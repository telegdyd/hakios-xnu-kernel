/*
 * apple_net.m — Apple HTTPS / plist client (T1.4, implements sapd_net.h)
 *
 * Uses NSURLSession (synchronous via dispatch_semaphore_t, 30s timeout) and
 * NSPropertyListSerialization (NSPropertyListXMLFormat_v1_0).
 */
#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>

#include "sapd_net.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAPD_NET_TIMEOUT_SEC   30.0
#define SAPD_NET_MAX_BODY      (1u << 20) /* 1 MiB */
#define SAPD_GSA_USER_AGENT    @"akd/1.0 CFNetwork/811.5.4 Darwin/16.7.0"
#define SAPD_SAP_USER_AGENT    @"Configurator/2.21 (Macintosh; OS X 27.0.1; 26A434) AppleWebKit/0625.2.5.11.6"
#define SAPD_CLIENT_INFO       @"<MacBookPro13,3> <Mac OS X;10.12.6;16G29> <com.apple.AuthKit/1 (com.apple.akd/1.0)>"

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

static int copy_data_out(NSData *data, uint8_t **out_buf, size_t *out_len,
                         char *err, size_t err_len, const char *what)
{
    if (!data || data.length == 0) {
        set_err(err, err_len, "missing %s", what);
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc(data.length);
    if (!buf) {
        set_err(err, err_len, "out of memory copying %s", what);
        return -1;
    }
    memcpy(buf, data.bytes, data.length);
    *out_buf = buf;
    *out_len = (size_t)data.length;
    return 0;
}

static NSString *hex_sha256(const uint8_t *bytes, size_t len)
{
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes, (CC_LONG)len, digest);
    NSMutableString *s = [NSMutableString stringWithCapacity:CC_SHA256_DIGEST_LENGTH * 2];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        [s appendFormat:@"%02x", digest[i]];
    }
    return s;
}

static NSString *uuid_from_id(const uint8_t identifier[16])
{
    return [NSString stringWithFormat:
            @"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            identifier[0], identifier[1], identifier[2], identifier[3],
            identifier[4], identifier[5],
            identifier[6], identifier[7],
            identifier[8], identifier[9],
            identifier[10], identifier[11], identifier[12], identifier[13],
            identifier[14], identifier[15]];
}

static void apply_identity_headers(NSMutableURLRequest *req, const uint8_t identifier[16],
                                   BOOL include_store_extras)
{
    NSString *lu = hex_sha256(identifier, 16);
    NSString *dev = uuid_from_id(identifier);

    [req setValue:lu forHTTPHeaderField:@"X-Apple-I-MD-LU"];
    [req setValue:dev forHTTPHeaderField:@"X-Mme-Device-Id"];
    [req setValue:SAPD_CLIENT_INFO forHTTPHeaderField:@"X-MMe-Client-Info"];

    if (include_store_extras) {
        NSDateFormatter *df = [[NSDateFormatter alloc] init];
        df.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
        df.timeZone = [NSTimeZone timeZoneWithAbbreviation:@"UTC"];
        df.dateFormat = @"yyyy-MM-dd'T'HH:mm:ss'Z'";
        NSString *now = [df stringFromDate:[NSDate date]];

        [req setValue:now forHTTPHeaderField:@"X-Apple-I-Client-Time"];
        [req setValue:@"0" forHTTPHeaderField:@"X-Apple-I-SRL-NO"];
        [req setValue:@"UTC" forHTTPHeaderField:@"X-Apple-I-TimeZone"];
        [req setValue:@"en_US" forHTTPHeaderField:@"X-Apple-Locale"];
    }
}

