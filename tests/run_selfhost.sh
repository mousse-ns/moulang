#!/bin/sh
# Self-hosting fixed-point & parity verification (Tier 2 contract):
#   BOOT (Stage-0 seed: $MOUC_BOOT, else bootstrap/mouc, else ./mouc)
#     compiles selfhost/main.mou -> Stage-1 A (asm backend).
#   A compiles selfhost/main.mou -> Stage-2 B (asm backend).
#   Contract:
#     1. A == B fixed point: byte-identical AST stdout, diagnostics
#        stderr, exit codes, generated build/<stem>.c|.s, CLI output,
#        and compiler self-generation (self-gen-asm; self-gen-c in full).
#     2. Runtime behavioral sanity vs BOOT on BOOT_RUNTIME (legacy
#        v1.2-compatible programs only; post-v1.2 syntax tests are
#        compared A == B and never fail against Stage-0 BOOT).
#
#   sh tests/run_selfhost.sh          subset (make test): A==B AST/diag
#                                     on all files, A==B asm on
#                                     GEN_SUBSET, A==B C on C_SUBSET,
#                                     A==B CLI, A==B self-gen-asm, and
#                                     BOOT runtime sanity on BOOT_RUNTIME.
#   sh tests/run_selfhost.sh full     acceptance (make selfhost): A==B
#                                     AST/diag + gen-c + gen-asm on every
#                                     tests/*.mou, examples/*.mou, and
#                                     tests/m5_mod/main.mou, A==B CLI,
#                                     A==B self-gen-c & self-gen-asm,
#                                     build-C (B -> C, hello AST A==C),
#                                     and BOOT runtime sanity.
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

# Build Stage-1 A: Stage-0 seed (bootstrap) compiles selfhost/ (asm backend).
if ! "$BOOT" build --backend=asm selfhost/main.mou -o "$TMP/mouc_a" \
     >"$TMP/build_a.log" 2>&1; then
  echo "FAIL selfhost build-A"; cat "$TMP/build_a.log"; exit 1
fi
note_pass "build-A (bootstrap -> A, asm backend)"
A=$TMP/mouc_a

# Build Stage-2 B: A compiles selfhost/ -> B (asm backend, as/ld only).
if ! "$A" build --backend=asm selfhost/main.mou -o "$TMP/mouc_b" \
     >"$TMP/build_b.log" 2>&1; then
  echo "FAIL selfhost build-B"; cat "$TMP/build_b.log"; exit 1
fi
note_pass "build-B (A -> B, asm backend)"
B=$TMP/mouc_b

ALL_FILES="tests/*.mou examples/*.mou tests/m5_mod/main.mou selfhost/main.mou"
GEN_SUBSET="examples/hello.mou examples/price_watch_local.mou
  tests/ok_struct.mou tests/ok_contract_struct.mou tests/m5_stdlib.mou
  tests/m5_mod/main.mou tests/err_cap_scope.mou tests/asm_coverage.mou
  tests/asm_edge.mou examples/fetch_report.mou tests/m6_sys.mou
  tests/m8_stdlib.mou tests/m11_stdlib.mou tests/m12_stdlib.mou tests/m12_proc.mou tests/m11_io.mou tests/m11_net.mou tests/m11_for.mou
  tests/m14_stream.mou tests/m14_atomic_lock.mou scenarios/stream_log.mou
  tests/m15_net_session.mou tests/m15_net_bytes.mou
  tests/m16_stdlib.mou tests/m16_walk.mou tests/m17_interp_update.mou
  tests/m18_gc_churn.mou tests/m19_borrowed_and_capb.mou
  tests/m21_friction.mou"
C_SUBSET="examples/hello.mou tests/m5_stdlib.mou
  tests/m5_mod/main.mou examples/fetch_report.mou tests/m6_sys.mou
  tests/m8_stdlib.mou tests/m11_stdlib.mou tests/m11_io.mou
  tests/m11_net.mou tests/m11_for.mou"
# Legacy v1.2-compatible programs checked for runtime equivalence vs BOOT.
BOOT_RUNTIME=${BOOT_RUNTIME:-"examples/hello.mou tests/m5_stdlib.mou tests/m8_stdlib.mou"}

# ast_parity <c1> <c2> <label>: AST stdout, diagnostics stderr and
# exit code must match byte-for-byte between c1 and c2.
ast_parity() {
  c1=$1; c2=$2; label=$3
  for f in $ALL_FILES; do
    "$c1" "$f" >"$TMP/c1.out" 2>"$TMP/c1.err"; c1_code=$?
    "$c2" "$f" >"$TMP/c2.out" 2>"$TMP/c2.err"; c2_code=$?
    if [ "$c1_code" -eq "$c2_code" ] &&
       cmp -s "$TMP/c1.out" "$TMP/c2.out" &&
       cmp -s "$TMP/c1.err" "$TMP/c2.err"; then
      note_pass "$label ast $f (exit $c2_code)"
    else
      note_fail "$label ast $f (c1 exit $c1_code, c2 exit $c2_code)"
      diff "$TMP/c1.err" "$TMP/c2.err" | head -5
      diff "$TMP/c1.out" "$TMP/c2.out" | head -5
    fi
  done
}

