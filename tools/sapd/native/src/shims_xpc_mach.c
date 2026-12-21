/*
 * shims_xpc_mach.c — Virtual filesystem, XPC, Mach, FairPlay, and IOKit C++
 * shims (T1.3).
 *
 * Ports the VFS/XPC/Mach/IOKit portions of ipatool
 * internal/sap/machine/shim_platform.go.
 */
#include "sapd_shims.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

extern int sapd_emulate_ioaes(const uint8_t *source, size_t source_len,
                              const uint8_t *iv, size_t iv_len,
                              uint32_t operation,
                              const uint8_t *key_data, size_t key_data_len,
                              uint8_t *destination, size_t dest_cap,
                              uint8_t *out_iv);

#define SAPD_FAKE_HANDLE        0xffffffffffffffffULL
#define SAPD_COREFP_FD          3
#define SAPD_ADI_FD             5
#define SAPD_XPC_DICT_TYPE      0xffff100000000001ULL
#define SAPD_XPC_SYNC_REPLY_ID  0xffff200000000001ULL
#define SAPD_ICXS_PATH          "./../CoreFP.icxs"
#define SAPD_MAX_MACH_MSG_SIZE  (1u << 20)
#define SAPD_MAX_GUEST_TRANSFER (64u << 20)

/* ---------- Helpers ---------- */

static void set_guest_errno(int err) {
    if (g_sapd_vm) {
        g_sapd_vm->guest_errno = err;
    }
}

static int is_icxs_path(const char *path) {
    if (!path) {
        return 0;
    }
    return strcmp(path, SAPD_ICXS_PATH) == 0 ||
           strstr(path, "CoreFP.icxs") != NULL;
}

static int is_adi_path(const char *path) {
    if (!path) {
        return 0;
    }
    return strcmp(path, SAPD_MODERN_ADI_STATE_PATH) == 0 ||
           strstr(path, "adi.pb") != NULL ||
           strstr(path, "adi-") != NULL;
}

/* ---------- Virtual filesystem shims ---------- */

int sapd_shim_open(const char *path, int oflag, ...) {
    if (!g_sapd_vm || !path) {
        set_guest_errno(ENOENT);
        return -1;
    }
    if (strcmp(path, "/var/db") == 0 || strcmp(path, "/var/setup") == 0) {
        return 4;
    }
    if (is_icxs_path(path)) {
        if (!g_sapd_vm->icxs_map || g_sapd_vm->icxs_len == 0) {
            set_guest_errno(ENOENT);
            return -1;
        }
        g_sapd_vm->icxs_off = 0;
        return SAPD_COREFP_FD;
    }
    if (is_adi_path(path)) {
        size_t flen = 0;
        const uint8_t *existing = sapd_vm_get_adi_file(g_sapd_vm, path, &flen);
        if (!existing) {
            if ((oflag & 0x200) == 0) { /* O_CREAT on Darwin is 0x0200 */
                set_guest_errno(ENOENT);
                return -1;
            }
            (void)sapd_vm_set_adi_file(g_sapd_vm, path, NULL, 0);
        }
        strncpy(g_sapd_vm->adi_path, path, sizeof(g_sapd_vm->adi_path) - 1);
        g_sapd_vm->adi_path[sizeof(g_sapd_vm->adi_path) - 1] = '\0';
        g_sapd_vm->adi_offset = 0;
        return SAPD_ADI_FD;
    }
    set_guest_errno(ENOENT);
    return -1;
}

int64_t sapd_shim_read(int fd, void *buf, size_t count) {
    if (!g_sapd_vm || !buf) {
        set_guest_errno(EBADF);
        return -1;
    }
    if (fd == SAPD_COREFP_FD) {
        if (!g_sapd_vm->icxs_map || g_sapd_vm->icxs_off >= g_sapd_vm->icxs_len) {
            return 0;
        }
        size_t avail = g_sapd_vm->icxs_len - g_sapd_vm->icxs_off;
        size_t n = count < avail ? count : avail;
        memcpy(buf, g_sapd_vm->icxs_map + g_sapd_vm->icxs_off, n);
        g_sapd_vm->icxs_off += n;
        return (int64_t)n;
    }
    if (fd == SAPD_ADI_FD) {
        size_t flen = 0;
        const uint8_t *data = sapd_vm_get_adi_file(g_sapd_vm, g_sapd_vm->adi_path, &flen);
        if (!data || g_sapd_vm->adi_offset >= flen) {
            return 0;
        }
        size_t avail = flen - g_sapd_vm->adi_offset;
        size_t n = count < avail ? count : avail;
        memcpy(buf, data + g_sapd_vm->adi_offset, n);
        g_sapd_vm->adi_offset += n;
        return (int64_t)n;
    }
    set_guest_errno(EBADF);
    return -1;
}

