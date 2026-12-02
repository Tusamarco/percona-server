#!/bin/bash
# Copyright (c) 2026-present, Marco Tusa.
# DWL#9 step 2b: the cost of string expressions under utf8mb4_0900_ai_ci,
# InnoDB (OFF) against DuckDB (FORCED, mysql_weight()), on the data of
# like_ci_setup.sql.
# Usage: SOCK=/path/mysql.sock [MYSQL=/path/mysql] ./string_expr_ci_run.sh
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

run "compare LEFT(name, 6) = 'STRASS'" "SELECT COUNT(*) FROM lk WHERE LEFT(name, 6) = 'STRASS'"
run "IN (LEFT(name, 4))"          "SELECT COUNT(*) FROM lk WHERE LEFT(name, 4) IN ('cafe', 'naiv')"
run "GROUP BY LEFT(name, 3), counts" "SELECT COUNT(*) FROM lk GROUP BY LEFT(name, 3) ORDER BY 1"
run "ORDER BY SUBSTRING LIMIT 5"  "SELECT id FROM lk ORDER BY SUBSTRING(name, 3), id LIMIT 5"
run "MIN / MAX of SUBSTRING"      "SELECT MIN(SUBSTRING(name, 1, 6)), MAX(SUBSTRING(name, 1, 6)) FROM lk"
run "baseline: column = (stored weight)" "SELECT COUNT(*) FROM lk WHERE name = 'STRASSE 1 NORD'"
