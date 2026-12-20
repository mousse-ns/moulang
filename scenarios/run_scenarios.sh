#!/bin/sh
# Scenario coverage matrix runner: build each scenarios/<name>.mou,
# run it and its Python counterpart on the same synthetic fixtures,
# and require identical stdout and exit code. Side-effect gaps that
# stdout cannot show (copy-vs-move, append-vs-truncate) are checked
# explicitly and reported as GAP lines, not hidden. Offline.
# Usage: sh scenarios/run_scenarios.sh   (from anywhere)
set -u
cd "$(dirname "$0")/.." || exit 1
fail=0
mkdir -p build/scenarios scenarios/work
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# fresh work area: organize inboxes + watch history
rm -rf scenarios/work/inbox_mou scenarios/work/inbox_py \
  scenarios/work/organized_mou scenarios/work/organized_py \
  scenarios/work/watch_history_mou.log \
  scenarios/work/watch_history_py.log
cp -r scenarios/fixtures/inbox scenarios/work/inbox_mou
cp -r scenarios/fixtures/inbox scenarios/work/inbox_py

run_pair() {
  name=$1
  want_exit=$2
  if ! ./mouc build --backend=asm "scenarios/$name.mou" \
      -o "build/scenarios/$name" 2>"$TMP/err"; then
    echo "FAIL build scenarios/$name.mou"; cat "$TMP/err"; fail=1
    return
  fi
  "./build/scenarios/$name" >"$TMP/mou.out" 2>"$TMP/mou.err"
  mou_exit=$?
  python3 "scenarios/$name.py" >"$TMP/py.out" 2>"$TMP/py.err"
  py_exit=$?
  mou_lines=$(wc -l < "scenarios/$name.mou")
  py_lines=$(wc -l < "scenarios/$name.py")
  if [ "$mou_exit" -eq "$want_exit" ] && [ "$py_exit" -eq "$want_exit" ] \
      && diff -q "$TMP/mou.out" "$TMP/py.out" >/dev/null; then
    echo "PASS scenario $name (exit $mou_exit, mou $mou_lines lines, py $py_lines lines, stdout identical)"
  else
    echo "FAIL scenario $name (mou exit $mou_exit, py exit $py_exit, want $want_exit)"
    diff "$TMP/mou.out" "$TMP/py.out" || true
    cat "$TMP/mou.err" "$TMP/py.err"
    fail=1
  fi
}

run_pair fetch_report 0
run_pair log_batch 0
run_pair api_merge 0
run_pair file_organize 0
# gap evidence: Python moved the files, Moulang could only copy
mou_left=$(ls scenarios/work/inbox_mou | wc -l)
py_left=$(ls scenarios/work/inbox_py | wc -l)
if [ "$mou_left" -eq 8 ] && [ "$py_left" -eq 0 ]; then
  echo "GAP  file_organize: no rename/delete, mou inbox still holds $mou_left originals, py holds $py_left"
else
  echo "FAIL file_organize side effects (mou left $mou_left, py left $py_left)"
  fail=1
fi
run_pair csv_json_convert 0
run_pair watch_diff 2
# second run: history append (py) vs truncate (mou)
./build/scenarios/watch_diff >/dev/null 2>&1
python3 scenarios/watch_diff.py >/dev/null 2>&1
mou_hist=$(wc -l < scenarios/work/watch_history_mou.log)
py_hist=$(wc -l < scenarios/work/watch_history_py.log)
if [ "$mou_hist" -eq 1 ] && [ "$py_hist" -eq 2 ]; then
  echo "GAP  watch_diff: no append across runs, mou history $mou_hist line after 2 runs, py $py_hist lines"
else
  echo "FAIL watch_diff history (mou $mou_hist, py $py_hist)"
  fail=1
fi
run_pair text_extract 0
run_pair proc_orchestrate 0

exit $fail
