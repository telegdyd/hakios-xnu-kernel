/*
 * main.c — Native ARM64 sapd daemon entrypoint (T3.1)
 *
 * Drop-in replacement for the Go + Unicorn sapd on 127.0.0.1:8099.
 * Serves all 9 HTTP endpoints (/sign, /amd, /amd-provision, /amd-erase, /guid,
 * /kbsync, /anisette, /auth-cache-put, /auth-cache) using native ARM64 Mach-O
 * execution with lazy initialization and idle ADI teardown.
 */
#include "sapd_engines.h"
#include "sapd_http.h"
#include "sapd_net.h"
#include "sapd_store.h"

#include <CommonCrypto/CommonDigest.h>
#include <ctype.h>
#include <errno.h>
#include <libgen.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

static void crash_handler(int sig, siginfo_t *info, void *uctx)
{
    ucontext_t *uc = (ucontext_t *)uctx;
    uint64_t pc = 0, lr = 0, sp = 0, x0 = 0, x1 = 0, x16 = 0;
    if (uc && uc->uc_mcontext) {
        pc  = uc->uc_mcontext->__ss.__pc;
        lr  = uc->uc_mcontext->__ss.__lr;
        sp  = uc->uc_mcontext->__ss.__sp;
        x0  = uc->uc_mcontext->__ss.__x[0];
        x1  = uc->uc_mcontext->__ss.__x[1];
        x16 = uc->uc_mcontext->__ss.__x[16];
    }
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "CRASH sig=%d code=%d addr=%p pc=0x%llx lr=0x%llx sp=0x%llx x0=0x%llx x1=0x%llx x16=0x%llx\n",
                     sig, info ? info->si_code : 0, info ? info->si_addr : NULL,
                     (unsigned long long)pc, (unsigned long long)lr, (unsigned long long)sp,
                     (unsigned long long)x0, (unsigned long long)x1, (unsigned long long)x16);
    if (n > 0) {
        (void)write(STDERR_FILENO, buf, (size_t)n);
    }
    _exit(128 + sig);
}

#define SAPD_DEFAULT_HOST        "127.0.0.1"
#define SAPD_DEFAULT_PORT        8099u
#define SAPD_ASSET_SUBPATH       "apple-assets-macos-27-26A434-arm64-v5"
#define SAPD_STORE_USER_AGENT    "Configurator/2.21 (Macintosh; OS X 27.0.1; 26A434) AppleWebKit/0625.2.5.11.6"
#define SAPD_ANISETTE_CLIENT_INFO "<MacBookPro13,3> <Mac OS X;10.12.6;16G29> <com.apple.AuthKit/1 (com.apple.akd/1.0)>"

#define SAPD_ADI_CACHE_TTL_SEC   45.0
#define SAPD_AMD_CACHE_TTL_SEC   30.0
#define SAPD_AUTH_CACHE_TTL_SEC  300.0
#define SAPD_IDLE_TEARDOWN_SEC   120.0
#define SAPD_AMD_CACHE_MAX       32

/* --------------------------------------------------------------------------
 * Logging & monotonic clock
 * -------------------------------------------------------------------------- */
static void log_msg(const char *fmt, ...)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm_now;
    gmtime_r(&ts.tv_sec, &tm_now);

    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%Y/%m/%d %H:%M:%S", &tm_now);

    fprintf(stderr, "%s ", tbuf);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static double mono_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* --------------------------------------------------------------------------
 * Base64 & JSON helpers
 * -------------------------------------------------------------------------- */
static const char k_b64_tbl[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static char *b64_encode(const uint8_t *in, size_t len)
{
    size_t out_len = ((len + 2u) / 3u) * 4u;
    char *out = (char *)malloc(out_len + 1u);
    if (!out) {
        return NULL;
    }
    size_t i = 0, o = 0;
    while (i + 3u <= len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | (uint32_t)in[i + 2];
        out[o++] = k_b64_tbl[(v >> 18) & 0x3Fu];
        out[o++] = k_b64_tbl[(v >> 12) & 0x3Fu];
        out[o++] = k_b64_tbl[(v >> 6) & 0x3Fu];
        out[o++] = k_b64_tbl[v & 0x3Fu];
        i += 3u;
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1u < len) {
            v |= (uint32_t)in[i + 1u] << 8;
        }
        out[o++] = k_b64_tbl[(v >> 18) & 0x3Fu];
        out[o++] = k_b64_tbl[(v >> 12) & 0x3Fu];
        out[o++] = (i + 1u < len) ? k_b64_tbl[(v >> 6) & 0x3Fu] : '=';
        out[o++] = '=';
    }
    out[o] = '\0';
    return out;
}

static int b64_val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 26);
    if (c >= '0' && c <= '9') return (int)(c - '0' + 52);
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static int b64_decode(const char *src, size_t src_len, uint8_t **out, size_t *out_len)
{
    if (!src || !out || !out_len) {
        return -1;
    }
    *out = NULL;
    *out_len = 0;

    uint8_t *buf = (uint8_t *)malloc((src_len * 3u) / 4u + 4u);
    if (!buf) {
        return -1;
    }
    uint32_t acc = 0;
    int bits = 0;
    size_t o = 0;
    for (size_t i = 0; i < src_len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '=' || isspace(c)) {
            continue;
        }
        int v = b64_val(c);
        if (v < 0) {
            free(buf);
            return -1;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            buf[o++] = (uint8_t)((acc >> bits) & 0xFFu);
        }
    }
    *out = buf;
    *out_len = o;
    return 0;
}

static void hex_encode(const uint8_t *in, size_t len, char *out, bool upper)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2u]     = digits[(in[i] >> 4) & 0x0Fu];
        out[i * 2u + 1] = digits[in[i] & 0x0Fu];
    }
    out[len * 2u] = '\0';
}

/* Append a JSON-escaped string (with surrounding quotes) to a dynamic buffer. */
typedef struct strbuf {
    char  *data;
    size_t len;
    size_t cap;
} strbuf_t;

static int sb_reserve(strbuf_t *sb, size_t add)
{
    if (sb->len + add + 1u <= sb->cap) {
        return 0;
    }
    size_t ncap = sb->cap ? sb->cap * 2u : 256u;
    while (ncap < sb->len + add + 1u) {
        ncap *= 2u;
    }
    char *p = (char *)realloc(sb->data, ncap);
    if (!p) {
        return -1;
    }
    sb->data = p;
    sb->cap = ncap;
    return 0;
}

