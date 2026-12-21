/*
 * shims_mem.c — Per-VM context lifecycle, ADI virtual file helpers,
 * and native memory/string shims (T1.3).
 *
 * Ports ipatool internal/sap/machine/shim_memory.go to direct host libc
 * calls for arm64-apple-ios16.5.
 */
#include "sapd_shims.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#ifdef __APPLE__
#include <malloc/malloc.h>
#endif

_Thread_local sapd_vm_ctx_t *g_sapd_vm = NULL;

void sapd_vm_ctx_init(sapd_vm_ctx_t *ctx) {
    if (!ctx) {
        return;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->xpc_next_object = 0xffff000000000000ULL;
}

void sapd_vm_ctx_destroy(sapd_vm_ctx_t *ctx) {
    if (!ctx) {
        return;
    }
    if (ctx->adi_files) {
        for (size_t i = 0; i < ctx->adi_file_count; i++) {
            free(ctx->adi_files[i].path);
            free(ctx->adi_files[i].data);
        }
        free(ctx->adi_files);
    }
    free(ctx->xpc_data);
    free(ctx->xpc_reply);
    free(ctx->xpc_sync_reply);
    free(ctx->mach_msg_reply);
    free(ctx->aes_vtable);
    free(ctx->aes_service);
    free(ctx->buffer_vtable);
    if (g_sapd_vm == ctx) {
        g_sapd_vm = NULL;
    }
    memset(ctx, 0, sizeof(*ctx));
}

int sapd_vm_set_adi_file(sapd_vm_ctx_t *ctx,
                         const char *path,
                         const uint8_t *data,
                         size_t len) {
    if (!ctx || !path) {
        return -1;
    }

    for (size_t i = 0; i < ctx->adi_file_count; i++) {
        if (ctx->adi_files[i].path && strcmp(ctx->adi_files[i].path, path) == 0) {
            uint8_t *copy = NULL;
            if (len > 0) {
                copy = (uint8_t *)malloc(len);
                if (!copy) {
                    return -1;
                }
                if (data) {
                    memcpy(copy, data, len);
                } else {
                    memset(copy, 0, len);
                }
            }
            free(ctx->adi_files[i].data);
            ctx->adi_files[i].data = copy;
            ctx->adi_files[i].len = len;
            ctx->adi_files[i].cap = len;
            return 0;
        }
    }

    if (ctx->adi_file_count == ctx->adi_file_cap) {
        size_t new_cap = ctx->adi_file_cap ? ctx->adi_file_cap * 2 : 8;
        sapd_adi_file_t *arr = (sapd_adi_file_t *)realloc(
            ctx->adi_files, new_cap * sizeof(sapd_adi_file_t));
        if (!arr) {
            return -1;
        }
        ctx->adi_files = arr;
        ctx->adi_file_cap = new_cap;
    }

    size_t plen = strlen(path) + 1;
    char *pcopy = (char *)malloc(plen);
    if (!pcopy) {
        return -1;
    }
    memcpy(pcopy, path, plen);

    uint8_t *dcopy = NULL;
    if (len > 0) {
        dcopy = (uint8_t *)malloc(len);
        if (!dcopy) {
            free(pcopy);
            return -1;
        }
        if (data) {
            memcpy(dcopy, data, len);
        } else {
            memset(dcopy, 0, len);
        }
    }

    sapd_adi_file_t *slot = &ctx->adi_files[ctx->adi_file_count++];
    slot->path = pcopy;
    slot->data = dcopy;
    slot->len = len;
    slot->cap = len;
    return 0;
}

const uint8_t *sapd_vm_get_adi_file(const sapd_vm_ctx_t *ctx,
                                    const char *path,
                                    size_t *out_len) {
    if (out_len) {
        *out_len = 0;
    }
    if (!ctx || !path) {
        return NULL;
    }
    for (size_t i = 0; i < ctx->adi_file_count; i++) {
        if (ctx->adi_files[i].path && strcmp(ctx->adi_files[i].path, path) == 0) {
            if (out_len) {
                *out_len = ctx->adi_files[i].len;
            }
            return ctx->adi_files[i].data;
        }
    }
    return NULL;
}

/* ---------- Memory allocation shims ---------- */

void *sapd_shim_malloc(size_t size) {
    return malloc(size ? size : 1);
}

void *sapd_shim_IOMallocAligned(size_t size, size_t alignment) {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        return NULL;
    }
    if (alignment < sizeof(void *)) {
        alignment = sizeof(void *);
    }
    void *ptr = NULL;
    if (posix_memalign(&ptr, alignment, size ? size : 1) != 0) {
        return NULL;
    }
    return ptr;
}

