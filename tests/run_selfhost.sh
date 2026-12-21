#!/bin/sh
# M6 self-hosting parity: the Moulang-written compiler (selfhost/)
# must behave byte-identically to the C bootstrap compiler.
#   sh tests/run_selfhost.sh          subset (make test): build A with
#                                     the bootstrap (asm backend), AST
#                                     + diagnostics parity on every
#                                     source file, generated-code
#                                     parity (both backends) on a
#                                     representative subset
#   sh tests/run_selfhost.sh full     acceptance: generated-code parity
#                                     on every file, A compiles the
#                                     compiler source to B, B repeats
#                                     the whole parity suite, A/B/boot
#                                     generated code for selfhost/
#                                     itself compared byte for byte
# Bootstrap compiler: $MOUC_BOOT, else bootstrap/mouc, else ./mouc.
set -u
cd "$(dirname "$0")/.."
MODE=${1:-subset}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0
pass_count=0
fail_count=0

BOOT=${MOUC_BOOT:-}
if [ -z "$BOOT" ]; then
  if [ -x bootstrap/mouc ]; then BOOT=./bootstrap/mouc; else BOOT=./mouc; fi
fi

note_pass() { echo "PASS selfhost $1"; pass_count=$((pass_count + 1)); }
note_fail() {
  echo "FAIL selfhost $1"; fail=1; fail_count=$((fail_count + 1))
}

# Build A: bootstrap compiles the Moulang compiler (asm backend).
if ! "$BOOT" build --backend=asm selfhost/main.mou -o "$TMP/mouc_a" \
     >"$TMP/build_a.log" 2>&1; then
  echo "FAIL selfhost build-A"; cat "$TMP/build_a.log"; exit 1
fi
note_pass "build-A (bootstrap -> A, asm backend)"
A=$TMP/mouc_a

ALL_FILES="tests/*.mou examples/*.mou tests/m5_mod/main.mou selfhost/main.mou"
GEN_SUBSET="examples/hello.mou examples/price_watch_local.mou
  tests/ok_struct.mou tests/ok_contract_struct.mou tests/m5_stdlib.mou
  tests/m5_mod/main.mou tests/err_cap_scope.mou tests/asm_coverage.mou
  tests/asm_edge.mou examples/fetch_report.mou tests/m6_sys.mou
  tests/m8_stdlib.mou tests/m11_stdlib.mou tests/m12_stdlib.mou tests/m12_proc.mou tests/m11_io.mou tests/m11_net.mou tests/m11_for.mou
  tests/m14_stream.mou tests/m14_atomic_lock.mou scenarios/stream_log.mou
  tests/m15_net_session.mou tests/m15_net_bytes.mou
  tests/m16_stdlib.mou tests/m16_walk.mou tests/m17_interp_update.mou"

# ast_parity <compiler> <label>: AST stdout, diagnostics stderr and
# exit code must match the bootstrap on every file.
ast_parity() {
  comp=$1; label=$2
  for f in $ALL_FILES; do
    "$BOOT" "$f" >"$TMP/boot.out" 2>"$TMP/boot.err"; boot_code=$?
    "$comp" "$f" >"$TMP/comp.out" 2>"$TMP/comp.err"; comp_code=$?
    if [ "$boot_code" -eq "$comp_code" ] &&
       cmp -s "$TMP/boot.out" "$TMP/comp.out" &&
       cmp -s "$TMP/boot.err" "$TMP/comp.err"; then
      note_pass "$label ast $f (exit $comp_code)"
    else
      note_fail "$label ast $f (boot exit $boot_code, $label exit $comp_code)"
      diff "$TMP/boot.err" "$TMP/comp.err" | head -5
      diff "$TMP/boot.out" "$TMP/comp.out" | head -5
    fi
  done
}

stem_of() {
  base=$(basename "$1")
  echo "${base%.*}" | tr -c 'A-Za-z0-9_-' '_'
}

