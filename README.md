# Docksmith

A simplified Docker-like build and runtime system built entirely from scratch in **C++17** — no Docker, runc, or containerd involved.

---

## Platform Requirement

**Requires Linux.** The container isolation uses Linux-only kernel primitives
(`clone`, `pivot_root`, mount namespaces). On macOS or Windows, run inside a
Linux VM (UTM, Parallels, VirtualBox, or WSL2).

---

## What It Builds

### 1. Build System
Reads a `Docksmithfile` with six instructions (`FROM`, `WORKDIR`, `ENV`, `COPY`,
`RUN`, `CMD`). Each `COPY` and `RUN` produces an immutable delta layer — a
content-addressed tar file stored under `~/.docksmith/layers/`. The final image
is a JSON manifest in `~/.docksmith/images/`.

### 2. Deterministic Build Cache
Before every `COPY`/`RUN`, a SHA-256 cache key is derived from:
- Previous layer digest (or base image manifest digest for the first layer-producing step)
- Full instruction text as written in the Docksmithfile
- Current `WORKDIR` value at the time the instruction executes
- All accumulated `ENV` pairs, serialised in lexicographically sorted key order
- For `COPY` only: SHA-256 of each source file's raw bytes, in sorted path order

A hit prints `[CACHE HIT]` and reuses the stored layer. A miss executes, stores,
and prints `[CACHE MISS]`. Any miss cascades all downstream steps. Builds are
byte-for-byte reproducible: tar entries are sorted and all timestamps zeroed.

### 3. Container Runtime
Extracts layers in order into a temp directory, isolates a process using Linux
namespaces (`CLONE_NEWNS + CLONE_NEWPID + CLONE_NEWUTS + CLONE_NEWUSER`) and
`pivot_root`. The same isolation primitive is used for both `RUN` during builds
and `docksmith run`. Files written inside a container never appear on the host.

---

## Prerequisites

```bash
# Debian / Ubuntu
sudo apt install build-essential curl

# Check whether unprivileged user namespaces are enabled (needed for rootless)
sysctl kernel.unprivileged_userns_clone    # should print 1

# Enable if needed
sudo sysctl -w kernel.unprivileged_userns_clone=1

# Alternatively, run docksmith as root — no sysctl change required
sudo ./docksmith build ...
```

---

## Quick Start

```bash
# 1. One-time setup: build the binary and import the Alpine base image
chmod +x setup.sh
./setup.sh

# 2. Cold build (all CACHE MISS)
cd sample
../docksmith build -t myapp:latest .

# 3. Warm rebuild (all CACHE HIT, near-instant)
../docksmith build -t myapp:latest .

# 4. Run
../docksmith run myapp:latest

# 5. Override an environment variable
../docksmith run -e GREETING=Howdy myapp:latest
```

---

## State Layout

```
~/.docksmith/
├── images/     one JSON manifest per image    <name>_<tag>.json
├── layers/     content-addressed tar files    <sha256hex>.tar
└── cache/      cache key -> digest index      <sha256hex>
```

---

## CLI Reference

| Command | Description |
|---|---|
| `docksmith build -t name:tag [--no-cache] <ctx>` | Build from `Docksmithfile` in `<ctx>` |
| `docksmith images` | List all images: Name, Tag, ID (12-char), Created |
| `docksmith rmi name:tag` | Remove image manifest and all its layer files |
| `docksmith run [-e K=V]... name:tag [cmd...]` | Run container, block until exit |
| `docksmith import name:tag <tar>` | Import a base image from `.tar` or `.tar.gz` |

---

## Docksmithfile Instructions

All six required instructions are implemented. Any unrecognised instruction
fails immediately with a clear error message and the line number.

