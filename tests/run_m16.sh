#!/bin/sh
# Round 8 acceptance: hash/enc/glob pure modules + IoReadDir.walk.
# m16_stdlib is self-checking (standard known-answer vectors,
# strict-decode negatives, glob semantics table); m16_walk runs
# against a fresh fixture tree with inside/outside/broken
# symlinks. Both backends, plus an ASan/UBSan runtime build.
# Offline, scratch dirs under mktemp.
set -u
cd "$(dirname "$0")/.."
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0
bad() { echo "FAIL m16 $1"; fail=1; }

make_fixture() {
  work=$1
  mkdir -p "$work/root/sub/deep" "$work/root/empty" "$work/outside"
  printf 'hello\n' > "$work/root/a.log"
  echo b > "$work/root/b.txt"
  echo hidden > "$work/root/.hidden"
  echo c > "$work/root/sub/c.log"
  echo d > "$work/root/sub/deep/d.log"
  echo e > "$work/root/sub/deep/e.txt"
  echo secret > "$work/outside/secret.log"
  ln -s a.log "$work/root/link_file"
  ln -s sub "$work/root/link_dir_in"
  ln -s ../outside "$work/root/link_out"
  ln -s nowhere "$work/root/link_broken"
}

for backend in c asm; do
  if ./mouc build --backend=$backend tests/m16_stdlib.mou \
      -o "$TMP/m16_stdlib_$backend" >"$TMP/build.log" 2>&1 &&
     "$TMP/m16_stdlib_$backend" > "$TMP/out.txt" 2> "$TMP/err.txt" &&
     grep -q 'm16 failures=\[\]' "$TMP/out.txt"; then
    echo "PASS m16 stdlib hash/enc/glob ($backend)"
  else
    bad "stdlib $backend"; cat "$TMP/build.log" "$TMP/out.txt" "$TMP/err.txt"
  fi

  work="$TMP/run_walk_$backend"
  mkdir -p "$work"
  make_fixture "$work"
  if ./mouc build --backend=$backend tests/m16_walk.mou \
      -o "$TMP/m16_walk_$backend" >"$TMP/build.log" 2>&1 &&
     (cd "$work" && "$TMP/m16_walk_$backend" > out.txt 2> err.txt) &&
     grep -q 'm16_walk failures=\[\]' "$work/out.txt" &&
     grep -q secret "$work/outside/secret.log"; then
    echo "PASS m16 walk+glob ($backend, symlink escape refused, outside intact)"
  else
    bad "walk $backend"
    cat "$TMP/build.log" "$work/out.txt" "$work/err.txt" 2>/dev/null
  fi
done

# ASan/UBSan runtime over the generated C (hash/enc/glob/walk paths)
work="$TMP/run_walk_asan"
mkdir -p "$work"
make_fixture "$work"
if ./mouc build tests/m16_walk.mou -o "$TMP/m16_walk_c" \
     >"$TMP/build.log" 2>&1 &&
   cc -std=gnu11 -Wall -Wextra -Werror -O1 -g \
     -fsanitize=address,undefined -Iruntime \
     build/m16_walk.c runtime/mou_rt.c -lm \
     -o "$TMP/m16_walk_asan" 2>"$TMP/build.log" &&
   (cd "$work" && ASAN_OPTIONS=detect_leaks=0 \
     "$TMP/m16_walk_asan" > out.txt 2> err.txt) &&
   grep -q 'm16_walk failures=\[\]' "$work/out.txt" &&
   ! grep -qE 'AddressSanitizer|runtime error' "$work/err.txt"; then
  echo "PASS m16 walk asan-runtime"
else
  bad "walk asan"; cat "$TMP/build.log" "$work/out.txt" "$work/err.txt" 2>/dev/null
fi

# structured decode error shape: code + expected + fix_hint + site
cat > "$TMP/bad_b64.mou" <<'EOF'
program bad_b64 {
  budget { cpu_ms: 1000, mem_mb: 16, net_bytes: 0 }
  caps { stdout: io.write("/dev/stdout") }
}
fn main(caps: Caps) -> Result<Unit, Err> effects [io.write]
  requires true
{
  let x = enc.base64_decode("Zm9v Yg==")?
  caps.stdout.write(x)?
  return ok(unit)
}
EOF
if ./mouc build "$TMP/bad_b64.mou" -o "$TMP/bad_b64" >"$TMP/build.log" 2>&1 &&
   ! "$TMP/bad_b64" >"$TMP/out.txt" 2>"$TMP/err.txt" &&
   grep -q '"code":"E_ENC_001"' "$TMP/err.txt" &&
   grep -q '"expected":"valid base64"' "$TMP/err.txt" &&
   grep -q '"fix_hint":"pass canonical' "$TMP/err.txt" &&
   grep -q 'at byte 4' "$TMP/err.txt"; then
  echo "PASS m16 enc error diag shape"
else
  bad "enc diag"; cat "$TMP/build.log" "$TMP/out.txt" "$TMP/err.txt"
fi

exit $fail
