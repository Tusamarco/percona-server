# DWL#23: Operations guide

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: GA

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

A guide for the people who run the server: sizing, monitoring, failure
scenarios and what to do, beyond the HOWTO (reference) and the TUTORIAL
(first steps).

### CURRENT STATE

HOWTO (configuration, variables, status, limitations), TUTORIAL, MTR and
manual test plans, the PMM dashboard README, the container README. No
operations guide.

## Requirements

1. Sizing: memory split between InnoDB and DuckDB, threads, query slots,
   spill disk, repository disk growth (with DWL#12 and DWL#13 results).
2. Monitoring: what to watch and the alert thresholds (PMM dashboard).
3. Failure scenarios with runbooks: applier stopped (gap, error, stale
   copy), DuckDB out of memory, disk full, crash recovery, replica
   rebuilt, backup restore, divergence found by the consistency command.
4. Routine operations: loading and reloading tables, DDL on large tables,
   history purges and maintenance (DWL#8), upgrades (DWL#22).

## Dependent Tasks

- All DWLs (it documents them for operators).

## High Level Architecture

Written last, from the tested procedures of the other DWLs; each runbook
step verified on a test instance.

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- Each runbook executed on a test instance by someone who did not write
  it.

## Open points

- Format and place (repository Markdown or Percona's documentation site).
