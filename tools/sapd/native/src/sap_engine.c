/*
 * sap_engine.c — Native SAP Signer Engine (T2.1)
 *
 * Loads CoreFP + AppleMediaServices via sapd_image_load(), resolves the 6
 * CoreFP exports and 5 SAP entry points, runs the 2-step Apple SAP handshake,
 * and exposes sap_engine_sign() / sap_engine_close().
 */
#include "sapd_engines.h"
#include "sapd_loader.h"
#include "sapd_net.h"
#include "sapd_shims.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define SAPD_MAX_OUTPUT_SIZE (16u * 1024u * 1024u)
#define SAPD_DEFAULT_VERSION 200u

static const char *const k_core_export_names[6] = {
    "_WIn9UJ86JKdV4dM",
    "_X46O5IeS",
    "_YlCJ3lg",
    "_dku592fbFAj",
    "_fdjkDSAFjklaf2s",
    "_lxpgvVMLd0S7uRl",
};

typedef int32_t (*sap_init_fn)(uint64_t *ctx_out, const uint8_t *hw_block);
typedef int32_t (*sap_exchange_fn)(uint32_t version,
                                   const uint8_t *hw_block,
                                   uint64_t ctx,
                                   const uint8_t *in_buf,
                                   uint32_t in_len,
                                   uint8_t **out_buf,
                                   uint64_t *out_len,
                                   int32_t *state_out);
typedef int32_t (*sap_sign_fn)(uint64_t ctx,
                               const uint8_t *in_buf,
                               uint32_t in_len,
                               uint8_t **out_buf,
                               uint64_t *out_len);
typedef int32_t (*sap_teardown_fn)(uint64_t ctx);
typedef void    (*sap_dispose_fn)(void *ptr);

struct sap_engine {
    sapd_vm_ctx_t      vm;
    sapd_core_export_t core_exports[6];

    const uint8_t *icxs_map;
    size_t         icxs_len;

    sapd_image_t *corefp;
    sapd_image_t *ams;

    sap_init_fn     fn_init;
    sap_exchange_fn fn_exchange;
    sap_sign_fn     fn_sign;
    sap_teardown_fn fn_teardown;
    sap_dispose_fn  fn_dispose;

    uint64_t sap_ctx;
    uint8_t  hw_block[24];
};

static void set_err(char *err, size_t err_len, const char *fmt, ...) {
    if (!err || err_len == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_len, fmt, ap);
    va_end(ap);
}

static void *engine_sym_resolver(void *ctx, const char *name) {
    return sapd_shim_resolve((sapd_vm_ctx_t *)ctx, name);
}

static int build_hw_block(const uint8_t *hw_id, size_t hw_len, uint8_t out[24]) {
    if (!hw_id || hw_len == 0 || hw_len > 20) {
        return -1;
    }
    memset(out, 0, 24);
    uint32_t n = (uint32_t)hw_len;
    out[0] = (uint8_t)(n & 0xffu);
    out[1] = (uint8_t)((n >> 8) & 0xffu);
    out[2] = (uint8_t)((n >> 16) & 0xffu);
    out[3] = (uint8_t)((n >> 24) & 0xffu);
    memcpy(out + 4, hw_id, hw_len);
    return 0;
}

static int join_path(char *out, size_t out_len, const char *dir, const char *name) {
    int n = snprintf(out, out_len, "%s/%s", dir, name);
    return (n > 0 && (size_t)n < out_len) ? 0 : -1;
}

static int map_icxs(const char *asset_dir,
                    const uint8_t **out_map,
                    size_t *out_len,
                    char *err,
                    size_t err_len) {
    char path[PATH_MAX];
    if (join_path(path, sizeof(path), asset_dir, "CoreFP.icxs") != 0) {
        set_err(err, err_len, "CoreFP.icxs path too long");
        return -1;
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        set_err(err, err_len, "open %s: %s", path, strerror(errno));
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        set_err(err, err_len, "stat %s failed", path);
        close(fd);
        return -1;
    }

    size_t len = (size_t)st.st_size;
    void *p = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        set_err(err, err_len, "mmap %s: %s", path, strerror(errno));
        return -1;
    }

    *out_map = (const uint8_t *)p;
    *out_len = len;
    return 0;
}

