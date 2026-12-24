#!/bin/sh
# Rebased v1.5 acceptance: borrowed Reader map keys across buffer reuse,
# reader close, and forced GC, plus zero-allocation re.captures_borrowed
# (C, asm, ASM == C, forced GC, MOU_GC=off 100k mem_mb=4, ASan/UBSan).
# Offline; runs inside fresh mktemp cwds.
set -u
cd "$(dirname "$0")/.."
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0
bad() { echo "FAIL m19 $1"; fail=1; }

for backend in c asm; do
  work="$TMP/run_$backend"
  mkdir -p "$work"
  if ./mouc build --backend=$backend tests/m19_borrowed_and_capb.mou \
      -o "$TMP/m19_$backend" >"$TMP/build.log" 2>&1 &&
     (cd "$work" && "$TMP/m19_$backend" > "$TMP/out_$backend.txt" 2> "$TMP/err_$backend.txt") &&
     grep -q 'm19 failures=\[\]' "$TMP/out_$backend.txt"; then
    echo "PASS m19 borrowed+capb ($backend)"
  else
    bad "borrowed+capb $backend"
    cat "$TMP/build.log" "$TMP/out_$backend.txt" "$TMP/err_$backend.txt" 2>/dev/null
  fi

  work_gc="$TMP/run_gc_$backend"
  mkdir -p "$work_gc"
  if [ -x "$TMP/m19_$backend" ] &&
     (cd "$work_gc" && MOU_GC_THRESHOLD_KB=64 "$TMP/m19_$backend" > out.txt 2> err.txt) &&
     grep -q 'm19 failures=\[\]' "$work_gc/out.txt"; then
    echo "PASS m19 borrowed+capb forced-gc ($backend)"
  else
    bad "borrowed+capb forced-gc $backend"
    cat "$work_gc/out.txt" "$work_gc/err.txt" 2>/dev/null
  fi
done

if cmp -s "$TMP/out_c.txt" "$TMP/out_asm.txt" &&
   cmp -s "$TMP/err_c.txt" "$TMP/err_asm.txt"; then
  echo "PASS m19 asm==c stdout/stderr byte-identical"
else
  bad "asm!=c output"
  diff -u "$TMP/out_c.txt" "$TMP/out_asm.txt" | head -10
  diff -u "$TMP/err_c.txt" "$TMP/err_asm.txt" | head -10
fi

# 100k re.captures_borrowed calls inside mem_mb: 4 with MOU_GC=off (0 bytes/call)
cat > "$TMP/capb_100k.mou" <<'EOF'
program capb_100k {
  budget { cpu_ms: 15000, mem_mb: 4, net_bytes: 0 }
  caps { stdout: io.write("/dev/stdout") }
}
fn main(caps: Caps) -> Result<Unit, Err> effects [io.write] requires true {
  let line = "2026-12-24T08:00:00Z ERROR svc=api code=503 msg=timeout"
  let pat = "^(\\S+) (\\w+) svc=(\\w+) code=(\\d+) msg=(\\S+)$"
  mut i = 0
  mut hits = 0
  while i < 100000 {
    let cs = re.captures_borrowed(line, pat)?
    if cs.len == 6 && cs[4] == "503" { hits = hits + 1 }
    i = i + 1
  }
  caps.stdout.write(f"hits={hits}\n")?
  return ok(unit)
}
EOF
for backend in c asm; do
  if ./mouc build --backend=$backend "$TMP/capb_100k.mou" \
      -o "$TMP/capb_100k_$backend" >"$TMP/build.log" 2>&1 &&
     MOU_GC=off timeout 15 "$TMP/capb_100k_$backend" >"$TMP/out.txt" 2>"$TMP/err.txt" &&
     grep -q 'hits=100000' "$TMP/out.txt"; then
    echo "PASS m19 capb-100k mem_mb=4 MOU_GC=off ($backend)"
  else
    bad "capb-100k $backend"
    cat "$TMP/build.log" "$TMP/out.txt" "$TMP/err.txt" 2>/dev/null
  fi
done

# ASan/UBSan runtime over generated C
work_asan="$TMP/run_asan"
mkdir -p "$work_asan"
if ./mouc build tests/m19_borrowed_and_capb.mou -o "$TMP/m19_asan_c" \
     >"$TMP/build.log" 2>&1 &&
   cc -std=gnu11 -Wall -Wextra -Werror -O1 -g \
     -fsanitize=address,undefined -Iruntime \
     build/m19_borrowed_and_capb.c runtime/mou_rt.c -lm \
     -o "$TMP/m19_asan" 2>"$TMP/build.log" &&
   (cd "$work_asan" && ASAN_OPTIONS=detect_leaks=0 \
     "$TMP/m19_asan" > out.txt 2> err.txt) &&
   grep -q 'm19 failures=\[\]' "$work_asan/out.txt" &&
   ! grep -qE 'AddressSanitizer|runtime error' "$work_asan/err.txt"; then
  echo "PASS m19 borrowed+capb asan-runtime"
else
  bad "borrowed+capb asan"
  cat "$TMP/build.log" "$work_asan/out.txt" "$work_asan/err.txt" 2>/dev/null
fi

exit $fail