| Instruction | Produces layer | Behaviour |
|---|---|---|
| `FROM image[:tag]` | No | Loads base image layers; fails if not in local store |
| `WORKDIR /path` | No | Sets CWD for subsequent instructions; creates dir silently if missing |
| `ENV KEY=VALUE` | No | Stored in image config; injected into RUN and container env |
| `COPY src... dest` | **Yes** | Copies from build context; supports `*` and `**` globs |
| `RUN command` | **Yes** | Executes inside assembled image filesystem using isolation |
| `CMD ["exec","arg"]` | No | Default container command; JSON array form required |

---

## Full Demo Walkthrough

```bash
cd sample
DS=../docksmith
```

### Step 1 — Cold build (all `[CACHE MISS]`)
```bash
$DS build -t myapp:latest .
```
Expected output:
```
Step 1/7 : FROM alpine:3.18
Step 2/7 : WORKDIR /app
Step 3/7 : ENV GREETING=Hello
Step 4/7 : ENV APP_VERSION=1.0
Step 5/7 : COPY . /app [CACHE MISS] 0.01s
Step 6/7 : RUN chmod +x /app/app.sh && echo "Build complete" > /app/built_at.txt [CACHE MISS] 0.12s
Step 7/7 : CMD ["/bin/sh", "/app/app.sh"]
Successfully built sha256:8160603083ea myapp:latest (0.13s)
```

### Step 2 — Warm rebuild (all `[CACHE HIT]`, identical digest)
```bash
$DS build -t myapp:latest .
```
Every layer-producing step shows `[CACHE HIT]`. The digest is identical to step 1
because the `created` timestamp is preserved on full-cache-hit rebuilds.

### Step 3 — Partial cache invalidation
```bash
echo "feature_c=enabled" >> config.txt
$DS build -t myapp:latest .
```
`COPY` and `RUN` both show `[CACHE MISS]` (cascade). Steps above the changed
file (`FROM`, `WORKDIR`, `ENV`) are non-layer-producing so show no cache status.

### Step 4 — List images
```bash
$DS images
```
```
NAME                     TAG          ID             CREATED
myapp                    latest       a8784184ec28   2024-01-15T10:30:00Z
alpine                   3.18         ad5e79097b65   2024-01-15T10:28:00Z
```

### Step 5 — Run container
```bash
$DS run myapp:latest
```
```
========================================
  Docksmith Sample App
========================================

Hello, World!

App version : 1.0
Working dir : /app

--- config.txt ---
feature_a=enabled
...

Container exited with code 0
```

### Step 6 — ENV override
```bash
$DS run -e GREETING=Howdy myapp:latest
# Output: Howdy, World!

$DS run -e GREETING=Bonjour -e APP_VERSION=2.0 myapp:latest
# Output: Bonjour, World! / App version : 2.0
```

### Step 7 — Isolation verification (PASS/FAIL)
The sample app writes `/tmp/isolation_test_<PID>` inside the container.
After the container exits, that file must not exist on the host.

```bash
$DS run myapp:latest > /dev/null
ls /tmp/isolation_test_* 2>/dev/null && echo FAIL || echo PASS
# Expected: PASS
```

### Step 8 — Remove image
```bash
$DS rmi myapp:latest
$DS images                   # myapp gone; alpine still listed
ls ~/.docksmith/layers/      # myapp layer files are deleted
```

---

## Architecture

### Container Isolation

`run_in_container()` calls `clone()` with:
```
CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWUSER | SIGCHLD
```

