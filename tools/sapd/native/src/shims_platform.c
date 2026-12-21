/*
 * shims_platform.c — Platform/CF/IOKit/POSIX shims and symbol resolver (T1.3).
 *
 * Ports registerPlatformServices() and platform handlers from ipatool
 * internal/sap/machine/shim_platform.go.
 */
#include "sapd_shims.h"

#include <libgen.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define SAPD_FAKE_HANDLE   0xffffffffffffffffULL
#define SAPD_XPC_DICT_TYPE 0xffff100000000001ULL

/* ---------- External shims from shims_mem.c ---------- */
extern void  *sapd_shim_malloc(size_t size);
extern void  *sapd_shim_IOMallocAligned(size_t size, size_t alignment);
extern void  *sapd_shim_IOMallocTypeImpl(const void *view);
extern void  *sapd_shim_IOMallocTypeVarImpl(const void *view, size_t size);
extern void  *sapd_shim_IOLockAlloc(void);
extern size_t sapd_shim_malloc_good_size(size_t size);
extern size_t sapd_shim_malloc_size(const void *ptr);
extern void  *sapd_shim_calloc(size_t count, size_t size);
extern void  *sapd_shim_realloc(void *ptr, size_t size);
extern void  *sapd_shim_reallocf(void *ptr, size_t size);
extern void   sapd_shim_free(void *ptr);
extern void   sapd_shim_IOFreeTypeImpl(const void *view, void *ptr);
extern void  *sapd_shim_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t offset);
extern int    sapd_shim_munmap(void *addr, size_t len);
extern int    sapd_shim_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags);
extern int    sapd_shim_vm_deallocate(uint32_t target, uint64_t address, uint64_t size);
extern void  *sapd_shim_memcpy(void *dst, const void *src, size_t n);
extern void  *sapd_shim_memmove(void *dst, const void *src, size_t n);
extern void  *sapd_shim_memset(void *dst, int c, size_t n);
extern void   sapd_shim_bzero(void *dst, size_t n);
extern void  *sapd_shim_memcpy_chk(void *dst, const void *src, size_t n, size_t cap);
extern void  *sapd_shim_memset_chk(void *dst, int c, size_t n, size_t cap);
extern int    sapd_shim_memcmp(const void *a, const void *b, size_t n);
extern int    sapd_shim_strcmp(const char *a, const char *b);
extern int    sapd_shim_strncmp(const char *a, const char *b, size_t n);
extern size_t sapd_shim_strlen(const char *s);
extern size_t sapd_shim_strnlen(const char *s, size_t maxlen);

