/*
 * adi_engine.c — ModernADI 4-Component Engine + StoreAMD Headers (T2.2)
 *
 * Orchestrates commerce <-> adid <-> fairplayd <-> FairPlayIOKit natively on
 * ARM64 without Unicorn emulation, mirroring ipatool v2.8.1's
 * internal/sap/machine/modern_adi.go.
 */

#include "sapd_engines.h"
#include "sapd_loader.h"
#include "sapd_shims.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* --------------------------------------------------------------------------
 * Guest image entry-point offsets (relative to each image's mapped base)
 * -------------------------------------------------------------------------- */
#define STORE_AGENT_GLOBAL_INIT_OFF   0x1312fcULL
#define STORE_AGENT_GLOBAL_CLOSE_OFF  0x130eb4ULL

#define MODERN_ADI_START_OFF          0x1b4400ULL
#define MODERN_ADI_END_OFF            0x1d5124ULL
#define MODERN_ADI_OTP_OFF            0x1dab04ULL
#define MODERN_KEYBAG_ENTRY_OFF       0x16e0f8ULL

#define MODERN_ADID_ENTRY_OFF         0x11180ULL
#define MODERN_FAIRPLAYD_ENTRY_OFF    0x332040ULL

#define MODERN_KEXT_START_OFF         0x2bca984ULL
#define MODERN_KEXT_SETUP_OFF         0x2c67e50ULL
#define MODERN_KEXT_INIT_OFF          0x2bca714ULL
#define MODERN_KEXT_ENTRY_OFF         0x2cf978cULL
#define MODERN_KEXT_STACK_PROBE_OFF   0xb8c028ULL
#define MODERN_KEXT_STACK_EXPECT_OFF  0x2c66248ULL

#define ADI_MAX_OUTPUT_SIZE           (1u << 20)
#define ADI_HARDWARE_BLOCK_SIZE       20u
#define ADI_FAKE_HANDLE               0x10000001ULL

/* Zero-return pthread aliases required by commerce / StoreAgent. */
static const char *const k_store_agent_zero_return_aliases[] = {
    "_pthread_rwlock_rdlock",
    "_pthread_rwlock_rdlock$UNIX2003",
    "_pthread_mutex_init",
    "_pthread_mutex_destroy",
    "_pthread_rwlock_destroy",
};

/* CoreFP exports shared with runtime (commerce). */
static const char *const k_core_export_names[] = {
    "_WIn9UJ86JKdV4dM",
    "_X46O5IeS",
    "_YlCJ3lg",
    "_dku592fbFAj",
    "_fdjkDSAFjklaf2s",
    "_lxpgvVMLd0S7uRl",
};

#define ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* --------------------------------------------------------------------------
 * Engine struct
 * -------------------------------------------------------------------------- */
struct adi_engine {
    /* Shared read-only CoreFP.icxs mapping (owned by adi_engine). */
    uint8_t *icxs_map;
    size_t   icxs_len;

    /* Loaded Mach-O images (loaded once each). */
    sapd_image_t *corefp_img;
    sapd_image_t *runtime_img;  /* commerce */
    sapd_image_t *daemon_img;   /* adid */
    sapd_image_t *fairplay_img; /* fairplayd */
    sapd_image_t *kernel_img;   /* FairPlayIOKit (optional) */

    /* Shared CoreFP export table referenced by runtime_vm. */
    sapd_core_export_t core_exports[ARRAY_COUNT(k_core_export_names)];

    /* Per-component VM contexts. */
    sapd_vm_ctx_t runtime_vm;
    sapd_vm_ctx_t daemon_vm;
    sapd_vm_ctx_t fairplay_vm;
    sapd_vm_ctx_t kernel_vm;

    /* Runtime state captured during initialization. */
    uint64_t kernel_context;
    uint32_t store_global;
    void    *daemon_handler;
};

/* --------------------------------------------------------------------------
 * Guest function pointer typedefs
 * -------------------------------------------------------------------------- */
typedef uint64_t (*fn0_t)(void);
typedef uint64_t (*fn1_t)(uint64_t);
typedef uint64_t (*fn2_t)(uint64_t, uint64_t);
typedef uint64_t (*fn3_t)(uint64_t, uint64_t, uint64_t);
typedef uint64_t (*fn4_t)(uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*fn5_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*fn6_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

/* --------------------------------------------------------------------------
 * Error formatting & small utilities
 * -------------------------------------------------------------------------- */
static void set_err(char *err, size_t err_len, const char *fmt, ...) {
    if (err == NULL || err_len == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_len, fmt, ap);
    va_end(ap);
}

static void *vm_sym_resolver(void *ctx, const char *name) {
    return sapd_shim_resolve((sapd_vm_ctx_t *)ctx, name);
}

static int build_asset_path(char *dst, size_t dst_len, const char *dir, const char *name) {
    int n = snprintf(dst, dst_len, "%s/%s", dir, name);
    return (n > 0 && (size_t)n < dst_len) ? 0 : -1;
}

static sapd_image_t *load_asset_image(const char *asset_dir,
                                      const char *name,
                                      uint64_t required_page_offset,
                                      sapd_vm_ctx_t *vm,
                                      char *err,
                                      size_t err_len) {
    char bin_path[PATH_MAX];
    char reloc_path[PATH_MAX];
    char reloc_name[256];

    if (build_asset_path(bin_path, sizeof(bin_path), asset_dir, name) != 0) {
        set_err(err, err_len, "asset path too long: %s", name);
        return NULL;
    }
    int n = snprintf(reloc_name, sizeof(reloc_name), "%s.reloc", name);
    if (n <= 0 || (size_t)n >= sizeof(reloc_name) ||
        build_asset_path(reloc_path, sizeof(reloc_path), asset_dir, reloc_name) != 0) {
        set_err(err, err_len, "reloc path too long: %s", name);
        return NULL;
    }

    sapd_image_t *img = sapd_image_load(bin_path, reloc_path, required_page_offset,
                                        vm_sym_resolver, vm);
    if (img == NULL) {
        set_err(err, err_len, "failed to load %s", name);
    }
    return img;
}

static int map_icxs_once(const char *asset_dir,
                         uint8_t **out_map,
                         size_t *out_len,
                         char *err,
                         size_t err_len) {
    char path[PATH_MAX];
    if (build_asset_path(path, sizeof(path), asset_dir, "CoreFP.icxs") != 0) {
        set_err(err, err_len, "CoreFP.icxs path too long");
        return -1;
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        set_err(err, err_len, "open CoreFP.icxs: %s", strerror(errno));
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        set_err(err, err_len, "stat CoreFP.icxs failed");
        close(fd);
        return -1;
    }

    size_t len = (size_t)st.st_size;
    void *map = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        set_err(err, err_len, "mmap CoreFP.icxs: %s", strerror(errno));
        return -1;
    }

    *out_map = (uint8_t *)map;
    *out_len = len;
    return 0;
}

static int file_exists(const char *asset_dir, const char *name) {
    char path[PATH_MAX];
    if (build_asset_path(path, sizeof(path), asset_dir, name) != 0) {
        return 0;
    }
    return access(path, R_OK) == 0;
}

/* --------------------------------------------------------------------------
 * Base64 encoder for X-Apple-AMD / X-Apple-AMD-M headers
 * -------------------------------------------------------------------------- */
static char *base64_encode(const uint8_t *src, size_t len) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    size_t out_len = ((len + 2) / 3) * 4;
    char *out = (char *)malloc(out_len + 1);
    if (out == NULL) {
        return NULL;
    }

    size_t i = 0;
    size_t o = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)src[i] << 16) |
                     ((uint32_t)src[i + 1] << 8) |
                     ((uint32_t)src[i + 2]);
        out[o++] = tbl[(v >> 18) & 0x3f];
        out[o++] = tbl[(v >> 12) & 0x3f];
        out[o++] = tbl[(v >> 6) & 0x3f];
        out[o++] = tbl[v & 0x3f];
        i += 3;
    }
    if (i < len) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1 < len) {
            v |= (uint32_t)src[i + 1] << 8;
        }
        out[o++] = tbl[(v >> 18) & 0x3f];
        out[o++] = tbl[(v >> 12) & 0x3f];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 0x3f] : '=';
        out[o++] = '=';
    }
    out[o] = '\0';
    return out;
}

