#ifndef HEP_AUTH_H
#define HEP_AUTH_H

#include "http.h"

/* simple token + basic auth
 * tokens stored in .hep-server/tokens file: "token:username\n"
 * basic auth:  base64(username:password) checked against
 *              .hep-server/users file: "username:sha1(password)\n"
 */

int  auth_check(http_request *req, const char *server_root, char *username_out);
void auth_challenge(http_response *res, const char *realm);

/* token management */
int  auth_add_token(const char *server_root, const char *token, const char *user);
int  auth_add_user(const char *server_root, const char *user, const char *pass);

#endif
