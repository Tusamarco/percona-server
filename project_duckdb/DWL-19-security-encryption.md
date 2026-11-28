# DWL#19: Security: encryption and privilege review

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: GA

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Encrypt the copy at rest like InnoDB tablespaces, read encrypted binary
logs, and review every privilege the plugin checks or grants.

### CURRENT STATE

`duckdb_encryption` exists and refuses to load when ON (designed in the
design document, "Encryption", with the keyring component; not
implemented). `binlog_encryption = ON` is not supported (the reader stops).
Privileges: `DUCKDB_HISTORY_READER`, the FILE privilege warning for the
repository inside `secure_file_priv`, DWL#8's `DUCKDB_HISTORY_ADMIN`.

## Requirements

1. Encryption of the repository file, its WAL and the spill files, with
   the key from the server's keyring component; key rotation.
2. Encrypted binary logs read by the applier (the server's binary log
   reader with the keyring).
3. Privilege review: every entry point (loads, unloads, history scope,
   history requests, functions, I_S tables, status) with the privilege it
   needs; documented.
4. Security review of DuckDB inside mysqld: external access disabled,
   allowed directories, no extension loading at runtime (already set),
   kept under test.

## Dependent Tasks

- DWL#2 (repository file, `duckdb_encryption` reserved), DWL#4 (binary log reader).

## High Level Architecture

DuckDB's database encryption (AES, mbedtls bundled in DuckDB; we do not
patch DuckDB to use OpenSSL): to verify for the WAL and spill files and the
exact ATTACH options before implementing (design document).

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- MTR: encrypted repository, restart, data readable; the file unreadable
  without the key.
- MTR: binlog_encryption ON, the applier applies changes.

## Open points

- Crypto library and FIPS requirements.
