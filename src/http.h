#ifndef HEP_HTTP_H
#define HEP_HTTP_H

#include <stddef.h>

#define HTTP_METHOD_GET  1
#define HTTP_METHOD_POST 2

#define HTTP_MAX_HEADERS 32
#define HTTP_MAX_PATH    2048

typedef struct {
    int   method;
    char  path[HTTP_MAX_PATH];
    char  query[HTTP_MAX_PATH];   /* everything after ? */
    char  header_keys[HTTP_MAX_HEADERS][128];
    char  header_vals[HTTP_MAX_HEADERS][256];
    int   header_count;
    char *body;
    size_t body_len;
} http_request;

typedef struct {
    int    fd;
    int    status;
    char   content_type[128];
    /* response body buffered here */
    char  *buf;
    size_t buf_len;
    size_t buf_cap;
} http_response;

/* parse request from fd — reads headers + body */
int  http_parse(int fd, http_request *req);
void http_request_free(http_request *req);

/* response helpers */
void http_response_init(http_response *res, int fd);
void http_write(http_response *res, const void *data, size_t len);
void http_writef(http_response *res, const char *fmt, ...);
void http_flush(http_response *res);   /* sends headers + body */
void http_response_free(http_response *res);

/* header lookup */
const char *http_header(http_request *req, const char *key);

#endif
