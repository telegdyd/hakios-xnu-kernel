/*
 * kbsync_engine.c — Native KBSync Generator (T2.1)
 *
 * Loads CoreFP, AppleMediaServices (for _jEHf8Xzsv8K dispose), and commerce
 * (with StoreAgent pthread zero-return aliases), initializes the StoreAgent
 * global context, generates the KBSync blob for dsid, and tears down cleanly.
 */
#include "sapd_engines.h"
#include "sapd_loader.h"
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

#define STORE_AGENT_GLOBAL_INIT_OFF   0x1312fcULL
#define STORE_AGENT_KBSYNC_ENTRY_OFF  0x19ae34ULL
#define STORE_AGENT_GLOBAL_CLOSE_OFF  0x130eb4ULL
#define KBSYNC_MAX_OUTPUT_SIZE        (16u * 1024u * 1024u)

static const char *const k_core_export_names[6] = {
    "_WIn9UJ86JKdV4dM",
    "_X46O5IeS",
    "_YlCJ3lg",
    "_dku592fbFAj",
    "_fdjkDSAFjklaf2s",
    "_lxpgvVMLd0S7uRl",
};

static const char *const k_store_agent_zero_return_aliases[] = {
    "_pthread_rwlock_rdlock",
    "_pthread_rwlock_rdlock$UNIX2003",
    "_pthread_mutex_init",
    "_pthread_mutex_destroy",
    "_pthread_rwlock_destroy",
};

typedef int32_t (*store_global_init_fn)(uint64_t unused,
                                        const uint8_t *hw_block,
                                        const char *sc_info_path,
                                        uint32_t *ctx_out);
typedef int32_t (*store_kbsync_fn)(uint32_t global_ctx,
                                   uint64_t dsid,
                                   uint64_t arg2,
                                   uint64_t arg3,
                                   uint8_t **out_buf,
                                   uint64_t *out_len);
typedef int32_t (*store_global_close_fn)(uint32_t global_ctx);
typedef void    (*store_dispose_fn)(void *ptr);

static void set_err(char *err, size_t err_len, const char *fmt, ...) {
    if (!err || err_len == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_len, fmt, ap);
    va_end(ap);
}

static void *kbsync_sym_resolver(void *ctx, const char *name) {
    return sapd_shim_resolve((sapd_vm_ctx_t *)ctx, name);
}

