/*
 * nac_engine.c — Native ARM64 iCloud Absinthe/NAC Engine (macOS 27 AppleAccount)
 *
 * Loads pre-stripped macOS 27.0.1 (26A434) AppleAccount via sapd_image_load(),
 * resolves its 5 private NAC exports (_KxmB0CKvgWt, _nDYmeMqvWb, _t1BoNctgaUu66,
 * _IW1PcFszqNK, _Be81a395Bf0), establishes a 9-minute qualification session with
 * setup.icloud.com, and produces X-MMe-Nas-Qualify signatures natively on arm64.
 *
 * After NamiOS (github.com/DenialOfGravity/NamiOS, phone/store/naminacd.mm).
 */
#include "sapd_engines.h"
#include "sapd_loader.h"
#include "sapd_net.h"
#include "sapd_shims.h"
#include "sapd_store.h"

#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NAC_SESSION_TTL_SEC  540.0
#define NAC_MAX_OUT_SIZE     (1u << 20)
#define NAC_CF_MAX           256
#define NAC_SHA_MAX          32
#define NAC_CF_HANDLE_BASE   0x70000001ULL
#define NAC_CF_TYPE_STRING   7ULL
#define NAC_CF_TYPE_DATA     19ULL
#define NAC_SEED_KEY         "nac-identity.seed"
#define NAC_AA_IMAGE_PATH    "/System/Library/PrivateFrameworks/AppleAccount.framework/Versions/A/AppleAccount"

typedef int32_t (*nac_init_fn)(const uint8_t *cert,
                               uint32_t cert_len,
                               uint64_t *ctx_out,
                               uint8_t **req_out,
                               uint32_t *req_len_out);
typedef int32_t (*nac_keyest_fn)(uint64_t ctx,
                                 const uint8_t *session_info,
                                 uint32_t session_len);
typedef int32_t (*nac_sign_fn)(uint64_t ctx,
                               const uint8_t *data,
                               uint32_t data_len,
                               uint8_t **sig_out,
                               uint32_t *sig_len_out);
typedef void (*nac_dispose_fn)(uint64_t ctx);
typedef void (*nac_free_fn)(void *ptr);

typedef struct nac_identity {
    char     os_version[16];
    uint32_t os_revision;
    char     hw_model[16];
    char     platform_uuid[40];
    char     boot_uuid[40];
    char     serial_number[16];
    char     mlb[24];
    uint8_t  board_id[4];
    uint8_t  wifi_mac[6];
    uint8_t  ecid_le[8];
    char     unique_device_id[32];
} nac_identity_t;

typedef struct nac_cf_obj {
    uint64_t handle;
    uint64_t type_id;
    uint8_t *data;
    size_t   len;
} nac_cf_obj_t;

typedef struct nac_sha_slot {
    const void    *guest_ctx;
    CC_SHA256_CTX  ctx;
} nac_sha_slot_t;

struct nac_engine {
    sapd_vm_ctx_t   vm;
    sapd_image_t   *image;
    nac_identity_t  ident;

    nac_init_fn     fn_init;
    nac_keyest_fn   fn_keyest;
    nac_sign_fn     fn_sign;
    nac_dispose_fn  fn_dispose;
    nac_free_fn     fn_free;

    uint64_t        nac_ctx;
    double          established_at;
    uint8_t        *cached_cert;
    size_t          cached_cert_len;
    uint64_t        handshakes;
    uint64_t        signed_count;

    nac_cf_obj_t    cf_objs[NAC_CF_MAX];
    uint64_t        next_cf_handle;
    nac_sha_slot_t  sha_slots[NAC_SHA_MAX];
};

static _Thread_local nac_engine_t *g_nac = NULL;
static uint64_t g_nac_zero_global = 0;

static void set_err(char *err, size_t err_len, const char *fmt, ...)
{
    if (!err || err_len == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_len, fmt, ap);
    va_end(ap);
}

static double nac_mono_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* --------------------------------------------------------------------------
 * Persistent synthetic Mac14,2 identity
 * -------------------------------------------------------------------------- */