static NSData *perform_request(NSURLRequest *req, char *err, size_t err_len, const char *label)
{
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = SAPD_NET_TIMEOUT_SEC;
    cfg.timeoutIntervalForResource = SAPD_NET_TIMEOUT_SEC;
    NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg];

    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block NSData *resp_data = nil;
    __block NSURLResponse *resp_obj = nil;
    __block NSError *resp_err = nil;

    NSURLSessionDataTask *task =
        [session dataTaskWithRequest:req
                   completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
                       resp_data = data;
                       resp_obj = response;
                       resp_err = error;
                       dispatch_semaphore_signal(sem);
                   }];
    [task resume];

    dispatch_time_t deadline =
        dispatch_time(DISPATCH_TIME_NOW, (int64_t)(SAPD_NET_TIMEOUT_SEC * NSEC_PER_SEC) + (2 * NSEC_PER_SEC));
    if (dispatch_semaphore_wait(sem, deadline) != 0) {
        [task cancel];
        [session invalidateAndCancel];
        set_err(err, err_len, "%s: request timed out", label);
        return nil;
    }
    [session finishTasksAndInvalidate];

    if (resp_err) {
        set_err(err, err_len, "%s: %s", label,
                resp_err.localizedDescription.UTF8String ?: "network error");
        return nil;
    }
    if ([resp_obj isKindOfClass:[NSHTTPURLResponse class]]) {
        NSInteger code = ((NSHTTPURLResponse *)resp_obj).statusCode;
        if (code != 200) {
            set_err(err, err_len, "%s: HTTP %ld", label, (long)code);
            return nil;
        }
    }
    if (!resp_data || resp_data.length == 0) {
        set_err(err, err_len, "%s: empty response", label);
        return nil;
    }
    if (resp_data.length > SAPD_NET_MAX_BODY) {
        set_err(err, err_len, "%s: response exceeds %u bytes", label, SAPD_NET_MAX_BODY);
        return nil;
    }
    return resp_data;
}

static NSDictionary *parse_plist_dict(NSData *data, char *err, size_t err_len, const char *label)
{
    NSError *perr = nil;
    id obj = [NSPropertyListSerialization propertyListWithData:data
                                                       options:NSPropertyListImmutable
                                                        format:NULL
                                                         error:&perr];
    if (!obj || ![obj isKindOfClass:[NSDictionary class]]) {
        set_err(err, err_len, "%s: invalid plist (%s)", label,
                perr ? (perr.localizedDescription.UTF8String ?: "decode error") : "not a dict");
        return nil;
    }
    return (NSDictionary *)obj;
}

static NSData *encode_plist_dict(NSDictionary *dict, char *err, size_t err_len, const char *label)
{
    NSError *perr = nil;
    NSData *body = [NSPropertyListSerialization dataWithPropertyList:dict
                                                              format:NSPropertyListXMLFormat_v1_0
                                                             options:0
                                                               error:&perr];
    if (!body) {
        set_err(err, err_len, "%s: plist encode failed (%s)", label,
                perr ? (perr.localizedDescription.UTF8String ?: "encode error") : "nil");
        return nil;
    }
    return body;
}

static NSData *decode_base64_value(id val, const char *key, char *err, size_t err_len)
{
    if (![val isKindOfClass:[NSString class]] || [(NSString *)val length] == 0) {
        set_err(err, err_len, "missing %s", key);
        return nil;
    }
    NSData *decoded = [[NSData alloc] initWithBase64EncodedString:(NSString *)val
                                                          options:NSDataBase64DecodingIgnoreUnknownCharacters];
    if (!decoded || decoded.length == 0) {
        set_err(err, err_len, "invalid base64 in %s", key);
        return nil;
    }
    return decoded;
}

int sap_net_fetch_cert(const char *url,
                       uint8_t **out_cert,
                       size_t *out_len,
                       char *err,
                       size_t err_len)
{
    @autoreleasepool {
        if (!url || !out_cert || !out_len) {
            set_err(err, err_len, "invalid arguments");
            return -1;
        }
        *out_cert = NULL;
        *out_len = 0;

        NSURL *nsurl = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
        if (!nsurl) {
            set_err(err, err_len, "invalid SAP cert URL");
            return -1;
        }
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsurl];
        req.HTTPMethod = @"GET";
        req.timeoutInterval = SAPD_NET_TIMEOUT_SEC;
        [req setValue:SAPD_SAP_USER_AGENT forHTTPHeaderField:@"User-Agent"];

        NSData *body = perform_request(req, err, err_len, "sap_net_fetch_cert");
        if (!body) {
            return -1;
        }
        NSDictionary *dict = parse_plist_dict(body, err, err_len, "sap_net_fetch_cert");
        if (!dict) {
            return -1;
        }
        id cert = dict[@"sign-sap-setup-cert"];
        if (![cert isKindOfClass:[NSData class]]) {
            set_err(err, err_len, "plist missing sign-sap-setup-cert");
            return -1;
        }
        return copy_data_out((NSData *)cert, out_cert, out_len, err, err_len, "sign-sap-setup-cert");
    }
}

