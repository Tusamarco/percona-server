#!/bin/bash
# Copyright (c) 2026-present, Marco Tusa. All rights reserved.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# Entry point of the Percona Server + DuckDB container.
#
# First start (empty /var/lib/mysql): initializes the data directory, sets
# the root password and runs /docker-entrypoint-initdb.d/*.sql and *.sh,
# then starts mysqld. Later starts: starts mysqld.
#
# Environment (first start only):
#   MYSQL_ROOT_PASSWORD          root password (root@localhost and root@'%')
#   MYSQL_ALLOW_EMPTY_PASSWORD=1 root without a password
#   MYSQL_RANDOM_ROOT_PASSWORD=1 a random password, printed in the log
#   MYSQL_ROOT_HOST              host of the second root account (default %)
#   MYSQL_DATABASE               a database to create
#   MYSQL_USER / MYSQL_PASSWORD  an account with all privileges on it
#
# Environment (every start): sizing from the container's limits, written to
# /etc/mysql/auto.d/00-autotune.cnf (files in /etc/mysql/conf.d still win):
#   MYSQL_AUTOTUNE=0             no sizing file (default 1)
#   INNODB_MEMORY_PCT            buffer pool, % of the memory (default 40)
#   DUCKDB_MEMORY_PCT            duckdb_memory_limit, % of the memory (default 40)
#   REDO_LOG_PCT                 innodb_redo_log_capacity, % of the buffer pool
#                                (default 70)
set -eo pipefail

log() { echo "$(date -u +%Y-%m-%dT%H:%M:%SZ) [entrypoint] $*"; }

# "docker run image --option" means mysqld --option.
if [ "${1:0:1}" = "-" ]; then
  set -- mysqld "$@"
fi
if [ "$1" != "mysqld" ]; then
  exec "$@"
fi

# Running as root: fix ownership of mounted volumes, then run as mysql.
if [ "$(id -u)" = "0" ]; then
  chown -R mysql:mysql /var/lib/mysql /var/lib/mysql-files /var/run/mysqld
fi

# ---------------------------------------------------------------- sizing
# Memory and CPUs the container may use: the cgroup limits (docker run
# --memory, --cpus, --cpuset-cpus), else the host's.
container_memory() {
  local host lim=""
  host=$(awk '/^MemTotal:/ { print $2 * 1024 }' /proc/meminfo)
  if [ -r /sys/fs/cgroup/memory.max ]; then                 # cgroup v2
    lim=$(cat /sys/fs/cgroup/memory.max)
  elif [ -r /sys/fs/cgroup/memory/memory.limit_in_bytes ]; then  # v1
    lim=$(cat /sys/fs/cgroup/memory/memory.limit_in_bytes)
  fi
  if [[ "$lim" =~ ^[0-9]+$ ]] && [ "$lim" -lt "$host" ]; then
    echo "$lim"
  else
    echo "$host"
  fi
}
container_cpus() {
  local n quota period
  n=$(nproc)                                    # honours --cpuset-cpus
  if [ -r /sys/fs/cgroup/cpu.max ]; then                     # cgroup v2
    read -r quota period < /sys/fs/cgroup/cpu.max
  elif [ -r /sys/fs/cgroup/cpu/cpu.cfs_quota_us ]; then      # v1
    quota=$(cat /sys/fs/cgroup/cpu/cpu.cfs_quota_us)
    period=$(cat /sys/fs/cgroup/cpu/cpu.cfs_period_us)
  fi
  if [[ "$quota" =~ ^[0-9]+$ ]] && [ "${period:-0}" -gt 0 ]; then
    local q=$(( (quota + period - 1) / period ))  # --cpus=2.5 counts as 3
    [ "$q" -lt "$n" ] && n=$q
  fi
  [ "$n" -lt 1 ] && n=1
  echo "$n"
}
pct() {  # pct NAME DEFAULT: an integer percentage from the environment
  local v=${!1:-$2}
  if ! [[ "$v" =~ ^[0-9]+$ ]] || [ "$v" -lt 1 ] || [ "$v" -gt 100 ]; then
    log "error: $1=$v must be an integer from 1 to 100"; exit 1
  fi
  echo "$v"
}

