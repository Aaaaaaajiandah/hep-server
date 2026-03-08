# hep-server

the server layer of the hep ecosystem. run it and your repos are accessible
via browser, hep CLI, and standard git clients — all from one C binary.

## build

```sh
gcc -O2 -Isrc \
  src/main.c src/http.c src/git_http.c src/auth.c \
  src/repo.c src/refs.c src/index.c src/util.c \
  src/core/sha1.c src/core/zlib_utils.c \
  src/core/odb.c src/core/blob.c src/core/tree.c src/core/commit.c \
  -lz -o hep-server
```

requires: zlib (`apt install zlib1g-dev`)

## quickstart

```sh
# create a repo
./hep-server --create myproject

# start the server (public read, auth required for writes)
./hep-server -p 7070 -d ./repos --public

# add a user for write access
./hep-server --add-user alice hunter2

# add a token (for CI/scripts)
./hep-server --add-token mytoken alice
```

## clone

```sh
# from hep
hep stl http://localhost:7070/myproject

# from git (full compatibility)
git clone http://localhost:7070/myproject.git
```

## options

| flag | default | does |
|---|---|---|
| `-p <port>` | 7070 | port to listen on |
| `-d <dir>` | ./repos | directory containing repos |
| `-s <dir>` | .hep-server | server metadata (users, tokens) |
| `--public` | off | allow unauthenticated reads |
| `-v` | off | verbose request logging |

## API

| endpoint | method | does |
|---|---|---|
| `/` | GET | web UI — repo list |
| `/<repo>` | GET | web UI — repo detail, commit history |
| `/api/repos` | GET | JSON list of repos |
| `/api/repos` | POST `{"name":"x"}` | create a repo |
| `/<repo>.git/info/refs` | GET | git smart HTTP refs |
| `/<repo>.git/git-upload-pack` | POST | git clone/fetch |
| `/<repo>.git/git-receive-pack` | POST | git push |

## auth

two methods:

**basic auth** (username:password)
```sh
git clone http://alice:hunter2@localhost:7070/myproject.git
hep stl http://alice:hunter2@localhost:7070/myproject
```

**bearer token** (for CI)
```sh
curl -H "Authorization: Bearer mytoken" http://localhost:7070/api/repos
```

## the hep ecosystem

```
hep           version control CLI   (you have this)
hep-server    repo server + web UI  (this)
hep-ci        CI runner             (existing)
hep-forge     code review + issues  (existing)
```

one C codebase. no runtime. no docker. no kubernetes.
