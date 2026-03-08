#include "git_http.h"
#include "http.h"
#include "repo.h"
#include "refs.h"
#include "index.h"
#include "util.h"
#include "core/types.h"
#include "core/sha1.h"
#include "core/odb.h"
#include "core/blob.h"
#include "core/tree.h"
#include "core/commit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include <zlib.h>
#include <arpa/inet.h>

/* ── pkt-line helpers ───────────────────────────────────────────────────── */

void pktline_write(http_response *res, const char *data, size_t len) {
    /* length includes the 4-byte length prefix itself */
    char prefix[5];
    snprintf(prefix, sizeof(prefix), "%04x", (unsigned)(len + 4));
    http_write(res, prefix, 4);
    http_write(res, data, len);
}

void pktline_writef(http_response *res, const char *fmt, ...) {
    char buf[4096];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) pktline_write(res, buf, (size_t)n);
}

void pktline_flush(http_response *res) {
    http_write(res, "0000", 4);
}

/* ── collect all refs from a hep repo ───────────────────────────────────── */
typedef struct { char name[256]; char hex[41]; } ref_entry;

static int collect_refs(const char *repo_root,
                        ref_entry **out, int *count) {
    *out = malloc(256 * sizeof(ref_entry));
    *count = 0;

    char refs_dir[HEP_PATH_MAX];
    snprintf(refs_dir, sizeof(refs_dir), "%s/.hep/refs/heads", repo_root);

    DIR *d = opendir(refs_dir);
    if (!d) return 0;

    struct dirent *de;
    while ((de = readdir(d)) && *count < 256) {
        if (de->d_name[0] == '.') continue;
        char path[HEP_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", refs_dir, de->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char hex[41] = {0};
        fscanf(f, "%40s", hex); fclose(f);
        if (!hex[0]) continue;
        snprintf((*out)[*count].name, 256, "refs/heads/%s", de->d_name);
        strncpy((*out)[*count].hex, hex, 40);
        (*count)++;
    }
    closedir(d);

    /* also collect tags */
    snprintf(refs_dir, sizeof(refs_dir), "%s/.hep/refs/tags", repo_root);
    d = opendir(refs_dir);
    if (d) {
        while ((de = readdir(d)) && *count < 256) {
            if (de->d_name[0] == '.') continue;
            char path[HEP_PATH_MAX];
            snprintf(path, sizeof(path), "%s/%s", refs_dir, de->d_name);
            FILE *f = fopen(path, "r");
            if (!f) continue;
            char hex[41] = {0};
            fscanf(f, "%40s", hex); fclose(f);
            snprintf((*out)[*count].name, 256, "refs/tags/%s", de->d_name);
            strncpy((*out)[*count].hex, hex, 40);
            (*count)++;
        }
        closedir(d);
    }

    /* HEAD */
    char head_hex[41] = {0};
    char head_path[HEP_PATH_MAX];
    snprintf(head_path, sizeof(head_path), "%s/.hep/HEAD", repo_root);
    FILE *hf = fopen(head_path, "r");
    if (hf) {
        char line[256]; fgets(line, sizeof(line), hf); fclose(hf);
        if (strncmp(line, "ref: ", 5) == 0) {
            /* symbolic ref — resolve */
            char ref[256]; sscanf(line + 5, "%255s", ref);
            char rpath[HEP_PATH_MAX];
            snprintf(rpath, sizeof(rpath), "%s/.hep/%s", repo_root, ref);
            FILE *rf = fopen(rpath, "r");
            if (rf) { fscanf(rf, "%40s", head_hex); fclose(rf); }
        } else {
            sscanf(line, "%40s", head_hex);
        }
    }

    /* add HEAD entry at front if we have it */
    if (head_hex[0] && *count < 256) {
        /* shift everything up */
        memmove((*out) + 1, *out, *count * sizeof(ref_entry));
        strncpy((*out)[0].name, "HEAD", 255);
        strncpy((*out)[0].hex, head_hex, 40);
        (*count)++;
    }

    return *count;
}

/* ── collect all objects reachable from a commit ────────────────────────── */
/* returns malloc'd array of hex strings */
static char **collect_objects(const char *repo_root,
                               const char *tip_hex, int *count) {
    char **objs = malloc(65536 * sizeof(char *));
    *count = 0;

    /* BFS queue */
    char **queue = malloc(65536 * sizeof(char *));
    int qhead = 0, qtail = 0;
    queue[qtail++] = strdup(tip_hex);

    /* visited set (simple linear scan — fine for reasonable repos) */
    char **visited = malloc(65536 * sizeof(char *));
    int nvisited = 0;

    while (qhead < qtail && *count < 65535) {
        char *hex = queue[qhead++];

        /* check if visited */
        int seen = 0;
        for (int i = 0; i < nvisited; i++)
            if (strcmp(visited[i], hex) == 0) { seen = 1; break; }
        if (seen) { free(hex); continue; }
        visited[nvisited++] = strdup(hex);

        /* add this object */
        objs[(*count)++] = strdup(hex);

        /* try to read as commit */
        hep_commit c;
        if (commit_read(hex, &c) == HEP_OK) {
            /* add tree */
            char tree_hex[41]; sha1_to_hex(c.tree_sha, tree_hex);
            queue[qtail++] = strdup(tree_hex);
            /* add parents */
            for (size_t i = 0; i < c.parent_count; i++) {
                char ph[41]; sha1_to_hex(c.parents[i], ph);
                queue[qtail++] = strdup(ph);
            }
            commit_free(&c);
            continue;
        }

        /* try to read as tree */
        hep_tree t;
        if (tree_read(hex, &t) == HEP_OK) {
            for (size_t i = 0; i < t.count; i++) {
                char bh[41]; sha1_to_hex(t.entries[i].sha, bh);
                queue[qtail++] = strdup(bh);
            }
            tree_free(&t);
        }
        /* blobs have no children */
        free(hex);
    }
    /* cleanup remaining queue */
    while (qhead < qtail) free(queue[qhead++]);
    free(queue);
    for (int i = 0; i < nvisited; i++) free(visited[i]);
    free(visited);

    return objs;
}

/* ── read raw object bytes from odb ─────────────────────────────────────── */
/* returns malloc'd buffer with zlib-compressed object, sets *out_len */
static char *read_raw_object(const char *repo_root,
                              const char *hex, size_t *out_len) {
    char path[HEP_PATH_MAX];
    snprintf(path, sizeof(path), "%s/.hep/objects/%.2s/%s",
             repo_root, hex, hex + 2);

    FILE *f = fopen(path, "rb");
    if (!f) { *out_len = 0; return NULL; }

    fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);
    if (sz <= 0) { fclose(f); *out_len = 0; return NULL; }

    char *buf = malloc(sz);
    fread(buf, 1, sz, f);
    fclose(f);
    *out_len = sz;
    return buf;
}