autotune() {
  local dir=/etc/mysql/auto.d f
  f=$dir/00-autotune.cnf
  mkdir -p "$dir"
  if [ "${MYSQL_AUTOTUNE:-1}" = "0" ]; then
    rm -f "$f"
    log "sizing: off (MYSQL_AUTOTUNE=0)"
    return
  fi
  local MB=$((1024 * 1024)) GB=$((1024 * 1024 * 1024)) chunk=$((128 * 1024 * 1024))
  local mem cpus ipct dpct rpct
  mem=$(container_memory)
  cpus=$(container_cpus)
  ipct=$(pct INNODB_MEMORY_PCT 40)
  dpct=$(pct DUCKDB_MEMORY_PCT 40)
  rpct=$(pct REDO_LOG_PCT 70)
  [ $((ipct + dpct)) -gt 90 ] &&
    log "warning: INNODB_MEMORY_PCT + DUCKDB_MEMORY_PCT = $((ipct + dpct))%:" \
        "little memory left for connections and the OS"

  # Buffer pool: one instance per GB, at most 64; the size a multiple of
  # chunk x instances (InnoDB would round it up otherwise).
  local bp inst cleaners redo
  bp=$((mem * ipct / 100))
  inst=$((bp / GB))
  [ "$inst" -lt 1 ] && inst=1
  [ "$inst" -gt 64 ] && inst=64
  bp=$((bp / (chunk * inst) * chunk * inst))
  [ "$bp" -lt "$chunk" ] && bp=$chunk
  cleaners=$inst
  # Redo: REDO_LOG_PCT of the buffer pool, 1 GB .. 128 GB, whole MB.
  redo=$((bp * rpct / 100))
  [ "$redo" -lt "$GB" ] && redo=$GB
  [ "$redo" -gt $((128 * GB)) ] && redo=$((128 * GB))
  redo=$((redo / MB * MB))
  local readers=$((cpus / 8)) purge=1
  [ "$readers" -lt 1 ] && readers=1
  [ "$cpus" -gt 4 ] && purge=2
  [ "$cpus" -gt 16 ] && purge=4

  # DuckDB: the plugin counts the host's cores, not the container's, so its
  # thread settings are given explicitly.
  local duck=$((mem * dpct / 100 / MB * MB))
  if [ "$duck" -lt $((256 * MB)) ]; then
    log "warning: duckdb_memory_limit raised to its minimum, 256M"
    duck=$((256 * MB))
  fi
  local slots=$((cpus / 4))
  [ "$slots" -lt 2 ] && slots=2

  cat > "$f" <<CNF
# Written by docker-entrypoint.sh at every start: do not edit. Sizing for
# $((mem / MB)) MB and $cpus CPUs (container limits); files in
# /etc/mysql/conf.d override any value here. MYSQL_AUTOTUNE=0 disables it.
[mysqld]
innodb_buffer_pool_size       = $bp
innodb_buffer_pool_instances  = $inst
innodb_page_cleaners          = $cleaners
innodb_redo_log_capacity      = $redo
innodb_parallel_read_threads  = $readers
innodb_purge_threads          = $purge
loose-duckdb_memory_limit           = $duck
loose-duckdb_threads                = $cpus
loose-duckdb_executor_threads       = $cpus
loose-duckdb_max_concurrent_queries = $slots
CNF
  chown -R mysql:mysql "$dir" 2>/dev/null || true
  log "sizing for $((mem / MB)) MB, $cpus CPUs:" \
      "buffer pool $((bp / MB)) MB in $inst instances ($ipct%)," \
      "redo $((redo / MB)) MB ($rpct% of the buffer pool)," \
      "purge $purge, parallel read $readers;" \
      "DuckDB $((duck / MB)) MB ($dpct%), threads $cpus, query slots $slots"
}
autotune

# The value of a server option: the last one in the configuration files
# (my_print_defaults reads them as mysqld does, includes too) or on the
# command line. mysqld --help would load the plugin to list its options.
option() {
  local k=$1 v
  shift
  v=$({ my_print_defaults mysqld; printf '%s\n' "$@"; } |
        sed -n "s/^--$k=//p; s/^--${k//_/-}=//p" | tail -1)
  printf '%s' "$v"
}
DATADIR=$(option datadir "${@:2}")
DATADIR=${DATADIR:-/var/lib/mysql}
SOCKET=$(option socket "${@:2}")
SOCKET=${SOCKET:-/var/run/mysqld/mysqld.sock}