void *sapd_shim_IOMallocTypeImpl(const void *view) {
    if (!view) {
        return NULL;
    }
    uint32_t raw = 0;
    memcpy(&raw, (const uint8_t *)view + 44, sizeof(raw));
    size_t size = (size_t)(raw & 0x00ffffffu);
    return calloc(1, size ? size : 1);
}

void *sapd_shim_IOMallocTypeVarImpl(const void *view, size_t size) {
    (void)view;
    return calloc(1, size ? size : 1);
}

void *sapd_shim_IOLockAlloc(void) {
    return calloc(1, 8);
}

size_t sapd_shim_malloc_good_size(size_t size) {
    if (size == 0) {
        size = 1;
    }
    return (size + 15u) & ~(size_t)15u;
}

size_t sapd_shim_malloc_size(const void *ptr) {
    if (!ptr) {
        return 0;
    }
#ifdef __APPLE__
    return malloc_size(ptr);
#else
    return 0;
#endif
}

void *sapd_shim_calloc(size_t count, size_t size) {
    return calloc(count, size);
}

void *sapd_shim_realloc(void *ptr, size_t size) {
    return realloc(ptr, size);
}

void *sapd_shim_reallocf(void *ptr, size_t size) {
    void *n = realloc(ptr, size);
    if (!n && size != 0) {
        free(ptr);
    }
    return n;
}

void sapd_shim_free(void *ptr) {
    free(ptr);
}

void sapd_shim_IOFreeTypeImpl(const void *view, void *ptr) {
    (void)view;
    free(ptr);
}

/* ---------- VM / mmap shims ---------- */

void *sapd_shim_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t offset) {
    (void)addr;
    (void)prot;
    (void)flags;
    (void)fd;
    (void)offset;
    if (len == 0) {
        return MAP_FAILED;
    }
    void *p = calloc(1, len);
    return p ? p : MAP_FAILED;
}

int sapd_shim_munmap(void *addr, size_t len) {
    (void)len;
    free(addr);
    return 0;
}

int sapd_shim_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) {
    (void)target;
    (void)flags;
    if (!address) {
        return 4; /* KERN_INVALID_ADDRESS */
    }
    void *p = calloc(1, size ? (size_t)size : 1);
    if (!p) {
        return 3; /* KERN_RESOURCE_SHORTAGE */
    }
    *address = (uint64_t)(uintptr_t)p;
    return 0;
}

int sapd_shim_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) {
    (void)target;
    (void)size;
    free((void *)(uintptr_t)address);
    return 0;
}

/* ---------- Memory / string shims ---------- */

void *sapd_shim_memcpy(void *dst, const void *src, size_t n) {
    return memmove(dst, src, n);
}

void *sapd_shim_memmove(void *dst, const void *src, size_t n) {
    return memmove(dst, src, n);
}

void *sapd_shim_memset(void *dst, int c, size_t n) {
    return memset(dst, c, n);
}

void sapd_shim_bzero(void *dst, size_t n) {
    memset(dst, 0, n);
}

void *sapd_shim_memcpy_chk(void *dst, const void *src, size_t n, size_t cap) {
    if (n > cap) {
        abort();
    }
    return memmove(dst, src, n);
}

void *sapd_shim_memset_chk(void *dst, int c, size_t n, size_t cap) {
    if (n > cap) {
        abort();
    }
    return memset(dst, c, n);
}

int sapd_shim_memcmp(const void *a, const void *b, size_t n) {
    return memcmp(a, b, n);
}

int sapd_shim_strcmp(const char *a, const char *b) {
    return strcmp(a, b);
}

int sapd_shim_strncmp(const char *a, const char *b, size_t n) {
    return strncmp(a, b, n);
}

size_t sapd_shim_strlen(const char *s) {
    return strlen(s);
}

size_t sapd_shim_strnlen(const char *s, size_t maxlen) {
    return strnlen(s, maxlen);
}