int sap_net_exchange(const char *url,
                     const uint8_t *in_buf,
                     size_t in_len,
                     uint8_t **out_buf,
                     size_t *out_len,
                     char *err,
                     size_t err_len)
{
    @autoreleasepool {
        if (!url || !in_buf || in_len == 0 || !out_buf || !out_len) {
            set_err(err, err_len, "invalid arguments");
            return -1;
        }
        *out_buf = NULL;
        *out_len = 0;

        NSURL *nsurl = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
        if (!nsurl) {
            set_err(err, err_len, "invalid SAP exchange URL");
            return -1;
        }
        NSData *inData = [NSData dataWithBytes:in_buf length:in_len];
        NSData *reqBody = encode_plist_dict(@{@"sign-sap-setup-buffer": inData},
                                            err, err_len, "sap_net_exchange");
        if (!reqBody) {
            return -1;
        }

        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsurl];
        req.HTTPMethod = @"POST";
        req.timeoutInterval = SAPD_NET_TIMEOUT_SEC;
        req.HTTPBody = reqBody;
        [req setValue:@"application/x-plist" forHTTPHeaderField:@"Content-Type"];
        [req setValue:SAPD_SAP_USER_AGENT forHTTPHeaderField:@"User-Agent"];

        NSData *body = perform_request(req, err, err_len, "sap_net_exchange");
        if (!body) {
            return -1;
        }
        NSDictionary *dict = parse_plist_dict(body, err, err_len, "sap_net_exchange");
        if (!dict) {
            return -1;
        }
        id outVal = dict[@"sign-sap-setup-buffer"];
        if (![outVal isKindOfClass:[NSData class]]) {
            set_err(err, err_len, "plist missing sign-sap-setup-buffer");
            return -1;
        }
        return copy_data_out((NSData *)outVal, out_buf, out_len, err, err_len, "sign-sap-setup-buffer");
    }
}

