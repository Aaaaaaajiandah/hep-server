#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <time.h>

#include "http.h"
#include "git_http.h"
#include "auth.h"
#include "repo.h"
#include "core/types.h"
#include <zlib.h>

#define DEFAULT_PORT     7070
#define DEFAULT_REPO_DIR "./repos"
#define SERVER_META_DIR  ".hep-server"
#define MAX_PATH         2048

/* ── global config ──────────────────────────────────────────────────────── */
static int   g_port        = DEFAULT_PORT;
static char  g_repo_dir[MAX_PATH] = DEFAULT_REPO_DIR;
static char  g_server_root[MAX_PATH] = SERVER_META_DIR;
static int   g_public      = 0;   /* 0 = auth required, 1 = public read */
static int   g_verbose     = 0;

/* ── logging ──────────────────────────────────────────────────────────────*/
static void log_req(const char *method, const char *path, int status,
                    const char *user) {
    time_t t = time(NULL);
    char ts[32]; strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&t));
    printf("[%s] %s %s -> %d %s\n", ts, method,
           path, status, user[0] ? user : "-");
    fflush(stdout);
}

/* ── resolve repo path from URL ─────────────────────────────────────────── */
/* URL format: /<reponame>[.git][/...] → g_repo_dir/<reponame> */
static int resolve_repo(const char *url_path, char *repo_root, int max) {
    const char *p = url_path;
    if (*p == '/') p++;

    /* extract repo name — up to next / or end, strip .git suffix */
    char name[256] = {0};
    int i = 0;
    while (*p && *p != '/' && i < 255)
        name[i++] = *p++;
    name[i] = '\0';

    /* strip .git suffix */
    int nlen = (int)strlen(name);
    if (nlen > 4 && strcmp(name + nlen - 4, ".git") == 0)
        name[nlen - 4] = '\0';

    if (!name[0]) return -1;

    snprintf(repo_root, max, "%s/%s", g_repo_dir, name);

    char hep_dir[MAX_PATH];
    snprintf(hep_dir, sizeof(hep_dir), "%s/.hep", repo_root);
    struct stat st;
    if (stat(hep_dir, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
    return 0;
}

/* ── web UI: repo list ───────────────────────────────────────────────────── */
static void handle_web_root(http_response *res) {
    strcpy(res->content_type, "text/html");
    http_writef(res,
        "<!DOCTYPE html><html><head>"
        "<title>hep server</title>"
        "<style>"
        "body{font-family:monospace;background:#0d1117;color:#c9d1d9;padding:2em;}"
        "h1{color:#58a6ff;}a{color:#58a6ff;}"
        "table{border-collapse:collapse;width:100%%;}"
        "td,th{padding:8px 12px;border-bottom:1px solid #21262d;text-align:left;}"
        "th{color:#8b949e;font-weight:normal;}"
        ".tag{background:#1f6feb;padding:2px 8px;border-radius:10px;font-size:0.8em;}"
        "</style></head><body>"
        "<h1>⚡ hep server</h1>"
        "<p>version control. compact ecosystem.</p>"
        "<table><tr><th>repository</th><th>last commit</th><th>clone</th></tr>\n"
    );

    DIR *d = opendir(g_repo_dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            if (de->d_name[0] == '.') continue;
            char repo_path[MAX_PATH];
            snprintf(repo_path, sizeof(repo_path), "%s/%s", g_repo_dir, de->d_name);
            char hep_dir[MAX_PATH];
            snprintf(hep_dir, sizeof(hep_dir), "%s/.hep", repo_path);
            struct stat st;
            if (stat(hep_dir, &st) != 0) continue;

            /* get last commit message */
            char head_path[MAX_PATH];
            snprintf(head_path, sizeof(head_path), "%s/HEAD", hep_dir);
            char last_msg[128] = "no commits";
            char last_date[32] = "";
            FILE *hf = fopen(head_path, "r");
            if (hf) {
                char line[256]; fgets(line, sizeof(line), hf); fclose(hf);
                char hex[41] = {0};
                if (strncmp(line, "ref: ", 5) == 0) {
                    char ref[256]; sscanf(line+5, "%255s", ref);
                    char rpath[MAX_PATH];
                    snprintf(rpath, sizeof(rpath), "%s/.hep/%s", repo_path, ref);
                    FILE *rf = fopen(rpath, "r");
                    if (rf) { fscanf(rf, "%40s", hex); fclose(rf); }
                } else sscanf(line, "%40s", hex);

                if (hex[0]) {
                    /* read commit — need to chdir to repo */
                    char old_cwd[MAX_PATH]; getcwd(old_cwd, sizeof(old_cwd));
                    chdir(repo_path);
                    /* read commit object directly */
                    char obj_path[MAX_PATH];
                    snprintf(obj_path, sizeof(obj_path),
                             ".hep/objects/%.2s/%s", hex, hex+2);
                    FILE *of = fopen(obj_path, "rb");
                    if (of) {
                        fseek(of, 0, SEEK_END); long sz = ftell(of); rewind(of);
                        char *raw = malloc(sz);
                        fread(raw, 1, sz, of); fclose(of);
                        /* decompress */
                        char dbuf[4096] = {0};
                        z_stream zs = {0};
                        inflateInit(&zs);
                        zs.next_in  = (Bytef*)raw;
                        zs.avail_in = (uInt)sz;
                        zs.next_out = (Bytef*)dbuf;
                        zs.avail_out = sizeof(dbuf)-1;
                        inflate(&zs, Z_SYNC_FLUSH);
                        inflateEnd(&zs);
                        free(raw);
                        /* parse commit: find blank line before message */
                        char *msg_start = strstr(dbuf, "\n\n");
                        if (msg_start) {
                            msg_start += 2;
                            char *nl = strchr(msg_start, '\n');
                            if (nl) *nl = '\0';
                            strncpy(last_msg, msg_start, 127);
                        }
                        /* parse committer time */
                        char *ct = strstr(dbuf, "committer ");
                        if (!ct) ct = strstr(dbuf, "author ");
                        if (ct) {
                            char *ts = strrchr(ct, '>');
                            if (ts) {
                                long epoch; sscanf(ts+2, "%ld", &epoch);
                                time_t t = (time_t)epoch;
                                strftime(last_date, sizeof(last_date),
                                         "%Y-%m-%d", localtime(&t));
                            }
                        }
                    }
                    chdir(old_cwd);
                }
            }

            http_writef(res,
                "<tr><td><a href=\"/%s\">%s</a></td>"
                "<td>%s <span style='color:#8b949e'>%s</span></td>"
                "<td><code>hep stl http://HOST:%d/%s</code></td></tr>\n",
                de->d_name, de->d_name,
                last_date, last_msg,
                g_port, de->d_name);
        }
        closedir(d);
    }

    http_writef(res, "</table>"
        "<br><p style='color:#8b949e'>api: "
        "<a href='/api/repos'>GET /api/repos</a> · "
        "POST /api/repos · "
        "DELETE /api/repos/:name</p>"
        "</body></html>\n");
    http_flush(res);
}

/* ── web UI: single repo view ───────────────────────────────────────────── */
static void handle_web_repo(http_response *res, const char *repo_name,
                             const char *repo_root) {
    strcpy(res->content_type, "text/html");

    /* collect commits */
    char head_hex[41] = {0};
    char head_path[MAX_PATH];
    snprintf(head_path, sizeof(head_path), "%s/.hep/HEAD", repo_root);
    FILE *hf = fopen(head_path, "r");
    if (hf) {
        char line[256]; fgets(line, sizeof(line), hf); fclose(hf);
        if (strncmp(line, "ref: ", 5) == 0) {
            char ref[256]; sscanf(line+5, "%255s", ref);
            char rpath[MAX_PATH];
            snprintf(rpath, sizeof(rpath), "%s/.hep/%s", repo_root, ref);
            FILE *rf = fopen(rpath, "r");
            if (rf) { fscanf(rf, "%40s", head_hex); fclose(rf); }
        } else sscanf(line, "%40s", head_hex);
    }

    http_writef(res,
        "<!DOCTYPE html><html><head>"
        "<title>%s — hep</title>"
        "<style>"
        "body{font-family:monospace;background:#0d1117;color:#c9d1d9;padding:2em;}"
        "h1,h2{color:#58a6ff;}a{color:#58a6ff;text-decoration:none;}"
        ".commit{padding:12px;border-bottom:1px solid #21262d;}"
        ".sha{color:#8b949e;font-size:0.85em;}"
        ".date{color:#8b949e;float:right;}"
        ".box{background:#161b22;padding:1em;border-radius:6px;margin:1em 0;}"
        "code{background:#161b22;padding:2px 6px;border-radius:3px;}"
        "</style></head><body>"
        "<p><a href='/'>← all repos</a></p>"
        "<h1>%s</h1>"
        "<div class='box'>"
        "<strong>clone:</strong> "
        "<code>hep stl http://HOST:%d/%s</code><br>"
        "<strong>clone with git:</strong> "
        "<code>git clone http://HOST:%d/%s.git</code>"
        "</div>"
        "<h2>commits</h2>\n",
        repo_name, repo_name,
        g_port, repo_name,
        g_port, repo_name
    );

    /* walk commit history */
    char hex[41]; strncpy(hex, head_hex, 41);
    int shown = 0;
    char old_cwd[MAX_PATH]; getcwd(old_cwd, sizeof(old_cwd));
    chdir(repo_root);

    while (hex[0] && shown < 50) {
        char obj_path[MAX_PATH];
        snprintf(obj_path, sizeof(obj_path),
                 ".hep/objects/%.2s/%s", hex, hex+2);
        FILE *of = fopen(obj_path, "rb");
        if (!of) break;
        fseek(of, 0, SEEK_END); long sz = ftell(of); rewind(of);
        char *raw = malloc(sz);
        fread(raw, 1, sz, of); fclose(of);

        char dbuf[8192] = {0};
        z_stream zs = {0};
        inflateInit(&zs);
        zs.next_in  = (Bytef*)raw;
        zs.avail_in = (uInt)sz;
        zs.next_out = (Bytef*)dbuf;
        zs.avail_out = sizeof(dbuf)-1;
        inflate(&zs, Z_SYNC_FLUSH);
        inflateEnd(&zs);
        free(raw);

        /* parse author */
        char author[128] = "unknown";
        char *al = strstr(dbuf, "\nauthor ");
        if (al) {
            al += 8; char *nl = strchr(al, '<');
            if (nl) { int len = (int)(nl-al)-1; if(len>0&&len<127){
                memcpy(author, al, len); author[len]='\0'; }}
        }
        /* parse date */
        char date_str[32] = "";
        char *ct = strstr(dbuf, "committer ");
        if (!ct) ct = strstr(dbuf, "\nauthor ");
        if (ct) {
            char *ts = strrchr(ct, '>');
            if (ts) {
                long epoch; sscanf(ts+2, "%ld", &epoch);
                time_t t = (time_t)epoch;
                strftime(date_str, sizeof(date_str), "%Y-%m-%d %H:%M", localtime(&t));
            }
        }
        /* parse message */
        char msg[256] = "";
        char *ms = strstr(dbuf, "\n\n");
        if (ms) {
            ms += 2; char *nl = strchr(ms, '\n');
            int mlen = nl ? (int)(nl-ms) : (int)strlen(ms);
            if (mlen > 255) mlen = 255;
            memcpy(msg, ms, mlen); msg[mlen] = '\0';
        }
        /* parse parent */
        char next_hex[41] = {0};
        char *pl = strstr(dbuf, "\nparent ");
        if (pl) sscanf(pl+8, "%40s", next_hex);

        char sh[8]; memcpy(sh, hex, 7); sh[7]='\0';
        http_writef(res,
            "<div class='commit'>"
            "<strong>%s</strong>"
            "<span class='date'>%s</span><br>"
            "<span class='sha'>%s · %s</span>"
            "</div>\n",
            msg[0] ? msg : "(no message)",
            date_str, sh, author);

        strncpy(hex, next_hex, 41);
        shown++;
    }
    chdir(old_cwd);

    if (shown == 0)
        http_writef(res, "<p style='color:#8b949e'>no commits yet</p>");

    http_writef(res, "</body></html>\n");
    http_flush(res);
}

/* ── JSON API ────────────────────────────────────────────────────────────── */
static void handle_api_repos_list(http_response *res) {
    strcpy(res->content_type, "application/json");
    http_writef(res, "[");
    DIR *d = opendir(g_repo_dir);
    int first = 1;
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            if (de->d_name[0] == '.') continue;
            char hep_dir[MAX_PATH];
            snprintf(hep_dir, sizeof(hep_dir), "%s/%s/.hep",
                     g_repo_dir, de->d_name);
            struct stat st;
            if (stat(hep_dir, &st) != 0) continue;
            if (!first) http_writef(res, ",");
            http_writef(res, "{\"name\":\"%s\",\"clone_url\":\"http://HOST:%d/%s\"}",
                        de->d_name, g_port, de->d_name);
            first = 0;
        }
        closedir(d);
    }
    http_writef(res, "]\n");
    http_flush(res);
}

