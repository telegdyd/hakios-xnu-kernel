/*
 * state_store.c — Persistent state store (T1.4, implements sapd_store.h)
 *
 * Atomically persists sapd state blobs under /private/var/local/sapd/state/
 * using write-to-.tmp.<pid> + rename(), with minimal self-contained Base64
 * and JSON helpers matching Go sapd's anisetteState / kbsyncEntry schema.
 */
#include "sapd_store.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int mkdir_p(const char *path, mode_t mode)
{
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) {
        return -1;
    }
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int build_key_path(const char *key, char *out, size_t out_cap)
{
    if (!key || key[0] == '\0' || strchr(key, '/') != NULL || strstr(key, "..") != NULL) {
        return -1;
    }
    int n = snprintf(out, out_cap, "%s/%s", SAPD_STATE_DIR, key);
    return (n > 0 && (size_t)n < out_cap) ? 0 : -1;
}

static int read_file_bytes(const char *path, uint8_t **out_data, size_t *out_len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0 || st.st_size > (16 * 1024 * 1024)) {
        close(fd);
        return -1;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz + 1);
    if (!buf) {
        close(fd);
        return -1;
    }
    size_t total = 0;
    while (total < sz) {
        ssize_t r = read(fd, buf + total, sz - total);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return -1;
        }
        if (r == 0) {
            break;
        }
        total += (size_t)r;
    }
    close(fd);
    buf[total] = '\0';
    *out_data = buf;
    *out_len = total;
    return 0;
}

int sapd_store_read(const char *key, uint8_t **out_data, size_t *out_len)
{
    if (!out_data || !out_len) {
        return -1;
    }
    *out_data = NULL;
    *out_len = 0;
    char path[512];
    if (build_key_path(key, path, sizeof(path)) != 0) {
        return -1;
    }
    return read_file_bytes(path, out_data, out_len);
}