static int consume_output(sap_engine_t *e,
                          uint8_t *ptr,
                          uint64_t len,
                          uint8_t **out_buf,
                          size_t *out_len,
                          char *err,
                          size_t err_len) {
    int rc = 0;
    uint8_t *copy = NULL;

    if (len > SAPD_MAX_OUTPUT_SIZE) {
        set_err(err, err_len, "SAP output is %llu bytes (max %u)",
                (unsigned long long)len, SAPD_MAX_OUTPUT_SIZE);
        rc = -1;
    } else if (len > 0) {
        if (!ptr) {
            set_err(err, err_len, "SAP returned null output pointer");
            rc = -1;
        } else if (out_buf && out_len) {
            copy = (uint8_t *)malloc((size_t)len);
            if (!copy) {
                set_err(err, err_len, "out of memory allocating %llu bytes",
                        (unsigned long long)len);
                rc = -1;
            } else {
                memcpy(copy, ptr, (size_t)len);
            }
        }
    }

    if (ptr && e->fn_dispose) {
        sapd_vm_ctx_t *prev = sapd_vm_enter(&e->vm);
        e->fn_dispose(ptr);
        sapd_vm_leave(prev);
    }

    if (rc != 0) {
        free(copy);
        return -1;
    }

    if (out_buf && out_len) {
        *out_buf = copy;
        *out_len = (size_t)len;
    }
    return 0;
}

static void *resolve_export_addr(sapd_image_t *img,
                                 const char *name,
                                 char *err,
                                 size_t err_len) {
    uint64_t off = sapd_image_export(img, name);
    if (off == 0) {
        set_err(err, err_len, "missing export %s", name);
        return NULL;
    }
    void *addr = sapd_image_addr(img, off);
    if (!addr) {
        set_err(err, err_len, "export %s offset 0x%llx out of range",
                name, (unsigned long long)off);
        return NULL;
    }
    return addr;
}

