#!/bin/sh
# M5 acceptance beyond parity: module import safety (symlink escape),
# duplicate-name diagnostic carries both files, fetch_report example offline
# acceptance on the synthetic snapshot with both backends, and
# deterministic assembly for a multi-file program.
set -u
cd "$(dirname "$0")/.."
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0

# symlink inside the program tree pointing outside must not import
mkdir -p "$TMP/proj" "$TMP/outside"
printf 'fn secret() -> Int { return 1 }\n' > "$TMP/outside/secret.mou"
ln -s "$TMP/outside/secret.mou" "$TMP/proj/link.mou"
printf 'import "link.mou"\nfn main() -> Int { return secret() }\n' > "$TMP/proj/main.mou"
if ./mouc "$TMP/proj/main.mou" >"$TMP/out" 2>"$TMP/err"; then
  echo "FAIL m5 import-symlink-escape (parsed but should not)"; fail=1
elif grep -q '"code":"E_IMPORT_003"' "$TMP/err"; then
  echo "PASS m5 import-symlink-escape (E_IMPORT_003)"
else
  echo "FAIL m5 import-symlink-escape"; cat "$TMP/err"; fail=1
fi

# duplicate across files: diagnostic file = second definition,
# message names the first definition's file:line
if ./mouc tests/err_import_dup.mou >"$TMP/out" 2>"$TMP/err"; then
  echo "FAIL m5 dup-diag (parsed but should not)"; fail=1
elif grep -q '"file":"tests/m5_mod/dup_lib.mou"' "$TMP/err" &&
     grep -q 'first defined at tests/err_import_dup.mou:2' "$TMP/err"; then
  echo "PASS m5 dup-diag-files"
else
  echo "FAIL m5 dup-diag-files"; cat "$TMP/err"; fail=1
fi

# fetch_report example, offline snapshot, both backends: same
# stdout, same report file (synthetic fixture prices)
if ./mouc build examples/fetch_report.mou -o "$TMP/fr_c" >"$TMP/build.log" 2>&1 &&
   ./mouc build --backend=asm examples/fetch_report.mou -o "$TMP/fr_a" >>"$TMP/build.log" 2>&1 &&
   "$TMP/fr_c" offline >"$TMP/fr_c.out" 2>"$TMP/err" &&
   cp build/fetch_report.md "$TMP/report_c.md" &&
   "$TMP/fr_a" offline >"$TMP/fr_a.out" 2>"$TMP/err" &&
   cp build/fetch_report.md "$TMP/report_a.md" &&
   cmp -s "$TMP/fr_c.out" "$TMP/fr_a.out" &&
   cmp -s "$TMP/report_c.md" "$TMP/report_a.md" &&
   grep -q '| Widget Large | 385.00 | 270.00 | 335.13 |' "$TMP/report_c.md" &&
   grep -q 'Series X: 10.07' "$TMP/report_c.md"; then
  echo "PASS m5 fetch-report-offline (both backends, report identical)"
else
  echo "FAIL m5 fetch-report-offline"; cat "$TMP/build.log" "$TMP/err"; fail=1
fi

# multi-file assembly is deterministic (import order fixed)
if ./mouc build --backend=asm examples/fetch_report.mou -o "$TMP/det1" >"$TMP/build.log" 2>&1 &&
   cp build/fetch_report.s "$TMP/det1.s" &&
   ./mouc build --backend=asm ./examples/fetch_report.mou -o "$TMP/det2" >>"$TMP/build.log" 2>&1 &&
   cmp -s "$TMP/det1.s" build/fetch_report.s; then
  echo "PASS m5 module-asm-deterministic"
else
  echo "FAIL m5 module-asm-deterministic"; cat "$TMP/build.log"; fail=1
fi

exit $fail