/* ── info/refs handler ───────────────────────────────────────────────────── */
static void handle_info_refs(http_request *req, http_response *res,
                              const char *repo_root) {
    /* query: service=git-upload-pack or service=git-receive-pack */
    char service[64] = {0};
    const char *q = req->query;
    char *sp = strstr(q, "service=");
    if (sp) sscanf(sp + 8, "%63[^&]", service);

    if (!service[0]) {
        /* dumb HTTP fallback — not implemented */
        res->status = 400;
        http_writef(res, "smart HTTP only\n");
        http_flush(res); return;
    }

    /* set content type */
    snprintf(res->content_type, sizeof(res->content_type),
             "application/x-git-%s-advertisement", service);

    /* service announcement pkt-line */
    char announce[128];
    snprintf(announce, sizeof(announce), "# service=%s\n", service);
    pktline_write(res, announce, strlen(announce));
    pktline_flush(res);

    /* collect refs */
    ref_entry *refs; int nrefs;
    collect_refs(repo_root, &refs, &nrefs);

    if (nrefs == 0) {
        /* empty repo — advertise null sha */
        char null_sha[41];
        memset(null_sha, '0', 40); null_sha[40] = '\0';
        char line[256];
        int n = snprintf(line, sizeof(line),
                         "%s capabilities^{}\0side-band-64k ofs-delta\n",
                         null_sha);
        pktline_write(res, line, n);
    } else {
        /* first ref gets capabilities appended */
        char line[512];
        int n = snprintf(line, sizeof(line),
                         "%s %s\0side-band-64k ofs-delta\n",
                         refs[0].hex, refs[0].name);
        pktline_write(res, line, n);
        for (int i = 1; i < nrefs; i++) {
            n = snprintf(line, sizeof(line),
                         "%s %s\n", refs[i].hex, refs[i].name);
            pktline_writef(res, "%s %s\n", refs[i].hex, refs[i].name);
            (void)n;
        }
    }
    pktline_flush(res);

    free(refs);
    http_flush(res);
}