static int sb_append_mem(strbuf_t *sb, const char *s, size_t n)
{
    if (sb_reserve(sb, n) != 0) {
        return -1;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return 0;
}

static int sb_append(strbuf_t *sb, const char *s)
{
    return sb_append_mem(sb, s, strlen(s));
}

static int sb_append_json_str(strbuf_t *sb, const char *s)
{
    if (sb_append_mem(sb, "\"", 1) != 0) {
        return -1;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        char esc[8];
        if (*p == '"') {
            if (sb_append_mem(sb, "\\\"", 2) != 0) return -1;
        } else if (*p == '\\') {
            if (sb_append_mem(sb, "\\\\", 2) != 0) return -1;
        } else if (*p == '\n') {
            if (sb_append_mem(sb, "\\n", 2) != 0) return -1;
        } else if (*p == '\r') {
            if (sb_append_mem(sb, "\\r", 2) != 0) return -1;
        } else if (*p == '\t') {
            if (sb_append_mem(sb, "\\t", 2) != 0) return -1;
        } else if (*p < 0x20u) {
            int n = snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)*p);
            if (sb_append_mem(sb, esc, (size_t)n) != 0) return -1;
        } else {
            char c = (char)*p;
            if (sb_append_mem(sb, &c, 1) != 0) return -1;
        }
    }
    return sb_append_mem(sb, "\"", 1);
}

/* --------------------------------------------------------------------------
 * Minimal JSON string parser for /auth-cache-put
 * -------------------------------------------------------------------------- */
static const char *json_skip_ws(const char *p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
        p++;
    }
    return p;
}

static const char *json_parse_string(const char *p, const char *end, char **out_str)
{
    p = json_skip_ws(p, end);
    if (p >= end || *p != '"') {
        return NULL;
    }
    p++;
    strbuf_t sb = {0};
    while (p < end) {
        char c = *p++;
        if (c == '"') {
            if (!sb.data) {
                sb.data = strdup("");
            }
            *out_str = sb.data;
            return p;
        }
        if (c == '\\') {
            if (p >= end) {
                free(sb.data);
                return NULL;
            }
            char e = *p++;
            switch (e) {
            case '"':  c = '"';  break;
            case '\\': c = '\\'; break;
            case '/':  c = '/';  break;
            case 'b':  c = '\b'; break;
            case 'f':  c = '\f'; break;
            case 'n':  c = '\n'; break;
            case 'r':  c = '\r'; break;
            case 't':  c = '\t'; break;
            case 'u': {
                if (p + 4 > end) {
                    free(sb.data);
                    return NULL;
                }
                unsigned val = 0;
                for (int i = 0; i < 4; i++) {
                    char h = p[i];
                    val <<= 4;
                    if (h >= '0' && h <= '9') val |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') val |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') val |= (unsigned)(h - 'A' + 10);
                    else {
                        free(sb.data);
                        return NULL;
                    }
                }
                p += 4;
                c = (val < 128u) ? (char)val : '?';
                break;
            }
            default:
                c = e;
                break;
            }
        }
        if (sb_append_mem(&sb, &c, 1) != 0) {
            free(sb.data);
            return NULL;
        }
    }
    free(sb.data);
    return NULL;
}

static const char *json_skip_value(const char *p, const char *end);

static const char *json_skip_object(const char *p, const char *end)
{
    p++; /* skip '{' */
    p = json_skip_ws(p, end);
    if (p < end && *p == '}') return p + 1;
    while (p < end) {
        char *k = NULL;
        p = json_parse_string(p, end, &k);
        free(k);
        if (!p) return NULL;
        p = json_skip_ws(p, end);
        if (p >= end || *p != ':') return NULL;
        p = json_skip_value(p + 1, end);
        if (!p) return NULL;
        p = json_skip_ws(p, end);
        if (p < end && *p == ',') {
            p++;
            continue;
        }
        if (p < end && *p == '}') return p + 1;
        return NULL;
    }
    return NULL;
}

static const char *json_skip_array(const char *p, const char *end)
{
    p++; /* skip '[' */
    p = json_skip_ws(p, end);
    if (p < end && *p == ']') return p + 1;
    while (p < end) {
        p = json_skip_value(p, end);
        if (!p) return NULL;
        p = json_skip_ws(p, end);
        if (p < end && *p == ',') {
            p++;
            continue;
        }
        if (p < end && *p == ']') return p + 1;
        return NULL;
    }
    return NULL;
}

static const char *json_skip_value(const char *p, const char *end)
{
    p = json_skip_ws(p, end);
    if (p >= end) return NULL;
    if (*p == '"') {
        char *s = NULL;
        p = json_parse_string(p, end, &s);
        free(s);
        return p;
    }
    if (*p == '{') return json_skip_object(p, end);
    if (*p == '[') return json_skip_array(p, end);
    while (p < end && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        p++;
    }
    return p;
}

/* --------------------------------------------------------------------------
 * Global daemon state
 * -------------------------------------------------------------------------- */
typedef struct amd_cache_entry {
    char  *url;
    char  *json;
    double at;
} amd_cache_entry_t;

static char   g_asset_dir[1024];
static double g_idle_teardown_sec = SAPD_IDLE_TEARDOWN_SEC;

/* Two independent locks so fast /sign never waits behind /anisette or /amd. */
static pthread_mutex_t g_sign_mu = PTHREAD_MUTEX_INITIALIZER;
static sap_engine_t   *g_signer = NULL;

static pthread_mutex_t g_nac_mu = PTHREAD_MUTEX_INITIALIZER;
static nac_engine_t   *g_nac_signer = NULL;

static pthread_mutex_t g_adi_mu = PTHREAD_MUTEX_INITIALIZER;
static adi_engine_t   *g_adi_warm = NULL;
static uint8_t         g_adi_warm_id[16];
static char            g_adi_warm_key[32];
static double          g_adi_last_used = 0.0;

static char           *g_adi_cache_json = NULL;
static double          g_adi_cache_at = 0.0;

static amd_cache_entry_t g_amd_cache[SAPD_AMD_CACHE_MAX];

static pthread_mutex_t g_auth_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t        *g_auth_cache_body = NULL;
static size_t          g_auth_cache_body_len = 0;
static char           *g_auth_cache_hdrs = NULL;
static bool            g_auth_cache_has_ct = false;
static double          g_auth_cache_at = 0.0;

/* --------------------------------------------------------------------------
 * Asset directory discovery
 * -------------------------------------------------------------------------- */