/* --------------------------------------------------------------------------
 * Cross-component callbacks
 * -------------------------------------------------------------------------- */
static int handle_fairplay_mach_rpc(void *ctx,
                                    const uint8_t *msg, size_t msg_len,
                                    int msg_id,
                                    uint8_t **out_reply, size_t *out_reply_len) {
    adi_engine_t *e = (adi_engine_t *)ctx;
    if (e == NULL || e->fairplay_vm.mach_port_callback == NULL) {
        return -1;
    }

    size_t recv_size = (msg_id > 0) ? (size_t)msg_id : 0;
    size_t buf_cap = (msg_len > recv_size) ? msg_len : recv_size;
    uint8_t *buf = (buf_cap > 0) ? (uint8_t *)calloc(1, buf_cap) : NULL;
    if (buf_cap > 0 && buf == NULL) {
        return -1;
    }
    if (msg != NULL && msg_len > 0) {
        memcpy(buf, msg, msg_len);
    }

    free(e->fairplay_vm.mach_msg_reply);
    e->fairplay_vm.mach_msg_reply = NULL;
    e->fairplay_vm.mach_msg_reply_len = 0;

    fn4_t cb = (fn4_t)e->fairplay_vm.mach_port_callback;
    sapd_vm_ctx_t *prev = sapd_vm_enter(&e->fairplay_vm);
    (void)cb(ADI_FAKE_HANDLE, (uint64_t)(uintptr_t)buf, (uint64_t)msg_len,
             e->fairplay_vm.mach_port_info);
    sapd_vm_leave(prev);

    free(buf);

    if (e->fairplay_vm.mach_msg_reply == NULL || e->fairplay_vm.mach_msg_reply_len == 0) {
        return -1;
    }

    uint8_t *reply = (uint8_t *)malloc(e->fairplay_vm.mach_msg_reply_len);
    if (reply == NULL) {
        return -1;
    }
    memcpy(reply, e->fairplay_vm.mach_msg_reply, e->fairplay_vm.mach_msg_reply_len);
    *out_reply = reply;
    *out_reply_len = e->fairplay_vm.mach_msg_reply_len;
    return 0;
}