/* ── upload-pack: serve objects to cloning/fetching client ──────────────── */

/* parse pkt-line from buffer, return line content and advance *pos */
static int parse_pktline(const char *buf, size_t buf_len,
                         size_t *pos, char *out, size_t out_max) {
    if (*pos + 4 > buf_len) return -1;
    char hex[5]; memcpy(hex, buf + *pos, 4); hex[4] = '\0';
    unsigned len = (unsigned)strtol(hex, NULL, 16);
    if (len == 0) { *pos += 4; out[0] = '\0'; return 0; } /* flush */
    if (len < 4 || *pos + len > buf_len) return -1;
    size_t data_len = len - 4;
    if (data_len >= out_max) data_len = out_max - 1;
    memcpy(out, buf + *pos + 4, data_len);
    out[data_len] = '\0';
    *pos += len;
    return (int)data_len;
}

static void handle_upload_pack(http_request *req, http_response *res,
                                const char *repo_root) {
    (void)req;
    snprintf(res->content_type, sizeof(res->content_type),
             "application/x-git-upload-pack-result");

    if (!req->body || req->body_len == 0) {
        res->status = 400; http_writef(res, "empty request\n");
        http_flush(res); return;
    }

    /* parse "want" lines from client request */
    char **wants = malloc(256 * sizeof(char *)); int nwants = 0;
    size_t pos = 0;
    char line[256];
    while (parse_pktline(req->body, req->body_len, &pos, line, sizeof(line)) >= 0) {
        if (line[0] == '\0') break; /* flush packet = done */
        if (strncmp(line, "want ", 5) == 0 && nwants < 256) {
            char hex[41]; sscanf(line + 5, "%40s", hex);
            wants[nwants++] = strdup(hex);
        }
    }
    /* skip "have" lines (we send everything for simplicity) */

    if (nwants == 0) {
        res->status = 200;
        /* NAK + flush */
        pktline_writef(res, "NAK\n");
        http_flush(res);
        for (int i=0;i<nwants;i++) free(wants[i]);
        free(wants);
        return;
    }

    /* NAK */
    pktline_writef(res, "NAK\n");

    /* collect all objects reachable from wanted commits */
    char **all_objs = NULL; int nall = 0;
    for (int i = 0; i < nwants; i++) {
        int cnt = 0;
        char **objs = collect_objects(repo_root, wants[i], &cnt);
        /* merge into all_objs (dedup) */
        for (int j = 0; j < cnt; j++) {
            int dup = 0;
            for (int k = 0; k < nall; k++)
                if (all_objs && strcmp(all_objs[k], objs[j]) == 0)
                    { dup = 1; break; }
            if (!dup) {
                all_objs = realloc(all_objs, (nall+1) * sizeof(char *));
                all_objs[nall++] = strdup(objs[j]);
            }
            free(objs[j]);
        }
        free(objs);
    }

    /* build a simple pack stream
     * pack format:
     *   4 bytes: "PACK"
     *   4 bytes: version (2)
     *   4 bytes: number of objects (big-endian)
     *   for each object: type+size varint, then zlib deflated data
     *
     * we send raw object data as "OBJ_REF_DELTA" is complex —
     * instead we send each object as its full undeltified form */

    /* build pack in memory */
    size_t pack_cap = 1024 * 1024; /* start 1MB, grow as needed */
    char *pack = malloc(pack_cap);
    size_t pack_len = 0;

#define PACK_WRITE(data, len) do { \
    while (pack_len + (len) > pack_cap) { \
        pack_cap *= 2; pack = realloc(pack, pack_cap); \
    } \
    memcpy(pack + pack_len, data, len); \
    pack_len += (len); \
} while(0)

    /* header */
    PACK_WRITE("PACK", 4);
    uint32_t ver = htonl(2);
    PACK_WRITE(&ver, 4);
    uint32_t nobjs = htonl((uint32_t)nall);
    PACK_WRITE(&nobjs, 4);

    /* each object */
    for (int i = 0; i < nall; i++) {
        size_t raw_len = 0;
        char *raw = read_raw_object(repo_root, all_objs[i], &raw_len);
        if (!raw) continue;

        /* decompress to find type and size */
        /* our odb stores: zlib(type SP size NUL data) */
        /* for pack we need: type varint + size varint + zlib data */

        /* decompress header to get type */
        hep_buf decompressed;
        decompressed.data = NULL; decompressed.len = 0;

        /* read zlib to get object type */
        /* use zlib to decompress just the header */
        z_stream zs = {0};
        inflateInit(&zs);
        char head_buf[64] = {0};
        zs.next_in  = (Bytef *)raw;
        zs.avail_in = (uInt)raw_len;
        zs.next_out = (Bytef *)head_buf;
        zs.avail_out = sizeof(head_buf) - 1;
        inflate(&zs, Z_SYNC_FLUSH);
        inflateEnd(&zs);

        /* parse "blob 123\0" or "commit 456\0" etc */
        int obj_type = 3; /* default: blob = 3 */
        size_t obj_size = 0;
        char type_str[16] = {0};
        sscanf(head_buf, "%15s %zu", type_str, &obj_size);
        if      (strcmp(type_str, "commit") == 0) obj_type = 1;
        else if (strcmp(type_str, "tree")   == 0) obj_type = 2;
        else if (strcmp(type_str, "blob")   == 0) obj_type = 3;
        else if (strcmp(type_str, "tag")    == 0) obj_type = 4;

        /* encode type+size as git pack varint:
         * first byte: (type << 4) | (size & 0xf), MSB set if more bytes
         * subsequent bytes: 7 bits of size, MSB set if more */
        unsigned char varint[16]; int vi = 0;
        size_t sz = obj_size;
        varint[vi] = (unsigned char)((obj_type << 4) | (sz & 0xf));
        sz >>= 4;
        while (sz > 0) {
            varint[vi++] |= 0x80;
            varint[vi] = (unsigned char)(sz & 0x7f);
            sz >>= 7;
        }
        vi++;
        PACK_WRITE(varint, vi);

        /* write raw zlib data (git pack stores zlib-compressed object data
         * without the loose object header, but for simplicity we recompress) */
        /* decompress full object */
        size_t full_cap = obj_size + 256;
        char *full = malloc(full_cap);
        z_stream zs2 = {0};
        inflateInit(&zs2);
        zs2.next_in  = (Bytef *)raw;
        zs2.avail_in = (uInt)raw_len;
        zs2.next_out = (Bytef *)full;
        zs2.avail_out = (uInt)full_cap;
        inflate(&zs2, Z_FINISH);
        size_t full_len = full_cap - zs2.avail_out;
        inflateEnd(&zs2);

        /* find the null byte separating header from data */
        char *nul = memchr(full, '\0', full_len);
        char *data_start = nul ? nul + 1 : full;
        size_t data_len  = nul ? (full_len - (size_t)(nul - full) - 1) : full_len;

        /* recompress just the data portion */
        size_t zdata_cap = data_len + 64;
        char *zdata = malloc(zdata_cap);
        z_stream zs3 = {0};
        deflateInit(&zs3, Z_DEFAULT_COMPRESSION);
        zs3.next_in  = (Bytef *)data_start;
        zs3.avail_in = (uInt)data_len;
        zs3.next_out = (Bytef *)zdata;
        zs3.avail_out = (uInt)zdata_cap;
        deflate(&zs3, Z_FINISH);
        size_t zdata_len = zdata_cap - zs3.avail_out;
        deflateEnd(&zs3);

        PACK_WRITE(zdata, zdata_len);

        free(zdata); free(full); free(raw);
    }

    /* pack checksum: SHA1 of pack data so far */
    hep_sha1 pack_sha;
    sha1_buf((uint8_t*)pack, pack_len, pack_sha);
    char pack_sha_hex[41]; sha1_to_hex(pack_sha, pack_sha_hex);
    /* convert hex to raw bytes for pack footer */
    unsigned char sha_bytes[20];
    for (int i = 0; i < 20; i++) {
        char b[3] = { pack_sha_hex[i*2], pack_sha_hex[i*2+1], 0 };
        sha_bytes[i] = (unsigned char)strtol(b, NULL, 16);
    }
    PACK_WRITE(sha_bytes, 20);

    /* send pack as side-band-64k data */
    /* side-band: 1=data, 2=progress, 3=error */
    size_t sent = 0;
    while (sent < pack_len) {
        size_t chunk = pack_len - sent;
        if (chunk > 65515) chunk = 65515; /* 65519 - 4 pktlen header - 1 band byte */
        /* pkt-line: 4 + 1 + chunk */
        char prefix[5];
        snprintf(prefix, sizeof(prefix), "%04x", (unsigned)(4 + 1 + chunk));
        http_write(res, prefix, 4);
        http_write(res, "\x01", 1); /* band 1 = data */
        http_write(res, pack + sent, chunk);
        sent += chunk;
    }
    pktline_flush(res);

    free(pack);
    for (int i = 0; i < nall; i++) free(all_objs[i]);
    if (all_objs) free(all_objs);
    for (int i = 0; i < nwants; i++) free(wants[i]);
    free(wants);

    http_flush(res);
}

