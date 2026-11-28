# Percona Server + DuckDB secondary engine: container image

Copyright (c) 2026-present, Marco Tusa.

A container image of Percona Server 9.7 with the DuckDB secondary engine
plugin (`ha_duckdb.so`), built from this source tree.

| File | Content |
|---|---|
| `Dockerfile` | Two stages: `build` compiles Percona Server with `-DWITH_DUCKDB=ON`; the runtime stage holds only the installed server, clients and plugin. |
| `Dockerfile.dockerignore` | What is left out of the build context (`.git`, build files). |
| `my.cnf` | Defaults, installed as `/etc/my.cnf`: fixed settings and every `duckdb_*` variable; includes `/etc/mysql/auto.d` (sizing) and `/etc/mysql/conf.d` (yours). |
| `docker-entrypoint.sh` | Every start: sizes InnoDB and DuckDB from the container's limits. First start: initializes the data directory, creates the accounts, runs `/docker-entrypoint-initdb.d`. Then starts mysqld. |

Contents:

1. [What the build does](#1-what-the-build-does)
2. [Requirements](#2-requirements)
3. [Prepare the source tree](#3-prepare-the-source-tree)
4. [Build the image](#4-build-the-image)
5. [Check the image](#5-check-the-image)
6. [Rebuilds, tags and moving the image](#6-rebuilds-tags-and-moving-the-image)
7. [Troubleshooting the build](#7-troubleshooting-the-build)
8. [Run](#8-run)
9. [Configuration](#9-configuration)
10. [What was tested, known gaps](#10-what-was-tested-known-gaps)

---

## 1. What the build does

```
repository root (build context, without .git)
        │
        ▼
stage "build"  fedora:43 + clang 21, cmake, development packages
        │  cmake -S /src -B /build  (options below)
        │  cmake --build /build -j $JOBS       server, clients, DuckDB, plugin
        │  cmake --install /build --strip      into /usr/local/mysql
        ▼
runtime stage  fedora:43 + runtime libraries only
        │  COPY /usr/local/mysql from "build"
        │  ldd check: every library of mysqld and ha_duckdb.so present
        │  /etc/my.cnf, docker-entrypoint.sh, user mysql (uid 27)
        ▼
image  percona-server-duckdb:<tag>   (the build stage is not in it)
```

CMake options of the build stage, the same as the release build used for
the TPC-H measurements, without what a server image does not need:

| Option | Value | Why |
|---|---|---|
| `CMAKE_C_COMPILER` / `CMAKE_CXX_COMPILER` | clang / clang++ (21 on Fedora 43) | reference compiler; the server is C++23 |
| `CMAKE_BUILD_TYPE` | `RelWithDebInfo` (`BUILD_TYPE` argument) | optimized; debug info removed by `--strip` at install |
| `CMAKE_INSTALL_PREFIX` | `/usr/local/mysql` | |
| `WITH_DUCKDB` | `ON` | builds DuckDB, DuckLake, CRoaring (submodules) and the plugin |
| `WITH_SSL`, `WITH_CURL` | `system` | Fedora's OpenSSL and libcurl (installed in the runtime stage too) |
| `WITH_UNIT_TESTS`, `WITH_ROUTER`, `WITH_NDB` | `OFF` | not part of a server image |
| `WITH_PERCONA_TELEMETRY`, `WITH_AUTHENTICATION_KERBEROS` | `OFF` | as in the release build |
| `INSTALL_MYSQLTESTDIR` | empty | no MTR suite in the image |
| `COMPILATION_COMMENT` | "Percona Server with the DuckDB secondary engine (container)" | shown in `@@version_comment` |

## 2. Requirements

- **Docker with BuildKit** (Docker 23 or later, or `docker buildx`): BuildKit
  reads `Dockerfile.dockerignore` next to the Dockerfile. With the legacy
  builder copy it to `.dockerignore` at the repository root first. Podman
  works too (section 4).
- **Access to the Docker daemon** without sudo: your user in the `docker`
  group.
  ```bash
  sudo usermod -aG docker $USER     # then log out and in again
  docker info                        # must answer without "permission denied"
  ```
- **Disk**: about 3 GB of build context, about 15 GB for the build stage
  (DuckDB objects), about 1 GB for the final image. Docker keeps the build
  stage cache until `docker builder prune`.
- **Memory and time**: the first build compiles the whole server and
  DuckDB. DuckDB's large files take 1.5 to 2.5 GB of memory per compile job:
  choose `JOBS` so that `JOBS x 2.5 GB` fits in the memory Docker can use
  (8 cores and 23 GB: `JOBS=6`). Expect about one to two hours with 8 cores;
  a build machine with more cores is much faster.
- **Network**: the build pulls `fedora:43` and Fedora packages. Nothing else
  is downloaded: Boost, DuckDB and the other libraries come from the source
  tree.
- **Architecture**: x86_64 is what was used. Another architecture builds
  natively on that architecture (not tested).

## 3. Prepare the source tree

The DuckDB, DuckLake and CRoaring sources are git submodules: they must be
checked out before the build, the image build has no `.git` to fetch them.

```bash
cd /opt/mysql_source/percona-server          # the repository root
git submodule update --init extra/duckdb/duckdb extra/duckdb/ducklake extra/duckdb/croaring
git submodule status extra/duckdb            # three lines, no leading "-"
```

The build context is the whole working tree as it is, uncommitted changes
included (they are built). Out-of-tree build directories (such as
`../percona-server-9.7-build`) are not in it. Nothing inside the tree is
generated by an earlier local build, so no cleaning is needed; if an
in-tree build directory exists, add it to `Dockerfile.dockerignore`.

## 4. Build the image

From the repository root:

```bash
DOCKER_BUILDKIT=1 docker build \
  -f project_duckdb/docker/Dockerfile \
  --build-arg JOBS=6 \
  --build-arg GIT_COMMIT=$(git describe --always --dirty --abbrev=12) \
  -t percona-server-duckdb:9.7 \
  .  2>&1 | tee /tmp/psduck-build.log
```

- The final `.` is the build context: the repository root, not
  `project_duckdb/docker`. The Dockerfile copies `project_duckdb/docker/*`
  from it.
- `--progress=plain` shows the full compiler output instead of the
  collapsed BuildKit view (useful with `tee`).
- Run it in the background on a remote machine:
  `nohup docker build ... > /tmp/psduck-build.log 2>&1 &`, then
  `tail -f /tmp/psduck-build.log`.

Build arguments:

| Argument | Default | Meaning |
|---|---|---|
| `JOBS` | 4 | parallel compile jobs (section 2, memory) |
| `BUILD_TYPE` | `RelWithDebInfo` | `Release` builds a little faster; `Debug` gives a debug server (slow DuckDB, large image) |
| `FEDORA_VERSION` | 43 | base of both stages; the version must ship clang with C++23 (clang 17 or later) |
| `GIT_COMMIT` | `unknown` | the `org.opencontainers.image.revision` label (see section 10 for the plugin's own commit) |

Only the build stage (to inspect a failed or finished compile):

```bash
docker build -f project_duckdb/docker/Dockerfile --target build -t psduck-build .
docker run --rm -it psduck-build bash        # /build is the build directory
```

With podman (rootless, no daemon):

```bash
podman build --format docker \
  --ignorefile project_duckdb/docker/Dockerfile.dockerignore \
  -f project_duckdb/docker/Dockerfile \
  --build-arg JOBS=6 --build-arg GIT_COMMIT=$(git describe --always --dirty --abbrev=12) \
  -t percona-server-duckdb:9.7 .
```

`--format docker` keeps the HEALTHCHECK (the OCI format drops it).

## 5. Check the image

```bash
docker images percona-server-duckdb                   # about 1 GB
docker run --rm percona-server-duckdb:9.7 mysqld --version
docker run --rm --entrypoint ls percona-server-duckdb:9.7 -la /usr/local/mysql/lib/plugin/ha_duckdb.so
docker inspect -f '{{index .Config.Labels "org.opencontainers.image.revision"}}' percona-server-duckdb:9.7
```

A first start and an offloaded query:

```bash
docker run -d --name psduck-check -e MYSQL_ROOT_PASSWORD=check percona-server-duckdb:9.7
docker logs -f psduck-check          # wait for "first start done" and "ready for connections ... port: 3306"
docker exec -i psduck-check mysql -uroot -pcheck <<'SQL'
CREATE DATABASE t;
CREATE TABLE t.x (id INT PRIMARY KEY, g INT, v INT) SECONDARY_ENGINE = duckdb;
INSERT INTO t.x VALUES (1, 1, 10), (2, 1, 20), (3, 2, 30);
ALTER TABLE t.x SECONDARY_LOAD;
INSERT INTO t.x VALUES (4, 2, 40);
SET use_secondary_engine = FORCED;
SELECT g, SUM(v) FROM t.x GROUP BY g ORDER BY g;       -- 1 30, 2 70
SHOW GLOBAL STATUS LIKE 'duckdb_offload_queries';     -- 1
SELECT PLUGIN_NAME, PLUGIN_STATUS FROM INFORMATION_SCHEMA.PLUGINS WHERE PLUGIN_NAME LIKE 'duckdb%';
SQL
docker rm -f psduck-check
```

The error log (`docker logs`) shows `Plugin duckdb reported: 'DuckDB
repository: file=/var/lib/mysql/duckdb_data/repository.duckdb, created=yes
...'` and `binlog reader started`.

## 6. Rebuilds, tags and moving the image

- **Rebuilds**: the source is copied in one layer (`COPY . /src`), so any
  change in the tree invalidates it and the next build compiles everything
  again. The package layer before it stays cached. For quick iterations on
  the plugin, build on the host (`project_duckdb/HOWTO.md`, section 1) and
  use the image for releases.
- **Tags**: tag by version and commit, for example
  `-t percona-server-duckdb:9.7.2-$(git rev-parse --short=12 HEAD)` and
  `-t percona-server-duckdb:9.7`.
- **Moving the image** to a machine without the source:
  ```bash
  docker save percona-server-duckdb:9.7 | zstd -T0 > psduck-9.7.tar.zst
  zstd -dc psduck-9.7.tar.zst | docker load        # on the other machine
  ```
  or push it to a registry: `docker tag ... registry.example.com/psduck:9.7`
  and `docker push`.
- **Cleaning**: `docker builder prune` removes the build stage cache (the
  15 GB of objects); the image itself stays.

## 7. Troubleshooting the build

| Symptom | Cause, fix |
|---|---|
| `permission denied while trying to connect to the docker API` | your user is not in the `docker` group, or the session started before it was added (section 2) |
| `extra/duckdb/duckdb is missing. Run: git submodule update --init ...` | submodules not checked out (section 3) |
| `clang++: error: unable to execute command: Killed` or `signal 9` during the compile | out of memory: lower `JOBS`, or give Docker more memory (Docker Desktop: Settings, Resources) |
| `no space left on device` | `/var/lib/docker` full: `docker builder prune`, `docker system df` |
| a long silent step after `COPY . /src` | the build context is being sent; check that `.git` is excluded (BuildKit and `Dockerfile.dockerignore`, section 2) |
| `ldd ... not found` at the end of the build | a runtime library missing from the runtime stage's `dnf install` list: add the package that provides it (`dnf provides '*/libname.so*'`) |
| CMake cannot find a development package | add its `-devel` package to the build stage's `dnf install` list |

## 8. Run

```bash
docker run -d --name psduck \
  -e MYSQL_ROOT_PASSWORD=secret \
  -v psduck-data:/var/lib/mysql \
  -v $PWD/conf.d:/etc/mysql/conf.d:ro \
  -p 3306:3306 \
  percona-server-duckdb:9.7
```

| Variable (first start only) | Meaning |
|---|---|
| `MYSQL_ROOT_PASSWORD` | root password, for `root@localhost` and `root@'%'` |
| `MYSQL_ALLOW_EMPTY_PASSWORD=1` | root without a password |
| `MYSQL_RANDOM_ROOT_PASSWORD=1` | a random root password, printed in the log |
| `MYSQL_ROOT_HOST` | host of the second root account (default `%`) |
| `MYSQL_DATABASE`, `MYSQL_USER`, `MYSQL_PASSWORD` | a database and an account with all privileges on it |

One of the three password variables is required when the data directory is
empty. The account setup runs with `sql_log_bin = 0`. `*.sql`, `*.sql.gz`
and `*.sh` files in `/docker-entrypoint-initdb.d` run once at the first
start, after the accounts are created, with the plugin loaded (they can
create tables with `SECONDARY_ENGINE = duckdb` and load them).

Data: `/var/lib/mysql` (keep it on a volume), with the DuckDB repository in
`/var/lib/mysql/duckdb_data`. `secure_file_priv` is `/var/lib/mysql-files`.
Arguments after the image name go to mysqld:
`docker run ... percona-server-duckdb:9.7 --duckdb_memory_limit=8G`.

## 9. Configuration

Three layers, read in this order (later values win):

| File | Written by | Content |
|---|---|---|
| `/etc/my.cnf` | the image | fixed settings: paths, the binary log settings `SECONDARY_LOAD` requires, the fixed InnoDB settings below, every `duckdb_*` variable with its default |
| `/etc/mysql/auto.d/00-autotune.cnf` | the entry point, at every start | sizes computed from the container's memory and CPUs (below) |
| `/etc/mysql/conf.d/*.cnf` | you (mounted) | anything you set here wins over both |

Command-line options after the image name win over all three.

**Fixed InnoDB settings** (`/etc/my.cnf`): `innodb_adaptive_hash_index =
OFF`, `innodb_autoinc_lock_mode = 2`, `innodb_flush_method = O_DIRECT`,
`innodb_use_fdatasync = 1`, `innodb_log_buffer_size = 64M`,
`innodb_monitor_enable = all`, `innodb_numa_interleave = ON`.

**Sizing from the container's limits.** At every start the entry point
reads the memory (`docker run --memory`, cgroup `memory.max`) and the CPUs
(`--cpus`, cgroup `cpu.max`, rounded up; `--cpuset-cpus`) the container may
use; without limits, the host's. M is the memory, C the CPUs:

| Variable | Value |
|---|---|
| `innodb_buffer_pool_size` | M x `INNODB_MEMORY_PCT` (default 40%), rounded down to a multiple of 128M x instances |
| `innodb_buffer_pool_instances` | one per GB of buffer pool, 1 to 64 |
| `innodb_page_cleaners` | = instances |
| `innodb_redo_log_capacity` | `REDO_LOG_PCT` of the buffer pool (default 70; 100 for the same size), 1G to 128G |
| `innodb_parallel_read_threads` | C / 8, at least 1 |
| `innodb_purge_threads` | 4 above 16 CPUs, 2 above 4, else 1 |
| `duckdb_memory_limit` | M x `DUCKDB_MEMORY_PCT` (default 40%), at least 256M |
| `duckdb_threads`, `duckdb_executor_threads` | C |
| `duckdb_max_concurrent_queries` | C / 4, at least 2 |

The DuckDB thread settings are set explicitly because the plugin counts
the host's cores, not the container's (`--cpus` would be ignored). The
remaining memory (about 20% by default) is for connections, temporary
tables and the OS. The log shows the result:

```
[entrypoint] sizing for 6144 MB, 3 CPUs: buffer pool 2304 MB in 2 instances (40%),
redo 1612 MB (70% of the buffer pool), purge 1, parallel read 1;
DuckDB 2457 MB (40%), threads 3, query slots 2
```

Example: 100 GB and 64 CPUs give a 40G buffer pool in 40 instances, 40
page cleaners, 28G of redo, 8 parallel read threads, 4 purge threads, 40G
for DuckDB, 64 DuckDB threads and 16 query slots.

| Environment | Default | Meaning |
|---|---|---|
| `MYSQL_AUTOTUNE` | 1 | 0: no sizing file; the `duckdb_*` values of `/etc/my.cnf` (2G, 2 threads) and InnoDB's defaults apply unless `conf.d` sets them |
| `INNODB_MEMORY_PCT` | 40 | buffer pool, % of the container's memory |
| `DUCKDB_MEMORY_PCT` | 40 | `duckdb_memory_limit`, % of the container's memory |
| `REDO_LOG_PCT` | 70 | redo capacity, % of the buffer pool |

```bash
docker run -d --name psduck --memory=64g --cpus=16 \
  -e MYSQL_ROOT_PASSWORD=secret -e INNODB_MEMORY_PCT=50 -e DUCKDB_MEMORY_PCT=30 \
  -v psduck-data:/var/lib/mysql -v $PWD/conf.d:/etc/mysql/conf.d:ro \
  percona-server-duckdb:9.7
```

Notes:

- The sizing is computed again at every start: change `--memory` /
  `--cpus` and restart, the values follow.
- Do not override the binary log settings: `SECONDARY_LOAD` requires them.
- At the first start, `--initialize` does not load the plugin: its log
  lists the `loose-duckdb_*` options as unknown variables, which is
  expected.
- The variables: `project_duckdb/HOWTO.md`, section 11.

## 10. What was tested, known gaps

Tested on 2026-11-28 with podman, with the runtime stage built from the
binaries of an existing release build instead of the build stage: first
start with a root password, a database and an account; login over TCP;
`SECONDARY_LOAD`, a change through the binary log and an offloaded query;
an override in `conf.d` (memory limit, threads, `max_connections`); a
restart on the same volume without a new initialization; refusal to start
on an empty data directory without a password variable; the sizing with
`--memory=6g --cpus=3` (every computed value in effect, a `conf.d` value
winning over it) and its arithmetic for 2 GB / 1 CPU, 8 GB / 4 CPUs and
100 GB / 64 CPUs. The build stage was run up to the end of CMake's
configuration with Docker 29 (BuildKit): the context was 2.07 GB
(`Dockerfile.dockerignore`, `.git` left out), and CMake completed without
warnings after two packages were added (`cyrus-sasl-scram` for LDAP
authentication, `systemd-devel` for the bundled FIDO library). The full
compile in the container has not run here (it runs on the build machine).

Known gaps:

- The plugin reports its commit from `git describe` at build time; the
  build context has no `.git`, so the image's plugin shows `unknown`
  (`GIT_COMMIT` sets only the image label). A small change to
  `storage/duckdb/duckdb_version.cmake` (take the commit from a CMake
  variable when given) would fix it: to decide.
- The configuration to pass in (memory, threads, query slots, spill
  directory on another volume) is still to be discussed; the mounted
  `conf.d` is the place for it.