Inside the child:
1. Block on sync pipe until parent writes `uid_map` / `gid_map`
   (maps container UID 0 to the host's real UID — no root required)
2. Bind-mount `rootfs` onto itself (`MS_BIND | MS_REC`) to make it a distinct mount point
3. `pivot_root(rootfs, rootfs/.old_root)` — image becomes the new `/`
4. `umount2("/.old_root", MNT_DETACH)` — host filesystem completely detached
5. Mount `/proc` for the new PID namespace
6. `clearenv()` then inject image `ENV` variables
7. `execvp()` — becomes PID 1 inside the container

Fallback path: if `pivot_root` fails, `chroot` is used (still isolated inside
`CLONE_NEWNS`). If `CLONE_NEWUSER` is unavailable, falls back to privileged mode
(requires root / `CAP_SYS_ADMIN`).

### RUN Delta Detection

Before each `RUN`:
1. All current layers are extracted into a fresh temp directory
2. Every file's SHA-256 content digest is recorded (`snapshot_fs`)
3. The command runs inside an isolated container
4. After exit, the directory is walked again; files that are new or whose
   content digest changed are collected (`fs_delta`)
5. A deterministic sorted tar of those files is stored as the new layer

Path computation in both functions uses `path::lexically_relative()` — a pure
string operation — rather than `fs::relative()` which calls `weakly_canonical()`
and follows symlinks, producing incorrect paths for symlinked binaries.

### Cache Key Formula

```
SHA-256 of:
  "prev:"    + prevLayerDigest  + NUL
  "instr:"   + instructionText  + NUL
  "workdir:" + currentWorkdir   + NUL
  "env:"     + sortedEnvPairs   + NUL
  "files:"   + srcFileHashes    + NUL    (COPY only)
```

### Manifest Digest

The manifest is serialised with `digest` set to `""`, SHA-256'd, then the real
`digest` field is filled in and the file is written. This matches the spec exactly.

On a full cache-hit rebuild the original `created` timestamp is reused so the
manifest digest is **identical** across warm rebuilds on the same machine.

### Reproducible Builds

- Tar entries sorted lexicographically by archive path
- All timestamps zeroed to `1970-01-01T00:00:00Z`
- UID/GID zeroed in all tar headers
- Source file hashes use context-relative paths for cross-machine determinism

---

## Source Layout

```
docksmith/
├── Makefile
├── setup.sh              one-time setup: build binary + import Alpine
├── README.md
├── src/
│   ├── main.cpp          entry point and usage
│   ├── sha256.hpp        public-domain SHA-256, zero dependencies
│   ├── json.hpp          manifest JSON serialiser and parser
│   ├── store.hpp/cpp     ~/.docksmith/ dirs, manifest I/O, layer/cache storage
│   ├── parser.hpp/cpp    Docksmithfile parser, all 6 instructions
│   ├── tar.hpp/cpp       deterministic ustar creation, extraction, normalisation
│   ├── glob.hpp/cpp      * and ** glob support
│   ├── container.hpp/cpp clone()+pivot_root isolation, same for build and run
│   ├── engine.hpp/cpp    runBuild, COPY/RUN handlers, cache keys, snapshot/delta
│   └── commands.hpp/cpp  cmd_build, cmd_images, cmd_rmi, cmd_run, cmd_import
└── sample/
    ├── Docksmithfile     uses all 6 instructions
    ├── app.sh            prints ENV vars, WORKDIR, config; writes isolation test file
    └── config.txt        edit this to trigger cache invalidation (demo step 3)
```

---

## Importing a Base Image

Using the `setup.sh` script (recommended — downloads Alpine directly):
```bash
./setup.sh
```

Using Docker for the one-time download:
```bash
docker pull alpine:3.18
docker save alpine:3.18 | gzip > alpine-3.18.tar.gz
./docksmith import alpine:3.18 alpine-3.18.tar.gz
```

---

## Troubleshooting

| Problem | Solution |
|---|---|
| `clone() failed` or `bind mount: Operation not permitted` | Enable user namespaces: `sudo sysctl -w kernel.unprivileged_userns_clone=1`, or run as root |
| `image X:Y not found` | Run `./setup.sh` or `docksmith import` first |
| `exec /bin/sh: No such file or directory` | The base image has no `/bin/sh`; import a proper rootfs |
| Cache hits after `rmi` then rebuild | Expected — cache entries are not purged by `rmi`; they self-invalidate via `layer_exists()` check |
| Broken image after `rmi` of a shared layer | Expected per spec — no reference counting |