static void handle_api_repo_create(http_request *req, http_response *res) {
    /* expect JSON: {"name":"reponame"} */
    const char *body = req->body ? req->body : "";
    char name[256] = {0};
    char *np = strstr(body, "\"name\"");
    if (np) {
        np = strchr(np, ':');
        if (np) {
            np++; while (*np == ' ' || *np == '"') np++;
            int i = 0;
            while (*np && *np != '"' && i < 255) name[i++] = *np++;
            name[i] = '\0';
        }
    }
    if (!name[0]) {
        res->status = 400;
        strcpy(res->content_type, "application/json");
        http_writef(res, "{\"error\":\"name required\"}\n");
        http_flush(res); return;
    }

    /* validate name */
    for (int i = 0; name[i]; i++) {
        char c = name[i];
        if (!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
              c=='-'||c=='_'||c=='.')) {
            res->status = 400;
            strcpy(res->content_type, "application/json");
            http_writef(res, "{\"error\":\"invalid name\"}\n");
            http_flush(res); return;
        }
    }

    char repo_path[MAX_PATH];
    snprintf(repo_path, sizeof(repo_path), "%s/%s", g_repo_dir, name);

    struct stat st;
    if (stat(repo_path, &st) == 0) {
        res->status = 400;
        strcpy(res->content_type, "application/json");
        http_writef(res, "{\"error\":\"repo already exists\"}\n");
        http_flush(res); return;
    }

    /* init the hep repo */
    mkdir(repo_path, 0755);
    char old_cwd[MAX_PATH]; getcwd(old_cwd, sizeof(old_cwd));
    chdir(repo_path);

    /* create .hep structure */
    mkdir(".hep", 0755);
    mkdir(".hep/objects", 0755);
    mkdir(".hep/refs", 0755);
    mkdir(".hep/refs/heads", 0755);
    mkdir(".hep/refs/tags", 0755);
    mkdir(".hep/stash", 0755);
    FILE *hf = fopen(".hep/HEAD", "w");
    if (hf) { fprintf(hf, "ref: refs/heads/main\n"); fclose(hf); }
    FILE *cf = fopen(".hep/config", "w");
    if (cf) { fprintf(cf, "\trepository = %s\n", name); fclose(cf); }

    chdir(old_cwd);

    res->status = 201;
    strcpy(res->content_type, "application/json");
    http_writef(res,
        "{\"name\":\"%s\","
        "\"clone_url\":\"http://HOST:%d/%s\","
        "\"git_clone_url\":\"http://HOST:%d/%s.git\"}\n",
        name, g_port, name, g_port, name);
    http_flush(res);

    if (g_verbose) printf("created repo: %s\n", name);
}