int gsa_net_start_provisioning(const char *url,
                               const uint8_t identifier[16],
                               uint8_t **out_spim,
                               size_t *out_spim_len,
                               char *err,
                               size_t err_len)
{
    @autoreleasepool {
        if (!url || !identifier || !out_spim || !out_spim_len) {
            set_err(err, err_len, "invalid arguments");
            return -1;
        }
        *out_spim = NULL;
        *out_spim_len = 0;

        NSURL *nsurl = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
        if (!nsurl) {
            set_err(err, err_len, "invalid GSA start URL");
            return -1;
        }
        NSData *reqBody = encode_plist_dict(@{@"Header": @{}, @"Request": @{}},
                                            err, err_len, "gsa_net_start_provisioning");
        if (!reqBody) {
            return -1;
        }

        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsurl];
        req.HTTPMethod = @"POST";
        req.timeoutInterval = SAPD_NET_TIMEOUT_SEC;
        req.HTTPBody = reqBody;
        [req setValue:@"text/x-xml-plist" forHTTPHeaderField:@"Content-Type"];
        [req setValue:SAPD_GSA_USER_AGENT forHTTPHeaderField:@"User-Agent"];
        apply_identity_headers(req, identifier, NO);

        NSData *body = perform_request(req, err, err_len, "gsa_net_start_provisioning");
        if (!body) {
            return -1;
        }
        NSDictionary *dict = parse_plist_dict(body, err, err_len, "gsa_net_start_provisioning");
        if (!dict) {
            return -1;
        }
        NSDictionary *resp = [dict[@"Response"] isKindOfClass:[NSDictionary class]] ? dict[@"Response"] : nil;
        if (!resp) {
            set_err(err, err_len, "GSA start response missing Response dict");
            return -1;
        }
        NSData *spim = decode_base64_value(resp[@"spim"], "Response.spim", err, err_len);
        if (!spim) {
            return -1;
        }
        return copy_data_out(spim, out_spim, out_spim_len, err, err_len, "spim");
    }
}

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
                                size_t err_len)
{
    @autoreleasepool {
        if (!url || !identifier || !cpim || cpim_len == 0 ||
            !out_ptm || !out_ptm_len || !out_tk || !out_tk_len || !out_routing_info) {
            set_err(err, err_len, "invalid arguments");
            return -1;
        }
        *out_ptm = NULL;
        *out_ptm_len = 0;
        *out_tk = NULL;
        *out_tk_len = 0;
        *out_routing_info = 0;

        NSURL *nsurl = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
        if (!nsurl) {
            set_err(err, err_len, "invalid GSA finish URL");
            return -1;
        }
        NSData *cpimData = [NSData dataWithBytes:cpim length:cpim_len];
        NSString *cpimB64 = [cpimData base64EncodedStringWithOptions:0];
        NSData *reqBody = encode_plist_dict(@{@"Header": @{}, @"Request": @{@"cpim": cpimB64}},
                                            err, err_len, "gsa_net_finish_provisioning");
        if (!reqBody) {
            return -1;
        }

        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsurl];
        req.HTTPMethod = @"POST";
        req.timeoutInterval = SAPD_NET_TIMEOUT_SEC;
        req.HTTPBody = reqBody;
        [req setValue:@"text/x-xml-plist" forHTTPHeaderField:@"Content-Type"];
        [req setValue:SAPD_GSA_USER_AGENT forHTTPHeaderField:@"User-Agent"];
        apply_identity_headers(req, identifier, NO);

        NSData *body = perform_request(req, err, err_len, "gsa_net_finish_provisioning");
        if (!body) {
            return -1;
        }
        NSDictionary *dict = parse_plist_dict(body, err, err_len, "gsa_net_finish_provisioning");
        if (!dict) {
            return -1;
        }
        NSDictionary *resp = [dict[@"Response"] isKindOfClass:[NSDictionary class]] ? dict[@"Response"] : nil;
        if (!resp) {
            set_err(err, err_len, "GSA finish response missing Response dict");
            return -1;
        }
        NSData *ptm = decode_base64_value(resp[@"ptm"], "Response.ptm", err, err_len);
        if (!ptm) {
            return -1;
        }
        NSData *tk = decode_base64_value(resp[@"tk"], "Response.tk", err, err_len);
        if (!tk) {
            return -1;
        }
        id rinfoVal = resp[@"X-Apple-I-MD-RINFO"];
        if ([rinfoVal isKindOfClass:[NSNumber class]]) {
            *out_routing_info = [(NSNumber *)rinfoVal unsignedLongLongValue];
        } else if ([rinfoVal isKindOfClass:[NSString class]]) {
            *out_routing_info = strtoull([(NSString *)rinfoVal UTF8String], NULL, 10);
        }

        if (copy_data_out(ptm, out_ptm, out_ptm_len, err, err_len, "ptm") != 0) {
            return -1;
        }
        if (copy_data_out(tk, out_tk, out_tk_len, err, err_len, "tk") != 0) {
            free(*out_ptm);
            *out_ptm = NULL;
            *out_ptm_len = 0;
            return -1;
        }
        return 0;
    }
}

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
                                  size_t err_len)
{
    @autoreleasepool {
        if (!url || !identifier || !cpim || cpim_len == 0 ||
            !out_setting_info || !out_setting_len ||
            !out_transport_key || !out_transport_len) {
            set_err(err, err_len, "invalid arguments");
            return -1;
        }
        *out_setting_info = NULL;
        *out_setting_len = 0;
        *out_transport_key = NULL;
        *out_transport_len = 0;
        if (out_keybag) {
            *out_keybag = NULL;
        }
        if (out_keybag_len) {
            *out_keybag_len = 0;
        }

        NSURL *nsurl = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
        if (!nsurl) {
            set_err(err, err_len, "invalid store provisioning URL");
            return -1;
        }
        NSData *cpimData = [NSData dataWithBytes:cpim length:cpim_len];
        NSString *cpimB64 = [cpimData base64EncodedStringWithOptions:0];

        NSMutableDictionary *payload = [NSMutableDictionary dictionaryWithObject:cpimB64 forKey:@"clientData"];
        if (kbsync_b64 && kbsync_b64[0] != '\0') {
            payload[@"kbsync"] = [NSString stringWithUTF8String:kbsync_b64];
        }

        NSData *reqBody = encode_plist_dict(payload, err, err_len, "store_net_finish_provisioning");
        if (!reqBody) {
            return -1;
        }

        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsurl];
        req.HTTPMethod = @"POST";
        req.timeoutInterval = SAPD_NET_TIMEOUT_SEC;
        req.HTTPBody = reqBody;
        [req setValue:@"*/*" forHTTPHeaderField:@"Accept"];
        [req setValue:@"application/x-apple-plist" forHTTPHeaderField:@"Content-Type"];
        NSString *ua = (user_agent && user_agent[0] != '\0')
                           ? [NSString stringWithUTF8String:user_agent]
                           : SAPD_SAP_USER_AGENT;
        [req setValue:ua forHTTPHeaderField:@"User-Agent"];
        apply_identity_headers(req, identifier, YES);

        NSData *body = perform_request(req, err, err_len, "store_net_finish_provisioning");
        if (!body) {
            return -1;
        }
        NSDictionary *dict = parse_plist_dict(body, err, err_len, "store_net_finish_provisioning");
        if (!dict) {
            return -1;
        }

        NSData *settingInfo = decode_base64_value(dict[@"settingInfo"], "settingInfo", err, err_len);
        if (!settingInfo) {
            return -1;
        }
        NSData *transportKey = decode_base64_value(dict[@"transportKey"], "transportKey", err, err_len);
        if (!transportKey) {
            return -1;
        }

        if (copy_data_out(settingInfo, out_setting_info, out_setting_len, err, err_len, "settingInfo") != 0) {
            return -1;
        }
        if (copy_data_out(transportKey, out_transport_key, out_transport_len, err, err_len, "transportKey") != 0) {
            free(*out_setting_info);
            *out_setting_info = NULL;
            *out_setting_len = 0;
            return -1;
        }

        if (out_keybag && out_keybag_len) {
            id kbVal = dict[@"keybag"];
            NSData *kbData = nil;
            if ([kbVal isKindOfClass:[NSData class]]) {
                kbData = (NSData *)kbVal;
            } else if ([kbVal isKindOfClass:[NSString class]] && [(NSString *)kbVal length] > 0) {
                kbData = [[NSData alloc] initWithBase64EncodedString:(NSString *)kbVal
                                                             options:NSDataBase64DecodingIgnoreUnknownCharacters];
            }
            if (kbData && kbData.length > 0 && kbData.length <= SAPD_NET_MAX_BODY) {
                uint8_t *kbBuf = (uint8_t *)malloc(kbData.length);
                if (kbBuf) {
                    memcpy(kbBuf, kbData.bytes, kbData.length);
                    *out_keybag = kbBuf;
                    *out_keybag_len = (size_t)kbData.length;
                }
            }
        }
        return 0;
    }
}

