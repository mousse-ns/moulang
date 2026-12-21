#!/bin/sh
# M4 acceptance: the x86-64 asm backend must behave identically to the C
# backend on the same programs (stdout, stderr, exit code, written
# files), emit deterministic assembly, and build without invoking cc
# (only as/ld; runtime/mou_rt.o is the prebuilt bootstrap archive).
# Expects ./mouc, ./mouc_asan and runtime/mou_rt.o to exist (make test).
set -u
cd "$(dirname "$0")/.."
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0

# parity_case <name> <src> [args...]
parity_case() {
  name=$1; src=$2; shift 2
  if ! ./mouc build "$src" -o "$TMP/${name}_c" >"$TMP/build.log" 2>&1; then
    echo "FAIL asm-parity $name (C build)"; cat "$TMP/build.log"; fail=1; return
  fi
  if ! ./mouc build --backend=asm "$src" -o "$TMP/${name}_a" >"$TMP/build.log" 2>&1; then
    echo "FAIL asm-parity $name (asm build)"; cat "$TMP/build.log"; fail=1; return
  fi
  mkdir -p "$TMP/run_c" "$TMP/run_a"
  rm -f "$TMP/run_c"/* "$TMP/run_a"/*
  (cd "$TMP/run_c" && timeout 15 "$TMP/${name}_c" "$@" >out.txt 2>err.txt); c_code=$?
  (cd "$TMP/run_a" && timeout 15 "$TMP/${name}_a" "$@" >out.txt 2>err.txt); a_code=$?
  ok=1
  [ "$c_code" -eq "$a_code" ] || ok=0
  cmp -s "$TMP/run_c/out.txt" "$TMP/run_a/out.txt" || ok=0
  cmp -s "$TMP/run_c/err.txt" "$TMP/run_a/err.txt" || ok=0
  # any other files the program wrote must match too
  for f in "$TMP/run_c"/*; do
    base=$(basename "$f")
    [ "$base" = out.txt ] || [ "$base" = err.txt ] && continue
    cmp -s "$f" "$TMP/run_a/$base" || ok=0
  done
  if [ $ok -eq 1 ]; then
    echo "PASS asm-parity $name (exit $a_code)"
  else
    echo "FAIL asm-parity $name (C exit $c_code, asm exit $a_code)"
    diff "$TMP/run_c/out.txt" "$TMP/run_a/out.txt" || true
    diff "$TMP/run_c/err.txt" "$TMP/run_a/err.txt" || true
    fail=1
  fi
}

parity_case hello examples/hello.mou
parity_case coverage tests/asm_coverage.mou a b
parity_case edge tests/asm_edge.mou
parity_case cap_scope tests/err_cap_scope.mou
parity_case net_scheme tests/err_net_scheme.mou
parity_case net_userinfo tests/err_net_userinfo.mou
parity_case m3_args tests/m3_args.mou hello-args world
parity_case m3_proc tests/m3_proc.mou
parity_case m3_proc_scope tests/m3_proc_scope.mou
parity_case m3_requires tests/m3_requires.mou
parity_case m3_ensures tests/m3_ensures.mou
parity_case m3_body_contract tests/m3_body_contract.mou
parity_case m3_deferred_ensure tests/m3_deferred_ensure.mou
parity_case m3_limit tests/m3_limit.mou
parity_case m3_limit_ok tests/m3_limit_ok.mou
parity_case m3_recursion tests/m3_recursion.mou
parity_case m3_mem tests/m3_mem.mou
parity_case m5_stdlib tests/m5_stdlib.mou
parity_case m8_stdlib tests/m8_stdlib.mou
parity_case m11_stdlib tests/m11_stdlib.mou
parity_case m12_stdlib tests/m12_stdlib.mou
parity_case m12_proc tests/m12_proc.mou
parity_case m11_io tests/m11_io.mou
parity_case m11_for tests/m11_for.mou
parity_case m5_io_dir tests/m5_io_dir.mou
parity_case m5_io_escape tests/m5_io_escape.mou
parity_case m5_mod tests/m5_mod/main.mou
parity_case m17_interp_update tests/m17_interp_update.mou

# cpu budget: exit code and error code must match; the "used" figure in
# the message is timing-dependent even between two runs of one backend
if ./mouc build --backend=asm tests/m3_cpu.mou -o "$TMP/cpu_a" 2>"$TMP/build.log"; then
  timeout 15 "$TMP/cpu_a" >"$TMP/out.txt" 2>"$TMP/err.txt"; code=$?
  if [ "$code" -eq 3 ] && grep -q '"code":"E_BUDGET"' "$TMP/err.txt"; then
    echo "PASS asm-parity m3_cpu (exit 3, E_BUDGET)"
  else
    echo "FAIL asm-parity m3_cpu (exit $code)"; cat "$TMP/err.txt"; fail=1
  fi
else
  echo "FAIL asm-parity m3_cpu (asm build)"; cat "$TMP/build.log"; fail=1
fi

# local HTTP: price_watch_local and net_bytes budget, both backends
mkdir -p build/www
printf '{"price_cents": 12345}\n' > build/www/price.json
python3 -m http.server 18765 --directory build/www >/dev/null 2>&1 &
server1=$!
python3 -m http.server 18766 --directory build/www >/dev/null 2>&1 &
server2=$!
trap 'kill $server1 $server2 2>/dev/null || true; rm -rf "$TMP"' EXIT
i=0
until curl -s http://127.0.0.1:18765/price.json >/dev/null 2>&1 &&
      curl -s http://127.0.0.1:18766/price.json >/dev/null 2>&1; do
  i=$((i + 1))
  if [ "$i" -gt 50 ]; then echo "FAIL asm-parity local server did not start"; exit 1; fi
  sleep 0.1
done
# price_watch_local writes build/report_local.md relative to cwd (repo root)
rm -f build/report_local.md
if ./mouc build --backend=asm examples/price_watch_local.mou -o "$TMP/pwl_a" 2>"$TMP/build.log" &&
   "$TMP/pwl_a" >"$TMP/out.txt" 2>"$TMP/err.txt" &&
   grep -q 'price=12345' build/report_local.md; then
  echo "PASS asm-parity price_watch_local"
else
  echo "FAIL asm-parity price_watch_local"; cat "$TMP/build.log" "$TMP/err.txt"; fail=1
fi
# DNS rebinding guard: hostname scope resolving to loopback is refused
if ./mouc build --backend=asm tests/m8_dns_localhost.mou -o "$TMP/dns_a" 2>"$TMP/build.log" &&
   ! "$TMP/dns_a" >"$TMP/out.txt" 2>"$TMP/err.txt" &&
   grep -q 'E_CAP_001' "$TMP/err.txt" &&
   grep -q 'DNS rebinding guard' "$TMP/err.txt" &&
   grep -q '"fix_hint":"[^"]' "$TMP/err.txt"; then
  echo "PASS asm-parity m8_dns_rebinding_blocked"
else
  echo "FAIL asm-parity m8_dns_rebinding_blocked"; cat "$TMP/build.log" "$TMP/err.txt"; fail=1
fi
parity_case m3_net_bytes tests/m3_net_bytes.mou
kill $server1 $server2 2>/dev/null || true

# deterministic assembly: same source, twice, different path spellings
if ./mouc build --backend=asm examples/hello.mou -o "$TMP/det1" 2>"$TMP/build.log" &&
   cp build/hello.s "$TMP/det1.s" &&
   ./mouc build --asm ./examples/hello.mou -o "$TMP/det2" 2>"$TMP/build.log" &&
   cmp -s "$TMP/det1.s" build/hello.s &&
   ./mouc build --backend=asm tests/asm_coverage.mou -o "$TMP/det3" 2>"$TMP/build.log" &&
   cp build/asm_coverage.s "$TMP/det3.s" &&
   ./mouc build --backend=asm tests/asm_coverage.mou -o "$TMP/det4" 2>"$TMP/build.log" &&
   cmp -s "$TMP/det3.s" build/asm_coverage.s; then
  echo "PASS asm-deterministic"
else
  echo "FAIL asm-deterministic"; cat "$TMP/build.log"; fail=1
fi

# no cc: PATH contains only as/ld plus booby-trapped cc/gcc/clang that
# record any invocation and fail; the asm build must still succeed
mkdir -p "$TMP/nocc"
ln -s "$(command -v as)" "$TMP/nocc/as"
ln -s "$(command -v ld)" "$TMP/nocc/ld"
for tool in cc gcc clang; do
  printf '#!/bin/sh\necho %s >> "%s/cc_called"\nexit 99\n' "$tool" "$TMP" > "$TMP/nocc/$tool"
  chmod +x "$TMP/nocc/$tool"
done
if env PATH="$TMP/nocc" ./mouc build --backend=asm examples/hello.mou -o "$TMP/nocc_hello" 2>"$TMP/build.log" &&
   [ ! -e "$TMP/cc_called" ] &&
   (cd "$TMP" && rm -f hello.txt && ./nocc_hello >nocc_out.txt 2>nocc_err.txt) &&
   grep -q 'hello moulang' "$TMP/nocc_out.txt"; then
  echo "PASS asm-no-cc"
else
  echo "FAIL asm-no-cc"; cat "$TMP/build.log"; cat "$TMP/cc_called" 2>/dev/null; fail=1
fi

# compiler itself under ASan/UBSan on the asm codegen path
if ASAN_OPTIONS=detect_leaks=0 ./mouc_asan build --backend=asm tests/asm_coverage.mou -o "$TMP/cov_asan" >"$TMP/out.txt" 2>"$TMP/err.txt" &&
   ! grep -qE 'AddressSanitizer|runtime error' "$TMP/err.txt" &&
   "$TMP/cov_asan" a b >"$TMP/out.txt" 2>"$TMP/err.txt" &&
   grep -q 'args=2' "$TMP/out.txt"; then
  echo "PASS asm-compiler-asan"
else
  echo "FAIL asm-compiler-asan"; cat "$TMP/out.txt" "$TMP/err.txt"; fail=1
fi

exit $fail
