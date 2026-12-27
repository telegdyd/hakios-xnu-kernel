/*
 * sapd_engines.h — High-level SAP, KBSync, ModernADI & StoreAMD APIs (Wave 2)
 *
 * All returned buffers and strings are malloc()-allocated and must be freed by
 * the caller. Functions returning int return 0 on success or non-zero on error,
 * writing a NUL-terminated description into err when err != NULL && err_len > 0.
 */
#ifndef SAPD_ENGINES_H
#define SAPD_ENGINES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAPD_MACHINE_DSID     (~(uint64_t)1) /* ^uint64(1) */
#define SAPD_STORE_ADI_DSID   (~(uint64_t)0) /* ^uint64(0) */
#define SAPD_STORE_KBSYNC_DSID (~(uint64_t)1)

/* --------------------------------------------------------------------------
 * SAP Signer Engine (T2.1, sap_engine.c) — CoreFP + AppleMediaServices
 * -------------------------------------------------------------------------- */
typedef struct sap_engine sap_engine_t;

typedef struct sap_config {
    const char    *asset_dir;       /* Directory holding prepped assets + .reloc */
    const char    *setup_url;       /* Defaults to SAPD_URL_SAP_SETUP */
    const char    *cert_url;        /* Defaults to SAPD_URL_SAP_CERT */
    uint32_t       version;         /* SAP version (200) */
    const uint8_t *hardware_id;     /* 1..20 byte hardware ID */
    size_t         hardware_id_len;
} sap_config_t;

sap_engine_t *sap_engine_init(const sap_config_t *cfg, char *err, size_t err_len);

int sap_engine_sign(sap_engine_t *e,
                    const uint8_t *input,
                    size_t input_len,
                    uint8_t **out_sig,
                    size_t *out_len,
                    char *err,
                    size_t err_len);

void sap_engine_close(sap_engine_t *e);

/* --------------------------------------------------------------------------
 * KBSync Engine (T2.1, kbsync_engine.c) — CoreFP + commerce
 * -------------------------------------------------------------------------- */
int kbsync_engine_generate(const char *asset_dir,
                           const uint8_t *hardware_id,
                           size_t hardware_id_len,
                           uint64_t dsid,
                           uint8_t **out_buf,
                           size_t *out_len,
                           char *err,
                           size_t err_len);

/* --------------------------------------------------------------------------
 * ModernADI 4-Component Engine (T2.2, adi_engine.c)
 * commerce <-> adid <-> fairplayd <-> FairPlayIOKit
 * -------------------------------------------------------------------------- */
typedef struct adi_engine adi_engine_t;

adi_engine_t *adi_engine_open(const char *asset_dir,
                              const uint8_t identifier[16],
                              const uint8_t *state,
                              size_t state_len,
                              char *err,
                              size_t err_len);

int adi_engine_start_provisioning(adi_engine_t *e,
                                  uint64_t dsid,
                                  const uint8_t *spim,
                                  size_t spim_len,
                                  uint8_t **out_cpim,
                                  size_t *out_cpim_len,
                                  uint32_t *out_session,
                                  char *err,
                                  size_t err_len);

int adi_engine_end_provisioning(adi_engine_t *e,
                                uint32_t session,
                                const uint8_t *setting_info,
                                size_t setting_len,
                                const uint8_t *transport_key,
                                size_t transport_len,
                                char *err,
                                size_t err_len);

int adi_engine_request_otp(adi_engine_t *e,
                           uint64_t dsid,
                           uint8_t **out_mid,
                           size_t *out_mid_len,
                           uint8_t **out_otp,
                           size_t *out_otp_len,
                           char *err,
                           size_t err_len);

int adi_engine_import_keybag(adi_engine_t *e,
                             const uint8_t *hardware_id,
                             size_t hardware_id_len,
                             const uint8_t *keybag,
                             size_t keybag_len,
                             char *err,
                             size_t err_len);

int adi_engine_exchange_xpc(adi_engine_t *e,
                            const uint8_t *req,
                            size_t req_len,
                            uint8_t **out_reply,
                            size_t *out_reply_len,
                            char *err,
                            size_t err_len);

int adi_engine_get_state(const adi_engine_t *e,
                         uint8_t **out_state,
                         size_t *out_len,
                         char *err,
                         size_t err_len);

void adi_engine_close(adi_engine_t *e);

/* --------------------------------------------------------------------------
 * StoreAMD Headers Helper (T2.2, adi_engine.c)
 * Produces base64 X-Apple-AMD and X-Apple-AMD-M values for /amd.
 * -------------------------------------------------------------------------- */
int store_amd_headers(adi_engine_t *e,
                      const char *url,
                      char **out_amd,
                      char **out_amd_m,
                      char *err,
                      size_t err_len);

/* --------------------------------------------------------------------------
 * iCloud Absinthe/NAC Engine (nac_engine.c) — macOS 27 AppleAccount
 * Produces X-MMe-Nas-Qualify signatures for setup.icloud.com.
 * -------------------------------------------------------------------------- */
typedef struct nac_engine nac_engine_t;

nac_engine_t *nac_engine_init(const char *asset_dir, char *err, size_t err_len);

int nac_engine_sign(nac_engine_t *e,
                    const uint8_t *data,
                    size_t data_len,
                    uint8_t **out_sig,
                    size_t *out_len,
                    char *err,
                    size_t err_len);

void nac_engine_stats(const nac_engine_t *e,
                      int *session_ready,
                      uint64_t *handshakes,
                      uint64_t *signed_count,
                      char *serial_out,
                      size_t serial_cap);

void nac_engine_close(nac_engine_t *e);

#ifdef __cplusplus
}
#endif

#endif /* SAPD_ENGINES_H */