static bool dir_has_corefp(const char *dir)
{
    char path[1200];
    snprintf(path, sizeof(path), "%s/CoreFP.reloc", dir);
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool resolve_asset_dir(const char *cli_override, char *out, size_t out_cap)
{
    if (cli_override && cli_override[0]) {
        snprintf(out, out_cap, "%s", cli_override);
        return dir_has_corefp(out);
    }
    const char *env_dir = getenv("SAPD_ASSETS");
    if (env_dir && env_dir[0]) {
        snprintf(out, out_cap, "%s", env_dir);
        return dir_has_corefp(out);
    }

    char exe_buf[1024];
    uint32_t exe_sz = (uint32_t)sizeof(exe_buf);
    char exe_dir[1024] = {0};
    if (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) {
        char *d = dirname(exe_buf);
        if (d) {
            snprintf(exe_dir, sizeof(exe_dir), "%s", d);
        }
    }

    char cand[6][1200];
    int n = 0;
    snprintf(cand[n++], sizeof(cand[0]),
             "/private/var/local/sapd/sapd-home/Library/Caches/ipatool/sap/%s",
             SAPD_ASSET_SUBPATH);
    if (exe_dir[0]) {
        snprintf(cand[n++], sizeof(cand[0]),
                 "%s/sapd-home/Library/Caches/ipatool/sap/%s",
                 exe_dir, SAPD_ASSET_SUBPATH);
        snprintf(cand[n++], sizeof(cand[0]),
                 "%s/sap-cache/%s", exe_dir, SAPD_ASSET_SUBPATH);
        snprintf(cand[n++], sizeof(cand[0]),
                 "%s/%s", exe_dir, SAPD_ASSET_SUBPATH);
    }
    snprintf(cand[n++], sizeof(cand[0]),
             "/usr/local/sapd-home/Library/Caches/ipatool/sap/%s",
             SAPD_ASSET_SUBPATH);
    snprintf(cand[n++], sizeof(cand[0]),
             "/usr/local/sap-cache/%s", SAPD_ASSET_SUBPATH);

    for (int i = 0; i < n; i++) {
        if (dir_has_corefp(cand[i])) {
            snprintf(out, out_cap, "%s", cand[i]);
            return true;
        }
    }
    return false;
}

/* --------------------------------------------------------------------------
 * Signer helpers (caller holds g_sign_mu)
 * -------------------------------------------------------------------------- */
static void signer_drop_locked(void)
{
    if (g_signer) {
        sap_engine_close(g_signer);
        g_signer = NULL;
    }
}

static sap_engine_t *signer_get_locked(char *err, size_t err_len)
{
    if (g_signer) {
        return g_signer;
    }
    uint8_t hwid[32];
    size_t hwid_len = sapd_resolve_hardware_id(hwid, sizeof(hwid));

    sap_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.asset_dir = g_asset_dir;
    cfg.setup_url = SAPD_URL_SAP_SETUP;
    cfg.cert_url = SAPD_URL_SAP_CERT;
    cfg.version = 200u;
    cfg.hardware_id = hwid;
    cfg.hardware_id_len = hwid_len;

    g_signer = sap_engine_init(&cfg, err, err_len);
    return g_signer;
}

/* --------------------------------------------------------------------------
 * Warm ADI helpers (caller holds g_adi_mu)
 * -------------------------------------------------------------------------- */
static void adi_close_warm_locked(void)
{
    if (g_adi_warm) {
        adi_engine_close(g_adi_warm);
        g_adi_warm = NULL;
    }
    memset(g_adi_warm_id, 0, sizeof(g_adi_warm_id));
    g_adi_warm_key[0] = '\0';
    g_adi_last_used = 0.0;
}

static adi_engine_t *adi_get_warm_locked(const char *key,
                                         const sapd_anisette_state_t *st,
                                         char *err,
                                         size_t err_len)
{
    if (g_adi_warm &&
        strcmp(g_adi_warm_key, key) == 0 &&
        memcmp(g_adi_warm_id, st->identifier, 16) == 0) {
        g_adi_last_used = mono_sec();
        return g_adi_warm;
    }
    adi_close_warm_locked();
    adi_engine_t *adi = adi_engine_open(g_asset_dir,
                                        st->identifier,
                                        st->provisioning,
                                        st->provisioning_len,
                                        err, err_len);
    if (!adi) {
        return NULL;
    }
    g_adi_warm = adi;
    memcpy(g_adi_warm_id, st->identifier, 16);
    snprintf(g_adi_warm_key, sizeof(g_adi_warm_key), "%s", key);
    g_adi_last_used = mono_sec();
    return g_adi_warm;
}

static void amd_cache_clear_locked(void)
{
    for (int i = 0; i < SAPD_AMD_CACHE_MAX; i++) {
        free(g_amd_cache[i].url);
        free(g_amd_cache[i].json);
        g_amd_cache[i].url = NULL;
        g_amd_cache[i].json = NULL;
        g_amd_cache[i].at = 0.0;
    }
}

static const char *amd_cache_get_locked(const char *url, double now)
{
    for (int i = 0; i < SAPD_AMD_CACHE_MAX; i++) {
        if (g_amd_cache[i].url && strcmp(g_amd_cache[i].url, url) == 0) {
            if (now - g_amd_cache[i].at < SAPD_AMD_CACHE_TTL_SEC) {
                return g_amd_cache[i].json;
            }
            return NULL;
        }
    }
    return NULL;
}

static void amd_cache_put_locked(const char *url, const char *json, double now)
{
    int slot = -1;
    int oldest = 0;
    for (int i = 0; i < SAPD_AMD_CACHE_MAX; i++) {
        if (g_amd_cache[i].url && strcmp(g_amd_cache[i].url, url) == 0) {
            slot = i;
            break;
        }
        if (!g_amd_cache[i].url && slot < 0) {
            slot = i;
        }
        if (g_amd_cache[i].at < g_amd_cache[oldest].at) {
            oldest = i;
        }
    }
    if (slot < 0) {
        slot = oldest;
    }
    free(g_amd_cache[slot].url);
    free(g_amd_cache[slot].json);
    g_amd_cache[slot].url = strdup(url);
    g_amd_cache[slot].json = strdup(json);
    g_amd_cache[slot].at = now;
}

/* Load or provision gsa-anisette-v1. Caller holds g_adi_mu. */
static int load_or_provision_gsa_locked(sapd_anisette_state_t *out, char *err, size_t err_len)
{
    memset(out, 0, sizeof(*out));
    if (sapd_store_load_anisette(SAPD_STATE_GSA_ANISETTE, out) == 0 &&
        out->provisioning && out->provisioning_len > 0) {
        return 0;
    }
    sapd_anisette_state_free(out);

    log_msg("anisette: provisioning fresh private ADI state...");
    arc4random_buf(out->identifier, sizeof(out->identifier));

    uint8_t *spim = NULL;
    size_t spim_len = 0;
    if (gsa_net_start_provisioning(SAPD_URL_GSA_START, out->identifier,
                                   &spim, &spim_len, err, err_len) != 0) {
        return -1;
    }

    adi_close_warm_locked();
    adi_engine_t *adi = adi_engine_open(g_asset_dir, out->identifier, NULL, 0, err, err_len);
    if (!adi) {
        free(spim);
        return -1;
    }

    uint8_t *cpim = NULL;
    size_t cpim_len = 0;
    uint32_t session = 0;
    int rc = adi_engine_start_provisioning(adi, SAPD_MACHINE_DSID,
                                           spim, spim_len,
                                           &cpim, &cpim_len, &session,
                                           err, err_len);
    free(spim);
    if (rc != 0) {
        adi_engine_close(adi);
        return -1;
    }

    uint8_t *ptm = NULL, *tk = NULL;
    size_t ptm_len = 0, tk_len = 0;
    uint64_t rinfo = 0;
    rc = gsa_net_finish_provisioning(SAPD_URL_GSA_FINISH, out->identifier,
                                     cpim, cpim_len,
                                     &ptm, &ptm_len, &tk, &tk_len, &rinfo,
                                     err, err_len);
    free(cpim);
    if (rc != 0) {
        adi_engine_close(adi);
        return -1;
    }

    rc = adi_engine_end_provisioning(adi, session, ptm, ptm_len, tk, tk_len, err, err_len);
    free(ptm);
    free(tk);
    if (rc != 0) {
        adi_engine_close(adi);
        return -1;
    }

    rc = adi_engine_get_state(adi, &out->provisioning, &out->provisioning_len, err, err_len);
    if (rc != 0) {
        adi_engine_close(adi);
        return -1;
    }
    out->routing_info = rinfo;

    /* Keep this newly provisioned ADI warm! */
    g_adi_warm = adi;
    memcpy(g_adi_warm_id, out->identifier, 16);
    snprintf(g_adi_warm_key, sizeof(g_adi_warm_key), "%s", SAPD_STATE_GSA_ANISETTE);
    g_adi_last_used = mono_sec();

    if (sapd_store_save_anisette(SAPD_STATE_GSA_ANISETTE, out) != 0) {
        log_msg("anisette: warning saving %s", SAPD_STATE_GSA_ANISETTE);
    }
    log_msg("anisette: provisioned private ADI (rinfo=%llu)", (unsigned long long)rinfo);
    return 0;
}

static char *build_anisette_json(const sapd_anisette_state_t *st,
                                 const uint8_t *mid, size_t mid_len,
                                 const uint8_t *otp, size_t otp_len)
{
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(st->identifier, 16, digest);

    char lu_hex[CC_SHA256_DIGEST_LENGTH * 2 + 1];
    hex_encode(digest, sizeof(digest), lu_hex, false);

    char id_hex[33];
    hex_encode(st->identifier, 16, id_hex, false);
    char device_id[40];
    snprintf(device_id, sizeof(device_id),
             "%.8s-%.4s-%.4s-%.4s-%.12s",
             id_hex, id_hex + 8, id_hex + 12, id_hex + 16, id_hex + 20);

    time_t now_t = time(NULL);
    struct tm tm_utc;
    gmtime_r(&now_t, &tm_utc);
    char client_time[32];
    strftime(client_time, sizeof(client_time), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);

    char *mid_b64 = b64_encode(mid, mid_len);
    char *otp_b64 = b64_encode(otp, otp_len);
    if (!mid_b64 || !otp_b64) {
        free(mid_b64);
        free(otp_b64);
        return NULL;
    }

    char rinfo_buf[32];
    snprintf(rinfo_buf, sizeof(rinfo_buf), "%llu", (unsigned long long)st->routing_info);

    strbuf_t sb = {0};
    int rc = 0;
    rc |= sb_append(&sb, "{");
    rc |= sb_append(&sb, "\"X-Apple-I-Client-Time\":");  rc |= sb_append_json_str(&sb, client_time);
    rc |= sb_append(&sb, ",\"X-Apple-I-MD\":");          rc |= sb_append_json_str(&sb, otp_b64);
    rc |= sb_append(&sb, ",\"X-Apple-I-MD-LU\":");       rc |= sb_append_json_str(&sb, lu_hex);
    rc |= sb_append(&sb, ",\"X-Apple-I-MD-M\":");        rc |= sb_append_json_str(&sb, mid_b64);
    rc |= sb_append(&sb, ",\"X-Apple-I-MD-RINFO\":");    rc |= sb_append_json_str(&sb, rinfo_buf);
    rc |= sb_append(&sb, ",\"X-Apple-I-SRL-NO\":\"0\"");
    rc |= sb_append(&sb, ",\"X-Apple-I-TimeZone\":\"UTC\"");
    rc |= sb_append(&sb, ",\"X-Apple-Locale\":\"en_US\"");
    rc |= sb_append(&sb, ",\"X-MMe-Client-Info\":");     rc |= sb_append_json_str(&sb, SAPD_ANISETTE_CLIENT_INFO);
    rc |= sb_append(&sb, ",\"X-Mme-Device-Id\":");       rc |= sb_append_json_str(&sb, device_id);
    rc |= sb_append(&sb, "}\n");

    free(mid_b64);
    free(otp_b64);
    if (rc != 0) {
        free(sb.data);
        return NULL;
    }
    return sb.data;
}

/* Generate or return cached Anisette JSON. Caller holds g_adi_mu. */
static int generate_anisette_locked(const char **out_json, char *err, size_t err_len)
{
    double now = mono_sec();
    if (g_adi_cache_json && (now - g_adi_cache_at) < SAPD_ADI_CACHE_TTL_SEC) {
        *out_json = g_adi_cache_json;
        return 0;
    }

    sapd_anisette_state_t st;
    if (load_or_provision_gsa_locked(&st, err, err_len) != 0) {
        return -1;
    }

    double t0 = mono_sec();
    uint8_t *mid = NULL, *otp = NULL;
    size_t mid_len = 0, otp_len = 0;
    int rc = -1;

    for (int attempt = 0; attempt < 2; attempt++) {
        adi_engine_t *adi = adi_get_warm_locked(SAPD_STATE_GSA_ANISETTE, &st, err, err_len);
        if (!adi) {
            break;
        }
        rc = adi_engine_request_otp(adi, SAPD_MACHINE_DSID,
                                    &mid, &mid_len, &otp, &otp_len,
                                    err, err_len);
        if (rc == 0) {
            break;
        }
        adi_close_warm_locked();
        if (attempt == 0) {
            log_msg("anisette: open ADI failed (%s); opening a fresh one", err);
        }
    }

    if (rc != 0) {
        sapd_anisette_state_free(&st);
        return -1;
    }

    uint8_t *updated_prov = NULL;
    size_t updated_len = 0;
    if (g_adi_warm &&
        adi_engine_get_state(g_adi_warm, &updated_prov, &updated_len, NULL, 0) == 0 &&
        updated_prov && updated_len > 0) {
        free(st.provisioning);
        st.provisioning = updated_prov;
        st.provisioning_len = updated_len;
        (void)sapd_store_save_anisette(SAPD_STATE_GSA_ANISETTE, &st);
    }

    char *json = build_anisette_json(&st, mid, mid_len, otp, otp_len);
    free(mid);
    free(otp);
    uint64_t rinfo = st.routing_info;
    sapd_anisette_state_free(&st);

    if (!json) {
        snprintf(err, err_len, "out of memory formatting anisette json");
        return -1;
    }

    free(g_adi_cache_json);
    g_adi_cache_json = json;
    g_adi_cache_at = mono_sec();
    log_msg("anisette: generated OTP (rinfo=%llu) (%.0fms)",
            (unsigned long long)rinfo, (mono_sec() - t0) * 1000.0);
    *out_json = g_adi_cache_json;
    return 0;
}

/* --------------------------------------------------------------------------
 * HTTP route handlers
 * -------------------------------------------------------------------------- */
static void respond_err(int fd, int status, const char *msg)
{
    if (!msg || !msg[0]) {
        msg = "error";
    }
    sapd_http_respond(fd, status, "text/plain; charset=utf-8", NULL, msg, strlen(msg));
}

static void handle_sign(const sapd_http_req_t *req)
{
    if (strcmp(req->method, "POST") != 0) {
        respond_err(req->fd, 405, "POST only\n");
        return;
    }
    double t0 = mono_sec();
    char err[256] = {0};
    uint8_t *sig = NULL;
    size_t sig_len = 0;

    pthread_mutex_lock(&g_sign_mu);
    sap_engine_t *s = signer_get_locked(err, sizeof(err));
    int rc = -1;
    if (s) {
        rc = sap_engine_sign(s, req->body, req->body_len, &sig, &sig_len, err, sizeof(err));
        if (rc != 0) {
            signer_drop_locked();
            s = signer_get_locked(err, sizeof(err));
            if (s) {
                rc = sap_engine_sign(s, req->body, req->body_len, &sig, &sig_len, err, sizeof(err));
            }
        }
    }
    pthread_mutex_unlock(&g_sign_mu);

    if (rc != 0) {
        log_msg("sign(%zu bytes) failed: %s", req->body_len, err);
        respond_err(req->fd, 500, err);
        return;
    }
    log_msg("sign(%zu bytes) -> signature %zu bytes (%.1fms)",
            req->body_len, sig_len, (mono_sec() - t0) * 1000.0);
    sapd_http_respond(req->fd, 200, "application/octet-stream", NULL, sig, sig_len);
    free(sig);
}

static void handle_amd(const sapd_http_req_t *req)
{
    char ep[2048];
    if (sapd_http_query_get(req->query, "url", ep, sizeof(ep)) != 0 || ep[0] == '\0') {
        respond_err(req->fd, 400, "missing url\n");
        return;
    }

    double t0 = mono_sec();
    char err[256] = {0};

    pthread_mutex_lock(&g_adi_mu);
    const char *cached = amd_cache_get_locked(ep, t0);
    if (cached) {
        char *copy = strdup(cached);
        pthread_mutex_unlock(&g_adi_mu);
        if (copy) {
            sapd_http_respond(req->fd, 200, "application/json", NULL, copy, strlen(copy));
            free(copy);
        } else {
            respond_err(req->fd, 500, "out of memory");
        }
        return;
    }

    sapd_anisette_state_t st;
    if (sapd_store_load_anisette(SAPD_STATE_ANISETTE_V4, &st) != 0 ||
        !st.provisioning || st.provisioning_len == 0) {
        sapd_anisette_state_free(&st);
        pthread_mutex_unlock(&g_adi_mu);
        log_msg("amd: state %s not found", SAPD_STATE_ANISETTE_V4);
        respond_err(req->fd, 500, "anisette-v4 not provisioned");
        return;
    }

    adi_engine_t *adi = adi_get_warm_locked(SAPD_STATE_ANISETTE_V4, &st, err, sizeof(err));
    char *amd = NULL, *amd_m = NULL;
    int rc = -1;
    if (adi) {
        rc = store_amd_headers(adi, ep, &amd, &amd_m, err, sizeof(err));
        if (rc != 0) {
            adi_close_warm_locked();
            adi = adi_get_warm_locked(SAPD_STATE_ANISETTE_V4, &st, err, sizeof(err));
            if (adi) {
                rc = store_amd_headers(adi, ep, &amd, &amd_m, err, sizeof(err));
            }
        }
    }

    if (rc != 0) {
        sapd_anisette_state_free(&st);
        pthread_mutex_unlock(&g_adi_mu);
        log_msg("amd(%s) failed: %s", ep, err);
        respond_err(req->fd, 500, err);
        return;
    }

    uint8_t *updated_prov = NULL;
    size_t updated_len = 0;
    if (g_adi_warm &&
        adi_engine_get_state(g_adi_warm, &updated_prov, &updated_len, NULL, 0) == 0 &&
        updated_prov && updated_len > 0) {
        free(st.provisioning);
        st.provisioning = updated_prov;
        st.provisioning_len = updated_len;
        (void)sapd_store_save_anisette(SAPD_STATE_ANISETTE_V4, &st);
    }
    sapd_anisette_state_free(&st);

    strbuf_t sb = {0};
    int jrc = 0;
    jrc |= sb_append(&sb, "{\"X-Apple-AMD\":");
    jrc |= sb_append_json_str(&sb, amd);
    jrc |= sb_append(&sb, ",\"X-Apple-AMD-M\":");
    jrc |= sb_append_json_str(&sb, amd_m);
    jrc |= sb_append(&sb, "}\n");
    free(amd);
    free(amd_m);

    if (jrc != 0 || !sb.data) {
        free(sb.data);
        pthread_mutex_unlock(&g_adi_mu);
        respond_err(req->fd, 500, "out of memory");
        return;
    }

    amd_cache_put_locked(ep, sb.data, mono_sec());
    pthread_mutex_unlock(&g_adi_mu);

    log_msg("amd(%s) -> 2 headers (%.0fms)", ep, (mono_sec() - t0) * 1000.0);
    sapd_http_respond(req->fd, 200, "application/json", NULL, sb.data, sb.len);
    free(sb.data);
}

static void handle_amd_provision(const sapd_http_req_t *req)
{
    if (strcmp(req->method, "POST") != 0) {
        respond_err(req->fd, 405, "POST only\n");
        return;
    }
    if (!req->body || req->body_len == 0) {
        respond_err(req->fd, 400, "missing provisioning data\n");
        return;
    }

    uint8_t *spim = NULL;
    size_t spim_len = 0;
    if (b64_decode((const char *)req->body, req->body_len, &spim, &spim_len) != 0 || spim_len == 0) {
        free(spim);
        respond_err(req->fd, 400, "invalid base64 provisioning challenge\n");
        return;
    }

    double t0 = mono_sec();
    char err[256] = {0};

    pthread_mutex_lock(&g_adi_mu);

    /* Ensure machine identity (gsa-anisette-v1) exists first. */
    sapd_anisette_state_t st;
    if (load_or_provision_gsa_locked(&st, err, sizeof(err)) != 0) {
        pthread_mutex_unlock(&g_adi_mu);
        free(spim);
        log_msg("amd-provision failed (gsa): %s", err);
        respond_err(req->fd, 500, err);
        return;
    }

    uint8_t hwid[32];
    size_t hwid_len = sapd_resolve_hardware_id(hwid, sizeof(hwid));

    uint8_t *kbsync = NULL;
    size_t kbsync_len = 0;
    if (kbsync_engine_generate(g_asset_dir, hwid, hwid_len, SAPD_STORE_KBSYNC_DSID,
                               &kbsync, &kbsync_len, err, sizeof(err)) != 0) {
        sapd_anisette_state_free(&st);
        pthread_mutex_unlock(&g_adi_mu);
        free(spim);
        log_msg("amd-provision failed (kbsync): %s", err);
        respond_err(req->fd, 500, err);
        return;
    }
    char *kbsync_b64 = b64_encode(kbsync, kbsync_len);
    free(kbsync);
    if (!kbsync_b64) {
        sapd_anisette_state_free(&st);
        pthread_mutex_unlock(&g_adi_mu);
        free(spim);
        respond_err(req->fd, 500, "out of memory");
        return;
    }

    adi_close_warm_locked();
    adi_engine_t *adi = adi_engine_open(g_asset_dir, st.identifier,
                                        st.provisioning, st.provisioning_len,
                                        err, sizeof(err));
    if (!adi) {
        free(kbsync_b64);
        sapd_anisette_state_free(&st);
        pthread_mutex_unlock(&g_adi_mu);
        free(spim);
        log_msg("amd-provision failed (adi open): %s", err);
        respond_err(req->fd, 500, err);
        return;
    }

    uint8_t *cpim = NULL;
    size_t cpim_len = 0;
    uint32_t session = 0;
    int rc = adi_engine_start_provisioning(adi, SAPD_STORE_ADI_DSID,
                                           spim, spim_len,
                                           &cpim, &cpim_len, &session,
                                           err, sizeof(err));
    free(spim);
    if (rc != 0) {
        adi_engine_close(adi);
        free(kbsync_b64);
        sapd_anisette_state_free(&st);
        pthread_mutex_unlock(&g_adi_mu);
        log_msg("amd-provision failed (start): %s", err);
        respond_err(req->fd, 500, err);
        return;
    }

    uint8_t *setting_info = NULL, *tk = NULL, *keybag = NULL;
    size_t setting_len = 0, tk_len = 0, keybag_len = 0;
    rc = store_net_finish_provisioning(SAPD_URL_STORE_PROVISION,
                                       SAPD_STORE_USER_AGENT,
                                       st.identifier,
                                       cpim, cpim_len,
                                       kbsync_b64,
                                       &setting_info, &setting_len,
                                       &tk, &tk_len,
                                       &keybag, &keybag_len,
                                       err, sizeof(err));
    free(cpim);
    free(kbsync_b64);
    if (rc != 0) {
        adi_engine_close(adi);
        sapd_anisette_state_free(&st);
        pthread_mutex_unlock(&g_adi_mu);
        log_msg("amd-provision failed (finish net): %s", err);
        respond_err(req->fd, 500, err);
        return;
    }

    rc = adi_engine_end_provisioning(adi, session, setting_info, setting_len,
                                     tk, tk_len, err, sizeof(err));
    free(setting_info);
    free(tk);
    if (rc == 0 && keybag && keybag_len > 0) {
        rc = adi_engine_import_keybag(adi, hwid, hwid_len, keybag, keybag_len, err, sizeof(err));
    }
    free(keybag);

    if (rc != 0) {
        adi_engine_close(adi);
        sapd_anisette_state_free(&st);
        pthread_mutex_unlock(&g_adi_mu);
        log_msg("amd-provision failed (end/keybag): %s", err);
        respond_err(req->fd, 500, err);
        return;
    }

    uint8_t *new_prov = NULL;
    size_t new_prov_len = 0;
    rc = adi_engine_get_state(adi, &new_prov, &new_prov_len, err, sizeof(err));
    if (rc != 0) {
        adi_engine_close(adi);
        sapd_anisette_state_free(&st);
        pthread_mutex_unlock(&g_adi_mu);
        log_msg("amd-provision failed (get_state): %s", err);
        respond_err(req->fd, 500, err);
        return;
    }

    free(st.provisioning);
    st.provisioning = new_prov;
    st.provisioning_len = new_prov_len;
    int save_rc = sapd_store_save_anisette(SAPD_STATE_ANISETTE_V4, &st);

    /* Keep this provisioned store ADI warm for the immediate follow-up /amd request. */
    g_adi_warm = adi;
    memcpy(g_adi_warm_id, st.identifier, 16);
    snprintf(g_adi_warm_key, sizeof(g_adi_warm_key), "%s", SAPD_STATE_ANISETTE_V4);
    g_adi_last_used = mono_sec();

    amd_cache_clear_locked();
    sapd_anisette_state_free(&st);
    pthread_mutex_unlock(&g_adi_mu);

    if (save_rc != 0) {
        log_msg("amd-provision failed saving %s", SAPD_STATE_ANISETTE_V4);
        respond_err(req->fd, 500, "failed saving store anisette state");
        return;
    }
    log_msg("amd-provision: the store's anisette is provisioned (%.0fms)",
            (mono_sec() - t0) * 1000.0);
    sapd_http_respond(req->fd, 204, NULL, NULL, NULL, 0);
}

static void handle_amd_erase(const sapd_http_req_t *req)
{
    if (strcmp(req->method, "POST") != 0) {
        respond_err(req->fd, 405, "POST only\n");
        return;
    }
    pthread_mutex_lock(&g_adi_mu);
    (void)sapd_store_remove(SAPD_STATE_ANISETTE_V4);
    amd_cache_clear_locked();
    if (g_adi_warm && strcmp(g_adi_warm_key, SAPD_STATE_ANISETTE_V4) == 0) {
        adi_close_warm_locked();
    }
    pthread_mutex_unlock(&g_adi_mu);
    log_msg("amd-erase: the store's anisette is gone");
    sapd_http_respond(req->fd, 204, NULL, NULL, NULL, 0);
}

static void handle_guid(const sapd_http_req_t *req)
{
    uint8_t hwid[32];
    size_t len = sapd_resolve_hardware_id(hwid, sizeof(hwid));
    char hex[65];
    hex_encode(hwid, len, hex, true);
    sapd_http_respond(req->fd, 200, "text/plain", NULL, hex, len * 2u);
}

static void handle_kbsync(const sapd_http_req_t *req)
{
    char *b64 = NULL;
    if (sapd_store_read_kbsync_b64(&b64) != 0 || !b64) {
        respond_err(req->fd, 500, "kbsync-v1 not found");
        return;
    }
    sapd_http_respond(req->fd, 200, "text/plain", NULL, b64, strlen(b64));
    free(b64);
}

static void handle_anisette(const sapd_http_req_t *req)
{
    char err[256] = {0};
    pthread_mutex_lock(&g_adi_mu);
    const char *json = NULL;
    int rc = generate_anisette_locked(&json, err, sizeof(err));
    char *copy = (rc == 0 && json) ? strdup(json) : NULL;
    pthread_mutex_unlock(&g_adi_mu);

    if (rc != 0 || !copy) {
        log_msg("anisette failed: %s", err);
        respond_err(req->fd, 500, err[0] ? err : "anisette error");
        return;
    }
    sapd_http_respond(req->fd, 200, "application/json", NULL, copy, strlen(copy));
    free(copy);
}

static void handle_auth_cache_put(const sapd_http_req_t *req)
{
    if (!req->body || req->body_len == 0) {
        respond_err(req->fd, 400, "empty body\n");
        return;
    }

    const char *p = (const char *)req->body;
    const char *end = p + req->body_len;
    p = json_skip_ws(p, end);
    if (p >= end || *p != '{') {
        respond_err(req->fd, 400, "invalid json\n");
        return;
    }
    p++;

    char *body_b64 = NULL;
    strbuf_t hdr_sb = {0};
    bool has_ct = false;
    int hdr_keys = 0;

    p = json_skip_ws(p, end);
    while (p < end && *p != '}') {
        char *key = NULL;
        p = json_parse_string(p, end, &key);
        if (!p) {
            goto bad_json;
        }
        p = json_skip_ws(p, end);
        if (p >= end || *p != ':') {
            free(key);
            goto bad_json;
        }
        p = json_skip_ws(p + 1, end);

        if (strcmp(key, "body") == 0) {
            free(body_b64);
            body_b64 = NULL;
            p = json_parse_string(p, end, &body_b64);
            free(key);
            if (!p) goto bad_json;
        } else if (strcmp(key, "headers") == 0 && p < end && *p == '{') {
            free(key);
            p++;
            p = json_skip_ws(p, end);
            while (p < end && *p != '}') {
                char *hk = NULL;
                p = json_parse_string(p, end, &hk);
                if (!p) goto bad_json;
                p = json_skip_ws(p, end);
                if (p >= end || *p != ':') {
                    free(hk);
                    goto bad_json;
                }
                p = json_skip_ws(p + 1, end);
                if (p >= end || *p != '[') {
                    free(hk);
                    goto bad_json;
                }
                p++;
                hdr_keys++;
                if (strcasecmp(hk, "Content-Type") == 0) {
                    has_ct = true;
                }
                p = json_skip_ws(p, end);
                while (p < end && *p != ']') {
                    char *hv = NULL;
                    p = json_parse_string(p, end, &hv);
                    if (!p) {
                        free(hk);
                        goto bad_json;
                    }
                    if (strcasecmp(hk, "Content-Length") != 0 &&
                        strcasecmp(hk, "Connection") != 0 &&
                        strcasecmp(hk, "Transfer-Encoding") != 0) {
                        sb_append(&hdr_sb, hk);
                        sb_append(&hdr_sb, ": ");
                        sb_append(&hdr_sb, hv);
                        sb_append(&hdr_sb, "\r\n");
                    }
                    free(hv);
                    p = json_skip_ws(p, end);
                    if (p < end && *p == ',') {
                        p++;
                        p = json_skip_ws(p, end);
                    }
                }
                free(hk);
                if (p >= end || *p != ']') goto bad_json;
                p++;
                p = json_skip_ws(p, end);
                if (p < end && *p == ',') {
                    p++;
                    p = json_skip_ws(p, end);
                }
            }
            if (p >= end || *p != '}') goto bad_json;
            p++;
        } else {
            free(key);
            p = json_skip_value(p, end);
            if (!p) goto bad_json;
        }
        p = json_skip_ws(p, end);
        if (p < end && *p == ',') {
            p++;
            p = json_skip_ws(p, end);
        }
    }

    if (!body_b64) {
        free(hdr_sb.data);
        respond_err(req->fd, 400, "bad base64 body\n");
        return;
    }

    uint8_t *raw = NULL;
    size_t raw_len = 0;
    int drc = b64_decode(body_b64, strlen(body_b64), &raw, &raw_len);
    free(body_b64);
    if (drc != 0 || raw_len == 0) {
        free(raw);
        free(hdr_sb.data);
        respond_err(req->fd, 400, "bad base64 body\n");
        return;
    }

    pthread_mutex_lock(&g_auth_cache_mu);
    free(g_auth_cache_body);
    free(g_auth_cache_hdrs);
    g_auth_cache_body = raw;
    g_auth_cache_body_len = raw_len;
    g_auth_cache_hdrs = hdr_sb.data;
    g_auth_cache_has_ct = has_ct;
    g_auth_cache_at = mono_sec();
    pthread_mutex_unlock(&g_auth_cache_mu);

    log_msg("auth-cache: stored %zu bytes (%d header keys)", raw_len, hdr_keys);
    sapd_http_respond(req->fd, 200, NULL, NULL, NULL, 0);
    return;

bad_json:
    free(body_b64);
    free(hdr_sb.data);
    respond_err(req->fd, 400, "invalid json\n");
}

static void handle_auth_cache_get(const sapd_http_req_t *req)
{
    double now = mono_sec();
    uint8_t *body = NULL;
    size_t body_len = 0;
    char *hdrs = NULL;
    bool has_ct = false;

    pthread_mutex_lock(&g_auth_cache_mu);
    if (g_auth_cache_body && g_auth_cache_body_len > 0 &&
        (now - g_auth_cache_at) <= SAPD_AUTH_CACHE_TTL_SEC) {
        body = (uint8_t *)malloc(g_auth_cache_body_len);
        if (body) {
            memcpy(body, g_auth_cache_body, g_auth_cache_body_len);
            body_len = g_auth_cache_body_len;
        }
        if (g_auth_cache_hdrs) {
            hdrs = strdup(g_auth_cache_hdrs);
        }
        has_ct = g_auth_cache_has_ct;
    }
    pthread_mutex_unlock(&g_auth_cache_mu);

    if (!body || body_len == 0) {
        free(body);
        free(hdrs);
        respond_err(req->fd, 404, "cache miss\n");
        return;
    }

    const char *ct = has_ct ? NULL : "application/x-apple-plist";
    sapd_http_respond(req->fd, 200, ct, hdrs, body, body_len);
    free(body);
    free(hdrs);
}

static void handle_absinthe_sign(const sapd_http_req_t *req)
{
    if (strcmp(req->method, "POST") != 0) {
        respond_err(req->fd, 405, "method not allowed\n");
        return;
    }
    char err[256] = {0};
    uint8_t *sig = NULL;
    size_t sig_len = 0;

    pthread_mutex_lock(&g_nac_mu);
    if (!g_nac_signer) {
        g_nac_signer = nac_engine_init(g_asset_dir, err, sizeof(err));
    }
    int rc = g_nac_signer
                 ? nac_engine_sign(g_nac_signer, req->body, req->body_len, &sig, &sig_len, err, sizeof(err))
                 : -1;
    pthread_mutex_unlock(&g_nac_mu);

    if (rc != 0 || !sig || sig_len == 0) {
        free(sig);
        log_msg("absinthe-sign failed: %s", err[0] ? err : "unknown error");
        respond_err(req->fd, 500, err[0] ? err : "NAC sign failed");
        return;
    }
    log_msg("absinthe-sign: in=%zu -> sig=%zu B", req->body_len, sig_len);
    sapd_http_respond(req->fd, 200, "application/octet-stream", NULL, sig, sig_len);
    free(sig);
}

static void handle_absinthe_health(const sapd_http_req_t *req)
{
    int ready = 0;
    uint64_t hs = 0, sc = 0;
    char serial[32] = {0};
    bool eng = false;

    pthread_mutex_lock(&g_nac_mu);
    if (g_nac_signer) {
        eng = true;
        nac_engine_stats(g_nac_signer, &ready, &hs, &sc, serial, sizeof(serial));
    }
    pthread_mutex_unlock(&g_nac_mu);

    char body[256];
    int n = snprintf(body, sizeof(body),
                     "{\"ok\":true,\"engine_ready\":%s,\"session_ready\":%s,"
                     "\"serial_number\":\"%s\",\"handshakes\":%llu,\"signed_count\":%llu}",
                     eng ? "true" : "false",
                     ready ? "true" : "false",
                     serial,
                     (unsigned long long)hs,
                     (unsigned long long)sc);
    if (n > 0 && (size_t)n < sizeof(body)) {
        sapd_http_respond(req->fd, 200, "application/json", NULL, body, (size_t)n);
    } else {
        respond_err(req->fd, 500, "format error");
    }
}

static void route_request(const sapd_http_req_t *req, void *ctx)
{
    (void)ctx;
    if (strcmp(req->path, "/sign") == 0) {
        handle_sign(req);
    } else if (strcmp(req->path, "/amd") == 0) {
        handle_amd(req);
    } else if (strcmp(req->path, "/amd-provision") == 0) {
        handle_amd_provision(req);
    } else if (strcmp(req->path, "/amd-erase") == 0) {
        handle_amd_erase(req);
    } else if (strcmp(req->path, "/guid") == 0) {
        handle_guid(req);
    } else if (strcmp(req->path, "/kbsync") == 0) {
        handle_kbsync(req);
    } else if (strcmp(req->path, "/anisette") == 0) {
        handle_anisette(req);
    } else if (strcmp(req->path, "/auth-cache-put") == 0) {
        handle_auth_cache_put(req);
    } else if (strcmp(req->path, "/auth-cache") == 0) {
        handle_auth_cache_get(req);
    } else if (strcmp(req->path, "/absinthe-sign") == 0 || strcmp(req->path, "/absinthe") == 0) {
        handle_absinthe_sign(req);
    } else if (strcmp(req->path, "/absinthe-healthz") == 0 || strcmp(req->path, "/health") == 0) {
        handle_absinthe_health(req);
    } else {
        respond_err(req->fd, 404, "404 page not found\n");
    }
}

/* --------------------------------------------------------------------------
 * Background idle-teardown reaper thread
 * -------------------------------------------------------------------------- */
static void *idle_reaper_thread(void *arg)
{
    (void)arg;
    for (;;) {
        sleep(15);
        if (g_idle_teardown_sec <= 0.0) {
            continue;
        }
        double now = mono_sec();
        pthread_mutex_lock(&g_adi_mu);
        if (g_adi_warm && g_adi_last_used > 0.0 &&
            (now - g_adi_last_used) >= g_idle_teardown_sec) {
            log_msg("sapd: idle teardown closing warm ADI (%s)", g_adi_warm_key);
            adi_close_warm_locked();
        }
        pthread_mutex_unlock(&g_adi_mu);
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * Entrypoint
 * -------------------------------------------------------------------------- */
int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);

    uint16_t port = SAPD_DEFAULT_PORT;
    const char *cli_assets = NULL;
    bool test_nac = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = (uint16_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--assets") == 0 && i + 1 < argc) {
            cli_assets = argv[++i];
        } else if (strcmp(argv[i], "--idle-teardown") == 0 && i + 1 < argc) {
            g_idle_teardown_sec = strtod(argv[++i], NULL);
        } else if (strcmp(argv[i], "--test-nac") == 0) {
            test_nac = true;
        }
    }

    if (test_nac) {
        const char *dir = cli_assets ? cli_assets : g_asset_dir;
        if (!cli_assets && !resolve_asset_dir(NULL, g_asset_dir, sizeof(g_asset_dir))) {
            log_msg("sapd: --test-nac: pass --assets DIR");
            return 1;
        }
        char err[256] = {0};
        nac_engine_t *nac = nac_engine_init(dir, err, sizeof(err));
        if (!nac) {
            log_msg("sapd: --test-nac init failed: %s", err);
            return 1;
        }
        const char *sample = "hakios-nac-selftest";
        uint8_t *sig = NULL;
        size_t sig_len = 0;
        int rc = nac_engine_sign(nac, (const uint8_t *)sample, strlen(sample),
                                 &sig, &sig_len, err, sizeof(err));
        if (rc != 0 || !sig || sig_len == 0) {
            log_msg("sapd: --test-nac sign failed: %s", err);
            free(sig);
            nac_engine_close(nac);
            return 1;
        }
        log_msg("sapd: --test-nac OK: in=%zu -> sig=%zu bytes", strlen(sample), sig_len);
        free(sig);
        nac_engine_close(nac);
        return 0;
    }

    if (!resolve_asset_dir(cli_assets, g_asset_dir, sizeof(g_asset_dir))) {
        log_msg("sapd: fatal: could not locate %s (CoreFP missing)", SAPD_ASSET_SUBPATH);
        return 1;
    }

    pthread_t reaper;
    if (pthread_create(&reaper, NULL, idle_reaper_thread, NULL) == 0) {
        pthread_detach(reaper);
    }

    log_msg("sapd: native arm64 daemon ready (assets=%s, idle_teardown=%.0fs)",
            g_asset_dir, g_idle_teardown_sec);
    log_msg("sapd: listening on %s:%u", SAPD_DEFAULT_HOST, (unsigned)port);

    if (sapd_http_serve(SAPD_DEFAULT_HOST, port, route_request, NULL) != 0) {
        log_msg("sapd: fatal: sapd_http_serve failed: %s", strerror(errno));
        return 1;
    }
    return 0;
}
