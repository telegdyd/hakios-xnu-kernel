/*
 * sapd_shims.h — Per-VM shim context & symbol resolution API (T1.3)
 *
 * Mirrors the per-instance state of ipatool's internal/sap/machine/shims.go.
 * All stateful C shims access the active guest image via thread-local
 * g_sapd_vm, switching cleanly on cross-component calls (commerce -> adid ->
 * fairplayd -> FairPlayIOKit).
 */
#ifndef SAPD_SHIMS_H
#define SAPD_SHIMS_H

#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAPD_MODERN_ADI_STATE_PATH "/var/db/fpsd/adi/adi.pb"
#define SAPD_STORE_SC_INFO_PATH    "/Users/Shared/SC Info"

/* Virtual in-memory file (e.g. /var/db/fpsd/adi/adi.pb). */
typedef struct sapd_adi_file {
    char    *path;
    uint8_t *data;
    size_t   len;
    size_t   cap;
} sapd_adi_file_t;

/* Named export address entry (CoreFP exports exposed to companion images). */
typedef struct sapd_core_export {
    const char *name;
    void       *addr;
} sapd_core_export_t;

/*
 * FairPlay message handler callback (adid/runtime -> fairplayd).
 * Matches ipatool fairPlayHandler func(in, req []byte, cmd int) (out, resp []byte, status int32, err error).
 * On success returns 0 and sets *out_status; caller frees *out_buf and *out_resp.
 */
typedef int (*sapd_fairplay_handler_fn)(void *ctx,
                                        const uint8_t *in_buf, size_t in_len,
                                        const uint8_t *req_buf, size_t req_len,
                                        int cmd,
                                        uint8_t **out_buf, size_t *out_len,
                                        uint8_t **out_resp, size_t *out_resp_len,
                                        int32_t *out_status);

/*
 * Mach RPC handler callback (fairplayd -> FairPlayIOKit).
 * Matches ipatool machRPCHandler func(msg []byte, id int) ([]byte, error).
 * On success returns 0; caller frees *out_reply.
 */
typedef int (*sapd_mach_rpc_handler_fn)(void *ctx,
                                        const uint8_t *msg, size_t msg_len,
                                        int msg_id,
                                        uint8_t **out_reply, size_t *out_reply_len);

/* Per-guest-image execution context. */
typedef struct sapd_vm_ctx {
    /* Machine identity */
    uint8_t host_uuid[16];

    /* Shared read-only mmap of CoreFP.icxs (owned externally) */
    const uint8_t *icxs_map;
    size_t         icxs_len;
    size_t         icxs_off;

    /* In-memory ADI virtual filesystem */
    sapd_adi_file_t *adi_files;
    size_t           adi_file_count;
    size_t           adi_file_cap;
    char             adi_path[512];
    size_t           adi_offset;

    /* XPC state */
    void    *xpc_objects;
    uint64_t xpc_next_object;
    void    *xpc_event_handler;
    uint8_t *xpc_data;
    size_t   xpc_data_len;
    uint8_t *xpc_reply;
    size_t   xpc_reply_len;
    int      xpc_replied;
    uint8_t *xpc_sync_reply;
    size_t   xpc_sync_reply_len;

    /* Mach port & message reply state */
    void    *mach_port_callback;
    void    *mach_port_context;
    uint64_t mach_port_info;
    uint8_t *mach_msg_reply;
    size_t   mach_msg_reply_len;

    /* Cross-component dispatch handlers */
    sapd_fairplay_handler_fn fairplay_handler;
    void                    *fairplay_handler_ctx;
    sapd_mach_rpc_handler_fn mach_rpc_handler;
    void                    *mach_rpc_handler_ctx;

    /* CoreFP exported symbols (e.g. _WIn9UJ86JKdV4dM, etc.) */
    const sapd_core_export_t *core_exports;
    size_t                    core_export_count;

    /* Runloop pause control for adid / fairplayd initialization */
    int     pause_runloop;
    jmp_buf runloop_exit_jmp;

    /* IOKit / C++ vtable pointers */
    void *aes_vtable;
    void *aes_service;
    void *buffer_vtable;

    /* Symbols aliased to a stub returning 0 (e.g. StoreAgent pthread stubs) */
    const char *const *zero_return_aliases;
    size_t             zero_return_alias_count;

    /* Miscellaneous POSIX / platform state */
    int      guest_errno;
    uint32_t io_iterator;
    void    *alloc_tracker;
    char     last_error[256];
} sapd_vm_ctx_t;

/* Active VM context for the current thread. */
extern _Thread_local sapd_vm_ctx_t *g_sapd_vm;

/* Context-switch helpers for cross-component calls. */
static inline sapd_vm_ctx_t *sapd_vm_enter(sapd_vm_ctx_t *target) {
    sapd_vm_ctx_t *prev = g_sapd_vm;
    g_sapd_vm = target;
    return prev;
}

static inline void sapd_vm_leave(sapd_vm_ctx_t *prev) {
    g_sapd_vm = prev;
}

/* Lifecycle helpers. */
void sapd_vm_ctx_init(sapd_vm_ctx_t *ctx);
void sapd_vm_ctx_destroy(sapd_vm_ctx_t *ctx);

/* ADI virtual file helpers. */
int            sapd_vm_set_adi_file(sapd_vm_ctx_t *ctx,
                                    const char *path,
                                    const uint8_t *data,
                                    size_t len);
const uint8_t *sapd_vm_get_adi_file(const sapd_vm_ctx_t *ctx,
                                    const char *path,
                                    size_t *out_len);

/*
 * Resolve an imported symbol name to a native C shim function or data address.
 * Checks ctx->core_exports, ctx->zero_return_aliases, and the built-in shim
 * table. Returns a diagnostic stub for unknown imports rather than NULL when
 * a callable symbol is requested.
 */
void *sapd_shim_resolve(sapd_vm_ctx_t *ctx, const char *symbol);

#ifdef __cplusplus
}
#endif

#endif /* SAPD_SHIMS_H */
