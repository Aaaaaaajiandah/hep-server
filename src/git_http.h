#ifndef HEP_GIT_HTTP_H
#define HEP_GIT_HTTP_H

#include "http.h"

/*
 * git smart HTTP protocol — two services:
 *
 *   git-upload-pack  (clone / fetch)
 *     GET  /repo/info/refs?service=git-upload-pack   → advertise refs
 *     POST /repo/git-upload-pack                     → send objects
 *
 *   git-receive-pack (push)
 *     GET  /repo/info/refs?service=git-receive-pack  → advertise refs
 *     POST /repo/git-receive-pack                    → receive objects
 *
 * pkt-line format: 4-byte hex length prefix + data
 *   "0000"      = flush packet
 *   "0014hello\n" = 4 (len) + 10 (data) = 14 hex
 */

/* route a request to the correct git HTTP handler.
   repo_root = absolute path to the .hep directory's parent */
void git_http_handle(http_request *req, http_response *res,
                     const char *repo_root);

/* pkt-line write helpers */
void pktline_write(http_response *res, const char *data, size_t len);
void pktline_writef(http_response *res, const char *fmt, ...);
void pktline_flush(http_response *res);

#endif