static int handle_fairplay_message(void *ctx,
                                   const uint8_t *in_buf, size_t in_len,
                                   const uint8_t *req_buf, size_t req_len,
                                   int cmd,
                                   uint8_t **out_buf, size_t *out_len,
                                   uint8_t **out_resp, size_t *out_resp_len,
                                   int32_t *out_status) {
    adi_engine_t *e = (adi_engine_t *)ctx;
    if (e == NULL || out_buf == NULL || out_len == NULL ||
        out_resp == NULL || out_resp_len == NULL || out_status == NULL) {
        return -1;
    }

    size_t out_size = (cmd > 0) ? (size_t)cmd : 0;
    uint8_t *resp = (req_len > 0) ? (uint8_t *)malloc(req_len) : NULL;
    if (req_len > 0 && resp == NULL) {
        return -1;
    }
    if (req_buf != NULL && req_len > 0) {
        memcpy(resp, req_buf, req_len);
    }

    int32_t status = 0;

    if (e->kernel_img != NULL) {
        uint64_t *stack_probe = (uint64_t *)sapd_image_addr(e->kernel_img, MODERN_KEXT_STACK_PROBE_OFF);
        uint64_t expect = (uint64_t)(uintptr_t)sapd_image_addr(e->kernel_img, MODERN_KEXT_STACK_EXPECT_OFF);
        if (stack_probe == NULL || *stack_probe != expect) {
            free(resp);
            return -1;
        }

        void *entry = sapd_image_addr(e->kernel_img, MODERN_KEXT_ENTRY_OFF);
        if (entry == NULL) {
            free(resp);
            return -1;
        }

        sapd_vm_ctx_t *prev = sapd_vm_enter(&e->kernel_vm);
        status = (int32_t)((fn3_t)entry)((uint64_t)(uintptr_t)resp,
                                         (uint64_t)req_len,
                                         e->kernel_context);
        sapd_vm_leave(prev);
    } else {
        if (e->fairplay_vm.mach_port_callback == NULL) {
            free(resp);
            return -1;
        }

        fn4_t cb = (fn4_t)e->fairplay_vm.mach_port_callback;
        sapd_vm_ctx_t *prev = sapd_vm_enter(&e->fairplay_vm);
        (void)cb(ADI_FAKE_HANDLE, (uint64_t)(uintptr_t)resp,
                 (uint64_t)req_len, e->fairplay_vm.mach_port_info);
        sapd_vm_leave(prev);
        status = 0;
    }

    size_t copy_len = (in_len < out_size) ? in_len : out_size;
    uint8_t *out = (copy_len > 0) ? (uint8_t *)malloc(copy_len) : NULL;
    if (copy_len > 0 && out == NULL) {
        free(resp);
        return -1;
    }
    if (in_buf != NULL && copy_len > 0) {
        memcpy(out, in_buf, copy_len);
    }

    *out_buf = out;
    *out_len = copy_len;
    *out_resp = resp;
    *out_resp_len = req_len;
    *out_status = status;
    return 0;
}

/* --------------------------------------------------------------------------
 * Daemon XPC helpers
 * -------------------------------------------------------------------------- */
static int invoke_daemon_block(adi_engine_t *e, void *block, uint64_t arg) {
    if (block == NULL) {
        return -1;
    }
    uint64_t handler_addr = 0;
    memcpy(&handler_addr, (const uint8_t *)block + 16, sizeof(handler_addr));
    if (handler_addr == 0) {
        return -1;
    }

    fn2_t handler = (fn2_t)(uintptr_t)handler_addr;
    sapd_vm_ctx_t *prev = sapd_vm_enter(&e->daemon_vm);
    (void)handler((uint64_t)(uintptr_t)block, arg);
    sapd_vm_leave(prev);
    return 0;
}

