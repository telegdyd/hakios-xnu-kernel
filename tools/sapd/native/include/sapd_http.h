/*
 * sapd_http.h — Lightweight POSIX TCP HTTP/1.1 loopback server API
 */
#ifndef SAPD_HTTP_H
#define SAPD_HTTP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sapd_http_req {
    char     method[16];
    char     path[256];
    char     query[2048];
    uint8_t *body;
    size_t   body_len;
    int      fd;
} sapd_http_req_t;

typedef void (*sapd_http_handler_fn)(const sapd_http_req_t *req, void *ctx);

int sapd_http_serve(const char *host, uint16_t port, sapd_http_handler_fn handler, void *ctx);

int sapd_http_respond(int fd,
                      int status,
                      const char *content_type,
                      const char *extra_headers,
                      const void *body,
                      size_t body_len);

int sapd_http_query_get(const char *query, const char *name, char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* SAPD_HTTP_H */