static void handle_api_repo_delete(http_request *req, http_response *res,
                                   const char *name) {
    (void)req;
    char repo_path[MAX_PATH];
    snprintf(repo_path, sizeof(repo_path), "%s/%s", g_repo_dir, name);
    struct stat st;
    if (stat(repo_path, &st) != 0) {
        res->status = 404;
        strcpy(res->content_type, "application/json");
        http_writef(res, "{\"error\":\"not found\"}\n");
        http_flush(res); return;
    }

    /* rm -rf repo_path */
    char cmd[MAX_PATH * 2];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", repo_path);
    system(cmd);

    strcpy(res->content_type, "application/json");
    http_writef(res, "{\"deleted\":\"%s\"}\n", name);
    http_flush(res);
    if (g_verbose) printf("deleted repo: %s\n", name);
}

/* ── connection handler ──────────────────────────────────────────────────── */
static void handle_connection(int fd) {
    http_request  req;
    http_response res;
    http_response_init(&res, fd);

    if (http_parse(fd, &req) != 0) {
        close(fd); return;
    }

    const char *path = req.path;
    char username[256] = {0};

    /* check auth unless public read and GET */
    int authed = auth_check(&req, g_server_root, username);
    int need_auth = !g_public;
    /* writes always need auth even in public mode — except repo create via API */
    if (g_public && req.method == HTTP_METHOD_POST) {
        /* allow unauthenticated POST to /api/repos only if --public */
        if (strcmp(path, "/api/repos") != 0)
            need_auth = 1;
    }
    if (need_auth && !authed) {
        auth_challenge(&res, "hep server");
        log_req(req.method == HTTP_METHOD_GET ? "GET" : "POST",
                path, 401, "");
        goto done;
    }

    /* route */

    /* web root */
    if (strcmp(path, "/") == 0 && req.method == HTTP_METHOD_GET) {
        handle_web_root(&res);
        goto done;
    }

    /* API routes */
    if (strcmp(path, "/api/repos") == 0) {
        if (req.method == HTTP_METHOD_GET) {
            handle_api_repos_list(&res);
        } else if (req.method == HTTP_METHOD_POST) {
            handle_api_repo_create(&req, &res);
        }
        goto done;
    }

    /* DELETE /api/repos/:name */
    if (strncmp(path, "/api/repos/", 11) == 0 &&
        req.method == HTTP_METHOD_POST) {
        /* use POST with {"action":"delete"} since we don't parse DELETE */
        const char *name = path + 11;
        if (req.body && strstr(req.body, "\"action\":\"delete\""))
            handle_api_repo_delete(&req, &res, name);
        else
            handle_api_repo_create(&req, &res);
        goto done;
    }

    /* git smart HTTP or web UI for a repo */
    {
        char repo_root[MAX_PATH];
        if (resolve_repo(path, repo_root, sizeof(repo_root)) == 0) {
            /* is it a git protocol request? */
            if (strstr(path, "/info/refs") ||
                strstr(path, "/git-upload-pack") ||
                strstr(path, "/git-receive-pack")) {
                git_http_handle(&req, &res, repo_root);
            } else {
                /* web UI for this repo */
                const char *p = path + 1;
                while (*p && *p != '/') p++;
                char repo_name[256] = {0};
                int nlen = (int)(p - (path+1));
                if (nlen > 255) nlen = 255;
                memcpy(repo_name, path+1, nlen);
                /* strip .git */
                if (nlen > 4 && strcmp(repo_name+nlen-4, ".git")==0)
                    repo_name[nlen-4]='\0';
                handle_web_repo(&res, repo_name, repo_root);
            }
            goto done;
        }
    }

    /* 404 */
    res.status = 404;
    http_writef(&res, "not found: %s\n", path);
    http_flush(&res);

done:
    log_req(req.method == HTTP_METHOD_GET ? "GET" : "POST",
            path, res.status, username);
    http_request_free(&req);
    http_response_free(&res);
    close(fd);
}

