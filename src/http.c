#include "http.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <ctype.h>

/* ── read a line from fd (strips \r\n) ─────────────────────────────────── */
static int read_line(int fd, char *buf, int max) {
    int i = 0;
    char c;
    while (i < max - 1) {
        if (read(fd, &c, 1) <= 0) break;
        if (c == '\n') break;
        if (c != '\r') buf[i++] = c;
    }
    buf[i] = '\0';
    return i;
}

/* ── read exactly n bytes ───────────────────────────────────────────────── */
static int read_exact(int fd, char *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r <= 0) return -1;
        got += r;
    }
    return 0;
}

int http_parse(int fd, http_request *req) {
    memset(req, 0, sizeof(*req));

    char line[4096];

    /* request line */
    if (read_line(fd, line, sizeof(line)) <= 0) return -1;

    char method[16], path_full[HTTP_MAX_PATH], version[16];
    if (sscanf(line, "%15s %2047s %15s", method, path_full, version) != 3)
        return -1;

    if      (strcmp(method, "GET")  == 0) req->method = HTTP_METHOD_GET;
    else if (strcmp(method, "POST") == 0) req->method = HTTP_METHOD_POST;
    else return -1;

    /* split path and query string */
    char *q = strchr(path_full, '?');
    if (q) {
        *q = '\0';
        strncpy(req->query, q + 1, HTTP_MAX_PATH - 1);
    }
    strncpy(req->path, path_full, HTTP_MAX_PATH - 1);

    /* URL-decode path */
    char decoded[HTTP_MAX_PATH]; int di = 0;
    for (int i = 0; req->path[i] && di < HTTP_MAX_PATH - 1; i++) {
        if (req->path[i] == '%' && isxdigit(req->path[i+1]) && isxdigit(req->path[i+2])) {
            char hex[3] = { req->path[i+1], req->path[i+2], 0 };
            decoded[di++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else {
            decoded[di++] = req->path[i];
        }
    }
    decoded[di] = '\0';
    strncpy(req->path, decoded, HTTP_MAX_PATH - 1);

    /* headers */
    size_t content_length = 0;
    while (read_line(fd, line, sizeof(line)) > 0) {
        char *colon = strchr(line, ':');
        if (!colon) break;
        *colon = '\0';
        char *val = colon + 1;
        while (*val == ' ') val++;

        if (req->header_count < HTTP_MAX_HEADERS) {
            strncpy(req->header_keys[req->header_count], line, 127);
            strncpy(req->header_vals[req->header_count], val, 255);
            req->header_count++;
        }

        /* case-insensitive content-length check */
        char lkey[128]; strncpy(lkey, line, 127);
        for (int i = 0; lkey[i]; i++) lkey[i] = tolower(lkey[i]);
        if (strcmp(lkey, "content-length") == 0)
            content_length = (size_t)atol(val);
    }

    /* body */
    if (content_length > 0) {
        req->body = malloc(content_length + 1);
        if (!req->body) return -1;
        if (read_exact(fd, req->body, content_length) != 0) {
            free(req->body); req->body = NULL; return -1;
        }
        req->body[content_length] = '\0';
        req->body_len = content_length;
    }

    return 0;
}

void http_request_free(http_request *req) {
    if (req->body) { free(req->body); req->body = NULL; }
}

const char *http_header(http_request *req, const char *key) {
    for (int i = 0; i < req->header_count; i++) {
        /* case-insensitive */
        char lk[128]; strncpy(lk, req->header_keys[i], 127);
        for (int j = 0; lk[j]; j++) lk[j] = tolower(lk[j]);
        char lkey[128]; strncpy(lkey, key, 127);
        for (int j = 0; lkey[j]; j++) lkey[j] = tolower(lkey[j]);
        if (strcmp(lk, lkey) == 0) return req->header_vals[i];
    }
    return NULL;
}

/* ── response ───────────────────────────────────────────────────────────── */
void http_response_init(http_response *res, int fd) {
    memset(res, 0, sizeof(*res));
    res->fd     = fd;
    res->status = 200;
    strcpy(res->content_type, "text/plain");
}

void http_write(http_response *res, const void *data, size_t len) {
    if (res->buf_len + len > res->buf_cap) {
        size_t new_cap = (res->buf_cap + len) * 2 + 4096;
        res->buf = realloc(res->buf, new_cap);
        res->buf_cap = new_cap;
    }
    memcpy(res->buf + res->buf_len, data, len);
    res->buf_len += len;
}

void http_writef(http_response *res, const char *fmt, ...) {
    char tmp[4096];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) http_write(res, tmp, (size_t)n);
}

static const char *status_text(int s) {
    switch (s) {
        case 200: return "OK";
        case 201: return "Created";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 500: return "Internal Server Error";
        default:  return "Unknown";
    }
}

void http_flush(http_response *res) {
    char header[1024];
    int hlen = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-cache\r\n"
        "\r\n",
        res->status, status_text(res->status),
        res->content_type,
        res->buf_len);
    write(res->fd, header, hlen);
    if (res->buf && res->buf_len > 0)
        write(res->fd, res->buf, res->buf_len);
}

void http_response_free(http_response *res) {
    if (res->buf) { free(res->buf); res->buf = NULL; }
}