static void format_uuid_v4(const uint8_t b[16], char out[40])
{
    uint8_t u[16];
    memcpy(u, b, 16);
    u[6] = (uint8_t)((u[6] & 0x0Fu) | 0x40u);
    u[8] = (uint8_t)((u[8] & 0x3Fu) | 0x80u);
    snprintf(out, 40,
             "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
             u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

static void nac_identity_init(nac_identity_t *id)
{
    memset(id, 0, sizeof(*id));
    snprintf(id->os_version, sizeof(id->os_version), "26A434");
    id->os_revision = 199506u;
    snprintf(id->hw_model, sizeof(id->hw_model), "Mac14,2");
    id->board_id[0] = 0x04;

    uint8_t seed[32];
    uint8_t *stored = NULL;
    size_t stored_len = 0;
    if (sapd_store_read(NAC_SEED_KEY, &stored, &stored_len) == 0 && stored_len == 32) {
        memcpy(seed, stored, 32);
    } else {
        arc4random_buf(seed, sizeof(seed));
        (void)sapd_store_write(NAC_SEED_KEY, seed, sizeof(seed));
    }
    free(stored);

    uint8_t d0[CC_SHA256_DIGEST_LENGTH];
    uint8_t d1[CC_SHA256_DIGEST_LENGTH];
    uint8_t d2[CC_SHA256_DIGEST_LENGTH];
    uint8_t buf[33];

    CC_SHA256(seed, 32, d0);
    memcpy(buf, seed, 32);
    buf[32] = 1;
    CC_SHA256(buf, 33, d1);
    buf[32] = 2;
    CC_SHA256(buf, 33, d2);

    format_uuid_v4(d0, id->platform_uuid);
    format_uuid_v4(d1, id->boot_uuid);

    static const char kAlpha[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    for (int i = 0; i < 10; i++) {
        id->serial_number[i] = kAlpha[d1[16 + i] & 31u];
    }
    id->serial_number[10] = '\0';

    id->mlb[0] = 'C';
    id->mlb[1] = '0';
    id->mlb[2] = '2';
    for (int i = 0; i < 14; i++) {
        id->mlb[3 + i] = kAlpha[d2[i] & 31u];
    }
    id->mlb[17] = '\0';

    id->wifi_mac[0] = 0x02;
    for (int i = 0; i < 5; i++) {
        id->wifi_mac[1 + i] = d2[14 + i];
    }

    uint64_t ecid = 0;
    for (int i = 0; i < 7; i++) {
        ecid = (ecid << 8) | (uint64_t)d2[19 + i];
    }
    if (ecid == 0) {
        ecid = 1ULL;
    }
    for (int i = 0; i < 8; i++) {
        id->ecid_le[i] = (uint8_t)((ecid >> (i * 8)) & 0xFFu);
    }
    snprintf(id->unique_device_id, sizeof(id->unique_device_id),
             "00008112-%016llX", (unsigned long long)ecid);
}

/* --------------------------------------------------------------------------
 * Fake CF & CoreCrypto SHA-256 helpers (scoped to g_nac)
 * -------------------------------------------------------------------------- */
static void nac_cf_reset(nac_engine_t *e)
{
    for (int i = 0; i < NAC_CF_MAX; i++) {
        free(e->cf_objs[i].data);
        e->cf_objs[i].data = NULL;
        e->cf_objs[i].handle = 0;
        e->cf_objs[i].type_id = 0;
        e->cf_objs[i].len = 0;
    }
    e->next_cf_handle = NAC_CF_HANDLE_BASE;
}

static void *nac_cf_alloc(uint64_t type_id, const void *bytes, size_t len)
{
    nac_engine_t *e = g_nac;
    if (!e) {
        return NULL;
    }
    for (int i = 0; i < NAC_CF_MAX; i++) {
        if (e->cf_objs[i].handle == 0) {
            uint8_t *copy = (uint8_t *)malloc(len + 1u);
            if (!copy) {
                return NULL;
            }
            if (bytes && len > 0) {
                memcpy(copy, bytes, len);
            }
            copy[len] = 0;
            uint64_t h = e->next_cf_handle++;
            e->cf_objs[i].handle = h;
            e->cf_objs[i].type_id = type_id;
            e->cf_objs[i].data = copy;
            e->cf_objs[i].len = len;
            return (void *)(uintptr_t)h;
        }
    }
    return NULL;
}

static nac_cf_obj_t *nac_cf_find(const void *obj)
{
    nac_engine_t *e = g_nac;
    if (!e || !obj) {
        return NULL;
    }
    uint64_t h = (uint64_t)(uintptr_t)obj;
    if (h < NAC_CF_HANDLE_BASE) {
        return NULL;
    }
    for (int i = 0; i < NAC_CF_MAX; i++) {
        if (e->cf_objs[i].handle == h) {
            return &e->cf_objs[i];
        }
    }
    return NULL;
}

static const char *nac_cf_cstr(const void *obj)
{
    if (!obj) {
        return NULL;
    }
    nac_cf_obj_t *c = nac_cf_find(obj);
    if (c) {
        return (const char *)c->data;
    }
    /* Compiled-in CFSTR literal inside AppleAccount: cstr pointer is at +16. */
    const char *p = NULL;
    memcpy(&p, (const uint8_t *)obj + 16, sizeof(p));
    return p;
}

static void nac_sha_reset(nac_engine_t *e)
{
    memset(e->sha_slots, 0, sizeof(e->sha_slots));
}

static nac_sha_slot_t *nac_sha_get(const void *guest_ctx, bool create)
{
    nac_engine_t *e = g_nac;
    if (!e || !guest_ctx) {
        return NULL;
    }
    for (int i = 0; i < NAC_SHA_MAX; i++) {
        if (e->sha_slots[i].guest_ctx == guest_ctx) {
            return &e->sha_slots[i];
        }
    }
    if (!create) {
        return NULL;
    }
    for (int i = 0; i < NAC_SHA_MAX; i++) {
        if (e->sha_slots[i].guest_ctx == NULL) {
            e->sha_slots[i].guest_ctx = guest_ctx;
            return &e->sha_slots[i];
        }
    }
    return NULL;
}

static void nac_ccsha256_final(const void *di, void *ctx, uint8_t *out)
{
    (void)di;
    nac_sha_slot_t *s = nac_sha_get(ctx, false);
    if (s && out) {
        CC_SHA256_Final(out, &s->ctx);
        s->guest_ctx = NULL;
    } else if (out) {
        memset(out, 0, CC_SHA256_DIGEST_LENGTH);
    }
}

static const void *nac_ccsha256_di(void)
{
    static uint8_t di[96];
    static bool inited = false;
    if (!inited) {
        memset(di, 0, sizeof(di));
        uint64_t v32 = 32, v64 = 64, v11 = 11;
        uint64_t fn = (uint64_t)(uintptr_t)nac_ccsha256_final;
        memcpy(di + 0,  &v32, 8);
        memcpy(di + 8,  &v32, 8);
        memcpy(di + 16, &v64, 8);
        memcpy(di + 24, &v11, 8);
        memcpy(di + 56, &fn,  8);
        inited = true;
    }
    return di;
}

static void nac_ccdigest_init(const void *di, void *ctx)
{
    (void)di;
    nac_sha_slot_t *s = nac_sha_get(ctx, true);
    if (s) {
        CC_SHA256_Init(&s->ctx);
    }
}

static void nac_ccdigest_update(const void *di, void *ctx, size_t len, const void *data)
{
    (void)di;
    nac_sha_slot_t *s = nac_sha_get(ctx, false);
    if (s && data && len > 0) {
        CC_SHA256_Update(&s->ctx, data, (CC_LONG)len);
    }
}

/* --------------------------------------------------------------------------
 * NAC-specific C shims for macOS 27 AppleAccount
 * -------------------------------------------------------------------------- */
static void *nac_malloc_type_malloc(size_t size, uint64_t type_id)
{
    (void)type_id;
    return malloc(size ? size : 1);
}

static char *nac_strcpy_chk(char *dst, const char *src, size_t dstlen)
{
    (void)dstlen;
    return strcpy(dst, src);
}

static size_t nac_platform_strnlen(const char *s, size_t maxlen)
{
    return s ? strnlen(s, maxlen) : 0;
}

static int nac_getpid(void)
{
    return 1234;
}

static int nac_proc_pidpath(int pid, void *buf, uint32_t bufsz)
{
    (void)pid;
    size_t len = strlen(NAC_AA_IMAGE_PATH);
    if (!buf || bufsz <= len) {
        return 0;
    }
    memcpy(buf, NAC_AA_IMAGE_PATH, len + 1u);
    return (int)len;
}

static int nac_sysctlbyname(const char *name, void *oldp, size_t *oldlenp,
                            const void *newp, size_t newlen)
{
    (void)newp;
    (void)newlen;
    nac_engine_t *e = g_nac;
    if (!e || !name || !oldlenp) {
        return -1;
    }
    const void *src = NULL;
    size_t slen = 0;
    uint32_t u32 = 0;

    if (strcmp(name, "kern.osrevision") == 0) {
        u32 = e->ident.os_revision;
        src = &u32;
        slen = sizeof(u32);
    } else if (strcmp(name, "kern.hv_vmm_present") == 0) {
        u32 = 0;
        src = &u32;
        slen = sizeof(u32);
    } else if (strcmp(name, "kern.osversion") == 0) {
        src = e->ident.os_version;
        slen = strlen(e->ident.os_version) + 1u;
    } else if (strcmp(name, "hw.model") == 0) {
        src = e->ident.hw_model;
        slen = strlen(e->ident.hw_model) + 1u;
    } else if (strcmp(name, "hw.machine") == 0) {
        src = "arm64";
        slen = 6;
    } else if (strcmp(name, "hw.targettype") == 0) {
        src = "J413";
        slen = 5;
    } else if (strcmp(name, "kern.osrelease") == 0) {
        src = "27.0.0";
        slen = 7;
    } else if (strcmp(name, "kern.osproductversion") == 0) {
        src = "27.0.1";
        slen = 7;
    } else if (strcmp(name, "kern.ostype") == 0) {
        src = "Darwin";
        slen = 7;
    } else {
        return -1;
    }

    if (oldp) {
        if (*oldlenp < slen) {
            return -1;
        }
        memcpy(oldp, src, slen);
    }
    *oldlenp = slen;
    return 0;
}

static int nac_IOMasterPort(uint32_t bp, uint32_t *out_port)
{
    (void)bp;
    if (out_port) {
        *out_port = 0;
    }
    return 0;
}

static void *nac_IOServiceMatching(const char *name)
{
    (void)name;
    return (void *)(uintptr_t)0x3001u;
}

static int nac_IOServiceGetMatchingServices(uint32_t mp, void *matching, uint32_t *out_iter)
{
    (void)mp;
    (void)matching;
    if (out_iter) {
        *out_iter = 0x2001u;
    }
    return 0;
}

static uint32_t nac_IOIteratorNext(uint32_t iter)
{
    (void)iter;
    return 0;
}

static uint32_t nac_IORegistryEntryFromPath(uint32_t mp, const char *path)
{
    (void)mp;
    (void)path;
    return 0x3002u;
}

static void *nac_IORegistryEntryCreateCFProperty(uint32_t entry, const void *key_cf,
                                                 void *alloc, uint32_t opts)
{
    (void)entry;
    (void)alloc;
    (void)opts;
    nac_engine_t *e = g_nac;
    if (!e || !key_cf) {
        return NULL;
    }
    const char *kname = nac_cf_cstr(key_cf);
    if (!kname) {
        return NULL;
    }
    if (strcmp(kname, "IOPlatformUUID") == 0) {
        return nac_cf_alloc(NAC_CF_TYPE_STRING, e->ident.platform_uuid, strlen(e->ident.platform_uuid));
    }
    if (strcmp(kname, "IOPlatformSerialNumber") == 0 || strcmp(kname, "serial-number") == 0) {
        return nac_cf_alloc(NAC_CF_TYPE_STRING, e->ident.serial_number, strlen(e->ident.serial_number));
    }
    if (strcmp(kname, "boot-uuid") == 0) {
        return nac_cf_alloc(NAC_CF_TYPE_DATA, e->ident.boot_uuid, strlen(e->ident.boot_uuid) + 1u);
    }
    if (strcmp(kname, "mac-address-wifi0") == 0) {
        return nac_cf_alloc(NAC_CF_TYPE_DATA, e->ident.wifi_mac, sizeof(e->ident.wifi_mac));
    }
    if (strcmp(kname, "mlb-serial-number") == 0) {
        return nac_cf_alloc(NAC_CF_TYPE_DATA, e->ident.mlb, strlen(e->ident.mlb) + 1u);
    }
    if (strcmp(kname, "unique-chip-id") == 0) {
        return nac_cf_alloc(NAC_CF_TYPE_DATA, e->ident.ecid_le, sizeof(e->ident.ecid_le));
    }
    if (strcmp(kname, "board-id") == 0) {
        return nac_cf_alloc(NAC_CF_TYPE_DATA, e->ident.board_id, sizeof(e->ident.board_id));
    }
    return NULL;
}

static int nac_IOServiceOpen(uint32_t svc, uint32_t task, uint32_t type, uint32_t *conn)
{
    (void)svc;
    (void)task;
    (void)type;
    (void)conn;
    return (int)0xe00002c2u;
}

static int nac_IOConnectCallStructMethod(uint32_t conn, uint32_t sel, const void *inb,
                                         size_t inl, void *outb, size_t *outl)
{
    (void)conn;
    (void)sel;
    (void)inb;
    (void)inl;
    (void)outb;
    (void)outl;
    return (int)0xe00002c2u;
}

static int nac_IOObjectRelease(uint32_t obj)
{
    (void)obj;
    return 0;
}

static void *nac_CFStringCreateWithCString(void *alloc, const char *cstr, uint32_t enc)
{
    (void)alloc;
    (void)enc;
    if (!cstr) {
        return NULL;
    }
    return nac_cf_alloc(NAC_CF_TYPE_STRING, cstr, strlen(cstr));
}

static void *nac_CFStringCreateWithCStringNoCopy(void *alloc, const char *cstr,
                                                 uint32_t enc, void *dealloc)
{
    (void)alloc;
    (void)enc;
    (void)dealloc;
    if (!cstr) {
        return NULL;
    }
    return nac_cf_alloc(NAC_CF_TYPE_STRING, cstr, strlen(cstr));
}

static uint64_t nac_CFGetTypeID(const void *obj)
{
    nac_cf_obj_t *c = nac_cf_find(obj);
    return c ? c->type_id : 0;
}

static uint64_t nac_CFStringGetTypeID(void) { return NAC_CF_TYPE_STRING; }
static uint64_t nac_CFDataGetTypeID(void)   { return NAC_CF_TYPE_DATA; }

static int64_t nac_CFStringGetLength(const void *obj)
{
    nac_cf_obj_t *c = nac_cf_find(obj);
    return c ? (int64_t)c->len : 0;
}

static int64_t nac_CFStringGetMaximumSizeForEncoding(int64_t len, uint32_t enc)
{
    int64_t mult = (enc == 0 || enc == 0x0600u || enc == 0x0201u) ? 1 : 3;
    return len * mult;
}

static uint8_t nac_CFStringGetCString(const void *obj, char *dst, int64_t bufsz, uint32_t enc)
{
    (void)enc;
    nac_cf_obj_t *c = nac_cf_find(obj);
    if (!c || !dst || bufsz <= (int64_t)c->len) {
        return 0;
    }
    if (c->len > 0) {
        memcpy(dst, c->data, c->len);
    }
    dst[c->len] = '\0';
    return 1;
}

static int64_t nac_CFDataGetLength(const void *obj)
{
    nac_cf_obj_t *c = nac_cf_find(obj);
    return c ? (int64_t)c->len : 0;
}

static void nac_CFDataGetBytes(const void *obj, int64_t loc, int64_t len, uint8_t *dst)
{
    nac_cf_obj_t *c = nac_cf_find(obj);
    if (!c || !dst || loc < 0 || len <= 0) {
        return;
    }
    if ((uint64_t)loc + (uint64_t)len <= (uint64_t)c->len) {
        memcpy(dst, c->data + loc, (size_t)len);
    }
}

static void nac_CFRelease(const void *obj)
{
    nac_cf_obj_t *c = nac_cf_find(obj);
    if (c) {
        free(c->data);
        c->data = NULL;
        c->handle = 0;
        c->type_id = 0;
        c->len = 0;
    }
}

static void *nac_MGCopyAnswer(const void *key_cf)
{
    nac_engine_t *e = g_nac;
    if (!e || !key_cf) {
        return NULL;
    }
    const char *kname = nac_cf_cstr(key_cf);
    if (!kname) {
        return NULL;
    }
    if (strcmp(kname, "UniqueDeviceID") == 0) {
        return nac_cf_alloc(NAC_CF_TYPE_STRING, e->ident.unique_device_id, strlen(e->ident.unique_device_id));
    }
    if (strcmp(kname, "HardwareUUID") == 0) {
        return nac_cf_alloc(NAC_CF_TYPE_STRING, e->ident.platform_uuid, strlen(e->ident.platform_uuid));
    }
    if (strcmp(kname, "SerialNumber") == 0) {
        return nac_cf_alloc(NAC_CF_TYPE_STRING, e->ident.serial_number, strlen(e->ident.serial_number));
    }
    return NULL;
}

static void *nac_sym_resolver(void *ctx, const char *name)
{
    nac_engine_t *e = (nac_engine_t *)ctx;
    if (!name) {
        return NULL;
    }
    if (strcmp(name, "_malloc_type_malloc") == 0) return (void *)nac_malloc_type_malloc;
    if (strcmp(name, "___strcpy_chk") == 0)       return (void *)nac_strcpy_chk;
    if (strcmp(name, "___snprintf_chk") == 0)     return dlsym(RTLD_DEFAULT, "__snprintf_chk");
    if (strcmp(name, "_sscanf") == 0)             return (void *)sscanf;
    if (strcmp(name, "__platform_strnlen") == 0)  return (void *)nac_platform_strnlen;
    if (strcmp(name, "_getpid") == 0)             return (void *)nac_getpid;
    if (strcmp(name, "_proc_pidpath") == 0)       return (void *)nac_proc_pidpath;
    if (strcmp(name, "_sysctlbyname") == 0)       return (void *)nac_sysctlbyname;
    if (strcmp(name, "_IOMasterPort") == 0)       return (void *)nac_IOMasterPort;
    if (strcmp(name, "_IOServiceMatching") == 0)  return (void *)nac_IOServiceMatching;
    if (strcmp(name, "_IOServiceGetMatchingServices") == 0) return (void *)nac_IOServiceGetMatchingServices;
    if (strcmp(name, "_IOIteratorNext") == 0)     return (void *)nac_IOIteratorNext;
    if (strcmp(name, "_IORegistryEntryFromPath") == 0)      return (void *)nac_IORegistryEntryFromPath;
    if (strcmp(name, "_IORegistryEntryCreateCFProperty") == 0) return (void *)nac_IORegistryEntryCreateCFProperty;
    if (strcmp(name, "_IOServiceOpen") == 0)      return (void *)nac_IOServiceOpen;
    if (strcmp(name, "_IOConnectCallStructMethod") == 0) return (void *)nac_IOConnectCallStructMethod;
    if (strcmp(name, "_IOObjectRelease") == 0)    return (void *)nac_IOObjectRelease;
    if (strcmp(name, "_CFStringCreateWithCString") == 0)       return (void *)nac_CFStringCreateWithCString;
    if (strcmp(name, "_CFStringCreateWithCStringNoCopy") == 0) return (void *)nac_CFStringCreateWithCStringNoCopy;
    if (strcmp(name, "_CFGetTypeID") == 0)        return (void *)nac_CFGetTypeID;
    if (strcmp(name, "_CFStringGetTypeID") == 0)  return (void *)nac_CFStringGetTypeID;
    if (strcmp(name, "_CFDataGetTypeID") == 0)    return (void *)nac_CFDataGetTypeID;
    if (strcmp(name, "_CFStringGetLength") == 0)  return (void *)nac_CFStringGetLength;
    if (strcmp(name, "_CFStringGetMaximumSizeForEncoding") == 0) return (void *)nac_CFStringGetMaximumSizeForEncoding;
    if (strcmp(name, "_CFStringGetCString") == 0) return (void *)nac_CFStringGetCString;
    if (strcmp(name, "_CFDataGetLength") == 0)    return (void *)nac_CFDataGetLength;
    if (strcmp(name, "_CFDataGetBytes") == 0)     return (void *)nac_CFDataGetBytes;
    if (strcmp(name, "_CFRelease") == 0)          return (void *)nac_CFRelease;
    if (strcmp(name, "_MGCopyAnswer") == 0)       return (void *)nac_MGCopyAnswer;
    if (strcmp(name, "_ccsha256_di") == 0)        return (void *)nac_ccsha256_di;
    if (strcmp(name, "_ccdigest_init") == 0)      return (void *)nac_ccdigest_init;
    if (strcmp(name, "_ccdigest_update") == 0)    return (void *)nac_ccdigest_update;
    if (strcmp(name, "_kCFAllocatorDefault") == 0 ||
        strcmp(name, "_kCFAllocatorNull") == 0 ||
        strcmp(name, "_kIOMainPortDefault") == 0) {
        return &g_nac_zero_global;
    }
    return sapd_shim_resolve(&e->vm, name);
}

/* --------------------------------------------------------------------------
 * Engine lifecycle & session management
 * -------------------------------------------------------------------------- */
static void nac_teardown_session(nac_engine_t *e)
{
    if (e->nac_ctx != 0 && e->fn_dispose) {
        sapd_vm_ctx_t *prev_vm = sapd_vm_enter(&e->vm);
        nac_engine_t *prev_nac = g_nac;
        g_nac = e;
        e->fn_dispose(e->nac_ctx);
        g_nac = prev_nac;
        sapd_vm_leave(prev_vm);
    }
    e->nac_ctx = 0;
    e->established_at = 0.0;
}

static int nac_ensure_session(nac_engine_t *e, char *err, size_t err_len)
{
    double now = nac_mono_sec();
    if (e->nac_ctx != 0 && (now - e->established_at) < NAC_SESSION_TTL_SEC) {
        return 0;
    }
    nac_teardown_session(e);

    if (!e->cached_cert || e->cached_cert_len == 0) {
        if (nac_net_fetch_cert(SAPD_URL_NAC_CERT, &e->cached_cert, &e->cached_cert_len,
                               err, err_len) != 0) {
            return -1;
        }
    }

    uint64_t ctx = 0;
    uint8_t *req_ptr = NULL;
    uint32_t req_len = 0;

    sapd_vm_ctx_t *prev_vm = sapd_vm_enter(&e->vm);
    nac_engine_t *prev_nac = g_nac;
    g_nac = e;
    nac_cf_reset(e);
    nac_sha_reset(e);
    int32_t rc = e->fn_init(e->cached_cert, (uint32_t)e->cached_cert_len,
                            &ctx, &req_ptr, &req_len);
    uint8_t *req_copy = NULL;
    if (rc == 0 && ctx != 0 && req_ptr != NULL && req_len > 0 && req_len <= NAC_MAX_OUT_SIZE) {
        req_copy = (uint8_t *)malloc(req_len);
        if (req_copy) {
            memcpy(req_copy, req_ptr, req_len);
        }
    }
    if (req_ptr && e->fn_free) {
        e->fn_free(req_ptr);
    }
    nac_cf_reset(e);
    nac_sha_reset(e);
    g_nac = prev_nac;
    sapd_vm_leave(prev_vm);

    if (rc != 0 || !req_copy) {
        free(req_copy);
        free(e->cached_cert);
        e->cached_cert = NULL;
        e->cached_cert_len = 0;
        set_err(err, err_len, "NACInit failed rc=%d len=%u", (int)rc, (unsigned)req_len);
        return -1;
    }

    uint8_t *sess_info = NULL;
    size_t sess_len = 0;
    int xrc = nac_net_exchange_session(SAPD_URL_NAC_SESSION, req_copy, req_len,
                                       &sess_info, &sess_len, err, err_len);
    free(req_copy);
    if (xrc != 0 || !sess_info || sess_len == 0) {
        free(sess_info);
        prev_vm = sapd_vm_enter(&e->vm);
        prev_nac = g_nac;
        g_nac = e;
        e->fn_dispose(ctx);
        g_nac = prev_nac;
        sapd_vm_leave(prev_vm);
        return -1;
    }

    prev_vm = sapd_vm_enter(&e->vm);
    prev_nac = g_nac;
    g_nac = e;
    rc = e->fn_keyest(ctx, sess_info, (uint32_t)sess_len);
    g_nac = prev_nac;
    sapd_vm_leave(prev_vm);
    free(sess_info);

    if (rc != 0) {
        prev_vm = sapd_vm_enter(&e->vm);
        prev_nac = g_nac;
        g_nac = e;
        e->fn_dispose(ctx);
        g_nac = prev_nac;
        sapd_vm_leave(prev_vm);
        free(e->cached_cert);
        e->cached_cert = NULL;
        e->cached_cert_len = 0;
        set_err(err, err_len, "NACKeyEstablishment failed rc=%d", (int)rc);
        return -1;
    }

    e->nac_ctx = ctx;
    e->established_at = nac_mono_sec();
    e->handshakes++;
    return 0;
}

nac_engine_t *nac_engine_init(const char *asset_dir, char *err, size_t err_len)
{
    if (!asset_dir) {
        set_err(err, err_len, "missing asset_dir");
        return NULL;
    }

    nac_engine_t *e = (nac_engine_t *)calloc(1, sizeof(nac_engine_t));
    if (!e) {
        set_err(err, err_len, "out of memory");
        return NULL;
    }
    sapd_vm_ctx_init(&e->vm);
    nac_identity_init(&e->ident);
    e->next_cf_handle = NAC_CF_HANDLE_BASE;

    char bin_path[PATH_MAX];
    char reloc_path[PATH_MAX];
    int n1 = snprintf(bin_path, sizeof(bin_path), "%s/AppleAccount", asset_dir);
    int n2 = snprintf(reloc_path, sizeof(reloc_path), "%s/AppleAccount.reloc", asset_dir);
    if (n1 <= 0 || (size_t)n1 >= sizeof(bin_path) || n2 <= 0 || (size_t)n2 >= sizeof(reloc_path)) {
        set_err(err, err_len, "AppleAccount path too long");
        nac_engine_close(e);
        return NULL;
    }

    e->image = sapd_image_load(bin_path, reloc_path, 0, nac_sym_resolver, e);
    if (!e->image) {
        set_err(err, err_len, "failed to load AppleAccount from %s", asset_dir);
        nac_engine_close(e);
        return NULL;
    }

    uint64_t o_init    = sapd_image_export(e->image, "_KxmB0CKvgWt");
    uint64_t o_keyest  = sapd_image_export(e->image, "_nDYmeMqvWb");
    uint64_t o_sign    = sapd_image_export(e->image, "_t1BoNctgaUu66");
    uint64_t o_dispose = sapd_image_export(e->image, "_IW1PcFszqNK");
    uint64_t o_free    = sapd_image_export(e->image, "_Be81a395Bf0");
    if (!o_init || !o_keyest || !o_sign || !o_dispose || !o_free) {
        set_err(err, err_len, "AppleAccount missing NAC exports");
        nac_engine_close(e);
        return NULL;
    }

    e->fn_init    = (nac_init_fn)sapd_image_addr(e->image, o_init);
    e->fn_keyest  = (nac_keyest_fn)sapd_image_addr(e->image, o_keyest);
    e->fn_sign    = (nac_sign_fn)sapd_image_addr(e->image, o_sign);
    e->fn_dispose = (nac_dispose_fn)sapd_image_addr(e->image, o_dispose);
    e->fn_free    = (nac_free_fn)sapd_image_addr(e->image, o_free);
    return e;
}

static int nac_sign_once(nac_engine_t *e,
                         const uint8_t *data,
                         size_t data_len,
                         uint8_t **out_sig,
                         size_t *out_len,
                         char *err,
                         size_t err_len)
{
    if (nac_ensure_session(e, err, err_len) != 0) {
        return -1;
    }
    static const uint8_t kEmpty[1] = {0};
    const uint8_t *in_ptr = (data && data_len > 0) ? data : kEmpty;

    uint8_t *sig_ptr = NULL;
    uint32_t sig_len = 0;

    sapd_vm_ctx_t *prev_vm = sapd_vm_enter(&e->vm);
    nac_engine_t *prev_nac = g_nac;
    g_nac = e;
    int32_t rc = e->fn_sign(e->nac_ctx, in_ptr, (uint32_t)data_len, &sig_ptr, &sig_len);
    uint8_t *copy = NULL;
    if (rc == 0 && sig_ptr != NULL && sig_len > 0 && sig_len <= NAC_MAX_OUT_SIZE) {
        copy = (uint8_t *)malloc(sig_len);
        if (copy) {
            memcpy(copy, sig_ptr, sig_len);
        }
    }
    if (sig_ptr && e->fn_free) {
        e->fn_free(sig_ptr);
    }
    g_nac = prev_nac;
    sapd_vm_leave(prev_vm);

    if (rc != 0 || !copy) {
        free(copy);
        set_err(err, err_len, "NACSign failed rc=%d len=%u", (int)rc, (unsigned)sig_len);
        return -1;
    }

    *out_sig = copy;
    *out_len = sig_len;
    e->signed_count++;
    return 0;
}

int nac_engine_sign(nac_engine_t *e,
                    const uint8_t *data,
                    size_t data_len,
                    uint8_t **out_sig,
                    size_t *out_len,
                    char *err,
                    size_t err_len)
{
    if (!e || !out_sig || !out_len) {
        set_err(err, err_len, "invalid arguments");
        return -1;
    }
    *out_sig = NULL;
    *out_len = 0;

    if (nac_sign_once(e, data, data_len, out_sig, out_len, err, err_len) == 0) {
        return 0;
    }
    if (e->nac_ctx != 0) {
        nac_teardown_session(e);
        return nac_sign_once(e, data, data_len, out_sig, out_len, err, err_len);
    }
    return -1;
}

void nac_engine_stats(const nac_engine_t *e,
                      int *session_ready,
                      uint64_t *handshakes,
                      uint64_t *signed_count,
                      char *serial_out,
                      size_t serial_cap)
{
    if (!e) {
        if (session_ready) *session_ready = 0;
        if (handshakes) *handshakes = 0;
        if (signed_count) *signed_count = 0;
        if (serial_out && serial_cap > 0) serial_out[0] = '\0';
        return;
    }
    if (session_ready) {
        *session_ready = (e->nac_ctx != 0 && (nac_mono_sec() - e->established_at) < NAC_SESSION_TTL_SEC) ? 1 : 0;
    }
    if (handshakes) *handshakes = e->handshakes;
    if (signed_count) *signed_count = e->signed_count;
    if (serial_out && serial_cap > 0) {
        snprintf(serial_out, serial_cap, "%s", e->ident.serial_number);
    }
}

void nac_engine_close(nac_engine_t *e)
{
    if (!e) {
        return;
    }
    nac_teardown_session(e);
    nac_cf_reset(e);
    free(e->cached_cert);
    if (e->image) {
        sapd_image_unload(e->image);
    }
    sapd_vm_ctx_destroy(&e->vm);
    free(e);
}
