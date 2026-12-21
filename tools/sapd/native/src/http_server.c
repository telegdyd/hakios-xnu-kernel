/*
 * http_server.c — Lightweight POSIX TCP HTTP/1.1 loopback server (T1.4)
 *
 * Runs a detached pthread per connection on 127.0.0.1:8099 so fast /sign
 * requests never block behind slower /anisette or /amd calls.
 */
#include "sapd_http.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define SAPD_HTTP_MAX_HEADER  (64u * 1024u)
#define SAPD_HTTP_MAX_BODY    (4u * 1024u * 1024u)

static const char *status_text(int code)
{
    switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    default:  return "OK";
    }
}

static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fd, p + sent, len - sent, 0);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

int sapd_http_respond(int fd,
                      int status,
                      const char *content_type,
                      const char *extra_headers,
                      const void *body,
                      size_t body_len)
{
    char hdr[4096];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Connection: close\r\n"
                     "%s%s%s"
                     "%s"
                     "Content-Length: %zu\r\n"
                     "\r\n",
                     status, status_text(status),
                     (content_type && content_type[0]) ? "Content-Type: " : "",
                     (content_type && content_type[0]) ? content_type : "",
                     (content_type && content_type[0]) ? "\r\n" : "",
                     extra_headers ? extra_headers : "",
                     body_len);
    if (n <= 0 || (size_t)n >= sizeof(hdr)) {
        return -1;
    }
    if (write_all(fd, hdr, (size_t)n) != 0) {
        return -1;
    }
    if (body && body_len > 0) {
        return write_all(fd, body, body_len);
    }
    return 0;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, size_t src_len, char *dst, size_t dst_cap)
{
    size_t i = 0, o = 0;
    while (i < src_len && o + 1 < dst_cap) {
        if (src[i] == '%' && i + 2 < src_len) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[o++] = (char)((hi << 4) | lo);
                i += 3;
                continue;
            }
        } else if (src[i] == '+') {
            dst[o++] = ' ';
            i++;
            continue;
        }
        dst[o++] = src[i++];
    }
    dst[o] = '\0';
}

/* Extract and URL-decode a query parameter value from req->query. Returns 0 if found. */
int sapd_http_query_get(const char *query, const char *name, char *out, size_t out_cap)
{
    if (!query || !name || !out || out_cap == 0) {
        return -1;
    }
    size_t name_len = strlen(name);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t part_len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = (const char *)memchr(p, '=', part_len);
        if (eq && (size_t)(eq - p) == name_len && strncmp(p, name, name_len) == 0) {
            const char *val = eq + 1;
            size_t val_len = part_len - name_len - 1;
            url_decode(val, val_len, out, out_cap);
            return 0;
        }
        if (!amp) {
            break;
        }
        p = amp + 1;
    }
    return -1;
}

static size_t parse_content_length(const char *hdrs, size_t hdr_len)
{
    const char *p = hdrs;
    const char *end = hdrs + hdr_len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (line_len >= 15 && strncasecmp(p, "Content-Length:", 15) == 0) {
            const char *v = p + 15;
            while (v < p + line_len && (*v == ' ' || *v == '\t')) {
                v++;
            }
            return (size_t)strtoull(v, NULL, 10);
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    return 0;
}

typedef struct conn_arg {
    int                  fd;
    sapd_http_handler_fn handler;
    void                *ctx;
} conn_arg_t;

static void *conn_thread(void *arg)
{
    conn_arg_t *ca = (conn_arg_t *)arg;
    int fd = ca->fd;
    sapd_http_handler_fn handler = ca->handler;
    void *ctx = ca->ctx;
    free(ca);

    char *hdr_buf = (char *)malloc(SAPD_HTTP_MAX_HEADER + 1);
    if (!hdr_buf) {
        close(fd);
        return NULL;
    }

    size_t used = 0;
    char *hdr_end = NULL;
    while (used < SAPD_HTTP_MAX_HEADER) {
        ssize_t r = recv(fd, hdr_buf + used, SAPD_HTTP_MAX_HEADER - used, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) {
                continue;
            }
            free(hdr_buf);
            close(fd);
            return NULL;
        }
        used += (size_t)r;
        hdr_buf[used] = '\0';
        hdr_end = strstr(hdr_buf, "\r\n\r\n");
        if (hdr_end) {
            break;
        }
    }

    if (!hdr_end) {
        sapd_http_respond(fd, 400, "text/plain", NULL, "bad request", 11);
        free(hdr_buf);
        close(fd);
        return NULL;
    }

    size_t hdr_len = (size_t)(hdr_end - hdr_buf);
    size_t content_len = parse_content_length(hdr_buf, hdr_len);
    if (content_len > SAPD_HTTP_MAX_BODY) {
        sapd_http_respond(fd, 413, "text/plain", NULL, "payload too large", 17);
        free(hdr_buf);
        close(fd);
        return NULL;
    }

    sapd_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.fd = fd;

    char target[sizeof(req.path) + sizeof(req.query)];
    target[0] = '\0';
    if (sscanf(hdr_buf, "%15s %2303s", req.method, target) != 2) {
        sapd_http_respond(fd, 400, "text/plain", NULL, "malformed request line", 22);
        free(hdr_buf);
        close(fd);
        return NULL;
    }
    char *q = strchr(target, '?');
    if (q) {
        *q = '\0';
        snprintf(req.query, sizeof(req.query), "%s", q + 1);
    }
    snprintf(req.path, sizeof(req.path), "%s", target);

    size_t body_start = hdr_len + 4;
    size_t already = (used > body_start) ? (used - body_start) : 0;

    if (content_len > 0) {
        req.body = (uint8_t *)malloc(content_len + 1);
        if (!req.body) {
            sapd_http_respond(fd, 500, "text/plain", NULL, "out of memory", 13);
            free(hdr_buf);
            close(fd);
            return NULL;
        }
        size_t copy = already < content_len ? already : content_len;
        if (copy > 0) {
            memcpy(req.body, hdr_buf + body_start, copy);
        }
        size_t got = copy;
        while (got < content_len) {
            ssize_t r = recv(fd, req.body + got, content_len - got, 0);
            if (r <= 0) {
                if (r < 0 && errno == EINTR) {
                    continue;
                }
                break;
            }
            got += (size_t)r;
        }
        req.body[got] = '\0';
        req.body_len = got;
    }
    free(hdr_buf);

    if (handler) {
        handler(&req, ctx);
    } else {
        sapd_http_respond(fd, 404, "text/plain", NULL, "not found", 9);
    }

    free(req.body);
    close(fd);
    return NULL;
}

int sapd_http_serve(const char *host, uint16_t port, sapd_http_handler_fn handler, void *ctx)
{
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        return -1;
    }
    int yes = 1;
    (void)setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host ? host : "127.0.0.1", &addr.sin_addr) != 1) {
        close(srv);
        return -1;
    }
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(srv);
        return -1;
    }
    if (listen(srv, 32) != 0) {
        close(srv);
        return -1;
    }

    for (;;) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(srv);
            return -1;
        }
        int nosig = 1;
        (void)setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
        conn_arg_t *ca = (conn_arg_t *)malloc(sizeof(*ca));
        if (!ca) {
            close(cfd);
            continue;
        }
        ca->fd = cfd;
        ca->handler = handler;
        ca->ctx = ctx;

        pthread_t tid;
        if (pthread_create(&tid, NULL, conn_thread, ca) == 0) {
            pthread_detach(tid);
        } else {
            free(ca);
            close(cfd);
        }
    }
}