stem_of() {
  base=$(basename "$1")
  # printf avoids trailing newline being translated to '_' by tr.
  printf '%s' "${base%.*}" | tr -c 'A-Za-z0-9_-' '_'
}

# gen_parity <c1> <c2> <label> <files...>: build mode; exit code,
# stdout, stderr and generated build/<stem>.c|.s must match byte-for-byte.
gen_parity() {
  c1=$1; c2=$2; label=$3; shift 3
  for f in "$@"; do
    stem=$(stem_of "$f")
    for backend in ${GEN_BACKENDS:-c asm}; do
      if [ "$backend" = c ]; then gen=build/$stem.c; else gen=build/$stem.s; fi
      rm -f "build/$stem.c" "build/$stem.s" "$TMP/gen_c1"
      "$c1" build --backend=$backend "$f" -o "$TMP/prog_c1" \
        >"$TMP/c1.out" 2>"$TMP/c1.err"; c1_code=$?
      if [ -f "$gen" ]; then cp "$gen" "$TMP/gen_c1"; fi
      rm -f "build/$stem.c" "build/$stem.s"
      "$c2" build --backend=$backend "$f" -o "$TMP/prog_c2" \
        >"$TMP/c2.out" 2>"$TMP/c2.err"; c2_code=$?
      ok=1
      [ "$c1_code" -eq "$c2_code" ] || ok=0
      cmp -s "$TMP/c1.out" "$TMP/c2.out" || ok=0
      cmp -s "$TMP/c1.err" "$TMP/c2.err" || ok=0
      if [ -f "$TMP/gen_c1" ] || [ -f "$gen" ]; then
        if [ -f "$TMP/gen_c1" ] && [ -f "$gen" ]; then
          cmp -s "$TMP/gen_c1" "$gen" || ok=0
        else
          ok=0
        fi
      fi
      if [ $ok -eq 1 ]; then
        note_pass "$label gen-$backend $f (exit $c2_code)"
      else
        note_fail "$label gen-$backend $f (c1 exit $c1_code, c2 exit $c2_code)"
        diff "$TMP/c1.err" "$TMP/c2.err" | head -5
        if [ -f "$TMP/gen_c1" ] && [ -f "$gen" ]; then
          diff "$TMP/gen_c1" "$gen" | head -10
        fi
      fi
    done
  done
}

# CLI parity: usage errors, missing file, directory source, bad backend.
cli_parity() {
  c1=$1; c2=$2; label=$3
  for args in "" "build" "build --backend=rust examples/hello.mou" \
              "examples/hello.mou extra" "no_such_file_xyz.mou" \
              "tests" "build no_such_file_xyz.mou -o $TMP/x"; do
    # shellcheck disable=SC2086
    "$c1" $args >"$TMP/c1.out" 2>"$TMP/c1.err"; c1_code=$?
    # shellcheck disable=SC2086
    "$c2" $args >"$TMP/c2.out" 2>"$TMP/c2.err"; c2_code=$?
    sed -i "s|$c1|MOUC|g" "$TMP/c1.err" "$TMP/c1.out"
    sed -i "s|$c2|MOUC|g" "$TMP/c2.err" "$TMP/c2.out"
    if [ "$c1_code" -eq "$c2_code" ] &&
       cmp -s "$TMP/c1.out" "$TMP/c2.out" &&
       cmp -s "$TMP/c1.err" "$TMP/c2.err"; then
      note_pass "$label cli [$args] (exit $c2_code)"
    else
      note_fail "$label cli [$args] (c1 exit $c1_code, c2 exit $c2_code)"
      diff "$TMP/c1.err" "$TMP/c2.err" | head -5
    fi
  done
}

# self_gen_parity <c1> <c2> <label> <backends...>: compare generated
# code for selfhost/main.mou itself byte-for-byte between A and B.
self_gen_parity() {
  c1=$1; c2=$2; label=$3; shift 3
  for backend in "$@"; do
    if [ "$backend" = c ]; then gen=build/main.c; else gen=build/main.s; fi
    rm -f "build/main.c" "build/main.s" "$TMP/self_gen_c1"
    "$c1" build --backend=$backend selfhost/main.mou \
      -o "$TMP/self_c1" >"$TMP/c1.out" 2>"$TMP/c1.err"
    c1_code=$?
    [ -f "$gen" ] && cp "$gen" "$TMP/self_gen_c1"
    rm -f "build/main.c" "build/main.s"
    "$c2" build --backend=$backend selfhost/main.mou \
      -o "$TMP/self_c2" >"$TMP/c2.out" 2>"$TMP/c2.err"
    c2_code=$?
    ok=1
    [ "$c1_code" -eq 0 ] && [ "$c2_code" -eq 0 ] || ok=0
    if [ -f "$TMP/self_gen_c1" ] && [ -f "$gen" ]; then
      cmp -s "$TMP/self_gen_c1" "$gen" || ok=0
    else
      ok=0
    fi
    cmp -s "$TMP/c1.out" "$TMP/c2.out" || ok=0
    cmp -s "$TMP/c1.err" "$TMP/c2.err" || ok=0
    if [ $ok -eq 1 ]; then
      note_pass "$label self-gen-$backend identical ($(wc -c < "$gen") bytes)"
    else
      note_fail "$label self-gen-$backend (c1 $c1_code c2 $c2_code)"
      diff "$TMP/c1.err" "$TMP/c2.err" | head -5
      if [ -f "$TMP/self_gen_c1" ] && [ -f "$gen" ]; then
        diff "$TMP/self_gen_c1" "$gen" | head -5
      fi
    fi
  done
}

