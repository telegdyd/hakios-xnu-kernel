/*
 * sapd_store.h — Persistent state store API (T1.4, implemented in state_store.c)
 *
 * Atomically persists sapd state blobs under /private/var/local/sapd/state/
 * (gsa-anisette-v1, anisette-v4, kbsync-v1) and resolves the hardware ID from
 * store_session.json -> kbsync-v1 -> default 02484B494F53.
 */
#ifndef SAPD_STORE_H
#define SAPD_STORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAPD_STATE_DIR          "/private/var/local/sapd/state"
#define SAPD_STORE_SESSION_PATH "/private/var/local/sapd/store_session.json"

#define SAPD_STATE_GSA_ANISETTE "gsa-anisette-v1"
#define SAPD_STATE_ANISETTE_V4  "anisette-v4"
#define SAPD_STATE_KBSYNC_V1    "kbsync-v1"

#define SAPD_DEFAULT_HWID_HEX   "02484B494F53"
#define SAPD_DEFAULT_HWID_LEN   6u

/* Persisted ADI state (matches JSON schema of Go sapd's anisetteState). */
typedef struct sapd_anisette_state {
    uint8_t  identifier[16];
    uint8_t *provisioning;
    size_t   provisioning_len;
    uint64_t routing_info;
} sapd_anisette_state_t;

/* Raw atomic key/value blob operations under SAPD_STATE_DIR. */
int sapd_store_read(const char *key, uint8_t **out_data, size_t *out_len);
int sapd_store_write(const char *key, const uint8_t *data, size_t len);
int sapd_store_remove(const char *key);

/* Structured load/save helpers for anisetteState JSON blobs. */
int  sapd_store_load_anisette(const char *key, sapd_anisette_state_t *out);
int  sapd_store_save_anisette(const char *key, const sapd_anisette_state_t *state);
void sapd_anisette_state_free(sapd_anisette_state_t *state);

/*
 * Resolve hardware ID bytes: store_session.json ("guid") -> kbsync-v1 ("guid")
 * -> default {0x02, 'H', 'K', 'I', 'O', 'S'}.
 * Writes up to out_cap bytes into out_buf and returns the byte count written.
 */
size_t sapd_resolve_hardware_id(uint8_t *out_buf, size_t out_cap);

/* Read kbsync-v1's "data" field as a malloc()-allocated C string, or error. */
int sapd_store_read_kbsync_b64(char **out_b64);

#ifdef __cplusplus
}
#endif

#endif /* SAPD_STORE_H */
