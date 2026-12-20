#!/bin/sh
# Round 6 acceptance: streaming handles, atomic write, flock.
# Self-checking programs (both backends, fresh symlink fixtures),
# crash modes, multi-process lock+atomic counter, lock contention
# across processes, and a streaming run whose input exceeds the
# mem budget. Offline, scratch dirs under mktemp.
set -u
cd "$(dirname "$0")/.."
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0
note() { echo "$1"; }
bad() { echo "FAIL m14 $1"; fail=1; }

for backend in c asm; do
  for prog in m14_stream m14_atomic_lock; do
    if ! ./mouc build --backend=$backend tests/$prog.mou \
        -o "$TMP/${prog}_$backend" >"$TMP/build.log" 2>&1; then
      bad "build $prog $backend"; cat "$TMP/build.log"; continue
    fi
    work="$TMP/run_${prog}_$backend"
    mkdir -p "$work"
    echo inside > "$work/in.txt"
    echo outside-secret > "$TMP/outside_${prog}_$backend.txt"
    ln -s in.txt "$work/link_in.txt"
    ln -s "../outside_${prog}_$backend.txt" "$work/link_out.txt"
    ln -s "../outside_${prog}_$backend.txt" "$work/lock_link"
    if (cd "$work" && "$TMP/${prog}_$backend" > out.txt 2> err.txt) &&
       grep -q "$prog failures=\[\]" "$work/out.txt" &&
       grep -q outside-secret "$TMP/outside_${prog}_$backend.txt"; then
      note "PASS m14 $prog ($backend, symlink fixtures, outside intact)"
    else
      bad "$prog $backend"
      cat "$work/out.txt" "$work/err.txt" 2>/dev/null
      cat "$TMP/outside_${prog}_$backend.txt"
    fi
  done
done

# crash modes: original intact, no temp left (except SIGKILL)
./mouc build --backend=asm tests/m14_atomic_crash.mou \
  -o "$TMP/crash" >"$TMP/build.log" 2>&1 || { bad "build crash"; cat "$TMP/build.log"; }
for mode in return exit panic; do
  work="$TMP/crash_$mode"; mkdir -p "$work"
  printf 'ORIGINAL\n' > "$work/report.md"
  (cd "$work" && "$TMP/crash" $mode > out.txt 2> err.txt)
  code=$?
  want=0; [ "$mode" = exit ] && want=9; [ "$mode" = panic ] && want=3
  if [ "$code" -eq $want ] && grep -q ORIGINAL "$work/report.md" &&
     ! ls -a "$work" | grep -q 'mou-tmp'; then
    note "PASS m14 atomic crash-$mode (exit $code, original intact, no temp)"
  else
    bad "atomic crash-$mode (exit $code want $want)"
    ls -a "$work"; cat "$work/report.md" "$work/err.txt"
  fi
done
work="$TMP/crash_kill"; mkdir -p "$work"
printf 'ORIGINAL\n' > "$work/report.md"
(cd "$work" && exec "$TMP/crash" hold > out.txt 2> err.txt) &
holder=$!
i=0; while [ ! -f "$work/ready.txt" ] && [ $i -lt 100 ]; do
  sleep 0.05; i=$((i + 1)); done
kill -9 $holder 2>/dev/null; wait $holder 2>/dev/null
if grep -q ORIGINAL "$work/report.md"; then
  note "PASS m14 atomic crash-SIGKILL (original intact; temp orphan allowed: $(ls -a "$work" | grep -c mou-tmp || true))"
else
  bad "atomic crash-SIGKILL"; ls -a "$work"; cat "$work/report.md"
fi

# multi-process counter: 4 workers x 25 increments under lock
./mouc build --backend=asm tests/m14_counter.mou \
  -o "$TMP/counter" >"$TMP/build.log" 2>&1 || bad "build counter"
work="$TMP/counter_work"; mkdir -p "$work"
pids=""
w=0
while [ $w -lt 4 ]; do
  (cd "$work" && i=0; while [ $i -lt 25 ]; do
     "$TMP/counter" || exit 1; i=$((i + 1)); done) &
  pids="$pids $!"
  w=$((w + 1))
done
ok=1
for pid in $pids; do wait $pid || ok=0; done
final=$(cat "$work/counter.txt" 2>/dev/null || echo missing)
if [ $ok -eq 1 ] && [ "$final" = "100" ]; then
  note "PASS m14 lock+atomic counter (4x25 concurrent, final=100)"
else
  bad "counter final=$final ok=$ok"; ls -a "$work"
fi

# lock contention across processes: holder vs try_lock probe
./mouc build --backend=asm tests/m14_lock_hold.mou \
  -o "$TMP/hold" >"$TMP/build.log" 2>&1 || bad "build hold"
work="$TMP/hold_work"; mkdir -p "$work"
(cd "$work" && exec "$TMP/hold" > out.txt 2> err.txt) &
holder=$!
i=0; while [ ! -f "$work/ready.txt" ] && [ $i -lt 100 ]; do
  sleep 0.05; i=$((i + 1)); done
if python3 - "$work/hold.lock" <<'PY'
import fcntl, sys
f = open(sys.argv[1], "r+")
try:
    fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
    sys.exit(1)  # got the lock: holder is not holding it
except BlockingIOError:
    sys.exit(0)
PY
then
  note "PASS m14 flock held across processes (python try-lock refused)"
else
  bad "flock not held across processes"
fi
touch "$work/release.txt"
wait $holder; code=$?
if [ $code -eq 0 ] && [ -f "$work/done.txt" ]; then
  note "PASS m14 lock holder released cleanly"
else
  bad "lock holder exit=$code"; cat "$work/err.txt"
fi

# streaming memory: input larger than mem_mb budget
./mouc build --backend=asm tests/m14_stream_mem.mou \
  -o "$TMP/stream_mem" >"$TMP/build.log" 2>&1 || bad "build stream_mem"
work="$TMP/mem_work"; mkdir -p "$work"
python3 - "$work/big.log" <<'PY'
import sys
levels = ["INFO", "WARN", "ERROR"]
with open(sys.argv[1], "w") as f:
    for i in range(300000):
        f.write("2026-01-01T00:00:00 %s api request ok ms=%d trace=abcdef0123\n"
                % (levels[i % 3], i % 1000))
PY
size=$(wc -c < "$work/big.log")
if (cd "$work" && "$TMP/stream_mem" > out.txt 2> err.txt) &&
   grep -q 'total=300000 levels=3' "$work/out.txt"; then
  note "PASS m14 streaming mem (input ${size}B > mem_mb 16 budget)"
else
  bad "streaming mem"; cat "$work/out.txt" "$work/err.txt"
fi

exit $fail