# gen_parity <compiler> <label> <files...>: build mode, both backends;
# exit code, stdout, stderr and the generated build/<stem>.c|.s file
# must match the bootstrap byte for byte.
gen_parity() {
  comp=$1; label=$2; shift 2
  for f in "$@"; do
    stem=$(stem_of "$f")
    for backend in ${GEN_BACKENDS:-c asm}; do
      rm -f "build/$stem.c" "build/$stem.s"
      "$BOOT" build --backend=$backend "$f" -o "$TMP/prog_boot" \
        >"$TMP/boot.out" 2>"$TMP/boot.err"; boot_code=$?
      if [ "$backend" = c ]; then gen=build/$stem.c; else gen=build/$stem.s; fi
      if [ -f "$gen" ]; then cp "$gen" "$TMP/gen_boot"; else rm -f "$TMP/gen_boot"; fi
      rm -f "build/$stem.c" "build/$stem.s"
      "$comp" build --backend=$backend "$f" -o "$TMP/prog_comp" \
        >"$TMP/comp.out" 2>"$TMP/comp.err"; comp_code=$?
      ok=1
      [ "$boot_code" -eq "$comp_code" ] || ok=0
      cmp -s "$TMP/boot.out" "$TMP/comp.out" || ok=0
      cmp -s "$TMP/boot.err" "$TMP/comp.err" || ok=0
      if [ -f "$TMP/gen_boot" ] || [ -f "$gen" ]; then
        cmp -s "$TMP/gen_boot" "$gen" || ok=0
      fi
      if [ $ok -eq 1 ]; then
        note_pass "$label gen-$backend $f (exit $comp_code)"
      else
        note_fail "$label gen-$backend $f (boot exit $boot_code, $label exit $comp_code)"
        diff "$TMP/boot.err" "$TMP/comp.err" | head -5
        if [ -f "$TMP/gen_boot" ] && [ -f "$gen" ]; then
          diff "$TMP/gen_boot" "$gen" | head -10
        fi
      fi
    done
  done
}

# CLI parity: usage errors, missing file, directory source, bad backend.
cli_parity() {
  comp=$1; label=$2
  for args in "" "build" "build --backend=rust examples/hello.mou" \
              "examples/hello.mou extra" "no_such_file_xyz.mou" \
              "tests" "build no_such_file_xyz.mou -o $TMP/x"; do
    # shellcheck disable=SC2086
    "$BOOT" $args >"$TMP/boot.out" 2>"$TMP/boot.err"; boot_code=$?
    # shellcheck disable=SC2086
    "$comp" $args >"$TMP/comp.out" 2>"$TMP/comp.err"; comp_code=$?
    sed -i "s|$BOOT|MOUC|g" "$TMP/boot.err" "$TMP/boot.out"
    sed -i "s|$comp|MOUC|g" "$TMP/comp.err" "$TMP/comp.out"
    if [ "$boot_code" -eq "$comp_code" ] &&
       cmp -s "$TMP/boot.out" "$TMP/comp.out" &&
       cmp -s "$TMP/boot.err" "$TMP/comp.err"; then
      note_pass "$label cli [$args] (exit $comp_code)"
    else
      note_fail "$label cli [$args] (boot exit $boot_code, $label exit $comp_code)"
      diff "$TMP/boot.err" "$TMP/comp.err" | head -5
    fi
  done
}

ast_parity "$A" A
# asm generation parity on the whole subset; C generation parity on a
# smaller set in subset mode (each case runs cc twice)
# shellcheck disable=SC2086
GEN_BACKENDS=asm gen_parity "$A" A $GEN_SUBSET
if [ "$MODE" = full ]; then
  # shellcheck disable=SC2086
  GEN_BACKENDS=c gen_parity "$A" A $GEN_SUBSET
else
  GEN_BACKENDS=c gen_parity "$A" A examples/hello.mou tests/m5_stdlib.mou \
    tests/m5_mod/main.mou examples/fetch_report.mou tests/m6_sys.mou \
    tests/m8_stdlib.mou tests/m11_stdlib.mou tests/m11_io.mou tests/m11_net.mou tests/m11_for.mou
