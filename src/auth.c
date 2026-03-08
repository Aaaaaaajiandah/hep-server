#include "auth.h"
#include "http.h"
#include "core/types.h"
#include "core/sha1.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── base64 decode ──────────────────────────────────────────────────────── */
static const char b64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_decode(const char *in, char *out, int out_max) {
    int i = 0, j = 0;
    unsigned char a4[4], a3[3];
    int len = (int)strlen(in);
    while (i < len && j < out_max - 1) {
        int k;
        for (k = 0; k < 4 && i < len; k++, i++) {
            const char *p = strchr(b64, in[i]);
            a4[k] = p ? (unsigned char)(p - b64) : 0;
        }
        a3[0] = (a4[0] << 2) | (a4[1] >> 4);
        a3[1] = (a4[1] << 4) | (a4[2] >> 2);
        a3[2] = (a4[2] << 6) | a4[3];
        for (int m = 0; m < k - 1 && j < out_max - 1; m++)
            out[j++] = a3[m];
    }
    out[j] = '\0';
    return j;
}

/* ── sha1 hex of a string ───────────────────────────────────────────────── */
static void sha1_of_str(const char *s, char hex_out[41]) {
    hep_sha1 sha;
    sha1_buf((const uint8_t *)s, strlen(s), sha);
    sha1_to_hex(sha, hex_out);
}

/* ── check bearer token ─────────────────────────────────────────────────── */
static int check_token(const char *server_root, const char *token,
                       char *username_out) {
    char path[512];
    snprintf(path, sizeof(path), "%s/tokens", server_root);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = '\0';
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        if (strcmp(line, token) == 0) {
            if (username_out) strncpy(username_out, colon + 1, 255);
            fclose(f); return 1;
        }
    }
    fclose(f);
    return 0;
}

/* ── check basic auth ───────────────────────────────────────────────────── */
static int check_basic(const char *server_root, const char *b64creds,
                       char *username_out) {
    char decoded[512];
    b64_decode(b64creds, decoded, sizeof(decoded));
    char *colon = strchr(decoded, ':');
    if (!colon) return 0;
    *colon = '\0';
    char *user = decoded, *pass = colon + 1;

    char pass_sha[41]; sha1_of_str(pass, pass_sha);

    char path[512];
    snprintf(path, sizeof(path), "%s/users", server_root);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = '\0';
        char *c = strchr(line, ':');
        if (!c) continue;
        *c = '\0';
        if (strcmp(line, user) == 0 && strcmp(c + 1, pass_sha) == 0) {
            if (username_out) strncpy(username_out, user, 255);
            fclose(f); return 1;
        }
    }
    fclose(f);
    return 0;
}

int auth_check(http_request *req, const char *server_root,
               char *username_out) {
    if (username_out) username_out[0] = '\0';

    const char *auth = http_header(req, "Authorization");
    if (!auth) return 0;

    if (strncmp(auth, "Bearer ", 7) == 0)
        return check_token(server_root, auth + 7, username_out);

    if (strncmp(auth, "Basic ", 6) == 0)
        return check_basic(server_root, auth + 6, username_out);

    return 0;
}

void auth_challenge(http_response *res, const char *realm) {
    res->status = 401;
    char www[256];
    snprintf(www, sizeof(www), "Basic realm=\"%s\"", realm ? realm : "hep");
    /* we can't add arbitrary headers in our simple http_response —
       embed it in the body as a hint */
    http_writef(res, "401 Unauthorized\nWWW-Authenticate: %s\n", www);
    http_flush(res);
}

int auth_add_token(const char *server_root, const char *token,
                   const char *user) {
    char path[512];
    snprintf(path, sizeof(path), "%s/tokens", server_root);
    FILE *f = fopen(path, "a");
    if (!f) return -1;
    fprintf(f, "%s:%s\n", token, user);
    fclose(f);
    return 0;
}

int auth_add_user(const char *server_root, const char *user,
                  const char *pass) {
    char path[512];
    snprintf(path, sizeof(path), "%s/users", server_root);
    char pass_sha[41]; sha1_of_str(pass, pass_sha);
    FILE *f = fopen(path, "a");
    if (!f) return -1;
    fprintf(f, "%s:%s\n", user, pass_sha);
    fclose(f);
    return 0;
}