static int run_daemon_xpc_locked(adi_engine_t *e,
                                 const uint8_t *req, size_t req_len,
                                 uint8_t **out_reply, size_t *out_reply_len,
                                 char *err, size_t err_len) {
    if (e->daemon_handler == NULL) {
        set_err(err, err_len, "modern ADI daemon handler is unavailable");
        return -1;
    }
    if (req == NULL || req_len == 0 || req_len > ADI_MAX_OUTPUT_SIZE) {
        set_err(err, err_len, "modern ADI XPC request is invalid");
        return -1;
    }

    free(e->daemon_vm.xpc_data);
    e->daemon_vm.xpc_data = (uint8_t *)malloc(req_len);
    if (e->daemon_vm.xpc_data == NULL) {
        set_err(err, err_len, "out of memory for XPC request");
        return -1;
    }
    memcpy(e->daemon_vm.xpc_data, req, req_len);
    e->daemon_vm.xpc_data_len = req_len;

    free(e->daemon_vm.xpc_reply);
    e->daemon_vm.xpc_reply = NULL;
    e->daemon_vm.xpc_reply_len = 0;
    e->daemon_vm.xpc_replied = 0;

    uint64_t req_obj = ++e->daemon_vm.xpc_next_object;
    if (invoke_daemon_block(e, e->daemon_handler, req_obj) != 0) {
        set_err(err, err_len, "failed to invoke modern ADI daemon handler");
        return -1;
    }

    if (!e->daemon_vm.xpc_replied || e->daemon_vm.xpc_reply == NULL ||
        e->daemon_vm.xpc_reply_len == 0) {
        set_err(err, err_len, "modern ADI XPC service returned no reply");
        return -1;
    }

    uint8_t *reply = (uint8_t *)malloc(e->daemon_vm.xpc_reply_len);
    if (reply == NULL) {
        set_err(err, err_len, "out of memory for XPC reply");
        return -1;
    }
    memcpy(reply, e->daemon_vm.xpc_reply, e->daemon_vm.xpc_reply_len);
    *out_reply = reply;
    *out_reply_len = e->daemon_vm.xpc_reply_len;
    return 0;
}