int nac_net_fetch_cert(const char *url,
                       uint8_t **out_cert,
                       size_t *out_len,
                       char *err,
                       size_t err_len)
{
    @autoreleasepool {
        if (!url || !out_cert || !out_len) {
            set_err(err, err_len, "invalid arguments");
            return -1;
        }
        *out_cert = NULL;
        *out_len = 0;

        NSURL *nsurl = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
        if (!nsurl) {
            set_err(err, err_len, "invalid NAC cert URL");
            return -1;
        }
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsurl];
        req.HTTPMethod = @"GET";
        req.timeoutInterval = SAPD_NET_TIMEOUT_SEC;

        NSData *body = perform_request(req, err, err_len, "nac_net_fetch_cert");
        if (!body || body.length < 100) {
            if (body) {
                set_err(err, err_len, "NAC cert too small (%lu bytes)", (unsigned long)body.length);
            }
            return -1;
        }
        return copy_data_out(body, out_cert, out_len, err, err_len, "NAC cert");
    }
}

int nac_net_exchange_session(const char *url,
                             const uint8_t *req_bytes,
                             size_t req_len,
                             uint8_t **out_session_info,
                             size_t *out_session_len,
                             char *err,
                             size_t err_len)
{
    @autoreleasepool {
        if (!url || !req_bytes || req_len == 0 || !out_session_info || !out_session_len) {
            set_err(err, err_len, "invalid arguments");
            return -1;
        }
        *out_session_info = NULL;
        *out_session_len = 0;

        NSURL *nsurl = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
        if (!nsurl) {
            set_err(err, err_len, "invalid NAC session URL");
            return -1;
        }
        NSData *rawReq = [NSData dataWithBytes:req_bytes length:req_len];
        NSString *b64Req = [rawReq base64EncodedStringWithOptions:0];

        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsurl];
        req.HTTPMethod = @"GET";
        req.timeoutInterval = SAPD_NET_TIMEOUT_SEC;
        [req setValue:b64Req forHTTPHeaderField:@"X-MMe-Nas-Session"];

        NSData *body = perform_request(req, err, err_len, "nac_net_exchange_session");
        if (!body || body.length == 0) {
            return -1;
        }
        NSError *jerr = nil;
        id parsed = [NSJSONSerialization JSONObjectWithData:body options:0 error:&jerr];
        if (![parsed isKindOfClass:[NSDictionary class]]) {
            set_err(err, err_len, "NAC session JSON parse failed: %s",
                    jerr ? jerr.localizedDescription.UTF8String : "not a dictionary");
            return -1;
        }
        id b64Val = ((NSDictionary *)parsed)[@"session-info"];
        NSData *sessInfo = decode_base64_value(b64Val, "session-info", err, err_len);
        if (!sessInfo) {
            return -1;
        }
        return copy_data_out(sessInfo, out_session_info, out_session_len, err, err_len, "session-info");
    }
}