int sapd_store_write(const char *key, const uint8_t *data, size_t len)
{
    if (!data && len > 0) {
        return -1;
    }
    if (mkdir_p(SAPD_STATE_DIR, 0700) != 0) {
        return -1;
    }
    char path[512];
    if (build_key_path(key, path, sizeof(path)) != 0) {
        return -1;
    }
    char tmp_path[560];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", path, (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        return -1;
    }
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        return -1;
    }
    size_t written = 0;
    while (written < len) {
        ssize_t w = write(fd, data + written, len - written);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            unlink(tmp_path);
            return -1;
        }
        written += (size_t)w;
    }
    if (close(fd) != 0) {
        unlink(tmp_path);
        return -1;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

int sapd_store_remove(const char *key)
{
    char path[512];
    if (build_key_path(key, path, sizeof(path)) != 0) {
        return -1;
    }
    if (unlink(path) != 0 && errno != ENOENT) {
        return -1;
    }
    return 0;
}

/* --- Minimal Base64 encoder / decoder --- */

static const char b64_enc_tbl[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static char *b64_encode(const uint8_t *in, size_t len)
{
    size_t out_len = 4 * ((len + 2) / 3);
    char *out = (char *)malloc(out_len + 1);
    if (!out) {
        return NULL;
    }
    size_t i = 0, j = 0;
    while (i < len) {
        uint32_t a = i < len ? in[i++] : 0;
        uint32_t b = i < len ? in[i++] : 0;
        uint32_t c = i < len ? in[i++] : 0;
        uint32_t t = (a << 16) | (b << 8) | c;
        out[j++] = b64_enc_tbl[(t >> 18) & 0x3F];
        out[j++] = b64_enc_tbl[(t >> 12) & 0x3F];
        out[j++] = b64_enc_tbl[(t >> 6) & 0x3F];
        out[j++] = b64_enc_tbl[t & 0x3F];
    }
    size_t mod = len % 3;
    if (mod == 1) {
        out[out_len - 1] = '=';
        out[out_len - 2] = '=';
    } else if (mod == 2) {
        out[out_len - 1] = '=';
    }
    out[out_len] = '\0';
    return out;
}

static int b64_val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static uint8_t *b64_decode(const char *in, size_t *out_len)
{
    size_t slen = strlen(in);
    uint8_t *out = (uint8_t *)malloc((slen / 4 + 1) * 3);
    if (!out) {
        return NULL;
    }
    size_t o = 0;
    int vals[4];
    int n = 0;
    for (size_t i = 0; i < slen; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isspace(c)) {
            continue;
        }
        if (c == '=') {
            vals[n++] = -2;
        } else {
            int v = b64_val(c);
            if (v < 0) {
                free(out);
                return NULL;
            }
            vals[n++] = v;
        }
        if (n == 4) {
            if (vals[0] < 0 || vals[1] < 0) {
                free(out);
                return NULL;
            }
            out[o++] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
            if (vals[2] >= 0) {
                out[o++] = (uint8_t)(((vals[1] & 0x0F) << 4) | (vals[2] >> 2));
                if (vals[3] >= 0) {
                    out[o++] = (uint8_t)(((vals[2] & 0x03) << 6) | vals[3]);
                }
            }
            n = 0;
        }
    }
    *out_len = o;
    return out;
}

/* --- Minimal JSON field extractors --- */

static const char *find_json_key_value(const char *json, const char *key)
{
    char pat[128];
    int n = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (n <= 0 || (size_t)n >= sizeof(pat)) {
        return NULL;
    }
    const char *p = strstr(json, pat);
    if (!p) {
        return NULL;
    }
    p += (size_t)n;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (*p != ':') {
        return NULL;
    }
    p++;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

static char *json_get_string(const char *json, const char *key)
{
    const char *p = find_json_key_value(json, key);
    if (!p || *p != '"') {
        return NULL;
    }
    p++;
    const char *end = strchr(p, '"');
    if (!end) {
        return NULL;
    }
    size_t len = (size_t)(end - p);
    char *s = (char *)malloc(len + 1);
    if (!s) {
        return NULL;
    }
    memcpy(s, p, len);
    s[len] = '\0';
    return s;
}

static int json_get_u64(const char *json, const char *key, uint64_t *out)
{
    const char *p = find_json_key_value(json, key);
    if (!p || !isdigit((unsigned char)*p)) {
        return -1;
    }
    char *end = NULL;
    uint64_t v = strtoull(p, &end, 10);
    if (end == p) {
        return -1;
    }
    *out = v;
    return 0;
}

/* --- Structured anisetteState helpers --- */

int sapd_store_load_anisette(const char *key, sapd_anisette_state_t *out)
{
    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    if (sapd_store_read(key, &raw, &raw_len) != 0) {
        return -1;
    }
    char *id_b64 = json_get_string((const char *)raw, "Identifier");
    char *prov_b64 = json_get_string((const char *)raw, "Provisioning");
    uint64_t rinfo = 0;
    (void)json_get_u64((const char *)raw, "RoutingInfo", &rinfo);
    free(raw);

    if (!id_b64 || !prov_b64) {
        free(id_b64);
        free(prov_b64);
        return -1;
    }

    size_t id_len = 0;
    uint8_t *id_bytes = b64_decode(id_b64, &id_len);
    free(id_b64);
    if (!id_bytes || id_len != 16) {
        free(id_bytes);
        free(prov_b64);
        return -1;
    }
    memcpy(out->identifier, id_bytes, 16);
    free(id_bytes);

    size_t prov_len = 0;
    uint8_t *prov_bytes = b64_decode(prov_b64, &prov_len);
    free(prov_b64);
    if (!prov_bytes || prov_len == 0) {
        free(prov_bytes);
        return -1;
    }
    out->provisioning = prov_bytes;
    out->provisioning_len = prov_len;
    out->routing_info = rinfo;
    return 0;
}

int sapd_store_save_anisette(const char *key, const sapd_anisette_state_t *state)
{
    if (!state || (!state->provisioning && state->provisioning_len > 0)) {
        return -1;
    }
    char *id_b64 = b64_encode(state->identifier, 16);
    char *prov_b64 = b64_encode(state->provisioning ? state->provisioning : (const uint8_t *)"",
                                state->provisioning_len);
    if (!id_b64 || !prov_b64) {
        free(id_b64);
        free(prov_b64);
        return -1;
    }
    size_t cap = strlen(id_b64) + strlen(prov_b64) + 128;
    char *json = (char *)malloc(cap);
    if (!json) {
        free(id_b64);
        free(prov_b64);
        return -1;
    }
    int n = snprintf(json, cap,
                     "{\"Identifier\":\"%s\",\"Provisioning\":\"%s\",\"RoutingInfo\":%" PRIu64 "}",
                     id_b64, prov_b64, state->routing_info);
    free(id_b64);
    free(prov_b64);
    if (n <= 0 || (size_t)n >= cap) {
        free(json);
        return -1;
    }
    int rc = sapd_store_write(key, (const uint8_t *)json, (size_t)n);
    free(json);
    return rc;
}

void sapd_anisette_state_free(sapd_anisette_state_t *state)
{
    if (!state) {
        return;
    }
    free(state->provisioning);
    memset(state, 0, sizeof(*state));
}

/* --- Hardware ID & kbsync helpers --- */

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t decode_hex(const char *hex, uint8_t *out, size_t out_cap)
{
    size_t len = strlen(hex);
    if (len == 0 || (len % 2) != 0) {
        return 0;
    }
    size_t nbytes = len / 2;
    if (nbytes > out_cap) {
        return 0;
    }
    for (size_t i = 0; i < nbytes; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return 0;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return nbytes;
}

size_t sapd_resolve_hardware_id(uint8_t *out_buf, size_t out_cap)
{
    if (!out_buf || out_cap == 0) {
        return 0;
    }

    uint8_t *raw = NULL;
    size_t raw_len = 0;
    if (read_file_bytes(SAPD_STORE_SESSION_PATH, &raw, &raw_len) == 0) {
        char *guid = json_get_string((const char *)raw, "guid");
        free(raw);
        if (guid) {
            size_t n = decode_hex(guid, out_buf, out_cap);
            free(guid);
            if (n > 0) {
                return n;
            }
        }
    }

    raw = NULL;
    raw_len = 0;
    if (sapd_store_read(SAPD_STATE_KBSYNC_V1, &raw, &raw_len) == 0) {
        char *guid = json_get_string((const char *)raw, "guid");
        free(raw);
        if (guid) {
            size_t n = decode_hex(guid, out_buf, out_cap);
            free(guid);
            if (n > 0) {
                return n;
            }
        }
    }

    return decode_hex(SAPD_DEFAULT_HWID_HEX, out_buf, out_cap);
}

int sapd_store_read_kbsync_b64(char **out_b64)
{
    if (!out_b64) {
        return -1;
    }
    *out_b64 = NULL;
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    if (sapd_store_read(SAPD_STATE_KBSYNC_V1, &raw, &raw_len) != 0) {
        return -1;
    }
    char *data = json_get_string((const char *)raw, "data");
    free(raw);
    if (!data || data[0] == '\0') {
        free(data);
        return -1;
    }
    *out_b64 = data;
    return 0;
}