# boot_runtime_parity: runtime behavioral sanity check comparing BOOT
# (Stage-0 seed) against Stage-2 B on legacy v1.2-compatible programs.
boot_runtime_parity() {
  for f in $BOOT_RUNTIME; do
    if ! "$BOOT" build --backend=asm "$f" -o "$TMP/rt_boot" \
         >"$TMP/rt_b.log" 2>&1 ||
       ! "$B" build --backend=asm "$f" -o "$TMP/rt_b" \
         >"$TMP/rt_2.log" 2>&1; then
      note_fail "boot-runtime $f (build)"
      cat "$TMP/rt_b.log" "$TMP/rt_2.log" | head -10
      continue
    fi
    rm -rf "$TMP/run_boot" "$TMP/run_b"
    mkdir -p "$TMP/run_boot" "$TMP/run_b"
    (cd "$TMP/run_boot" && timeout 15 "$TMP/rt_boot" >out.txt 2>err.txt)
    boot_code=$?
    (cd "$TMP/run_b" && timeout 15 "$TMP/rt_b" >out.txt 2>err.txt)
    b_code=$?
    ok=1
    [ "$boot_code" -eq "$b_code" ] || ok=0
    cmp -s "$TMP/run_boot/out.txt" "$TMP/run_b/out.txt" || ok=0
    cmp -s "$TMP/run_boot/err.txt" "$TMP/run_b/err.txt" || ok=0
    # Verify any extra files written match in both directions.
    (cd "$TMP/run_boot" && ls -1A | sort) > "$TMP/files_boot"
    (cd "$TMP/run_b" && ls -1A | sort) > "$TMP/files_b"
    cmp -s "$TMP/files_boot" "$TMP/files_b" || ok=0
    for wf in $(cat "$TMP/files_boot"); do
      [ "$wf" = out.txt ] || [ "$wf" = err.txt ] && continue
      cmp -s "$TMP/run_boot/$wf" "$TMP/run_b/$wf" || ok=0
    done
    if [ $ok -eq 1 ]; then
      note_pass "boot-runtime $f (exit $b_code)"
    else
      note_fail "boot-runtime $f (boot exit $boot_code, B exit $b_code)"
      diff "$TMP/run_boot/out.txt" "$TMP/run_b/out.txt" | head -5
      diff "$TMP/run_boot/err.txt" "$TMP/run_b/err.txt" | head -5
    fi
  done
}

ast_parity "$A" "$B" "A==B"
if [ "$MODE" = full ]; then
  # shellcheck disable=SC2086
  gen_parity "$A" "$B" "A==B" $(ls tests/*.mou examples/*.mou) \
    tests/m5_mod/main.mou
  cli_parity "$A" "$B" "A==B"
  # shellcheck disable=SC2086
  self_gen_parity "$A" "$B" "A==B" ${GEN_BACKENDS:-c asm}
  # Stage-2 B builds Stage-3 C; C must agree with A on hello AST.
  if "$B" build --backend=asm selfhost/main.mou -o "$TMP/mouc_c" \
       >"$TMP/build_c.log" 2>&1 &&
     "$TMP/mouc_c" examples/hello.mou >"$TMP/c.out" 2>"$TMP/c.err" &&
     "$A" examples/hello.mou >"$TMP/a.out" 2>"$TMP/a.err" &&
     cmp -s "$TMP/c.out" "$TMP/a.out" &&
     cmp -s "$TMP/c.err" "$TMP/a.err"; then
    note_pass "build-C (B -> C, hello AST A==C)"
  else
    note_fail "build-C"; cat "$TMP/build_c.log"
  fi
else
  # shellcheck disable=SC2086
  GEN_BACKENDS=asm gen_parity "$A" "$B" "A==B" $GEN_SUBSET
  # shellcheck disable=SC2086
  GEN_BACKENDS=c gen_parity "$A" "$B" "A==B" $C_SUBSET
  cli_parity "$A" "$B" "A==B"
  self_gen_parity "$A" "$B" "A==B" asm
fi
boot_runtime_parity

echo "selfhost A==B fixed-point: $pass_count passed, $fail_count failed (mode=$MODE)"
exit $fail