static int invoke_runtime_via_daemon(adi_engine_t *e,
                                     uint64_t offset,
                                     uint64_t a0, uint64_t a1, uint64_t a2,
                                     uint64_t a3, uint64_t a4, uint64_t a5,
                                     uint64_t *out_status,
                                     char *err, size_t err_len) {
    fn6_t fn = (fn6_t)sapd_image_addr(e->runtime_img, offset);
    if (fn == NULL) {
        set_err(err, err_len, "invalid runtime entry offset 0x%llx", (unsigned long long)offset);
        return -1;
    }

    /* First pass: runtime emits an XPC request via xpc_dictionary_set_data -> xpc_reply. */
    free(e->runtime_vm.xpc_reply);
    e->runtime_vm.xpc_reply = NULL;
    e->runtime_vm.xpc_reply_len = 0;
    free(e->runtime_vm.xpc_sync_reply);
    e->runtime_vm.xpc_sync_reply = NULL;
    e->runtime_vm.xpc_sync_reply_len = 0;

    sapd_vm_ctx_t *prev = sapd_vm_enter(&e->runtime_vm);
    (void)fn(a0, a1, a2, a3, a4, a5);
    sapd_vm_leave(prev);

    if (e->runtime_vm.xpc_reply == NULL || e->runtime_vm.xpc_reply_len == 0) {
        set_err(err, err_len, "modern ADI client created no daemon request");
        return -1;
    }

    uint8_t *req_copy = (uint8_t *)malloc(e->runtime_vm.xpc_reply_len);
    if (req_copy == NULL) {
        set_err(err, err_len, "out of memory copying daemon request");
        return -1;
    }
    memcpy(req_copy, e->runtime_vm.xpc_reply, e->runtime_vm.xpc_reply_len);
    size_t req_len = e->runtime_vm.xpc_reply_len;

    uint8_t *reply = NULL;
    size_t reply_len = 0;
    int rc = run_daemon_xpc_locked(e, req_copy, req_len, &reply, &reply_len, err, err_len);
    free(req_copy);
    if (rc != 0) {
        return rc;
    }

    /* Second pass: supply daemon reply synchronously and re-invoke. */
    e->runtime_vm.xpc_sync_reply = reply;
    e->runtime_vm.xpc_sync_reply_len = reply_len;

    prev = sapd_vm_enter(&e->runtime_vm);
    uint64_t status = fn(a0, a1, a2, a3, a4, a5);
    sapd_vm_leave(prev);

    if (out_status != NULL) {
        *out_status = status;
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * Component initialization
 * -------------------------------------------------------------------------- */
static int initialize_fairplay_kernel(adi_engine_t *e, char *err, size_t err_len) {
    void *start_fn = sapd_image_addr(e->kernel_img, MODERN_KEXT_START_OFF);
    void *setup_fn = sapd_image_addr(e->kernel_img, MODERN_KEXT_SETUP_OFF);
    void *init_fn  = sapd_image_addr(e->kernel_img, MODERN_KEXT_INIT_OFF);
    if (start_fn == NULL || setup_fn == NULL || init_fn == NULL) {
        set_err(err, err_len, "FairPlayIOKit entry points missing");
        return -1;
    }

    sapd_vm_ctx_t *prev = sapd_vm_enter(&e->kernel_vm);
    (void)((fn0_t)start_fn)();
    int32_t setup_status = (int32_t)((fn0_t)setup_fn)();
    sapd_vm_leave(prev);

    if (setup_status != 0) {
        set_err(err, err_len, "set up modern FairPlay kernel: status %d", setup_status);
        return -1;
    }

    uint64_t output = 0;
    void *task = calloc(1, 0x1000);
    if (task == NULL) {
        set_err(err, err_len, "allocate modern FairPlay kernel task failed");
        return -1;
    }

    prev = sapd_vm_enter(&e->kernel_vm);
    int32_t init_status = (int32_t)((fn4_t)init_fn)(0, (uint64_t)(uintptr_t)&output,
                                                    0, (uint64_t)(uintptr_t)task);
    sapd_vm_leave(prev);

    if (init_status != 0) {
        free(task);
        set_err(err, err_len, "initialize modern FairPlay kernel session: status %d", init_status);
        return -1;
    }
    if (output == 0) {
        free(task);
        set_err(err, err_len, "modern FairPlay kernel returned no session context");
        return -1;
    }

    e->kernel_context = output;
    return 0;
}

static int initialize_fairplay_daemon(adi_engine_t *e, char *err, size_t err_len) {
    fn3_t entry = (fn3_t)sapd_image_addr(e->fairplay_img, MODERN_FAIRPLAYD_ENTRY_OFF);
    if (entry == NULL) {
        set_err(err, err_len, "fairplayd entry point missing");
        return -1;
    }

    sapd_vm_ctx_t *prev = sapd_vm_enter(&e->fairplay_vm);
    if (setjmp(e->fairplay_vm.runloop_exit_jmp) == 0) {
        (void)entry(0, 0, 0);
    }
    sapd_vm_leave(prev);
    return 0;
}

static int initialize_daemon(adi_engine_t *e, char *err, size_t err_len) {
    fn4_t entry = (fn4_t)sapd_image_addr(e->daemon_img, MODERN_ADID_ENTRY_OFF);
    if (entry == NULL) {
        set_err(err, err_len, "adid entry point missing");
        return -1;
    }

    sapd_vm_ctx_t *prev = sapd_vm_enter(&e->daemon_vm);
    if (setjmp(e->daemon_vm.runloop_exit_jmp) == 0) {
        (void)entry(0, 0, 0, 0);
    }
    sapd_vm_leave(prev);

    if (e->daemon_vm.xpc_event_handler == NULL) {
        set_err(err, err_len, "initialize modern ADI daemon: no XPC event handler installed");
        return -1;
    }

    void *listener = e->daemon_vm.xpc_event_handler;
    uint64_t connection = ++e->daemon_vm.xpc_next_object;
    if (invoke_daemon_block(e, listener, connection) != 0) {
        set_err(err, err_len, "accept modern ADI daemon connection failed");
        return -1;
    }

    if (e->daemon_vm.xpc_event_handler == listener) {
        set_err(err, err_len, "modern ADI daemon did not install a request handler");
        return -1;
    }

    e->daemon_handler = e->daemon_vm.xpc_event_handler;
    return 0;
}

/* --------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------- */
adi_engine_t *adi_engine_open(const char *asset_dir,
                              const uint8_t identifier[16],
                              const uint8_t *state,
                              size_t state_len,
                              char *err,
                              size_t err_len) {
    if (asset_dir == NULL || identifier == NULL) {
        set_err(err, err_len, "invalid arguments to adi_engine_open");
        return NULL;
    }

    adi_engine_t *e = (adi_engine_t *)calloc(1, sizeof(*e));
    if (e == NULL) {
        set_err(err, err_len, "out of memory allocating adi_engine");
        return NULL;
    }

    sapd_vm_ctx_init(&e->runtime_vm);
    sapd_vm_ctx_init(&e->daemon_vm);
    sapd_vm_ctx_init(&e->fairplay_vm);
    sapd_vm_ctx_init(&e->kernel_vm);

    /* Map CoreFP.icxs ONCE and share across all 4 VM contexts. */
    if (map_icxs_once(asset_dir, &e->icxs_map, &e->icxs_len, err, err_len) != 0) {
        adi_engine_close(e);
        return NULL;
    }
    e->runtime_vm.icxs_map  = e->icxs_map;
    e->runtime_vm.icxs_len  = e->icxs_len;
    e->daemon_vm.icxs_map   = e->icxs_map;
    e->daemon_vm.icxs_len   = e->icxs_len;
    e->fairplay_vm.icxs_map = e->icxs_map;
    e->fairplay_vm.icxs_len = e->icxs_len;
    e->kernel_vm.icxs_map   = e->icxs_map;
    e->kernel_vm.icxs_len   = e->icxs_len;

    /* Load CoreFP once (if present) and share its 6 exports with runtime_vm. */
    if (file_exists(asset_dir, "CoreFP")) {
        e->corefp_img = load_asset_image(asset_dir, "CoreFP", 0, &e->runtime_vm, err, err_len);
        if (e->corefp_img == NULL) {
            adi_engine_close(e);
            return NULL;
        }
        for (size_t i = 0; i < ARRAY_COUNT(k_core_export_names); i++) {
            uint64_t off = sapd_image_export(e->corefp_img, k_core_export_names[i]);
            e->core_exports[i].name = k_core_export_names[i];
            e->core_exports[i].addr = (off != 0) ? sapd_image_addr(e->corefp_img, off) : NULL;
        }
        e->runtime_vm.core_exports = e->core_exports;
        e->runtime_vm.core_export_count = ARRAY_COUNT(k_core_export_names);
    }

    /* Configure runtime (commerce) zero-return pthread aliases. */
    e->runtime_vm.zero_return_aliases = k_store_agent_zero_return_aliases;
    e->runtime_vm.zero_return_alias_count = ARRAY_COUNT(k_store_agent_zero_return_aliases);

    e->runtime_img = load_asset_image(asset_dir, "commerce", 0, &e->runtime_vm, err, err_len);
    if (e->runtime_img == NULL) {
        adi_engine_close(e);
        return NULL;
    }

    /* Load adid with pause_runloop = 1. */
    e->daemon_vm.pause_runloop = 1;
    e->daemon_img = load_asset_image(asset_dir, "adid", 0, &e->daemon_vm, err, err_len);
    if (e->daemon_img == NULL) {
        adi_engine_close(e);
        return NULL;
    }

    /* Load fairplayd with pause_runloop = 1. */
    e->fairplay_vm.pause_runloop = 1;
    e->fairplay_img = load_asset_image(asset_dir, "fairplayd", 0, &e->fairplay_vm, err, err_len);
    if (e->fairplay_img == NULL) {
        adi_engine_close(e);
        return NULL;
    }

    /* Load FairPlayIOKit (optional) preserving its 0x510 intra-page offset. */
    if (file_exists(asset_dir, "FairPlayIOKit")) {
        e->kernel_img = load_asset_image(asset_dir, "FairPlayIOKit",
                                         SAPD_FAIRPLAY_KEXT_PAGE_OFFSET,
                                         &e->kernel_vm, err, err_len);
        if (e->kernel_img == NULL) {
            adi_engine_close(e);
            return NULL;
        }
    }

    /* Set host_uuid on all 4 VM contexts. */
    memcpy(e->runtime_vm.host_uuid, identifier, 16);
    memcpy(e->daemon_vm.host_uuid, identifier, 16);
    memcpy(e->fairplay_vm.host_uuid, identifier, 16);
    memcpy(e->kernel_vm.host_uuid, identifier, 16);

    if (state != NULL && state_len > 0) {
        if (sapd_vm_set_adi_file(&e->daemon_vm, SAPD_MODERN_ADI_STATE_PATH, state, state_len) != 0) {
            set_err(err, err_len, "failed to seed modern ADI state file");
            adi_engine_close(e);
            return NULL;
        }
    }

    /* Wire cross-component callbacks. */
    e->kernel_vm.mach_rpc_handler       = handle_fairplay_mach_rpc;
    e->kernel_vm.mach_rpc_handler_ctx   = e;
    e->fairplay_vm.fairplay_handler     = handle_fairplay_message;
    e->fairplay_vm.fairplay_handler_ctx = e;
    e->daemon_vm.fairplay_handler       = handle_fairplay_message;
    e->daemon_vm.fairplay_handler_ctx   = e;
    e->runtime_vm.fairplay_handler      = handle_fairplay_message;
    e->runtime_vm.fairplay_handler_ctx  = e;

    /* Initialize in exact modern_adi.go order. */
    if (e->kernel_img != NULL) {
        if (initialize_fairplay_kernel(e, err, err_len) != 0) {
            adi_engine_close(e);
            return NULL;
        }
    }

    if (initialize_fairplay_daemon(e, err, err_len) != 0) {
        adi_engine_close(e);
        return NULL;
    }

    if (initialize_daemon(e, err, err_len) != 0) {
        adi_engine_close(e);
        return NULL;
    }

    return e;
}

int adi_engine_start_provisioning(adi_engine_t *e,
                                  uint64_t dsid,
                                  const uint8_t *spim,
                                  size_t spim_len,
                                  uint8_t **out_cpim,
                                  size_t *out_cpim_len,
                                  uint32_t *out_session,
                                  char *err,
                                  size_t err_len) {
    if (e == NULL || e->runtime_img == NULL || out_cpim == NULL ||
        out_cpim_len == NULL || out_session == NULL) {
        set_err(err, err_len, "modern ADI runtime is unavailable");
        return -1;
    }

    uint64_t cpim_ptr = 0;
    uint32_t cpim_len = 0;
    uint32_t session  = 0;
    uint64_t status   = 0;

    if (invoke_runtime_via_daemon(e, MODERN_ADI_START_OFF,
                                  dsid,
                                  (uint64_t)(uintptr_t)spim,
                                  (uint64_t)spim_len,
                                  (uint64_t)(uintptr_t)&cpim_ptr,
                                  (uint64_t)(uintptr_t)&cpim_len,
                                  (uint64_t)(uintptr_t)&session,
                                  &status, err, err_len) != 0) {
        return -1;
    }

    if ((int32_t)status != 0) {
        set_err(err, err_len, "start modern ADI provisioning: status %d", (int32_t)status);
        return -1;
    }
    if (cpim_ptr == 0 || cpim_len == 0 || cpim_len > ADI_MAX_OUTPUT_SIZE) {
        set_err(err, err_len, "modern ADI returned invalid CPIM output");
        return -1;
    }

    uint8_t *cpim = (uint8_t *)malloc(cpim_len);
    if (cpim == NULL) {
        set_err(err, err_len, "out of memory for CPIM output");
        return -1;
    }
    memcpy(cpim, (const void *)(uintptr_t)cpim_ptr, cpim_len);

    *out_cpim = cpim;
    *out_cpim_len = cpim_len;
    *out_session = session;
    return 0;
}

int adi_engine_end_provisioning(adi_engine_t *e,
                                uint32_t session,
                                const uint8_t *setting_info,
                                size_t setting_len,
                                const uint8_t *transport_key,
                                size_t transport_len,
                                char *err,
                                size_t err_len) {
    if (e == NULL || e->runtime_img == NULL) {
        set_err(err, err_len, "modern ADI runtime is unavailable");
        return -1;
    }

    uint64_t status = 0;
    if (invoke_runtime_via_daemon(e, MODERN_ADI_END_OFF,
                                  (uint64_t)session,
                                  (uint64_t)(uintptr_t)setting_info,
                                  (uint64_t)setting_len,
                                  (uint64_t)(uintptr_t)transport_key,
                                  (uint64_t)transport_len,
                                  0,
                                  &status, err, err_len) != 0) {
        return -1;
    }

    if ((int32_t)status != 0) {
        set_err(err, err_len, "finish modern ADI provisioning: status %d", (int32_t)status);
        return -1;
    }
    return 0;
}

int adi_engine_request_otp(adi_engine_t *e,
                           uint64_t dsid,
                           uint8_t **out_mid,
                           size_t *out_mid_len,
                           uint8_t **out_otp,
                           size_t *out_otp_len,
                           char *err,
                           size_t err_len) {
    if (e == NULL || e->runtime_img == NULL || out_mid == NULL ||
        out_mid_len == NULL || out_otp == NULL || out_otp_len == NULL) {
        set_err(err, err_len, "modern ADI runtime is unavailable");
        return -1;
    }

    uint64_t mid_ptr = 0;
    uint32_t mid_len = 0;
    uint64_t otp_ptr = 0;
    uint32_t otp_len = 0;
    uint64_t status  = 0;

    if (invoke_runtime_via_daemon(e, MODERN_ADI_OTP_OFF,
                                  dsid,
                                  (uint64_t)(uintptr_t)&mid_ptr,
                                  (uint64_t)(uintptr_t)&mid_len,
                                  (uint64_t)(uintptr_t)&otp_ptr,
                                  (uint64_t)(uintptr_t)&otp_len,
                                  0,
                                  &status, err, err_len) != 0) {
        return -1;
    }

    if ((int32_t)status != 0) {
        set_err(err, err_len, "request modern ADI OTP: status %d", (int32_t)status);
        return -1;
    }
    if (mid_ptr == 0 || mid_len == 0 || mid_len > ADI_MAX_OUTPUT_SIZE ||
        otp_ptr == 0 || otp_len == 0 || otp_len > ADI_MAX_OUTPUT_SIZE) {
        set_err(err, err_len, "modern ADI returned invalid OTP output");
        return -1;
    }

    uint8_t *mid = (uint8_t *)malloc(mid_len);
    uint8_t *otp = (uint8_t *)malloc(otp_len);
    if (mid == NULL || otp == NULL) {
        free(mid);
        free(otp);
        set_err(err, err_len, "out of memory for OTP output");
        return -1;
    }
    memcpy(mid, (const void *)(uintptr_t)mid_ptr, mid_len);
    memcpy(otp, (const void *)(uintptr_t)otp_ptr, otp_len);

    *out_mid = mid;
    *out_mid_len = mid_len;
    *out_otp = otp;
    *out_otp_len = otp_len;
    return 0;
}

int adi_engine_import_keybag(adi_engine_t *e,
                             const uint8_t *hardware_id,
                             size_t hardware_id_len,
                             const uint8_t *keybag,
                             size_t keybag_len,
                             char *err,
                             size_t err_len) {
    if (e == NULL || e->runtime_img == NULL) {
        set_err(err, err_len, "modern ADI runtime is unavailable");
        return -1;
    }
    if (hardware_id == NULL || hardware_id_len == 0 || hardware_id_len > ADI_HARDWARE_BLOCK_SIZE) {
        set_err(err, err_len, "hardware ID must be 1..%u bytes", ADI_HARDWARE_BLOCK_SIZE);
        return -1;
    }

    uint8_t hw_block[ADI_HARDWARE_BLOCK_SIZE];
    memset(hw_block, 0, sizeof(hw_block));
    memcpy(hw_block, hardware_id, hardware_id_len);

    fn4_t init_fn = (fn4_t)sapd_image_addr(e->runtime_img, STORE_AGENT_GLOBAL_INIT_OFF);
    fn3_t kb_fn   = (fn3_t)sapd_image_addr(e->runtime_img, MODERN_KEYBAG_ENTRY_OFF);
    if (init_fn == NULL || kb_fn == NULL) {
        set_err(err, err_len, "keybag entry points missing");
        return -1;
    }

    uint32_t global = 0;
    sapd_vm_ctx_t *prev = sapd_vm_enter(&e->runtime_vm);
    int32_t init_status = (int32_t)init_fn(0,
                                           (uint64_t)(uintptr_t)hw_block,
                                           (uint64_t)(uintptr_t)SAPD_STORE_SC_INFO_PATH,
                                           (uint64_t)(uintptr_t)&global);
    sapd_vm_leave(prev);

    if (init_status != 0) {
        set_err(err, err_len, "initialize FairPlay keybag context: status %d", init_status);
        return -1;
    }
    if (global == 0) {
        set_err(err, err_len, "initialize FairPlay keybag context: null context");
        return -1;
    }

    prev = sapd_vm_enter(&e->runtime_vm);
    int32_t kb_status = (int32_t)kb_fn((uint64_t)global,
                                       (uint64_t)(uintptr_t)keybag,
                                       (uint64_t)keybag_len);
    sapd_vm_leave(prev);

    if (kb_status != 0) {
        set_err(err, err_len, "import FairPlay keybag: status %d", kb_status);
        return -1;
    }

    e->store_global = global;
    return 0;
}

int adi_engine_exchange_xpc(adi_engine_t *e,
                            const uint8_t *req,
                            size_t req_len,
                            uint8_t **out_reply,
                            size_t *out_reply_len,
                            char *err,
                            size_t err_len) {
    if (e == NULL || e->daemon_img == NULL || out_reply == NULL || out_reply_len == NULL) {
        set_err(err, err_len, "modern ADI daemon is unavailable");
        return -1;
    }
    return run_daemon_xpc_locked(e, req, req_len, out_reply, out_reply_len, err, err_len);
}

int adi_engine_get_state(const adi_engine_t *e,
                         uint8_t **out_state,
                         size_t *out_len,
                         char *err,
                         size_t err_len) {
    if (e == NULL || out_state == NULL || out_len == NULL) {
        set_err(err, err_len, "modern ADI runtime is unavailable");
        return -1;
    }

    size_t len = 0;
    const uint8_t *data = sapd_vm_get_adi_file(&e->daemon_vm, SAPD_MODERN_ADI_STATE_PATH, &len);
    if (data == NULL || len == 0) {
        set_err(err, err_len, "modern ADI state was not created");
        return -1;
    }

    uint8_t *copy = (uint8_t *)malloc(len);
    if (copy == NULL) {
        set_err(err, err_len, "out of memory copying modern ADI state");
        return -1;
    }
    memcpy(copy, data, len);
    *out_state = copy;
    *out_len = len;
    return 0;
}

void adi_engine_close(adi_engine_t *e) {
    if (e == NULL) {
        return;
    }

    if (e->store_global != 0 && e->runtime_img != NULL) {
        fn1_t close_fn = (fn1_t)sapd_image_addr(e->runtime_img, STORE_AGENT_GLOBAL_CLOSE_OFF);
        if (close_fn != NULL) {
            sapd_vm_ctx_t *prev = sapd_vm_enter(&e->runtime_vm);
            (void)close_fn((uint64_t)e->store_global);
            sapd_vm_leave(prev);
        }
        e->store_global = 0;
    }

    sapd_image_unload(e->kernel_img);
    sapd_image_unload(e->fairplay_img);
    sapd_image_unload(e->daemon_img);
    sapd_image_unload(e->runtime_img);
    sapd_image_unload(e->corefp_img);

    if (e->icxs_map != NULL && e->icxs_len > 0) {
        munmap(e->icxs_map, e->icxs_len);
    }

    sapd_vm_ctx_destroy(&e->kernel_vm);
    sapd_vm_ctx_destroy(&e->fairplay_vm);
    sapd_vm_ctx_destroy(&e->daemon_vm);
    sapd_vm_ctx_destroy(&e->runtime_vm);

    free(e);
}

int store_amd_headers(adi_engine_t *e,
                      const char *url,
                      char **out_amd,
                      char **out_amd_m,
                      char *err,
                      size_t err_len) {
    (void)url;
    if (e == NULL || out_amd == NULL || out_amd_m == NULL) {
        set_err(err, err_len, "invalid arguments to store_amd_headers");
        return -1;
    }

    uint8_t *mid = NULL;
    size_t mid_len = 0;
    uint8_t *otp = NULL;
    size_t otp_len = 0;

    if (adi_engine_request_otp(e, SAPD_STORE_ADI_DSID,
                               &mid, &mid_len,
                               &otp, &otp_len,
                               err, err_len) != 0) {
        return -1;
    }

    char *amd = base64_encode(otp, otp_len);
    char *amd_m = base64_encode(mid, mid_len);
    free(otp);
    free(mid);

    if (amd == NULL || amd_m == NULL) {
        free(amd);
        free(amd_m);
        set_err(err, err_len, "out of memory encoding AMD headers");
        return -1;
    }

    *out_amd = amd;
    *out_amd_m = amd_m;
    return 0;
}