sap_engine_t *sap_engine_init(const sap_config_t *cfg, char *err, size_t err_len) {
    if (!cfg || !cfg->asset_dir || cfg->asset_dir[0] == '\0') {
        set_err(err, err_len, "sap_config.asset_dir is required");
        return NULL;
    }

    uint8_t hw_block[24];
    if (build_hw_block(cfg->hardware_id, cfg->hardware_id_len, hw_block) != 0) {
        set_err(err, err_len, "hardware ID must contain between 1 and 20 bytes");
        return NULL;
    }

    uint32_t version = cfg->version ? cfg->version : SAPD_DEFAULT_VERSION;
    const char *cert_url = (cfg->cert_url && cfg->cert_url[0]) ? cfg->cert_url : SAPD_URL_SAP_CERT;
    const char *setup_url = (cfg->setup_url && cfg->setup_url[0]) ? cfg->setup_url : SAPD_URL_SAP_SETUP;

    sap_engine_t *e = (sap_engine_t *)calloc(1, sizeof(*e));
    if (!e) {
        set_err(err, err_len, "out of memory allocating sap_engine");
        return NULL;
    }

    sapd_vm_ctx_init(&e->vm);
    memcpy(e->hw_block, hw_block, sizeof(hw_block));

    if (map_icxs(cfg->asset_dir, &e->icxs_map, &e->icxs_len, err, err_len) != 0) {
        sap_engine_close(e);
        return NULL;
    }
    e->vm.icxs_map = e->icxs_map;
    e->vm.icxs_len = e->icxs_len;
    e->vm.icxs_off = 0;

    char img_path[PATH_MAX];
    char reloc_path[PATH_MAX];
    if (join_path(img_path, sizeof(img_path), cfg->asset_dir, "CoreFP") != 0 ||
        join_path(reloc_path, sizeof(reloc_path), cfg->asset_dir, "CoreFP.reloc") != 0) {
        set_err(err, err_len, "CoreFP path too long");
        sap_engine_close(e);
        return NULL;
    }

    e->corefp = sapd_image_load(img_path, reloc_path, 0, engine_sym_resolver, &e->vm);
    if (!e->corefp) {
        set_err(err, err_len, "failed to load CoreFP from %s", img_path);
        sap_engine_close(e);
        return NULL;
    }

    for (size_t i = 0; i < 6; i++) {
        void *addr = resolve_export_addr(e->corefp, k_core_export_names[i], err, err_len);
        if (!addr) {
            sap_engine_close(e);
            return NULL;
        }
        e->core_exports[i].name = k_core_export_names[i];
        e->core_exports[i].addr = addr;
    }
    e->vm.core_exports = e->core_exports;
    e->vm.core_export_count = 6;

    if (join_path(img_path, sizeof(img_path), cfg->asset_dir, "AppleMediaServices") != 0 ||
        join_path(reloc_path, sizeof(reloc_path), cfg->asset_dir, "AppleMediaServices.reloc") != 0) {
        set_err(err, err_len, "AppleMediaServices path too long");
        sap_engine_close(e);
        return NULL;
    }

    e->ams = sapd_image_load(img_path, reloc_path, 0, engine_sym_resolver, &e->vm);
    if (!e->ams) {
        set_err(err, err_len, "failed to load AppleMediaServices from %s", img_path);
        sap_engine_close(e);
        return NULL;
    }

    e->fn_init     = (sap_init_fn)resolve_export_addr(e->ams, "_cp2g1b9ro", err, err_len);
    e->fn_exchange = (sap_exchange_fn)resolve_export_addr(e->ams, "_Mib5yocT", err, err_len);
    e->fn_sign     = (sap_sign_fn)resolve_export_addr(e->ams, "_Fc3vhtJDvr", err, err_len);
    e->fn_teardown = (sap_teardown_fn)resolve_export_addr(e->ams, "_IPaI1oem5iL", err, err_len);
    e->fn_dispose  = (sap_dispose_fn)resolve_export_addr(e->ams, "_jEHf8Xzsv8K", err, err_len);
    if (!e->fn_init || !e->fn_exchange || !e->fn_sign || !e->fn_teardown || !e->fn_dispose) {
        sap_engine_close(e);
        return NULL;
    }

    /* Step 1: initialize SAP session context. */
    uint64_t sap_ctx = 0;
    sapd_vm_ctx_t *prev = sapd_vm_enter(&e->vm);
    int32_t status = e->fn_init(&sap_ctx, e->hw_block);
    sapd_vm_leave(prev);
    if (status != 0) {
        set_err(err, err_len, "SAP initialization returned %d", status);
        sap_engine_close(e);
        return NULL;
    }
    if (sap_ctx == 0) {
        set_err(err, err_len, "SAP initialization returned a null context");
        sap_engine_close(e);
        return NULL;
    }
    e->sap_ctx = sap_ctx;

    /* Step 2: fetch SAP setup certificate. */
    uint8_t *cert = NULL;
    size_t cert_len = 0;
    if (sap_net_fetch_cert(cert_url, &cert, &cert_len, err, err_len) != 0) {
        sap_engine_close(e);
        return NULL;
    }
    if (cert_len > UINT32_MAX) {
        free(cert);
        set_err(err, err_len, "SAP certificate is too large");
        sap_engine_close(e);
        return NULL;
    }

    /* Step 3: first exchange (certificate -> setup request). */
    uint8_t *req_ptr = NULL;
    uint64_t req_raw_len = 0;
    int32_t state = 0;
    prev = sapd_vm_enter(&e->vm);
    status = e->fn_exchange(version, e->hw_block, e->sap_ctx,
                            cert, (uint32_t)cert_len,
                            &req_ptr, &req_raw_len, &state);
    sapd_vm_leave(prev);
    free(cert);
    if (status != 0) {
        set_err(err, err_len, "SAP exchange (step 1) returned %d", status);
        sap_engine_close(e);
        return NULL;
    }

    uint8_t *req = NULL;
    size_t req_len = 0;
    if (consume_output(e, req_ptr, req_raw_len, &req, &req_len, err, err_len) != 0) {
        sap_engine_close(e);
        return NULL;
    }
    if (state != 1) {
        free(req);
        set_err(err, err_len, "SAP setup entered unexpected state %d", state);
        sap_engine_close(e);
        return NULL;
    }
    if (req_len == 0) {
        free(req);
        set_err(err, err_len, "SAP setup message is empty");
        sap_engine_close(e);
        return NULL;
    }

    /* Step 4: send setup request to Apple. */
    uint8_t *reply = NULL;
    size_t reply_len = 0;
    if (sap_net_exchange(setup_url, req, req_len, &reply, &reply_len, err, err_len) != 0) {
        free(req);
        sap_engine_close(e);
        return NULL;
    }
    free(req);
    if (reply_len > UINT32_MAX) {
        free(reply);
        set_err(err, err_len, "SAP setup reply is too large");
        sap_engine_close(e);
        return NULL;
    }

    /* Step 5: second exchange (reply -> complete setup). */
    uint8_t *out_ptr = NULL;
    uint64_t out_raw_len = 0;
    state = 0;
    prev = sapd_vm_enter(&e->vm);
    status = e->fn_exchange(version, e->hw_block, e->sap_ctx,
                            reply, (uint32_t)reply_len,
                            &out_ptr, &out_raw_len, &state);
    sapd_vm_leave(prev);
    free(reply);
    if (status != 0) {
        set_err(err, err_len, "SAP exchange (step 2) returned %d", status);
        sap_engine_close(e);
        return NULL;
    }
    if (consume_output(e, out_ptr, out_raw_len, NULL, NULL, err, err_len) != 0) {
        sap_engine_close(e);
        return NULL;
    }
    if (state != 0) {
        set_err(err, err_len, "SAP setup completed in unexpected state %d", state);
        sap_engine_close(e);
        return NULL;
    }

    return e;
}