/* ── main ────────────────────────────────────────────────────────────────── */
static void usage(void) {
    printf(
        "hep-server — hep version control server\n\n"
        "usage: hep-server [options]\n\n"
        "options:\n"
        "  -p <port>       port to listen on (default: %d)\n"
        "  -d <dir>        directory to serve repos from (default: %s)\n"
        "  -s <dir>        server metadata dir (default: %s)\n"
        "  --public        allow unauthenticated reads\n"
        "  -v              verbose logging\n"
        "  --add-user <user> <pass>    add a user\n"
        "  --add-token <token> <user>  add an auth token\n"
        "  --create <name>             create a repo and exit\n"
        "  -h              this help\n\n"
        "examples:\n"
        "  hep-server -p 8080 -d /srv/repos --public\n"
        "  hep-server --add-user alice hunter2\n"
        "  hep-server --create myproject\n\n"
        "clone from hep:  hep stl http://HOST:%d/reponame\n"
        "clone from git:  git clone http://HOST:%d/reponame.git\n",
        DEFAULT_PORT, DEFAULT_REPO_DIR, SERVER_META_DIR,
        DEFAULT_PORT, DEFAULT_PORT
    );
}

int main(int argc, char **argv) {
    /* parse args */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0 && i+1 < argc)
            g_port = atoi(argv[++i]);
        else if (strcmp(argv[i], "-d") == 0 && i+1 < argc)
            strncpy(g_repo_dir, argv[++i], MAX_PATH-1);
        else if (strcmp(argv[i], "-s") == 0 && i+1 < argc)
            strncpy(g_server_root, argv[++i], MAX_PATH-1);
        else if (strcmp(argv[i], "--public") == 0)
            g_public = 1;
        else if (strcmp(argv[i], "-v") == 0)
            g_verbose = 1;
        else if (strcmp(argv[i], "-h") == 0 ||
                 strcmp(argv[i], "--help") == 0) {
            usage(); return 0;
        }
        else if (strcmp(argv[i], "--add-user") == 0 && i+2 < argc) {
            mkdir(g_server_root, 0755);
            auth_add_user(g_server_root, argv[i+1], argv[i+2]);
            printf("added user: %s\n", argv[i+1]);
            return 0;
        }
        else if (strcmp(argv[i], "--add-token") == 0 && i+2 < argc) {
            mkdir(g_server_root, 0755);
            auth_add_token(g_server_root, argv[i+1], argv[i+2]);
            printf("added token for user: %s\n", argv[i+2]);
            return 0;
        }
        else if (strcmp(argv[i], "--create") == 0 && i+1 < argc) {
            const char *name = argv[++i];
            mkdir(g_repo_dir, 0755);
            char repo_path[MAX_PATH];
            snprintf(repo_path, sizeof(repo_path), "%s/%s", g_repo_dir, name);
            mkdir(repo_path, 0755);
            char old_cwd[MAX_PATH]; getcwd(old_cwd, sizeof(old_cwd));
            chdir(repo_path);
            mkdir(".hep", 0755); mkdir(".hep/objects", 0755);
            mkdir(".hep/refs", 0755); mkdir(".hep/refs/heads", 0755);
            mkdir(".hep/refs/tags", 0755); mkdir(".hep/stash", 0755);
            FILE *hf = fopen(".hep/HEAD", "w");
            if (hf) { fprintf(hf, "ref: refs/heads/main\n"); fclose(hf); }
            FILE *cf = fopen(".hep/config", "w");
            if (cf) { fprintf(cf, "\trepository = %s\n", name); fclose(cf); }
            chdir(old_cwd);
            printf("created repo '%s' in %s\n", name, g_repo_dir);
            return 0;
        }
    }

    /* create dirs */
    mkdir(g_repo_dir, 0755);
    mkdir(g_server_root, 0755);

    /* TCP socket */
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }

    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(g_port);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); return 1;
    }
    if (listen(srv, 64) < 0) {
        perror("listen"); return 1;
    }

    /* ignore SIGCHLD to auto-reap, SIGPIPE to survive broken connections */
    signal(SIGCHLD, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    printf("hep-server listening on :%d\n", g_port);
    printf("repos:  %s\n", g_repo_dir);
    printf("auth:   %s\n", g_public ? "public read, auth for write" : "auth required");
    printf("web UI: http://localhost:%d/\n\n", g_port);
    fflush(stdout);

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int fd = accept(srv, (struct sockaddr *)&client_addr, &client_len);
        if (fd < 0) continue;

        /* fork per connection */
        pid_t pid = fork();
        if (pid == 0) {
            /* child */
            close(srv);
            handle_connection(fd);
            exit(0);
        } else if (pid > 0) {
            /* parent */
            close(fd);
        } else {
            /* fork failed — handle inline */
            handle_connection(fd);
        }
    }

    return 0;
}