/* ---------- External shims from shims_xpc_mach.c ---------- */
extern int         sapd_shim_open(const char *path, int oflag, ...);
extern int64_t     sapd_shim_read(int fd, void *buf, size_t count);
extern int64_t     sapd_shim_write(int fd, const void *buf, size_t count);
extern int         sapd_shim_close(int fd);
extern int         sapd_shim_fstat(int fd, void *st);
extern int         sapd_shim_ftruncate(int fd, int64_t length);
extern int         sapd_shim_lstat(const char *path, void *st);
extern int         sapd_shim_unlink(const char *path);
extern void       *sapd_shim_xpc_connection_create_mach_service(const char *name, void *q, uint64_t flags);
extern void       *sapd_shim_xpc_connection_send_message_with_reply_sync(void *conn, void *msg);
extern void        sapd_shim_xpc_connection_set_event_handler(void *conn, void *handler);
extern void       *sapd_shim_xpc_dictionary_create_empty(void);
extern void       *sapd_shim_xpc_dictionary_create_reply(void *orig);
extern const void *sapd_shim_xpc_dictionary_get_data(void *dict, const char *key, size_t *out_len);
extern void        sapd_shim_xpc_dictionary_set_data(void *dict, const char *key, const void *bytes, size_t len);
extern void        sapd_shim_xpc_dictionary_get_audit_token(void *dict, uint32_t token[8]);
extern int         sapd_shim_xpc_dictionary_send_reply(void *reply);
extern void       *sapd_shim_xpc_get_type(void *obj);
extern int         sapd_shim_bootstrap_look_up(uint32_t bp, const char *service, uint32_t *out_port);
extern int         sapd_shim_bootstrap_check_in(uint32_t bp, const char *service, uint32_t *out_port);
extern void       *sapd_shim_CFMachPortCreateWithPort(void *alloc, uint32_t port, void *callout, void *ctx, uint8_t *should_free);
extern int         sapd_shim_mach_msg(void *msg, uint32_t option, uint32_t send_size, uint32_t rcv_size, uint32_t rcv_name, uint32_t timeout, uint32_t notify);
extern int         sapd_shim_mach_msg_rpc_from_kernel_proper(void *msg, uint32_t send_size, uint32_t rcv_size);
extern int         sapd_shim_IOConnectCallStructMethod(uint32_t conn, uint32_t selector, const void *in_buf, size_t in_len, void *out_buf, size_t *out_len);
extern int         sapd_shim_IOServiceOpen(uint32_t service, uint32_t owning_task, uint32_t type, uint32_t *connect);
extern int         sapd_shim_IOMainPort(uint32_t bootstrap_port, uint32_t *main_port);
extern int         sapd_shim_IOServiceGetMatchingServices(uint32_t main_port, void *matching, uint32_t *existing);
extern uint32_t    sapd_shim_IOIteratorNext(uint32_t iterator);
extern int         sapd_shim_IORegistryEntryGetParentEntry(uint32_t entry, const char *plane, uint32_t *parent);
extern int         sapd_shim_kqueue(void);
extern void       *sapd_shim_IOService_waitForService(void *matching, void *timeout);
extern void       *sapd_shim_IOBufferMemoryDescriptor_inTaskWithOptions(void *task, uint32_t options, size_t capacity, size_t alignment);
extern void       *sapd_shim_IOMemoryDescriptor_withAddressRange(uint64_t addr, uint64_t len, uint32_t options, void *task);

/* ---------- Generic stub helpers ---------- */

static uint64_t shim_return_zero(void) { return 0; }
static uint64_t shim_return_one(void) { return 1; }
static uint64_t shim_return_two(void) { return 2; }
static uint64_t shim_return_three(void) { return 3; }
static int64_t  shim_return_minus_one(void) { return -1; }
static uint64_t shim_return_fake_handle(void) { return SAPD_FAKE_HANDLE; }
static uint64_t shim_return_unchanged(uint64_t x0) { return x0; }

static uint64_t shim_unknown_stub(void) {
    fprintf(stderr, "[sapd-shim] warning: called unresolved shim stub\n");
    return 0;
}

/* ---------- Synthetic globals ---------- */

static uint64_t g_stack_chk_guard = 0x10ef4286d93c71a5ULL;
static uint64_t g_zero_global = 0;
static uint64_t g_fake_handle_global = SAPD_FAKE_HANDLE;
uint64_t g_sapd_xpc_type_dict = SAPD_XPC_DICT_TYPE;
static uint64_t g_xpc_type_error = SAPD_XPC_DICT_TYPE + 1;
static uint64_t g_xpc_err_conn_invalid = SAPD_XPC_DICT_TYPE + 2;

/* ---------- Platform shim implementations ---------- */

static void shim_CFRunLoopRun(void) {
    if (g_sapd_vm && g_sapd_vm->pause_runloop) {
        longjmp(g_sapd_vm->runloop_exit_jmp, 1);
    }
}

static void *shim_dlopen(const char *path, int mode) {
    (void)path;
    (void)mode;
    return (void *)(uintptr_t)SAPD_FAKE_HANDLE;
}

static void *shim_dlsym(void *handle, const char *name) {
    (void)handle;
    if (!g_sapd_vm || !name) {
        return NULL;
    }
    char prefixed[256];
    snprintf(prefixed, sizeof(prefixed), "_%s", name);
    for (size_t i = 0; i < g_sapd_vm->core_export_count; i++) {
        if (g_sapd_vm->core_exports[i].name &&
            (strcmp(g_sapd_vm->core_exports[i].name, name) == 0 ||
             strcmp(g_sapd_vm->core_exports[i].name, prefixed) == 0)) {
            return g_sapd_vm->core_exports[i].addr;
        }
    }
    return sapd_shim_resolve(g_sapd_vm, prefixed);
}