int64_t sapd_shim_write(int fd, const void *buf, size_t count) {
    if (!g_sapd_vm || !buf || fd != SAPD_ADI_FD) {
        set_guest_errno(EBADF);
        return -1;
    }
    size_t flen = 0;
    const uint8_t *existing = sapd_vm_get_adi_file(g_sapd_vm, g_sapd_vm->adi_path, &flen);
    size_t end = g_sapd_vm->adi_offset + count;
    size_t new_len = end > flen ? end : flen;
    uint8_t *tmp = (uint8_t *)calloc(1, new_len ? new_len : 1);
    if (!tmp) {
        set_guest_errno(ENOMEM);
        return -1;
    }
    if (existing && flen > 0) {
        memcpy(tmp, existing, flen);
    }
    if (count > 0) {
        memcpy(tmp + g_sapd_vm->adi_offset, buf, count);
    }
    int rc = sapd_vm_set_adi_file(g_sapd_vm, g_sapd_vm->adi_path, tmp, new_len);
    free(tmp);
    if (rc != 0) {
        set_guest_errno(ENOMEM);
        return -1;
    }
    g_sapd_vm->adi_offset += count;
    return (int64_t)count;
}

int sapd_shim_close(int fd) {
    (void)fd;
    return 0;
}

int sapd_shim_fstat(int fd, struct stat *st) {
    if (!g_sapd_vm || !st) {
        set_guest_errno(EINVAL);
        return -1;
    }
    memset(st, 0, sizeof(*st));
    if (fd == SAPD_COREFP_FD) {
        st->st_mode = S_IFREG | 0444;
        st->st_size = (off_t)g_sapd_vm->icxs_len;
        return 0;
    }
    if (fd == SAPD_ADI_FD) {
        size_t flen = 0;
        (void)sapd_vm_get_adi_file(g_sapd_vm, g_sapd_vm->adi_path, &flen);
        st->st_mode = S_IFREG | 0600;
        st->st_size = (off_t)flen;
        return 0;
    }
    set_guest_errno(EBADF);
    return -1;
}

int sapd_shim_ftruncate(int fd, int64_t length) {
    if (!g_sapd_vm || fd != SAPD_ADI_FD || length < 0) {
        set_guest_errno(EINVAL);
        return -1;
    }
    size_t target = (size_t)length;
    size_t flen = 0;
    const uint8_t *existing = sapd_vm_get_adi_file(g_sapd_vm, g_sapd_vm->adi_path, &flen);
    uint8_t *tmp = (uint8_t *)calloc(1, target ? target : 1);
    if (!tmp) {
        set_guest_errno(ENOMEM);
        return -1;
    }
    if (existing && flen > 0 && target > 0) {
        memcpy(tmp, existing, flen < target ? flen : target);
    }
    int rc = sapd_vm_set_adi_file(g_sapd_vm, g_sapd_vm->adi_path, tmp, target);
    free(tmp);
    return rc;
}

int sapd_shim_lstat(const char *path, struct stat *st) {
    if (!g_sapd_vm || !path || !st) {
        set_guest_errno(ENOENT);
        return -1;
    }
    memset(st, 0, sizeof(*st));
    if (is_icxs_path(path)) {
        if (!g_sapd_vm->icxs_map) {
            set_guest_errno(ENOENT);
            return -1;
        }
        st->st_mode = S_IFREG | 0444;
        st->st_size = (off_t)g_sapd_vm->icxs_len;
        return 0;
    }
    if (is_adi_path(path)) {
        size_t flen = 0;
        const uint8_t *data = sapd_vm_get_adi_file(g_sapd_vm, path, &flen);
        if (!data) {
            set_guest_errno(ENOENT);
            return -1;
        }
        st->st_mode = S_IFREG | 0600;
        st->st_size = (off_t)flen;
        return 0;
    }
    if (strstr(path, "SC Info") != NULL ||
        strcmp(path, "/var/db/fpsd/adi") == 0 ||
        strcmp(path, "/var/db") == 0 ||
        strcmp(path, "/var/setup") == 0) {
        st->st_mode = S_IFDIR | 0755;
        return 0;
    }
    set_guest_errno(ENOENT);
    return -1;
}