static int join_path(char *out, size_t out_len, const char *dir, const char *name) {
    int n = snprintf(out, out_len, "%s/%s", dir, name);
    return (n > 0 && (size_t)n < out_len) ? 0 : -1;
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

int kbsync_engine_generate(const char *asset_dir,
                           const uint8_t *hardware_id,
                           size_t hardware_id_len,
                           uint64_t dsid,
                           uint8_t **out_buf,
                           size_t *out_len,
                           char *err,
                           size_t err_len) {
    if (!asset_dir || asset_dir[0] == '\0') {
        set_err(err, err_len, "asset_dir is required");
        return -1;
    }
    if (!out_buf || !out_len) {
        set_err(err, err_len, "out_buf and out_len are required");
        return -1;
    }

    uint8_t hw_block[24];
    if (build_hw_block(hardware_id, hardware_id_len, hw_block) != 0) {
        set_err(err, err_len, "hardware ID must contain between 1 and 20 bytes");
        return -1;
    }

    int rc = -1;
    const uint8_t *icxs_map = NULL;
    size_t icxs_len = 0;
    sapd_image_t *corefp = NULL;
    sapd_image_t *ams = NULL;
    sapd_image_t *commerce = NULL;
    sapd_core_export_t core_exports[6];
    uint32_t global_ctx = 0;
    store_global_close_fn fn_close = NULL;
    store_dispose_fn fn_dispose = NULL;
    uint8_t *copy = NULL;

    sapd_vm_ctx_t vm;
    sapd_vm_ctx_init(&vm);
    vm.zero_return_aliases = k_store_agent_zero_return_aliases;
    vm.zero_return_alias_count =
        sizeof(k_store_agent_zero_return_aliases) / sizeof(k_store_agent_zero_return_aliases[0]);

    char path[PATH_MAX];
    char reloc_path[PATH_MAX];

    /* mmap CoreFP.icxs read-only. */
    if (join_path(path, sizeof(path), asset_dir, "CoreFP.icxs") != 0) {
        set_err(err, err_len, "CoreFP.icxs path too long");
        goto cleanup;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        set_err(err, err_len, "open %s: %s", path, strerror(errno));
        goto cleanup;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        set_err(err, err_len, "stat %s failed", path);
        close(fd);
        goto cleanup;
    }
    icxs_len = (size_t)st.st_size;
    void *mapped = mmap(NULL, icxs_len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        set_err(err, err_len, "mmap %s: %s", path, strerror(errno));
        icxs_len = 0;
        goto cleanup;
    }
    icxs_map = (const uint8_t *)mapped;
    vm.icxs_map = icxs_map;
    vm.icxs_len = icxs_len;
    vm.icxs_off = 0;

    /* Load CoreFP and resolve its 6 exports before loading companion images. */
    if (join_path(path, sizeof(path), asset_dir, "CoreFP") != 0 ||
        join_path(reloc_path, sizeof(reloc_path), asset_dir, "CoreFP.reloc") != 0) {
        set_err(err, err_len, "CoreFP path too long");
        goto cleanup;
    }
    corefp = sapd_image_load(path, reloc_path, 0, kbsync_sym_resolver, &vm);
    if (!corefp) {
        set_err(err, err_len, "failed to load CoreFP from %s", path);
        goto cleanup;
    }
    for (size_t i = 0; i < 6; i++) {
        uint64_t off = sapd_image_export(corefp, k_core_export_names[i]);
        void *addr = off ? sapd_image_addr(corefp, off) : NULL;
        if (!addr) {
            set_err(err, err_len, "missing CoreFP export %s", k_core_export_names[i]);
            goto cleanup;
        }
        core_exports[i].name = k_core_export_names[i];
        core_exports[i].addr = addr;
    }
    vm.core_exports = core_exports;
    vm.core_export_count = 6;

    /* Load AppleMediaServices for _jEHf8Xzsv8K dispose. */
    if (join_path(path, sizeof(path), asset_dir, "AppleMediaServices") != 0 ||
        join_path(reloc_path, sizeof(reloc_path), asset_dir, "AppleMediaServices.reloc") != 0) {
        set_err(err, err_len, "AppleMediaServices path too long");
        goto cleanup;
    }
    ams = sapd_image_load(path, reloc_path, 0, kbsync_sym_resolver, &vm);
    if (!ams) {
        set_err(err, err_len, "failed to load AppleMediaServices from %s", path);
        goto cleanup;
    }
    uint64_t dispose_off = sapd_image_export(ams, "_jEHf8Xzsv8K");
    fn_dispose = (store_dispose_fn)(dispose_off ? sapd_image_addr(ams, dispose_off) : NULL);
    if (!fn_dispose) {
        set_err(err, err_len, "missing AppleMediaServices export _jEHf8Xzsv8K");
        goto cleanup;
    }

    /* Load commerce. */
    if (join_path(path, sizeof(path), asset_dir, "commerce") != 0 ||
        join_path(reloc_path, sizeof(reloc_path), asset_dir, "commerce.reloc") != 0) {
        set_err(err, err_len, "commerce path too long");
        goto cleanup;
    }
    commerce = sapd_image_load(path, reloc_path, 0, kbsync_sym_resolver, &vm);
    if (!commerce) {
        set_err(err, err_len, "failed to load commerce from %s", path);
        goto cleanup;
    }

    store_global_init_fn fn_init =
        (store_global_init_fn)sapd_image_addr(commerce, STORE_AGENT_GLOBAL_INIT_OFF);
    store_kbsync_fn fn_kbsync =
        (store_kbsync_fn)sapd_image_addr(commerce, STORE_AGENT_KBSYNC_ENTRY_OFF);
    fn_close = (store_global_close_fn)sapd_image_addr(commerce, STORE_AGENT_GLOBAL_CLOSE_OFF);
    if (!fn_init || !fn_kbsync || !fn_close) {
        set_err(err, err_len, "commerce StoreAgent entry offset out of range");
        goto cleanup;
    }

    sapd_vm_ctx_t *prev = sapd_vm_enter(&vm);
    int32_t status = fn_init(0, hw_block, SAPD_STORE_SC_INFO_PATH, &global_ctx);
    sapd_vm_leave(prev);
    if (status != 0) {
        set_err(err, err_len, "StoreAgent global initialization returned %d", status);
        global_ctx = 0;
        goto cleanup;
    }
    if (global_ctx == 0) {
        set_err(err, err_len, "StoreAgent global initialization returned a null context");
        goto cleanup;
    }

    uint8_t *raw_ptr = NULL;
    uint64_t raw_len = 0;
    prev = sapd_vm_enter(&vm);
    status = fn_kbsync(global_ctx, dsid, 0, 1, &raw_ptr, &raw_len);
    sapd_vm_leave(prev);
    if (status != 0) {
        set_err(err, err_len, "StoreAgent KBSync returned %d", status);
        goto cleanup;
    }

    int out_err = 0;
    if (raw_len > KBSYNC_MAX_OUTPUT_SIZE) {
        set_err(err, err_len, "KBSync output is %llu bytes (max %u)",
                (unsigned long long)raw_len, KBSYNC_MAX_OUTPUT_SIZE);
        out_err = -1;
    } else if (raw_len > 0) {
        if (!raw_ptr) {
            set_err(err, err_len, "KBSync returned null output pointer");
            out_err = -1;
        } else {
            copy = (uint8_t *)malloc((size_t)raw_len);
            if (!copy) {
                set_err(err, err_len, "out of memory allocating %llu bytes",
                        (unsigned long long)raw_len);
                out_err = -1;
            } else {
                memcpy(copy, raw_ptr, (size_t)raw_len);
            }
        }
    }

    if (raw_ptr) {
        prev = sapd_vm_enter(&vm);
        fn_dispose(raw_ptr);
        sapd_vm_leave(prev);
    }

    if (out_err != 0) {
        free(copy);
        copy = NULL;
        goto cleanup;
    }

    *out_buf = copy;
    *out_len = (size_t)raw_len;
    copy = NULL;
    rc = 0;

cleanup:
    if (global_ctx && fn_close) {
        sapd_vm_ctx_t *prev = sapd_vm_enter(&vm);
        (void)fn_close(global_ctx);
        sapd_vm_leave(prev);
    }
    if (commerce) {
        sapd_image_unload(commerce);
    }
    if (ams) {
        sapd_image_unload(ams);
    }
    if (corefp) {
        sapd_image_unload(corefp);
    }
    if (icxs_map && icxs_len > 0) {
        munmap((void *)icxs_map, icxs_len);
    }
    free(copy);
    sapd_vm_ctx_destroy(&vm);
    memset(hw_block, 0, sizeof(hw_block));
    return rc;
}
