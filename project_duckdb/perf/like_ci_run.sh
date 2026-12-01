#!/bin/bash
# Copyright (c) 2026-present, Marco Tusa.
# DWL#9 step 2a: the cost of LIKE under utf8mb4_0900_ai_ci, InnoDB (OFF)
# against DuckDB (FORCED, mysql_like()), on the data of like_ci_setup.sql.
# Usage: SOCK=/path/mysql.sock [MYSQL=/path/mysql] ./like_ci_run.sh
# Each query 3 times on InnoDB (OFF) and on DuckDB (FORCED); prints the
# result (must match) and the best time of each.
B=$(cd "$(dirname "$0")" && pwd)
M=${MYSQL:-mysql}
SOCK=${SOCK:?set SOCK to the server socket}
q() { "$M" -uroot -S "$SOCK" -N -B lc -e "$1" 2>&1; }

pa() {  # pattern '%a' repeated k times, then '%c' (never matches)
  local k=$1 p=""
  for ((i = 0; i < k; i++)); do p+="%a"; done
  echo "${p}%c"
}

run() {
  local label=$1 sql=$2
  for mode in OFF FORCED; do
    local best="" res=""
    for r in 1 2 3; do
      local t0=$(date +%s.%N)
      res=$(q "SET SESSION max_execution_time = 120000; SET SESSION use_secondary_engine = $mode; $sql" | tr "\n" " " | cut -c1-60)
      local t1=$(date +%s.%N)
      local t=$(echo "$t1 - $t0" | bc)
      if [ -z "$best" ] || [ "$(echo "$t < $best" | bc)" = 1 ]; then best=$t; fi
    done
    printf "%-34s %-6s result=%-12s best=%7.3f s\n" "$label" "$mode" "$res" "$best"
  done
}

run "contains '%strasse%'"   "SELECT COUNT(*) FROM lk WHERE name LIKE '%strasse%'"
run "prefix 'straße%'"       "SELECT COUNT(*) FROM lk WHERE name LIKE 'straße%'"
run "two '%muller%sud%'"     "SELECT COUNT(*) FROM lk WHERE name LIKE '%muller%sud%'"
run "one char 'caf_ %'"      "SELECT COUNT(*) FROM lk WHERE name LIKE 'caf_ %'"
run "group by, 'İ%'"         "SELECT name LIKE 'i%' AS i, COUNT(*) FROM lk GROUP BY 1 ORDER BY 1"
for k in 8 16 32; do
  run "backtracking k=$k (200 rows)" "SELECT COUNT(*) FROM pa WHERE v LIKE '$(pa $k)'"
done