static int shim_gethostuuid(uint8_t uuid[16], const struct timespec *wait) {
    (void)wait;
    if (!uuid) {
        return -1;
    }
    if (g_sapd_vm) {
        memcpy(uuid, g_sapd_vm->host_uuid, 16);
    } else {
        memset(uuid, 0, 16);
    }
    return 0;
}

static int shim_sysctlbyname(const char *name, void *oldp, size_t *oldlenp,
                             const void *newp, size_t newlen) {
    (void)name;
    (void)newp;
    (void)newlen;
    if (oldp && oldlenp && *oldlenp > 0) {
        memset(oldp, 0, *oldlenp);
    }
    return 0;
}

static int shim_gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    return gettimeofday(tv, NULL);
}

static void shim_clock_get_calendar_microtime(int64_t *secs, uint32_t *microsecs) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (secs) {
        *secs = (int64_t)tv.tv_sec;
    }
    if (microsecs) {
        *microsecs = (uint32_t)tv.tv_usec;
    }
}

static time_t shim_time(time_t *tloc) {
    return time(tloc);
}

static uint32_t shim_arc4random(void) {
    return arc4random();
}

static uint32_t shim_arc4random_uniform(uint32_t upper_bound) {
    return arc4random_uniform(upper_bound);
}

static void shim_read_random(void *buf, size_t len) {
    if (buf && len > 0) {
        arc4random_buf(buf, len);
    }
}

static int *shim_error(void) {
    static _Thread_local int fallback_errno = 0;
    if (g_sapd_vm) {
        return &g_sapd_vm->guest_errno;
    }
    return &fallback_errno;
}

typedef struct sapd_block_literal {
    void  *isa;
    int    flags;
    int    reserved;
    void (*invoke)(void *);
} sapd_block_literal_t;

static void shim_dispatch_once(int64_t *predicate, void *block) {
    if (!predicate || *predicate != 0) {
        return;
    }
    *predicate = -1;
    if (block) {
        sapd_block_literal_t *lit = (sapd_block_literal_t *)block;
        if (lit->invoke) {
            lit->invoke(block);
        }
    }
}

static void shim_dispatch_once_f(int64_t *predicate, void *ctx, void (*fn)(void *)) {
    if (!predicate || *predicate != 0) {
        return;
    }
    *predicate = -1;
    if (fn) {
        fn(ctx);
    }
}

static int shim_pthread_once(uint64_t *once_control, void (*init_routine)(void)) {
    if (!once_control || *once_control == 0x4f4e4345ULL) {
        return 0;
    }
    *once_control = 0x4f4e4345ULL;
    if (init_routine) {
        init_routine();
    }
    return 0;
}

