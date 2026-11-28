# DWL#18: Table and type coverage

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: GA

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Load and keep current the tables and column types the plugin refuses
today.

### CURRENT STATE

Refused at SECONDARY_LOAD: tables without a primary key, VECTOR columns,
DECIMAL columns above precision 38. Partial JSON updates in the binary log
make a copy stale.

## Requirements

1. Tables without a primary key: a hidden row identity (for example
   InnoDB's `my_row_id` with `sql_generate_invisible_primary_key`, or a
   generated key in the copy), with changes from the binary log applied
   by full row image.
2. VECTOR columns: loaded as DuckDB arrays; distance functions offloaded
   where exact.
3. DECIMAL columns above 38 digits: stored as text or HUGEINT pairs; which
   operations can be exact.
4. Partial JSON updates (`binlog_row_value_options = PARTIAL_JSON`)
   applied by rebuilding the value, or kept refused with a clearer check.

## Dependent Tasks

- DWL#3 (load), DWL#4 (applier), DWL#6 (offload).

## High Level Architecture

Requirement 1 is the important one: `sql_generate_invisible_primary_key`
(GIPK, MySQL 8.0.30+) gives such tables a primary key; supporting GIPK
tables first may cover most cases.

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- MTR per type: load, applier, offloaded queries compared.
- A table without a primary key with duplicate rows: updates and deletes
  of one duplicate applied exactly.

## Open points

- Whether GIPK is enough for tables without a primary key.
