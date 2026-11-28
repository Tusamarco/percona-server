# Copyright (c) 2026-present, Marco Tusa. All rights reserved.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA
#
# Percona Server 9.7 with the DuckDB secondary engine plugin, built from
# this source tree. Build from the repository root (the submodules under
# extra/duckdb must be checked out):
#
#   git submodule update --init extra/duckdb/duckdb extra/duckdb/ducklake extra/duckdb/croaring
#   docker build -f project_duckdb/docker/Dockerfile \
#     --build-arg JOBS=8 --build-arg GIT_COMMIT=$(git describe --always --dirty --abbrev=12) \
#     -t percona-server-duckdb:9.7 .
#
# Configuration: /etc/my.cnf holds the defaults (plugin, binary log
# settings the plugin needs, DuckDB memory and threads); every *.cnf in
# /etc/mysql/conf.d is read after it and overrides it. See README.md.

ARG FEDORA_VERSION=43

# ------------------------------------------------------------------ build
FROM fedora:${FEDORA_VERSION} AS build

# clang 21 is the reference compiler (C++23); Fedora 43 ships it.
RUN dnf -y install --setopt=install_weak_deps=False \
      clang lld cmake make bison flex perl python3 git pkgconf-pkg-config \
      openssl-devel ncurses-devel libtirpc-devel rpcgen libaio-devel \
      numactl-devel libcurl-devel openldap-devel cyrus-sasl-devel cyrus-sasl-scram \
      systemd-devel procps-ng which findutils \
 && dnf clean all

ARG JOBS=4
ARG BUILD_TYPE=RelWithDebInfo
WORKDIR /src
COPY . /src

# Same options as the release build used for the benchmarks, without the
# test suite, the router and the unit tests.
RUN cmake -S /src -B /build \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
      -DCMAKE_BUILD_TYPE=${BUILD_TYPE} \
      -DCMAKE_INSTALL_PREFIX=/usr/local/mysql \
      -DWITH_DUCKDB=ON \
      -DWITH_SSL=system -DWITH_CURL=system \
      -DWITH_UNIT_TESTS=OFF -DWITH_ROUTER=OFF -DWITH_NDB=OFF \
      -DWITH_PERCONA_TELEMETRY=OFF -DWITH_AUTHENTICATION_KERBEROS=OFF \
      -DINSTALL_MYSQLTESTDIR= \
      -DCOMPILATION_COMMENT="Percona Server with the DuckDB secondary engine (container)" \
 && cmake --build /build -j ${JOBS} \
 && cmake --install /build --strip \
 && rm -rf /usr/local/mysql/mysql-test /usr/local/mysql/docs /usr/local/mysql/man

# ---------------------------------------------------------------- runtime
FROM fedora:${FEDORA_VERSION}

ARG GIT_COMMIT=unknown
LABEL org.opencontainers.image.title="Percona Server 9.7 with the DuckDB secondary engine" \
      org.opencontainers.image.authors="Marco Tusa" \
      org.opencontainers.image.licenses="GPL-2.0" \
      org.opencontainers.image.revision="${GIT_COMMIT}"

RUN dnf -y install --setopt=install_weak_deps=False \
      openssl-libs ncurses-libs libtirpc libaio numactl-libs libcurl \
      openldap cyrus-sasl-lib cyrus-sasl-scram systemd-libs libstdc++ tzdata procps-ng hostname \
 && dnf clean all \
 && groupadd -r -g 27 mysql \
 && useradd -r -u 27 -g mysql -d /var/lib/mysql -s /sbin/nologin mysql \
 && mkdir -p /var/lib/mysql /var/lib/mysql-files /var/run/mysqld \
             /etc/mysql/conf.d /etc/mysql/auto.d /docker-entrypoint-initdb.d \
 && chown -R mysql:mysql /var/lib/mysql /var/lib/mysql-files /var/run/mysqld /etc/mysql/auto.d \
 && chmod 750 /var/lib/mysql-files

COPY --from=build /usr/local/mysql /usr/local/mysql
ENV PATH=/usr/local/mysql/bin:$PATH

# Every library of mysqld and of the plugin is present (fails the build
# otherwise).
RUN ! ldd /usr/local/mysql/bin/mysqld /usr/local/mysql/lib/plugin/ha_duckdb.so \
      | grep "not found"

COPY project_duckdb/docker/my.cnf /etc/my.cnf
COPY project_duckdb/docker/docker-entrypoint.sh /usr/local/bin/docker-entrypoint.sh
RUN chmod 755 /usr/local/bin/docker-entrypoint.sh

VOLUME /var/lib/mysql
EXPOSE 3306 33060

HEALTHCHECK --interval=10s --timeout=5s --start-period=120s --retries=6 \
  CMD mysqladmin --defaults-file=/etc/my.cnf --socket=/var/run/mysqld/mysqld.sock ping --silent || exit 1

ENTRYPOINT ["docker-entrypoint.sh"]
CMD ["mysqld"]
