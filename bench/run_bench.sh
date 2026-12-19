#!/bin/sh
# M7 bench: task equivalence + race + diagnostics, offline.
# Usage (from repo root): sh bench/run_bench.sh [--quick]
# Full run ~4 minutes (7 rounds each, incl. mouc compiling itself);
# --quick uses 3 rounds and skips the selfhost compile race.
# Results: bench/results/results.json (summary printed to stdout).
set -eu
cd "$(dirname "$0")/.."
exec python3 bench/run_bench.py "$@"
