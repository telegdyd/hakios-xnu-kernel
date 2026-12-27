/*
 * sapd_net.h — Apple HTTPS / plist client API (T1.4, implemented in apple_net.m)
 *
 * Uses NSURLSession and NSPropertyListSerialization. All returned buffers are
 * malloc()-allocated and must be freed by the caller. Every function returns 0
 * on success or non-zero on error, writing a NUL-terminated message into err
 * if err != NULL && err_len > 0.
 */
#ifndef SAPD_NET_H
#define SAPD_NET_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAPD_URL_SAP_CERT         "https://s.mzstatic.com/sap/setupCert.plist"
#define SAPD_URL_SAP_SETUP        "https://fpinit.itunes.apple.com/v1/signSapSetup/legacy"
#define SAPD_URL_GSA_START        "https://gsa.apple.com/grandslam/MidService/startMachineProvisioning"
#define SAPD_URL_GSA_FINISH       "https://gsa.apple.com/grandslam/MidService/finishMachineProvisioning"
#define SAPD_URL_STORE_PROVISION  "https://auth.itunes.apple.com/auth/v1/otp/1.5/finish"
#define SAPD_URL_NAC_CERT         "https://setup.icloud.com/setup/qualify/cert?ver=P3.13.0"
#define SAPD_URL_NAC_SESSION      "https://setup.icloud.com/setup/qualify/session"

/* Fetch sign-sap-setup-cert bytes from Apple's setupCert.plist. */
int sap_net_fetch_cert(const char *url,
                       uint8_t **out_cert,
                       size_t *out_len,
                       char *err,
                       size_t err_len);

/* Exchange sign-sap-setup-buffer plist with Apple's signSapSetup endpoint. */
int sap_net_exchange(const char *url,
                     const uint8_t *in_buf,
                     size_t in_len,
                     uint8_t **out_buf,
                     size_t *out_len,
                     char *err,
                     size_t err_len);

/* GSA startMachineProvisioning: returns decoded spim bytes. */
int gsa_net_start_provisioning(const char *url,
                               const uint8_t identifier[16],
                               uint8_t **out_spim,
                               size_t *out_spim_len,
                               char *err,
                               size_t err_len);

/* GSA finishMachineProvisioning: sends cpim, returns ptm, tk, and routing info. */
int gsa_net_finish_provisioning(const char *url,
                                const uint8_t identifier[16],
                                const uint8_t *cpim,
                                size_t cpim_len,
                                uint8_t **out_ptm,
                                size_t *out_ptm_len,
                                uint8_t **out_tk,
                                size_t *out_tk_len,
                                uint64_t *out_routing_info,
                                char *err,
                                size_t err_len);

/*
 * Store auth/v1/otp/1.5/finish provisioning.
 * Sends clientData (base64 cpim) and optional kbsync string; returns decoded
 * settingInfo, transportKey, and optional keybag bytes (*out_keybag may be
 * NULL with *out_keybag_len == 0 when omitted by Apple).
 */
int store_net_finish_provisioning(const char *url,
                                  const char *user_agent,
                                  const uint8_t identifier[16],
                                  const uint8_t *cpim,
                                  size_t cpim_len,
                                  const char *kbsync_b64,
                                  uint8_t **out_setting_info,
                                  size_t *out_setting_len,
                                  uint8_t **out_transport_key,
                                  size_t *out_transport_len,
                                  uint8_t **out_keybag,
                                  size_t *out_keybag_len,
                                  char *err,
                                  size_t err_len);

/* iCloud Absinthe/NAC certificate fetch (GET setup.icloud.com/setup/qualify/cert). */
int nac_net_fetch_cert(const char *url,
                       uint8_t **out_cert,
                       size_t *out_len,
                       char *err,
                       size_t err_len);

/* iCloud Absinthe/NAC session exchange (GET setup.icloud.com/setup/qualify/session). */
int nac_net_exchange_session(const char *url,
                             const uint8_t *req_bytes,
                             size_t req_len,
                             uint8_t **out_session_info,
                             size_t *out_session_len,
                             char *err,
                             size_t err_len);

#ifdef __cplusplus
}
#endif

#endif /* SAPD_NET_H */