static int shim_OSAtomicCompareAndSwap32Barrier(int32_t oldval, int32_t newval, volatile int32_t *ptr) {
    if (!ptr) {
        return 0;
    }
    return __atomic_compare_exchange_n(ptr, &oldval, newval, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}

static void *shim_CFStringCreateWithCString(void *alloc, const char *cstr, uint32_t enc) {
    (void)alloc;
    (void)enc;
    if (!cstr) {
        return NULL;
    }
    if (strcmp(cstr, "IOPlatformSerialNumber") == 0 ||
        strcmp(cstr, "IOPlatformUUID") == 0 ||
        strcmp(cstr, "board-id") == 0) {
        return (void *)(uintptr_t)SAPD_FAKE_HANDLE;
    }
    return NULL;
}

static void *shim_CFStringCreateWithCStringNoCopy(void *alloc, const char *cstr, uint32_t enc, void *dealloc) {
    (void)alloc;
    (void)enc;
    (void)dealloc;
    return (void *)cstr;
}

static uint8_t shim_CFStringGetCString(void *str, char *buf, int64_t cap, uint32_t enc) {
    (void)enc;
    if (!buf || cap <= 0) {
        return 0;
    }
    if (!str || (uintptr_t)str == SAPD_FAKE_HANDLE) {
        buf[0] = '\0';
        return 1;
    }
    const char *s = (const char *)str;
    size_t n = strlen(s);
    if ((int64_t)(n + 1) > cap) {
        n = (size_t)(cap - 1);
    }
    memcpy(buf, s, n);
    buf[n] = '\0';
    return 1;
}

static uint8_t shim_CFNumberGetValue(void *num, int64_t type, void *out) {
    (void)num;
    (void)type;
    if (out) {
        uint32_t v = 3184554750u;
        memcpy(out, &v, sizeof(v));
    }
    return 1;
}

static uint32_t shim_notify_check(int token, int *check) {
    (void)token;
    if (check) {
        *check = 0;
    }
    return 0;
}

static uint32_t shim_notify_get_state(int token, uint64_t *state) {
    (void)token;
    if (state) {
        *state = 0;
    }
    return 0;
}

typedef struct sapd_audit_token {
    uint32_t val[8];
} sapd_audit_token_t;

static void shim_audit_token_to_au32(sapd_audit_token_t atoken,
                                     uint32_t *auidp, uint32_t *euidp, uint32_t *egidp,
                                     uint32_t *ruidp, uint32_t *rgidp, uint32_t *pidp,
                                     uint32_t *asidp, uint32_t *tidp) {
    (void)atoken;
    if (auidp) *auidp = 0;
    if (euidp) *euidp = 0;
    if (egidp) *egidp = 0;
    if (ruidp) *ruidp = 0;
    if (rgidp) *rgidp = 0;
    if (pidp)  *pidp  = 123;
    if (asidp) *asidp = 100000;
    if (tidp)  *tidp  = 1;
}

static void *shim_objc_msgSend(void *self, const char *sel, ...) {
    (void)self;
    (void)sel;
    return NULL;
}

static int shim_proc_pidpath(int pid, void *buf, uint32_t bufsize) {
    (void)pid;
    const char *fake = "/usr/libexec/adid";
    size_t len = strlen(fake) + 1;
    if (!buf || bufsize < len) {
        return 0;
    }
    memcpy(buf, fake, len);
    return (int)(len - 1);
}

static char *shim_basename(char *path) {
    return basename(path);
}

static long shim_sysconf(int name) {
    return sysconf(name);
}

/* ---------- Built-in shim table ---------- */

typedef struct shim_entry {
    const char *name;
    void       *addr;
} shim_entry_t;

static const shim_entry_t g_builtin_shims[] = {
    /* Memory & string shims */
    {"_malloc", (void *)sapd_shim_malloc},
    {"_IOMalloc", (void *)sapd_shim_malloc},
    {"_IOMallocData", (void *)sapd_shim_malloc},
    {"_IOMallocAligned", (void *)sapd_shim_IOMallocAligned},
    {"_IOMallocTypeImpl", (void *)sapd_shim_IOMallocTypeImpl},
    {"_IOMallocTypeVarImpl", (void *)sapd_shim_IOMallocTypeVarImpl},
    {"_OSObject_typed_operator_new", (void *)sapd_shim_IOMallocTypeVarImpl},
    {"_IOLockAlloc", (void *)sapd_shim_IOLockAlloc},
    {"_IORWLockAlloc", (void *)sapd_shim_IOLockAlloc},
    {"_malloc_good_size", (void *)sapd_shim_malloc_good_size},
    {"_malloc_size", (void *)sapd_shim_malloc_size},
    {"_calloc", (void *)sapd_shim_calloc},
    {"_realloc", (void *)sapd_shim_realloc},
    {"_reallocf", (void *)sapd_shim_reallocf},
    {"_free", (void *)sapd_shim_free},
    {"_IOFree", (void *)sapd_shim_free},
    {"_IOFreeAligned", (void *)sapd_shim_free},
    {"_IOFreeData", (void *)sapd_shim_free},
    {"_IOLockFree", (void *)sapd_shim_free},
    {"_IORWLockFree", (void *)sapd_shim_free},
    {"_OSObject_typed_operator_delete", (void *)sapd_shim_free},
    {"_IOFreeTypeImpl", (void *)sapd_shim_IOFreeTypeImpl},
    {"_IOFreeTypeVarImpl", (void *)sapd_shim_IOFreeTypeImpl},
    {"_mmap", (void *)sapd_shim_mmap},
    {"_munmap", (void *)sapd_shim_munmap},
    {"_vm_allocate", (void *)sapd_shim_vm_allocate},
    {"_vm_deallocate", (void *)sapd_shim_vm_deallocate},
    {"_memcpy", (void *)sapd_shim_memcpy},
    {"_memmove", (void *)sapd_shim_memmove},
    {"_memset", (void *)sapd_shim_memset},
    {"___bzero", (void *)sapd_shim_bzero},
    {"___memcpy_chk", (void *)sapd_shim_memcpy_chk},
    {"___memset_chk", (void *)sapd_shim_memset_chk},
    {"_memcmp", (void *)sapd_shim_memcmp},
    {"_strcmp", (void *)sapd_shim_strcmp},
    {"_strncmp", (void *)sapd_shim_strncmp},
    {"_strlen", (void *)sapd_shim_strlen},
    {"_strnlen", (void *)sapd_shim_strnlen},

    /* VFS shims */
    {"_open", (void *)sapd_shim_open},
    {"_open$UNIX2003", (void *)sapd_shim_open},
    {"_read", (void *)sapd_shim_read},
    {"_read$UNIX2003", (void *)sapd_shim_read},
    {"_write", (void *)sapd_shim_write},
    {"_close", (void *)sapd_shim_close},
    {"_close$UNIX2003", (void *)sapd_shim_close},
    {"_fstat", (void *)sapd_shim_fstat},
    {"_ftruncate", (void *)sapd_shim_ftruncate},
    {"_lstat", (void *)sapd_shim_lstat},
    {"_lstat$INODE64", (void *)sapd_shim_lstat},
    {"_stat", (void *)sapd_shim_lstat},
    {"_stat$INODE64", (void *)sapd_shim_lstat},
    {"_unlink", (void *)sapd_shim_unlink},

    /* XPC shims */
    {"_xpc_connection_create_mach_service", (void *)sapd_shim_xpc_connection_create_mach_service},
    {"_xpc_connection_send_message_with_reply_sync", (void *)sapd_shim_xpc_connection_send_message_with_reply_sync},
    {"_xpc_connection_set_event_handler", (void *)sapd_shim_xpc_connection_set_event_handler},
    {"_xpc_dictionary_create_empty", (void *)sapd_shim_xpc_dictionary_create_empty},
    {"_xpc_dictionary_create_reply", (void *)sapd_shim_xpc_dictionary_create_reply},
    {"_xpc_dictionary_get_data", (void *)sapd_shim_xpc_dictionary_get_data},
    {"_xpc_dictionary_set_data", (void *)sapd_shim_xpc_dictionary_set_data},
    {"_xpc_dictionary_get_audit_token", (void *)sapd_shim_xpc_dictionary_get_audit_token},
    {"_xpc_dictionary_send_reply", (void *)sapd_shim_xpc_dictionary_send_reply},
    {"_xpc_get_type", (void *)sapd_shim_xpc_get_type},

    /* Mach & FairPlay shims */
    {"_bootstrap_look_up", (void *)sapd_shim_bootstrap_look_up},
    {"_bootstrap_check_in", (void *)sapd_shim_bootstrap_check_in},
    {"_CFMachPortCreateWithPort", (void *)sapd_shim_CFMachPortCreateWithPort},
    {"_mach_msg", (void *)sapd_shim_mach_msg},
    {"_mach_msg2_internal", (void *)sapd_shim_mach_msg},
    {"_mach_msg_rpc_from_kernel_proper", (void *)sapd_shim_mach_msg_rpc_from_kernel_proper},
    {"_IOConnectCallStructMethod", (void *)sapd_shim_IOConnectCallStructMethod},
    {"_IOServiceOpen", (void *)sapd_shim_IOServiceOpen},
    {"_IOMainPort", (void *)sapd_shim_IOMainPort},
    {"_IOServiceGetMatchingServices", (void *)sapd_shim_IOServiceGetMatchingServices},
    {"_IOIteratorNext", (void *)sapd_shim_IOIteratorNext},
    {"_IORegistryEntryGetParentEntry", (void *)sapd_shim_IORegistryEntryGetParentEntry},
    {"_kqueue", (void *)sapd_shim_kqueue},
    {"__ZN9IOService14waitForServiceEP12OSDictionaryP13mach_timespec", (void *)sapd_shim_IOService_waitForService},
    {"__ZN24IOBufferMemoryDescriptor17inTaskWithOptionsEP4taskjmm", (void *)sapd_shim_IOBufferMemoryDescriptor_inTaskWithOptions},
    {"__ZN18IOMemoryDescriptor16withAddressRangeEyyjP4task", (void *)sapd_shim_IOMemoryDescriptor_withAddressRange},

    /* Core platform shims */
    {"_CFRunLoopRun", (void *)shim_CFRunLoopRun},
    {"_dlopen", (void *)shim_dlopen},
    {"_dlsym", (void *)shim_dlsym},
    {"_gethostuuid", (void *)shim_gethostuuid},
    {"_sysctlbyname", (void *)shim_sysctlbyname},
    {"_gettimeofday", (void *)shim_gettimeofday},
    {"_clock_get_calendar_microtime", (void *)shim_clock_get_calendar_microtime},
    {"_time", (void *)shim_time},
    {"_arc4random", (void *)shim_arc4random},
    {"_random", (void *)shim_arc4random},
    {"_arc4random_uniform", (void *)shim_arc4random_uniform},
    {"_read_random", (void *)shim_read_random},
    {"_kernel_read_random", (void *)shim_read_random},
    {"___error", (void *)shim_error},
    {"_dispatch_once", (void *)shim_dispatch_once},
    {"_dispatch_once_f", (void *)shim_dispatch_once_f},
    {"_pthread_once", (void *)shim_pthread_once},
    {"_OSAtomicCompareAndSwap32Barrier", (void *)shim_OSAtomicCompareAndSwap32Barrier},
    {"_objc_msgSend", (void *)shim_objc_msgSend},
    {"_proc_pidpath", (void *)shim_proc_pidpath},
    {"_basename", (void *)shim_basename},
    {"_sysconf", (void *)shim_sysconf},
    {"___chkstk_darwin", (void *)shim_return_unchanged},
    {"____chkstk_darwin", (void *)shim_return_unchanged},
    {"__ZN9IOService15serviceMatchingEPKcP12OSDictionary", (void *)shim_return_unchanged},

    /* Return-constant & alias shims */
    {"_CFMachPortGetPort", (void *)shim_return_one},
    {"_CFGetTypeID", (void *)shim_return_one},
    {"_CFNumberGetTypeID", (void *)shim_return_one},
    {"_CFStringGetTypeID", (void *)shim_return_two},
    {"_CFDictionaryGetTypeID", (void *)shim_return_three},
    {"_IOServiceGetMatchingService", (void *)shim_return_one},
    {"_mig_get_reply_port", (void *)shim_return_one},
    {"_os_log_type_enabled", (void *)shim_return_one},
    {"_statfs", (void *)shim_return_minus_one},
    {"_statfs$INODE64", (void *)shim_return_minus_one},
    {"_sysctl", (void *)shim_return_minus_one},
    {"_CFDictionaryGetValue", (void *)shim_return_fake_handle},
    {"_CFFileDescriptorCreate", (void *)shim_return_fake_handle},
    {"_CFFileDescriptorCreateRunLoopSource", (void *)shim_return_fake_handle},
    {"_CFMachPortCreateRunLoopSource", (void *)shim_return_fake_handle},
    {"_CFRunLoopGetCurrent", (void *)shim_return_fake_handle},
    {"_CFRunLoopGetMain", (void *)shim_return_fake_handle},
    {"_CFURLCreateFromFileSystemRepresentation", (void *)shim_return_fake_handle},
    {"_DADiskCopyDescription", (void *)shim_return_fake_handle},
    {"_DADiskCreateFromBSDName", (void *)shim_return_fake_handle},
    {"_DASessionCreate", (void *)shim_return_fake_handle},
    {"_IORegistryEntryCreateCFProperty", (void *)shim_return_fake_handle},
    {"_IOServiceMatching", (void *)shim_return_fake_handle},
    {"_SecTaskCreateWithAuditToken", (void *)shim_return_fake_handle},
    {"_SecTaskCopyValueForEntitlement", (void *)shim_return_fake_handle},
    {"_dispatch_get_global_queue", (void *)shim_return_fake_handle},
    {"_dispatch_queue_create", (void *)shim_return_fake_handle},
    {"_dispatch_queue_create_with_target", (void *)shim_return_fake_handle},
    {"_os_transaction_create", (void *)shim_return_fake_handle},
    {"_xpc_connection_create", (void *)shim_return_fake_handle},
    {"_CFBundleGetMainBundle", (void *)shim_return_zero},
    {"_CFDataGetBytePtr", (void *)shim_return_zero},
    {"_CFDataGetLength", (void *)shim_return_zero},
    {"_CFStringGetLength", (void *)shim_return_zero},
    {"_CFStringGetMaximumSizeForEncoding", (void *)shim_return_zero},
    {"_CFUUIDCreateString", (void *)shim_return_zero},
    {"_IORegistryEntryFromPath", (void *)shim_return_zero},
    {"_IORegistryEntrySearchCFProperty", (void *)shim_return_zero},
    {"_getenv", (void *)shim_return_zero},
    {"_pthread_self", (void *)shim_return_zero},
    {"_CFRelease", (void *)shim_return_zero},
    {"_CFFileDescriptorEnableCallBacks", (void *)shim_return_zero},
    {"_CFFileDescriptorInvalidate", (void *)shim_return_zero},
    {"_CFFileSecuritySetMode", (void *)shim_return_zero},
    {"_CFRunLoopAddSource", (void *)shim_return_zero},
    {"_CFURLCopyResourcePropertyForKey", (void *)shim_return_zero},
    {"_CFURLSetResourcePropertyForKey", (void *)shim_return_zero},
    {"_CSBackupIsItemExcluded", (void *)shim_return_zero},
    {"_CSBackupSetItemExcluded", (void *)shim_return_zero},
    {"_CFStringCreateWithCString", (void *)shim_CFStringCreateWithCString},
    {"_CFStringCreateWithCStringNoCopy", (void *)shim_CFStringCreateWithCStringNoCopy},
    {"_CFStringGetCString", (void *)shim_CFStringGetCString},
    {"_CFNumberGetValue", (void *)shim_CFNumberGetValue},
    {"_notify_check", (void *)shim_notify_check},
    {"_notify_get_state", (void *)shim_notify_get_state},
    {"_notify_register_check", (void *)shim_return_zero},
    {"_audit_token_to_au32", (void *)shim_audit_token_to_au32},
    {"_abort", (void *)abort},
    {"___stack_chk_fail", (void *)abort},
    {"_CFRunLoopStop", (void *)shim_return_zero},
    {"_IOObjectRelease", (void *)shim_return_zero},
    {"_IOLockLock", (void *)shim_return_zero},
    {"_IOLockUnlock", (void *)shim_return_zero},
    {"_IOLockWakeup", (void *)shim_return_zero},
    {"_IORWLockRead", (void *)shim_return_zero},
    {"_IORWLockWrite", (void *)shim_return_zero},
    {"_IORWLockUnlock", (void *)shim_return_zero},
    {"_lck_mtx_lock", (void *)shim_return_zero},
    {"_lck_mtx_unlock", (void *)shim_return_zero},
    {"_lck_rw_lock_exclusive", (void *)shim_return_zero},
    {"_lck_rw_unlock_exclusive", (void *)shim_return_zero},
    {"_IOLog", (void *)shim_return_zero},
    {"_IOLogv", (void *)shim_return_zero},
    {"_notify_cancel", (void *)shim_return_zero},
    {"_notify_post", (void *)shim_return_zero},
    {"_atexit", (void *)shim_return_zero},
    {"_getpid", (void *)shim_return_zero},
    {"_getuid", (void *)shim_return_zero},
    {"_chmod", (void *)shim_return_zero},
    {"_fchmod", (void *)shim_return_zero},
    {"_fcntl", (void *)shim_return_zero},
    {"_fcntl$UNIX2003", (void *)shim_return_zero},
    {"_kevent", (void *)shim_return_zero},
    {"_lockf", (void *)shim_return_zero},
    {"_mkdir", (void *)shim_return_zero},
    {"_pthread_mutex_lock", (void *)shim_return_zero},
    {"_pthread_mutex_unlock", (void *)shim_return_zero},
    {"_pthread_rwlock_init", (void *)shim_return_zero},
    {"_pthread_rwlock_init$UNIX2003", (void *)shim_return_zero},
    {"_pthread_rwlock_destroy", (void *)shim_return_zero},
    {"_pthread_rwlock_rdlock", (void *)shim_return_zero},
    {"_pthread_rwlock_unlock", (void *)shim_return_zero},
    {"_pthread_rwlock_unlock$UNIX2003", (void *)shim_return_zero},
    {"_pthread_rwlock_wrlock", (void *)shim_return_zero},
    {"_pthread_rwlock_wrlock$UNIX2003", (void *)shim_return_zero},
    {"_pthread_set_qos_class_self_np", (void *)shim_return_zero},
    {"_ptrace", (void *)shim_return_zero},
    {"_sched_yield", (void *)shim_return_zero},
    {"_signal", (void *)shim_return_zero},
    {"_umask", (void *)shim_return_zero},
    {"_os_release", (void *)shim_return_zero},
    {"_os_log_impl", (void *)shim_return_zero},
    {"__os_log_impl", (void *)shim_return_zero},
    {"_xpc_connection_activate", (void *)shim_return_zero},
    {"_xpc_connection_cancel", (void *)shim_return_zero},
    {"_xpc_connection_resume", (void *)shim_return_zero},
    {"_xpc_connection_set_target_queue", (void *)shim_return_zero},
    {"_xpc_dictionary_set_bool", (void *)shim_return_zero},
    {"_xpc_dictionary_set_int64", (void *)shim_return_zero},
    {"_xpc_dictionary_set_string", (void *)shim_return_zero},
    {"_xpc_dictionary_set_uint64", (void *)shim_return_zero},
    {"_xpc_dictionary_set_value", (void *)shim_return_zero},
    {"_xpc_release", (void *)shim_return_zero},
    {"_xpc_retain", (void *)shim_return_zero},
    {"_xpc_transaction_begin", (void *)shim_return_zero},
    {"_xpc_transaction_end", (void *)shim_return_zero},
    {"_mach_msg_destroy", (void *)shim_return_zero},
    {"_mach_msg_destroy_from_kernel_proper", (void *)shim_return_zero},
    {"_mach_port_deallocate", (void *)shim_return_zero},
    {"_mig_dealloc_reply_port", (void *)shim_return_zero},
    {"_mig_deallocate", (void *)shim_return_zero},
    {"_mig_put_reply_port", (void *)shim_return_zero},
    {"_audit_token_to_euid", (void *)shim_return_zero},

    /* Synthetic data globals */
    {"___stack_chk_guard", &g_stack_chk_guard},
    {"_NDR_record", &g_zero_global},
    {"_kCFAllocatorDefault", &g_zero_global},
    {"_kCFAllocatorNull", &g_zero_global},
    {"_kDADiskDescriptionVolumeUUIDKey", &g_zero_global},
    {"_kIOMasterPortDefault", &g_zero_global},
    {"_kCFBooleanFalse", &g_fake_handle_global},
    {"_kCFBooleanTrue", &g_fake_handle_global},
    {"__xpc_type_dictionary", &g_sapd_xpc_type_dict},
    {"__xpc_type_error", &g_xpc_type_error},
    {"__xpc_error_connection_invalid", &g_xpc_err_conn_invalid},
};

static const size_t g_builtin_shim_count =
    sizeof(g_builtin_shims) / sizeof(g_builtin_shims[0]);

void *sapd_shim_resolve(sapd_vm_ctx_t *ctx, const char *symbol) {
    if (!symbol) {
        return (void *)shim_unknown_stub;
    }

    if (ctx) {
        for (size_t i = 0; i < ctx->core_export_count; i++) {
            if (ctx->core_exports[i].name &&
                strcmp(ctx->core_exports[i].name, symbol) == 0) {
                return ctx->core_exports[i].addr;
            }
        }
        for (size_t i = 0; i < ctx->zero_return_alias_count; i++) {
            if (ctx->zero_return_aliases[i] &&
                strcmp(ctx->zero_return_aliases[i], symbol) == 0) {
                return (void *)shim_return_zero;
            }
        }
    }

    for (size_t i = 0; i < g_builtin_shim_count; i++) {
        if (strcmp(g_builtin_shims[i].name, symbol) == 0) {
            return g_builtin_shims[i].addr;
        }
    }

    return (void *)shim_unknown_stub;
}