int sapd_shim_unlink(const char *path) {
    if (!g_sapd_vm || !path) {
        return 0;
    }
    for (size_t i = 0; i < g_sapd_vm->adi_file_count; i++) {
        if (g_sapd_vm->adi_files[i].path &&
            strcmp(g_sapd_vm->adi_files[i].path, path) == 0) {
            free(g_sapd_vm->adi_files[i].data);
            g_sapd_vm->adi_files[i].data = NULL;
            g_sapd_vm->adi_files[i].len = 0;
            g_sapd_vm->adi_files[i].cap = 0;
            return 0;
        }
    }
    return 0;
}

/* ---------- XPC shims ---------- */

void *sapd_shim_xpc_connection_create_mach_service(const char *name, void *q, uint64_t flags) {
    (void)name;
    (void)q;
    (void)flags;
    return (void *)(uintptr_t)SAPD_FAKE_HANDLE;
}

void *sapd_shim_xpc_connection_send_message_with_reply_sync(void *conn, void *msg) {
    (void)conn;
    (void)msg;
    return (void *)(uintptr_t)SAPD_XPC_SYNC_REPLY_ID;
}

void sapd_shim_xpc_connection_set_event_handler(void *conn, void *handler) {
    (void)conn;
    if (!g_sapd_vm || !handler) {
        return;
    }
    void *copy = malloc(64);
    if (copy) {
        memcpy(copy, handler, 64);
        free(g_sapd_vm->xpc_event_handler);
        g_sapd_vm->xpc_event_handler = copy;
    }
}

void *sapd_shim_xpc_dictionary_create_empty(void) {
    if (!g_sapd_vm) {
        return (void *)(uintptr_t)SAPD_FAKE_HANDLE;
    }
    uint64_t id = g_sapd_vm->xpc_next_object++;
    return (void *)(uintptr_t)id;
}

void *sapd_shim_xpc_dictionary_create_reply(void *orig) {
    (void)orig;
    return sapd_shim_xpc_dictionary_create_empty();
}

const void *sapd_shim_xpc_dictionary_get_data(void *dict, const char *key, size_t *out_len) {
    (void)key;
    if (!g_sapd_vm) {
        if (out_len) {
            *out_len = 0;
        }
        return NULL;
    }
    if ((uintptr_t)dict == SAPD_XPC_SYNC_REPLY_ID) {
        if (out_len) {
            *out_len = g_sapd_vm->xpc_sync_reply_len;
        }
        return g_sapd_vm->xpc_sync_reply;
    }
    if (!g_sapd_vm->xpc_data) {
        if (out_len) {
            *out_len = 0;
        }
        return NULL;
    }
    if (out_len) {
        *out_len = g_sapd_vm->xpc_data_len;
    }
    return g_sapd_vm->xpc_data;
}

void sapd_shim_xpc_dictionary_set_data(void *dict, const char *key, const void *bytes, size_t len) {
    (void)dict;
    (void)key;
    if (!g_sapd_vm) {
        return;
    }
    uint8_t *copy = NULL;
    if (len > 0 && bytes) {
        copy = (uint8_t *)malloc(len);
        if (!copy) {
            return;
        }
        memcpy(copy, bytes, len);
    }
    free(g_sapd_vm->xpc_reply);
    g_sapd_vm->xpc_reply = copy;
    g_sapd_vm->xpc_reply_len = len;
}

void sapd_shim_xpc_dictionary_get_audit_token(void *dict, uint32_t token[8]) {
    (void)dict;
    if (token) {
        memset(token, 0, 8 * sizeof(uint32_t));
    }
}

int sapd_shim_xpc_dictionary_send_reply(void *reply) {
    (void)reply;
    if (g_sapd_vm) {
        g_sapd_vm->xpc_replied = 1;
    }
    return 0;
}

extern uint64_t g_sapd_xpc_type_dict;

void *sapd_shim_xpc_get_type(void *obj) {
    (void)obj;
    return (void *)&g_sapd_xpc_type_dict;
}

/* ---------- Mach & FairPlay shims ---------- */

int sapd_shim_bootstrap_look_up(uint32_t bp, const char *service, uint32_t *out_port) {
    (void)bp;
    (void)service;
    if (out_port) {
        *out_port = 1;
    }
    return 0;
}

int sapd_shim_bootstrap_check_in(uint32_t bp, const char *service, uint32_t *out_port) {
    (void)bp;
    (void)service;
    if (out_port) {
        *out_port = 1;
    }
    return 0;
}