sql_escape() { printf '%s' "$1" | sed "s/'/''/g; s/\\\\/\\\\\\\\/g"; }

if [ ! -d "$DATADIR/mysql" ]; then
  if [ -z "$MYSQL_ROOT_PASSWORD" ] && [ -z "$MYSQL_ALLOW_EMPTY_PASSWORD" ] &&
     [ -z "$MYSQL_RANDOM_ROOT_PASSWORD" ]; then
    log "error: the data directory is empty: set MYSQL_ROOT_PASSWORD," \
        "MYSQL_ALLOW_EMPTY_PASSWORD=1 or MYSQL_RANDOM_ROOT_PASSWORD=1"
    exit 1
  fi
  log "initializing the data directory $DATADIR"
  # The DuckDB repository is created at the first real start, not here.
  mysqld "${@:2}" --initialize-insecure --loose-duckdb_enable=OFF

  log "first start, local socket only"
  mysqld "${@:2}" --skip-networking --socket="$SOCKET" &
  pid=$!
  for _ in $(seq 1 120); do
    mysqladmin --socket="$SOCKET" -uroot ping --silent 2>/dev/null && break
    kill -0 "$pid" 2>/dev/null || { log "error: mysqld stopped, see the error log"; exit 1; }
    sleep 1
  done
  mysql_root=(mysql --socket="$SOCKET" -uroot --protocol=socket)

  if [ -n "$MYSQL_RANDOM_ROOT_PASSWORD" ]; then
    MYSQL_ROOT_PASSWORD=$(head -c 18 /dev/urandom | base64 | tr -d '/+=')
    log "GENERATED ROOT PASSWORD: $MYSQL_ROOT_PASSWORD"
  fi
  pw=$(sql_escape "${MYSQL_ROOT_PASSWORD:-}")
  host=$(sql_escape "${MYSQL_ROOT_HOST:-%}")
  # Account setup is local to this server: not in the binary log.
  {
    echo "SET SESSION sql_log_bin = 0;"
    echo "ALTER USER 'root'@'localhost' IDENTIFIED BY '$pw';"
    if [ "$host" != "localhost" ]; then
      echo "CREATE USER IF NOT EXISTS 'root'@'$host' IDENTIFIED BY '$pw';"
      echo "GRANT ALL ON *.* TO 'root'@'$host' WITH GRANT OPTION;"
    fi
    if [ -n "$MYSQL_DATABASE" ]; then
      echo "CREATE DATABASE IF NOT EXISTS \`$MYSQL_DATABASE\`;"
      if [ -n "$MYSQL_USER" ] && [ -n "$MYSQL_PASSWORD" ]; then
        echo "CREATE USER IF NOT EXISTS '$(sql_escape "$MYSQL_USER")'@'%' IDENTIFIED BY '$(sql_escape "$MYSQL_PASSWORD")';"
        echo "GRANT ALL ON \`$MYSQL_DATABASE\`.* TO '$(sql_escape "$MYSQL_USER")'@'%';"
      fi
    fi
  } | "${mysql_root[@]}"
  if [ -n "$MYSQL_ROOT_PASSWORD" ]; then
    mysql_root+=(-p"$MYSQL_ROOT_PASSWORD")
  fi

  for f in /docker-entrypoint-initdb.d/*; do
    case "$f" in
      *.sh)  log "running $f"; . "$f" ;;
      *.sql) log "running $f"; "${mysql_root[@]}" ${MYSQL_DATABASE:+"$MYSQL_DATABASE"} < "$f" ;;
      *.sql.gz) log "running $f"; gunzip -c "$f" | "${mysql_root[@]}" ${MYSQL_DATABASE:+"$MYSQL_DATABASE"} ;;
      *) ;;
    esac
  done

  log "first start done, restarting"
  "${mysql_root[@]}" -e "SHUTDOWN"
  wait "$pid" || true
fi

exec "$@"