int sap_engine_sign(sap_engine_t *e,
                    const uint8_t *input,
                    size_t input_len,
                    uint8_t **out_sig,
                    size_t *out_len,
                    char *err,
                    size_t err_len) {
    if (!e || !e->sap_ctx || !e->fn_sign) {
        set_err(err, err_len, "SAP engine is not initialized");
        return -1;
    }
    if (!out_sig || !out_len) {
        set_err(err, err_len, "out_sig and out_len are required");
        return -1;
    }
    if (input_len > UINT32_MAX) {
        set_err(err, err_len, "SAP signing input is too large");
        return -1;
    }

    uint8_t *sig_ptr = NULL;
    uint64_t sig_raw_len = 0;
    sapd_vm_ctx_t *prev = sapd_vm_enter(&e->vm);
    int32_t status = e->fn_sign(e->sap_ctx, input, (uint32_t)input_len,
                                &sig_ptr, &sig_raw_len);
    sapd_vm_leave(prev);
    if (status != 0) {
        set_err(err, err_len, "SAP signing returned %d", status);
        return -1;
    }

    if (consume_output(e, sig_ptr, sig_raw_len, out_sig, out_len, err, err_len) != 0) {
        return -1;
    }
    if (*out_len == 0) {
        free(*out_sig);
        *out_sig = NULL;
        set_err(err, err_len, "SAP signature is empty");
        return -1;
    }
    return 0;
}

void sap_engine_close(sap_engine_t *e) {
    if (!e) {
        return;
    }

    if (e->sap_ctx && e->fn_teardown) {
        sapd_vm_ctx_t *prev = sapd_vm_enter(&e->vm);
        (void)e->fn_teardown(e->sap_ctx);
        sapd_vm_leave(prev);
        e->sap_ctx = 0;
    }

    if (e->ams) {
        sapd_image_unload(e->ams);
        e->ams = NULL;
    }
    if (e->corefp) {
        sapd_image_unload(e->corefp);
        e->corefp = NULL;
    }

    if (e->icxs_map && e->icxs_len > 0) {
        munmap((void *)e->icxs_map, e->icxs_len);
        e->icxs_map = NULL;
        e->icxs_len = 0;
    }

    sapd_vm_ctx_destroy(&e->vm);
    memset(e->hw_block, 0, sizeof(e->hw_block));
    free(e);
}