void *sapd_shim_CFMachPortCreateWithPort(void *alloc, uint32_t port, void *callout,
                                         void *ctx, uint8_t *should_free) {
    (void)alloc;
    (void)port;
    if (g_sapd_vm) {
        g_sapd_vm->mach_port_callback = callout;
        g_sapd_vm->mach_port_context = ctx;
    }
    if (should_free) {
        *should_free = 0;
    }
    return (void *)(uintptr_t)SAPD_FAKE_HANDLE;
}

int sapd_shim_mach_msg(void *msg, uint32_t option, uint32_t send_size,
                       uint32_t rcv_size, uint32_t rcv_name,
                       uint32_t timeout, uint32_t notify) {
    (void)option;
    (void)rcv_size;
    (void)rcv_name;
    (void)timeout;
    (void)notify;
    if (!g_sapd_vm || !msg || send_size == 0 || send_size > SAPD_MAX_MACH_MSG_SIZE) {
        return 0;
    }
    uint8_t *copy = (uint8_t *)malloc(send_size);
    if (!copy) {
        return 0;
    }
    memcpy(copy, msg, send_size);
    free(g_sapd_vm->mach_msg_reply);
    g_sapd_vm->mach_msg_reply = copy;
    g_sapd_vm->mach_msg_reply_len = send_size;
    return 0;
}

int sapd_shim_mach_msg_rpc_from_kernel_proper(void *msg, uint32_t send_size, uint32_t rcv_size) {
    if (!g_sapd_vm || !msg || send_size == 0 ||
        send_size > SAPD_MAX_MACH_MSG_SIZE || rcv_size > SAPD_MAX_MACH_MSG_SIZE) {
        return -1;
    }
    if (!g_sapd_vm->mach_rpc_handler) {
        return -1;
    }
    uint8_t *reply = NULL;
    size_t reply_len = 0;
    int rc = g_sapd_vm->mach_rpc_handler(g_sapd_vm->mach_rpc_handler_ctx,
                                         (const uint8_t *)msg, send_size,
                                         (int)rcv_size, &reply, &reply_len);
    if (rc != 0 || !reply || reply_len == 0 || reply_len > rcv_size) {
        free(reply);
        return -1;
    }
    memcpy(msg, reply, reply_len);
    free(reply);
    return 0;
}