/* ── receive-pack: accept pushed objects ────────────────────────────────── */
static void handle_receive_pack(http_request *req, http_response *res,
                                 const char *repo_root) {
    snprintf(res->content_type, sizeof(res->content_type),
             "application/x-git-receive-pack-result");

    if (!req->body || req->body_len < 4) {
        /* advertise refs (second GET step done earlier) — just ack empty push */
        pktline_flush(res);
        http_flush(res); return;
    }

    /* parse push commands: old-sha new-sha refname */
    size_t pos = 0;
    char line[256];
    char old_sha[41] = {0}, new_sha[41] = {0}, refname[256] = {0};
    int got_cmd = 0;

    while (1) {
        int r = parse_pktline(req->body, req->body_len, &pos, line, sizeof(line));
        if (r < 0 || line[0] == '\0') break;
        if (!got_cmd) {
            /* first non-null line has null-separated ref + capabilities */
            char *nul = memchr(line, '\0', r);
            int cmd_len = nul ? (int)(nul - line) : r;
            char cmd[256]; memcpy(cmd, line, cmd_len); cmd[cmd_len] = '\0';
            sscanf(cmd, "%40s %40s %255s", old_sha, new_sha, refname);
            got_cmd = 1;
        }
    }

    /* find where pack data starts — after pkt-line commands */
    /* pack starts with "PACK" signature */
    const char *pack_start = NULL;
    for (size_t i = pos; i + 4 <= req->body_len; i++) {
        if (memcmp(req->body + i, "PACK", 4) == 0) {
            pack_start = req->body + i;
            break;
        }
    }

    if (pack_start) {
        /* unpack objects from pack stream */
        const char *p = pack_start + 8; /* skip "PACK" + version */
        uint32_t nobjs_be;
        memcpy(&nobjs_be, p, 4); p += 4;
        uint32_t nobjs = ntohl(nobjs_be);

        for (uint32_t i = 0; i < nobjs; i++) {
            /* read type+size varint */
            unsigned char b = (unsigned char)*p++;
            int obj_type = (b >> 4) & 7;
            size_t obj_size = b & 0xf;
            int shift = 4;
            while (b & 0x80) {
                b = (unsigned char)*p++;
                obj_size |= (size_t)(b & 0x7f) << shift;
                shift += 7;
            }

            /* decompress object data */
            size_t out_cap = obj_size + 256;
            char *out = malloc(out_cap);
            z_stream zs = {0};
            inflateInit(&zs);
            zs.next_in  = (Bytef *)p;
            /* give it the rest of the pack — inflate stops when done */
            zs.avail_in = (uInt)(req->body_len - (size_t)(p - req->body));
            zs.next_out = (Bytef *)out;
            zs.avail_out = (uInt)out_cap;
            int ret = inflate(&zs, Z_SYNC_FLUSH);
            size_t consumed = (size_t)(req->body_len - (size_t)(p - req->body)) - zs.avail_in;
            size_t out_len = out_cap - zs.avail_out;
            inflateEnd(&zs);
            p += consumed;

            /* determine type string */
            const char *type_str = "blob";
            if      (obj_type == 1) type_str = "commit";
            else if (obj_type == 2) type_str = "tree";
            else if (obj_type == 4) type_str = "tag";

            /* build loose object: zlib(type SP size NUL data) */
            char obj_header[64];
            int hlen = snprintf(obj_header, sizeof(obj_header),
                                "%s %zu", type_str, obj_size);

            /* compute sha1 of header+NUL+data */
            sha1_ctx ctx; sha1_init(&ctx);
            sha1_update(&ctx, (uint8_t*)obj_header, hlen + 1); /* include NUL */
            sha1_update(&ctx, (uint8_t*)out, out_len);
            hep_sha1 sha; sha1_final(&ctx, sha);
            char hex[41]; sha1_to_hex(sha, hex);

            /* write to object store */
            char obj_dir[HEP_PATH_MAX], obj_path[HEP_PATH_MAX];
            snprintf(obj_dir,  sizeof(obj_dir),  "%s/.hep/objects/%.2s", repo_root, hex);
            snprintf(obj_path, sizeof(obj_path), "%s/%s", obj_dir, hex + 2);

            struct stat st;
            if (stat(obj_path, &st) != 0) { /* don't overwrite */
                mkdir(obj_dir, 0755);

                /* recompress with header */
                size_t total_len = hlen + 1 + out_len;
                char *total = malloc(total_len);
                memcpy(total, obj_header, hlen);
                total[hlen] = '\0';
                memcpy(total + hlen + 1, out, out_len);

                size_t zout_cap = total_len + 64;
                char *zout = malloc(zout_cap);
                z_stream zs2 = {0};
                deflateInit(&zs2, Z_DEFAULT_COMPRESSION);
                zs2.next_in  = (Bytef *)total;
                zs2.avail_in = (uInt)total_len;
                zs2.next_out = (Bytef *)zout;
                zs2.avail_out = (uInt)zout_cap;
                deflate(&zs2, Z_FINISH);
                size_t zout_len = zout_cap - zs2.avail_out;
                deflateEnd(&zs2);

                FILE *of = fopen(obj_path, "wb");
                if (of) { fwrite(zout, 1, zout_len, of); fclose(of); }

                free(zout); free(total);
            }
            free(out);
            if (ret == Z_STREAM_ERROR) break;
        }
    }

    /* update ref */
    if (refname[0] && new_sha[0]) {
        char ref_path[HEP_PATH_MAX];
        /* strip refs/heads/ prefix for path */
        const char *ref_short = refname;
        if (strncmp(ref_short, "refs/heads/", 11) == 0)
            ref_short += 11;
        else if (strncmp(ref_short, "refs/tags/", 10) == 0)
            ref_short += 10;

        if (strncmp(refname, "refs/tags/", 10) == 0)
            snprintf(ref_path, sizeof(ref_path),
                     "%s/.hep/refs/tags/%s", repo_root, ref_short);
        else
            snprintf(ref_path, sizeof(ref_path),
                     "%s/.hep/refs/heads/%s", repo_root, ref_short);

        /* mkdir parents */
        char dir[HEP_PATH_MAX]; strncpy(dir, ref_path, sizeof(dir)-1);
        char *slash = strrchr(dir, '/');
        if (slash) { *slash = '\0'; mkdir(dir, 0755); }

        FILE *rf = fopen(ref_path, "w");
        if (rf) { fprintf(rf, "%s\n", new_sha); fclose(rf); }

        /* update HEAD if this is the current branch */
        char head_path[HEP_PATH_MAX];
        snprintf(head_path, sizeof(head_path), "%s/.hep/HEAD", repo_root);
        FILE *hf = fopen(head_path, "r");
        if (hf) {
            char head_line[256]; fgets(head_line, sizeof(head_line), hf);
            fclose(hf);
            if (strncmp(head_line, "ref: ", 5) == 0) {
                char head_ref[256]; sscanf(head_line+5, "%255s", head_ref);
                if (strcmp(head_ref, refname) == 0) {
                    /* update HEAD indirectly via the ref already updated */
                }
            }
        }
    }

    /* report success */
    pktline_writef(res, "unpack ok\n");
    if (refname[0])
        pktline_writef(res, "ok %s\n", refname);
    pktline_flush(res);
    http_flush(res);
}

/* ── main router ─────────────────────────────────────────────────────────── */
void git_http_handle(http_request *req, http_response *res,
                     const char *repo_root) {
    /* route based on path suffix */
    const char *path = req->path;

    if (strstr(path, "/info/refs")) {
        handle_info_refs(req, res, repo_root);
        return;
    }
    if (strstr(path, "/git-upload-pack")) {
        handle_upload_pack(req, res, repo_root);
        return;
    }
    if (strstr(path, "/git-receive-pack")) {
        handle_receive_pack(req, res, repo_root);
        return;
    }

    res->status = 404;
    http_writef(res, "not found: %s\n", path);
    http_flush(res);
}
