-- Copyright (c) 2026-present, Marco Tusa.
-- DWL#9 2a cost measurement: LIKE under utf8mb4_0900_ai_ci, InnoDB against
-- DuckDB (mysql_like). 10 million rows; loaded with sql_log_bin = 0 before
-- the table has a copy (the guard checks only tables with a copy).
CREATE DATABASE IF NOT EXISTS lc;
USE lc;
CREATE TABLE d (n INT PRIMARY KEY);
INSERT INTO d VALUES (0),(1),(2),(3),(4),(5),(6),(7),(8),(9);
CREATE TABLE lk (id INT PRIMARY KEY, name VARCHAR(48) COLLATE utf8mb4_0900_ai_ci NOT NULL)
  SECONDARY_ENGINE = duckdb;
SET SESSION sql_log_bin = 0;
INSERT INTO lk
SELECT n, CONCAT(ELT(n % 10 + 1, 'Straße', 'strasse', 'Müller', 'MULLER', 'Ångström',
                     'İstanbul', 'café', 'Cafe', 'naïve', 'Ørsted'),
                 ' ', n % 9973, ' ', ELT(n % 4 + 1, 'Nord', 'Süd', 'est', 'OUEST'))
FROM (SELECT a.n + 10 * b.n + 100 * c.n + 1000 * e.n + 10000 * f.n + 100000 * g.n + 1000000 * h.n AS n
      FROM d a, d b, d c, d e, d f, d g, d h) x;
-- Backtracking patterns: 200 rows of 24 'a'.
CREATE TABLE pa (id INT PRIMARY KEY, v VARCHAR(30) COLLATE utf8mb4_0900_ai_ci NOT NULL)
  SECONDARY_ENGINE = duckdb;
INSERT INTO pa SELECT a.n + 10 * b.n + 100 * c.n, REPEAT('a', 24)
FROM d a, d b, d c WHERE a.n + 10 * b.n + 100 * c.n < 200;
SET SESSION sql_log_bin = 1;
ALTER TABLE lk SECONDARY_LOAD;
ALTER TABLE pa SECONDARY_LOAD;
SELECT COUNT(*) FROM lk;