int sapd_shim_IOConnectCallStructMethod(uint32_t conn, uint32_t selector,
                                        const void *in_buf, size_t in_len,
                                        void *out_buf, size_t *out_len) {
    (void)conn;
    if (!g_sapd_vm || !g_sapd_vm->fairplay_handler) {
        return -1;
    }
    size_t out_size = out_len ? *out_len : 0;
    if (in_len > SAPD_MAX_MACH_MSG_SIZE || out_size > SAPD_MAX_MACH_MSG_SIZE) {
        return -1;
    }

    uint8_t *indirect_ptr = NULL;
    size_t indirect_len = 0;
    if (selector == 26 && in_buf && in_len == 16) {
        uint64_t iaddr = 0, isize = 0;
        memcpy(&iaddr, (const uint8_t *)in_buf, 8);
        memcpy(&isize, (const uint8_t *)in_buf + 8, 8);
        if (iaddr == 0 || isize == 0 || isize > SAPD_MAX_MACH_MSG_SIZE) {
            return -1;
        }
        indirect_ptr = (uint8_t *)(uintptr_t)iaddr;
        indirect_len = (size_t)isize;
    }

    uint8_t *out_data = NULL;
    size_t out_data_len = 0;
    uint8_t *resp = NULL;
    size_t resp_len = 0;
    int32_t status = 0;
    int rc = g_sapd_vm->fairplay_handler(g_sapd_vm->fairplay_handler_ctx,
                                         (const uint8_t *)in_buf, in_len,
                                         indirect_ptr, indirect_len,
                                         (int)out_size,
                                         &out_data, &out_data_len,
                                         &resp, &resp_len,
                                         &status);
    if (rc == 0 && status != 0 && selector == 26 &&
        indirect_ptr && indirect_len >= 16 && in_buf && in_len == out_size) {
        uint8_t digest[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(indirect_ptr, (CC_LONG)(indirect_len - 16), digest);
        memcpy(indirect_ptr + (indirect_len - 16), digest, 16);
        if (out_buf && out_len) {
            memcpy(out_buf, in_buf, in_len);
            *out_len = in_len;
        }
        free(out_data);
        free(resp);
        return 0;
    }
    if (rc == 0) {
        if (indirect_ptr && resp && resp_len > 0 && resp_len <= indirect_len) {
            memcpy(indirect_ptr, resp, resp_len);
        }
        if (out_buf && out_len && out_data && out_data_len <= *out_len) {
            memcpy(out_buf, out_data, out_data_len);
            *out_len = out_data_len;
        }
    }
    free(out_data);
    free(resp);
    return rc == 0 ? (int)status : rc;
}

int sapd_shim_IOServiceOpen(uint32_t service, uint32_t owning_task, uint32_t type, uint32_t *connect) {
    (void)service;
    (void)owning_task;
    (void)type;
    if (connect) {
        *connect = 1;
    }
    return 0;
}

int sapd_shim_IOMainPort(uint32_t bootstrap_port, uint32_t *main_port) {
    (void)bootstrap_port;
    if (main_port) {
        *main_port = 1;
    }
    return 0;
}

int sapd_shim_IOServiceGetMatchingServices(uint32_t main_port, void *matching, uint32_t *existing) {
    (void)main_port;
    (void)matching;
    if (g_sapd_vm) {
        g_sapd_vm->io_iterator = 1;
    }
    if (existing) {
        *existing = 1;
    }
    return 0;
}

uint32_t sapd_shim_IOIteratorNext(uint32_t iterator) {
    (void)iterator;
    if (!g_sapd_vm || g_sapd_vm->io_iterator == 0) {
        return 0;
    }
    g_sapd_vm->io_iterator = 0;
    return 1;
}

int sapd_shim_IORegistryEntryGetParentEntry(uint32_t entry, const char *plane, uint32_t *parent) {
    (void)entry;
    (void)plane;
    if (parent) {
        *parent = 1;
    }
    return 0;
}

int sapd_shim_kqueue(void) {
    return 10;
}

/* ---------- IOKit C++ descriptor & IOAESAccelerator vtables ---------- */

typedef struct sapd_kbuf_desc {
    void    *vtable;
    uint8_t *buffer;
    uint64_t capacity;
} sapd_kbuf_desc_t;

typedef struct sapd_ioaes_service {
    void *vtable;
    uint64_t reserved;
} sapd_ioaes_service_t;

static uint64_t kbuf_return_zero(void) { return 0; }
static void *kbuf_return_self(void *self) { return self; }

static uint64_t kbuf_unhandled(void) {
    fprintf(stderr, "[sapd-shim] error: unsupported IOMemoryDescriptor virtual method\n");
    return 0;
}

static uint64_t kbuf_prepare(sapd_kbuf_desc_t *desc) {
    if (!desc || !desc->buffer || desc->capacity == 0 || desc->capacity > SAPD_MAX_GUEST_TRANSFER) {
        return 3;
    }
    return 0;
}

static void *kbuf_get_address(sapd_kbuf_desc_t *desc) {
    return desc ? desc->buffer : NULL;
}

static uint64_t kbuf_read_bytes(sapd_kbuf_desc_t *desc, uint64_t offset, void *dst, uint64_t length) {
    if (!desc || !desc->buffer || !dst || offset > desc->capacity ||
        length > desc->capacity - offset || length > SAPD_MAX_GUEST_TRANSFER) {
        return 0;
    }
    memcpy(dst, desc->buffer + offset, (size_t)length);
    return length;
}

static uint64_t kbuf_write_bytes(sapd_kbuf_desc_t *desc, uint64_t offset, const void *src, uint64_t length) {
    if (!desc || !desc->buffer || !src || offset > desc->capacity ||
        length > desc->capacity - offset || length > SAPD_MAX_GUEST_TRANSFER) {
        return 0;
    }
    memcpy(desc->buffer + offset, src, (size_t)length);
    return length;
}

static uint64_t ioaes_perform_vmethod(void *self,
                                      sapd_kbuf_desc_t *src_desc,
                                      sapd_kbuf_desc_t *dst_desc,
                                      uint64_t length,
                                      uint8_t *iv,
                                      uint64_t operation,
                                      const uint8_t *key_data,
                                      uint64_t src_offset,
                                      uint64_t dst_offset) {
    (void)self;
    if (!src_desc || !dst_desc || !iv || !key_data) {
        return 3;
    }
    if (length == 0 || length > SAPD_MAX_GUEST_TRANSFER || (length % 16) != 0) {
        return 3;
    }
    if (src_offset > src_desc->capacity || length > src_desc->capacity - src_offset ||
        dst_offset > dst_desc->capacity || length > dst_desc->capacity - dst_offset) {
        return 3;
    }
    uint8_t out_iv[16];
    int rc = sapd_emulate_ioaes(src_desc->buffer + src_offset, (size_t)length,
                                iv, 16,
                                (uint32_t)operation,
                                key_data, 40,
                                dst_desc->buffer + dst_offset, (size_t)length,
                                out_iv);
    if (rc != 0) {
        return 3;
    }
    memcpy(iv, out_iv, 16);
    return 0;
}

static void *ensure_buffer_vtable(sapd_vm_ctx_t *ctx) {
    if (ctx->buffer_vtable) {
        return ctx->buffer_vtable;
    }
    size_t count = 0x1000 / sizeof(void *);
    void **vt = (void **)malloc(0x1000);
    if (!vt) {
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        vt[i] = (void *)kbuf_unhandled;
    }
    vt[0x28 / 8]  = (void *)kbuf_return_zero;
    vt[0xc8 / 8]  = (void *)kbuf_read_bytes;
    vt[0xd0 / 8]  = (void *)kbuf_write_bytes;
    vt[0xd8 / 8]  = (void *)kbuf_prepare;
    vt[0xe0 / 8]  = (void *)kbuf_return_zero;
    vt[0x148 / 8] = (void *)kbuf_get_address;
    vt[0x218 / 8] = (void *)kbuf_prepare;
    vt[0x220 / 8] = (void *)kbuf_return_zero;
    vt[0x308 / 8] = (void *)kbuf_get_address;
    ctx->buffer_vtable = vt;
    return vt;
}

static void *create_kbuf_descriptor(uint8_t *buf, uint64_t capacity) {
    if (!g_sapd_vm || !buf || capacity == 0 || capacity > SAPD_MAX_GUEST_TRANSFER) {
        return NULL;
    }
    void *vt = ensure_buffer_vtable(g_sapd_vm);
    if (!vt) {
        return NULL;
    }
    sapd_kbuf_desc_t *desc = (sapd_kbuf_desc_t *)calloc(1, sizeof(*desc));
    if (!desc) {
        return NULL;
    }
    desc->vtable = vt;
    desc->buffer = buf;
    desc->capacity = capacity;
    return desc;
}

void *sapd_shim_IOService_waitForService(void *matching, void *timeout) {
    (void)timeout;
    if (!g_sapd_vm || !matching) {
        return NULL;
    }
    if (strcmp((const char *)matching, "IOAESAccelerator") != 0) {
        return NULL;
    }
    if (g_sapd_vm->aes_service) {
        return g_sapd_vm->aes_service;
    }
    size_t count = 0x900 / sizeof(void *);
    void **vt = (void **)malloc(0x900);
    if (!vt) {
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        vt[i] = (void *)kbuf_return_zero;
    }
    vt[0x20 / 8]  = (void *)kbuf_return_self;
    vt[0x550 / 8] = (void *)ioaes_perform_vmethod;
    vt[0x890 / 8] = (void *)ioaes_perform_vmethod;

    sapd_ioaes_service_t *svc = (sapd_ioaes_service_t *)calloc(1, sizeof(*svc));
    if (!svc) {
        free(vt);
        return NULL;
    }
    svc->vtable = vt;
    g_sapd_vm->aes_vtable = vt;
    g_sapd_vm->aes_service = svc;
    return svc;
}

void *sapd_shim_IOBufferMemoryDescriptor_inTaskWithOptions(void *task, uint32_t options,
                                                           size_t capacity, size_t alignment) {
    (void)task;
    (void)options;
    (void)alignment;
    if (capacity == 0 || capacity > SAPD_MAX_GUEST_TRANSFER) {
        return NULL;
    }
    void *buf = NULL;
    if (posix_memalign(&buf, 16, capacity) != 0 || !buf) {
        return NULL;
    }
    memset(buf, 0, capacity);
    void *desc = create_kbuf_descriptor((uint8_t *)buf, (uint64_t)capacity);
    if (!desc) {
        free(buf);
        return NULL;
    }
    return desc;
}

void *sapd_shim_IOMemoryDescriptor_withAddressRange(uint64_t addr, uint64_t len,
                                                    uint32_t options, void *task) {
    (void)options;
    (void)task;
    if (addr == 0 || len == 0 || len > SAPD_MAX_GUEST_TRANSFER) {
        return NULL;
    }
    return create_kbuf_descriptor((uint8_t *)(uintptr_t)addr, len);
}