fi
cli_parity "$A" A

if [ "$MODE" = full ]; then
  # shellcheck disable=SC2086
  gen_parity "$A" A $(ls tests/*.mou examples/*.mou) \
    tests/m5_mod/main.mou
  # A compiles the compiler source -> B (asm backend, proc as/ld only)
  if ! "$A" build --backend=asm selfhost/main.mou -o "$TMP/mouc_b" \
       >"$TMP/build_b.log" 2>&1; then
    echo "FAIL selfhost build-B"; cat "$TMP/build_b.log"; fail=1
  else
    note_pass "build-B (A -> B, asm backend)"
    B=$TMP/mouc_b
    ast_parity "$B" B
    # shellcheck disable=SC2086
    gen_parity "$B" B $(ls tests/*.mou examples/*.mou) \
      tests/m5_mod/main.mou
    cli_parity "$B" B
    # A/B/bootstrap generated code for the compiler source itself,
    # both backends, byte for byte. (Backend c generation only here:
    # the generated C is compared, not compiled, so no cc timeout.)
    for backend in ${GEN_BACKENDS:-c asm}; do
      if [ "$backend" = c ]; then gen=build/main.c; else gen=build/main.s; fi
      "$BOOT" build --backend=$backend selfhost/main.mou \
        -o "$TMP/self_boot" >"$TMP/boot.out" 2>"$TMP/boot.err"
      boot_code=$?
      cp "$gen" "$TMP/self_gen_boot" 2>/dev/null || rm -f "$TMP/self_gen_boot"
      "$A" build --backend=$backend selfhost/main.mou \
        -o "$TMP/self_a" >"$TMP/comp.out" 2>"$TMP/comp.err"
      a_code=$?
      cp "$gen" "$TMP/self_gen_a" 2>/dev/null || rm -f "$TMP/self_gen_a"
      "$B" build --backend=$backend selfhost/main.mou \
        -o "$TMP/self_b" >"$TMP/comp2.out" 2>"$TMP/comp2.err"
      b_code=$?
      ok=1
      [ "$boot_code" -eq 0 ] && [ "$a_code" -eq 0 ] && [ "$b_code" -eq 0 ] || ok=0
      cmp -s "$TMP/self_gen_boot" "$TMP/self_gen_a" || ok=0
      cmp -s "$TMP/self_gen_boot" "$gen" || ok=0
      cmp -s "$TMP/boot.err" "$TMP/comp.err" || ok=0
      cmp -s "$TMP/boot.err" "$TMP/comp2.err" || ok=0
      if [ $ok -eq 1 ]; then
        note_pass "self-gen-$backend boot/A/B identical ($(wc -c < "$gen") bytes)"
      else
        note_fail "self-gen-$backend (boot $boot_code A $a_code B $b_code)"
        diff "$TMP/self_gen_boot" "$TMP/self_gen_a" | head -5
        diff "$TMP/self_gen_boot" "$gen" | head -5
      fi
    done
    # B builds the compiler once more; the result must still work.
    if "$B" build --backend=asm selfhost/main.mou -o "$TMP/mouc_c" \
         >"$TMP/build_c.log" 2>&1 &&
       "$TMP/mouc_c" examples/hello.mou >"$TMP/c.out" 2>"$TMP/c.err" &&
       "$BOOT" examples/hello.mou >"$TMP/boot.out" 2>"$TMP/boot.err" &&
       cmp -s "$TMP/c.out" "$TMP/boot.out" &&
       cmp -s "$TMP/c.err" "$TMP/boot.err"; then
      note_pass "build-C (B -> C, hello AST identical)"
    else
      note_fail "build-C"; cat "$TMP/build_c.log"
    fi
  fi
fi

echo "selfhost parity: $pass_count passed, $fail_count failed (mode=$MODE)"
exit $fail
