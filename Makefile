CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2
VERSION ?= 1.15.0
DIST_NAME = moulang-$(VERSION)-linux-x86_64
DIST_DIR = dist/$(DIST_NAME)

all: mouc runtime/mou_rt.o

# M6 self-hosting: bootstrap/main.c is the archived C compiler. It
# builds bootstrap/mouc, which compiles the Moulang compiler in
# selfhost/ (asm backend: as/ld only, fast) into the default ./mouc.
bootstrap/mouc: bootstrap/main.c
	$(CC) $(CFLAGS) -o $@ $<

mouc: bootstrap/mouc runtime/mou_rt.o selfhost/main.mou selfhost/common.mou \
      selfhost/lexer.mou selfhost/parser.mou selfhost/sema.mou \
      selfhost/codegen_c.mou selfhost/codegen_asm.mou selfhost/fmt.mou selfhost/lsp.mou selfhost/vendor.mou
	./bootstrap/mouc build --backend=asm selfhost/main.mou -o $@

# Prebuilt runtime object for the asm backend (bootstrap archive):
# cc compiles the runtime once here; `mouc build --backend=asm` itself
# only runs as/ld and links this object.
runtime: runtime/mou_rt.o

runtime/mou_rt.o: runtime/mou_rt.c runtime/mou_rt.h
	$(CC) -std=gnu11 -Wall -Wextra -Werror -O2 -fPIC -ffunction-sections -fdata-sections -c $< -o $@

mouc_asan: bootstrap/main.c
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -o $@ $<

test: mouc mouc_asan bootstrap/mouc runtime/mou_rt.o
	@fail=0; \
	TMP=$$(mktemp -d); \
	trap 'rm -rf "$$TMP"' EXIT; \
	for f in examples/price_watch.mou examples/hello.mou examples/price_watch_local.mou \
	         tests/ok_struct.mou tests/ok_option.mou tests/ok_contract.mou \
	         tests/ok_effects.mou tests/ok_return_path.mou tests/ok_shadow.mou \
	         tests/ok_contract_struct.mou tests/err_cap_scope.mou \
	         tests/m5_stdlib.mou tests/m5_io_dir.mou tests/m5_io_escape.mou \
	         tests/m5_mod/main.mou tests/m6_sys.mou tests/m8_stdlib.mou \
         tests/m11_stdlib.mou tests/m12_stdlib.mou tests/m12_proc.mou tests/m11_io.mou tests/m11_net.mou tests/m11_for.mou \
	         tests/m14_stream.mou tests/m14_atomic_lock.mou tests/m14_counter.mou tests/m14_lock_hold.mou \
	         tests/m14_atomic_crash.mou tests/m14_stream_mem.mou scenarios/stream_log.mou \
	         tests/m15_net_session.mou tests/m15_net_bytes.mou \
         tests/m16_stdlib.mou tests/m16_walk.mou tests/m17_interp_update.mou tests/m18_gc_churn.mou tests/m19_borrowed_and_capb.mou tests/m20_gc_generational.mou tests/m21_friction.mou \
	         examples/price_watch.mou; do \
	  if ./mouc $$f > /dev/null 2>"$$TMP/err"; then echo "PASS ok  $$f"; \
	  else echo "FAIL ok  $$f"; cat "$$TMP/err"; fail=1; fi; \
	done; \
	check_err() { \
	  if ./mouc $$1 > /dev/null 2>"$$TMP/err"; then echo "FAIL err $$1 (parsed but should not)"; fail=1; \
	  elif grep -q "\"code\":\"$$2\"" "$$TMP/err"; then echo "PASS err $$1 ($$2)"; \
	  else echo "FAIL err $$1 (want $$2)"; cat "$$TMP/err"; fail=1; fi; \
	}; \
	check_err tests/err_lex.mou E_LEX_001; \
	check_err tests/err_string.mou E_LEX_002; \
	check_err tests/err_nul.mou E_LEX_004; \
	check_err tests/err_parse.mou E_PARSE_001; \
	check_err tests/err_toplevel.mou E_PARSE_006; \
	check_err tests/err_undefined.mou E_SEMA_001; \
	check_err tests/err_undefined_module.mou E_SEMA_001; \
	check_err tests/err_for_nonlist.mou E_SEMA_002; \
	check_err tests/err_type.mou E_SEMA_002; \
	check_err tests/err_concat.mou E_SEMA_002; \
	check_err tests/err_interp_list.mou E_SEMA_006; \
	check_err tests/err_interp_lone.mou E_LEX_005; \
	check_err tests/err_interp_empty.mou E_LEX_005; \
	check_err tests/err_interp_unterm.mou E_LEX_005; \
	check_err tests/err_update_nonstruct.mou E_SEMA_010; \
	check_err tests/err_update_field.mou E_SEMA_006; \
	check_err tests/err_update_dup.mou E_SEMA_008; \
	check_err tests/err_update_type.mou E_SEMA_002; \
	check_err tests/err_result_or_type.mou E_SEMA_002; \
	check_err tests/err_effect.mou E_SEMA_004; \
	check_err tests/err_immutable.mou E_SEMA_007; \
	check_err tests/err_arity.mou E_SEMA_003; \
	check_err tests/err_cap.mou E_SEMA_006; \
	check_err tests/err_return.mou E_SEMA_002; \
	check_err tests/err_return_path.mou E_SEMA_012; \
	check_err tests/err_redecl.mou E_SEMA_008; \
	check_err tests/err_contract.mou E_SEMA_011; \
	check_err tests/err_multi.mou E_SEMA_002; \
	check_err tests/err_contract_effect.mou E_SEMA_014; \
	check_err tests/err_import_cycle.mou E_IMPORT_002; \
	check_err tests/err_import_missing.mou E_IMPORT_001; \
	check_err tests/err_import_escape.mou E_IMPORT_003; \
	check_err tests/err_import_dup.mou E_SEMA_008; \
	check_err tests/err_import_program.mou E_IMPORT_004; \
	if ./mouc tests/err_undefined.mou 2>&1 >/dev/null | grep -q '"candidates":\["price","re"\]'; then echo "PASS candidates err_undefined"; else echo "FAIL candidates err_undefined"; fail=1; fi; \
	if [ "$$(./mouc tests/err_multi.mou 2>&1 >/dev/null | grep -c E_SEMA_002)" -ge 2 ]; then echo "PASS multi-error err_multi"; else echo "FAIL multi-error err_multi"; fail=1; fi; \
	if ./mouc tests/err_parse.mou 2>&1 >/dev/null | grep -q '"level":"error".*"candidates":\[\]'; then echo "PASS diag-shape err_parse"; else echo "FAIL diag-shape err_parse"; fail=1; fi; \
	for f in tests/err_*.mou; do \
	  ./mouc $$f > /dev/null 2>"$$TMP/err"; \
	  if python3 -c 'import json,sys; [json.loads(l) for l in open(sys.argv[1]) if l.strip()]' "$$TMP/err"; then \
	    echo "PASS json-diag $$f"; else echo "FAIL json-diag $$f"; cat "$$TMP/err"; fail=1; fi; \
	done; \
	python3 -c "print('fn f() -> Str { return \"' + 'a'*5000 + '\" }')" > "$$TMP/long.mou"; \
	if [ "$$(./mouc "$$TMP/long.mou" 2>/dev/null | tr -cd 'a' | wc -c)" -ge 5000 ]; then echo "PASS long-string"; else echo "FAIL long-string"; fail=1; fi; \
	python3 -c "n=80; print('struct Big { ' + ', '.join('f%d: Int' % i for i in range(n)) + ' }'); print('fn f() -> Big { return Big { ' + ', '.join('f%d: %d' % (i,i) for i in range(n)) + ' } }')" > "$$TMP/big.mou"; \
	if ./mouc "$$TMP/big.mou" > /dev/null 2>"$$TMP/err"; then echo "PASS big-struct-80-fields"; else echo "FAIL big-struct-80-fields"; cat "$$TMP/err"; fail=1; fi; \
	python3 -c "print('fn f() -> Int effects [' + ', '.join(['net']*20) + '] requires true { return 1 }')" > "$$TMP/effects.mou"; \
	if ./mouc "$$TMP/effects.mou" > /dev/null 2>"$$TMP/err"; then echo "PASS many-effects"; else echo "FAIL many-effects"; cat "$$TMP/err"; fail=1; fi; \
	for f in examples/price_watch.mou tests/ok_*.mou tests/err_*.mou tests/m3_*.mou tests/m5_*.mou tests/m5_mod/main.mou examples/price_watch.mou "$$TMP/long.mou" "$$TMP/big.mou"; do \
	  ASAN_OPTIONS=detect_leaks=0 ./mouc_asan $$f > /dev/null 2>"$$TMP/err"; \
	  if grep -qE 'AddressSanitizer|runtime error' "$$TMP/err"; then \
	    echo "FAIL asan $$f"; cat "$$TMP/err"; fail=1; \
	  else echo "PASS asan $$f"; fi; \
	done; \
	mkdir -p build; \
	if ./mouc build examples/price_watch.mou -o build/price_watch 2>"$$TMP/err"; then echo "PASS build price_watch.mou"; else echo "FAIL build price_watch.mou"; cat "$$TMP/err"; fail=1; fi; \
	if ./mouc build examples/hello.mou -o build/hello 2>"$$TMP/err" && \
	   (cd build && rm -f hello.txt && ./hello > hello_out.txt) && \
	   grep -q 'hello moulang' build/hello_out.txt && grep -q 'hello moulang' build/hello.txt; then \
	  echo "PASS build+run hello"; else echo "FAIL build+run hello"; cat "$$TMP/err"; fail=1; fi; \
	if ./mouc build tests/err_cap_scope.mou -o build/cap_scope 2>"$$TMP/err" && \
	   ! ./build/cap_scope 2>"$$TMP/err" && grep -q 'E_CAP_001' "$$TMP/err" && grep -q '"file":"tests/err_cap_scope.mou","line":7' "$$TMP/err" && grep -q 'evil.example.net' "$$TMP/err" && grep -q '"expected":"api.example.com"' "$$TMP/err" && grep -q '"fix_hint":"[^"]' "$$TMP/err"; then \
	  echo "PASS runtime cap-scope intercept+diag"; else echo "FAIL runtime cap-scope intercept"; cat "$$TMP/err"; fail=1; fi; \
	for ns in scheme userinfo; do \
	  if ./mouc build tests/err_net_$$ns.mou -o build/net_$$ns 2>"$$TMP/err" && \
	     ! ./build/net_$$ns 2>"$$TMP/err" && grep -q 'E_CAP_001' "$$TMP/err"; then \
	    echo "PASS runtime net-$$ns intercept"; else echo "FAIL runtime net-$$ns intercept"; cat "$$TMP/err"; fail=1; fi; \
	done; \
	if sh tests/run_price_watch_local.sh > "$$TMP/err" 2>&1; then echo "PASS build+run price_watch_local"; else echo "FAIL build+run price_watch_local"; cat "$$TMP/err"; fail=1; fi; \
	run_m3() { \
	  m3_name=$$1; m3_exit=$$2; m3_pat=$$3; shift 3; \
	  if ! ./mouc build tests/m3_$$m3_name.mou -o build/m3_$$m3_name 2>"$$TMP/err"; then \
	    echo "FAIL m3 build $$m3_name"; cat "$$TMP/err"; fail=1; return; \
	  fi; \
	  timeout 15 ./build/m3_$$m3_name "$$@" >"$$TMP/out" 2>"$$TMP/err"; m3_code=$$?; \
	  if [ "$$m3_code" -eq "$$m3_exit" ] && grep -q "$$m3_pat" "$$TMP/out" "$$TMP/err"; then \
	    echo "PASS m3 $$m3_name (exit $$m3_code)"; \
	  else echo "FAIL m3 $$m3_name (exit $$m3_code, want $$m3_exit, pattern $$m3_pat)"; cat "$$TMP/out" "$$TMP/err"; fail=1; fi; \
	}; \
	run_m3 cpu 3 '"expected":"cpu_ms <= 5"'; \
	run_m3 mem 3 '"expected":"mem_mb <= 1"'; \
	run_m3 limit 1 '"expected":"io.write @limit <= 1 in fn write_twice"'; \
	run_m3 limit_ok 0 once; \
	run_m3 requires 3 '"contract":"requires"'; \
	run_m3 ensures 3 '"contract":"ensures"'; \
	run_m3 body_contract 3 '"contract":"require"'; \
	run_m3 deferred_ensure 3 '"contract":"ensure"'; \
	run_m3 args 0 'arg0=hello-args' hello-args world; \
	run_m3 proc 0 'exit=0 out=hello-proc'; \
	run_m3 proc 0 'fail_exit=1'; \
	run_m3 proc_scope 1 E_CAP_001; \
	run_m3 recursion 3 E_STACK_001; \
	if sh tests/run_m3_net_bytes.sh > "$$TMP/err" 2>&1; then echo "PASS m3 net_bytes (exit 1)"; else echo "FAIL m3 net_bytes"; cat "$$TMP/err"; fail=1; fi; \
	if sh tests/run_asm_parity.sh > "$$TMP/asm_parity.log" 2>&1; then cat "$$TMP/asm_parity.log"; else cat "$$TMP/asm_parity.log"; echo "FAIL asm parity suite"; fail=1; fi; \
	if sh tests/run_m5.sh > "$$TMP/m5.log" 2>&1; then cat "$$TMP/m5.log"; else cat "$$TMP/m5.log"; echo "FAIL m5 suite"; fail=1; fi; \
	if sh scenarios/run_scenarios.sh > "$$TMP/scenarios.log" 2>&1; then cat "$$TMP/scenarios.log"; else cat "$$TMP/scenarios.log"; echo "FAIL scenarios suite"; fail=1; fi; \
	if ./mouc build tests/m6_sys.mou -o build/m6_sys 2>"$$TMP/err" && \
	   MOU_TEST_HOME=hello-home ./build/m6_sys > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'home=hello-home missing=unset kind=1 dkind=2 mkind=2 isok=true' "$$TMP/out" && \
	   ./build/m6_sys exit7; [ $$? -eq 7 ] && \
	   ./mouc build --backend=asm tests/m6_sys.mou -o build/m6_sys_asm 2>"$$TMP/err" && \
	   MOU_TEST_HOME=hello-home ./build/m6_sys_asm > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'home=hello-home missing=unset kind=1 dkind=2 mkind=2 isok=true' "$$TMP/out" && \
	   ./build/m6_sys_asm exit7; [ $$? -eq 7 ]; then \
	  echo "PASS m6 sys/io-metadata/result.is_ok (both backends, exit 7)"; \
	else echo "FAIL m6 sys"; cat "$$TMP/out" "$$TMP/err"; fail=1; fi; \
	if ./mouc build tests/m11_stdlib.mou -o build/m11_stdlib 2>"$$TMP/err" && \
	   ./build/m11_stdlib > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'm11 failures=\[\]' "$$TMP/out" && \
	   ./mouc build --backend=asm tests/m11_stdlib.mou -o build/m11_stdlib_asm 2>"$$TMP/err" && \
	   ./build/m11_stdlib_asm > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'm11 failures=\[\]' "$$TMP/out"; then \
	  echo "PASS m11 stdlib (both backends)"; \
	else echo "FAIL m11 stdlib"; cat "$$TMP/out" "$$TMP/err"; fail=1; fi; \
	if ./mouc build tests/m12_stdlib.mou -o build/m12_stdlib 2>"$$TMP/err" && \
   ./build/m12_stdlib > "$$TMP/out" 2>"$$TMP/err" && \
   grep -q 'm12 failures=\[\]' "$$TMP/out" && \
   ./mouc build --backend=asm tests/m12_stdlib.mou -o build/m12_stdlib_asm 2>"$$TMP/err" && \
   ./build/m12_stdlib_asm > "$$TMP/out" 2>"$$TMP/err" && \
   grep -q 'm12 failures=\[\]' "$$TMP/out"; then \
  echo "PASS m12 stdlib round3 (both backends)"; \
else echo "FAIL m12 stdlib"; cat "$$TMP/out" "$$TMP/err"; fail=1; fi; \
	if ./mouc build tests/m12_proc.mou -o build/m12_proc 2>"$$TMP/err" && \
   ./build/m12_proc > "$$TMP/out" 2>"$$TMP/err" && \
   grep -q 'm12_proc failures=\[\]' "$$TMP/out" && \
   ./mouc build --backend=asm tests/m12_proc.mou -o build/m12_proc_asm 2>"$$TMP/err" && \
   ./build/m12_proc_asm > "$$TMP/out" 2>"$$TMP/err" && \
   grep -q 'm12_proc failures=\[\]' "$$TMP/out"; then \
  echo "PASS m12 proc run_with (both backends)"; \
else echo "FAIL m12 proc"; cat "$$TMP/out" "$$TMP/err"; fail=1; fi; \
	if ./mouc build tests/m11_for.mou -o "$$TMP/m11for" 2>"$$TMP/err" && "$$TMP/m11for" | grep -q 'm11_for failures=\[\]'; then echo "PASS m11 for/break/continue"; else cat "$$TMP/err"; echo "FAIL m11 for"; fail=1; fi; \
	mkdir -p "$$TMP/m11io"; \
	if ./mouc build --backend=asm tests/m11_io.mou -o "$$TMP/m11io/prog" 2>"$$TMP/err" && \
	   (cd "$$TMP/m11io" && ./prog > out.txt 2>err.txt) && \
	   grep -q 'm11_io failures=\[\]' "$$TMP/m11io/out.txt"; then \
	  echo "PASS m11 io rename/remove/append/stat"; \
	else echo "FAIL m11 io"; cat "$$TMP/m11io/out.txt" "$$TMP/m11io/err.txt" "$$TMP/err"; fail=1; fi; \
	if sh tests/run_m11_net.sh > "$$TMP/m11net.log" 2>&1; then cat "$$TMP/m11net.log"; else cat "$$TMP/m11net.log"; echo "FAIL m11 net suite"; fail=1; fi; \
	if sh tests/run_m13_net_proxy.sh > "$$TMP/m13proxy.log" 2>&1; then cat "$$TMP/m13proxy.log"; else cat "$$TMP/m13proxy.log"; echo "FAIL m13 net proxy suite"; fail=1; fi; \
	if sh tests/run_m14.sh > "$$TMP/m14.log" 2>&1; then cat "$$TMP/m14.log"; else cat "$$TMP/m14.log"; echo "FAIL m14 suite"; fail=1; fi; \
	if sh tests/run_m15.sh > "$$TMP/m15.log" 2>&1; then cat "$$TMP/m15.log"; else cat "$$TMP/m15.log"; echo "FAIL m15 suite"; fail=1; fi; \
	if sh tests/run_m16.sh > "$$TMP/m16.log" 2>&1; then cat "$$TMP/m16.log"; else cat "$$TMP/m16.log"; echo "FAIL m16 suite"; fail=1; fi; \
	if ./mouc build tests/m13_stdlib.mou -o build/m13_stdlib 2>"$$TMP/err" && \
	   ./build/m13_stdlib > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'm13 failures=\[\]' "$$TMP/out" && \
	   ./mouc build --backend=asm tests/m13_stdlib.mou -o build/m13_stdlib_asm 2>"$$TMP/err" && \
	   ./build/m13_stdlib_asm > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'm13 failures=\[\]' "$$TMP/out"; then \
	  echo "PASS m13 stdlib round5 (both backends)"; \
	else echo "FAIL m13 stdlib"; cat "$$TMP/out" "$$TMP/err"; fail=1; fi; \
	if ./mouc build tests/m17_interp_update.mou -o build/m17_interp_update 2>"$$TMP/err" && \
	   [ "$$(./build/m17_interp_update)" = "$$(printf 'base\no1\no2\nm17 failures=[]')" ] && \
	   ./mouc build --backend=asm tests/m17_interp_update.mou -o build/m17_interp_update_asm 2>"$$TMP/err" && \
	   [ "$$(./build/m17_interp_update_asm)" = "$$(printf 'base\no1\no2\nm17 failures=[]')" ]; then \
	  echo "PASS m17 interpolation/record-update (both backends, eval-once)"; \
	else echo "FAIL m17 interpolation/record-update"; cat "$$TMP/err"; fail=1; fi; \
	if ./mouc build tests/m18_gc_churn.mou -o build/m18_gc_churn 2>"$$TMP/err" && \
	   ./build/m18_gc_churn > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'm18 failures=\[\]' "$$TMP/out" && \
	   MOU_GC_THRESHOLD_KB=64 ./build/m18_gc_churn > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'm18 failures=\[\]' "$$TMP/out" && \
	   ./mouc build --backend=asm tests/m18_gc_churn.mou -o build/m18_gc_churn_asm 2>"$$TMP/err" && \
	   MOU_GC_THRESHOLD_KB=64 ./build/m18_gc_churn_asm > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'm18 failures=\[\]' "$$TMP/out"; then \
	  echo "PASS m18 gc churn (both backends, forced collection)"; \
	else echo "FAIL m18 gc churn"; cat "$$TMP/out" "$$TMP/err"; fail=1; fi; \
	if ./mouc build tests/m20_gc_generational.mou -o build/m20_gc_generational 2>"$$TMP/err" && \
	   (cd "$$TMP" && "$(CURDIR)/build/m20_gc_generational") > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'm20 failures=\[\]' "$$TMP/out" && \
	   (cd "$$TMP" && MOU_GC_THRESHOLD_KB=64 "$(CURDIR)/build/m20_gc_generational") > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'm20 failures=\[\]' "$$TMP/out" && \
	   ./mouc build --backend=asm tests/m20_gc_generational.mou -o build/m20_gc_generational_asm 2>"$$TMP/err" && \
	   (cd "$$TMP" && "$(CURDIR)/build/m20_gc_generational_asm") > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'm20 failures=\[\]' "$$TMP/out" && \
	   (cd "$$TMP" && MOU_GC_THRESHOLD_KB=64 "$(CURDIR)/build/m20_gc_generational_asm") > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q 'm20 failures=\[\]' "$$TMP/out"; then \
	  echo "PASS m20 generational gc (both backends, forced minor collection)"; \
	else echo "FAIL m20 generational gc"; cat "$$TMP/out" "$$TMP/err"; fail=1; fi; \
	if sh tests/run_fmt.sh > "$$TMP/fmt.log" 2>&1; then cat "$$TMP/fmt.log"; else cat "$$TMP/fmt.log"; echo "FAIL fmt suite"; fail=1; fi; \
	if sh tests/run_lsp.sh > "$$TMP/lsp.log" 2>&1; then cat "$$TMP/lsp.log"; else cat "$$TMP/lsp.log"; echo "FAIL lsp suite"; fail=1; fi; \
	if sh tests/run_vendor.sh > "$$TMP/vendor.log" 2>&1; then cat "$$TMP/vendor.log"; else cat "$$TMP/vendor.log"; echo "FAIL vendor suite"; fail=1; fi; \
	if sh tests/run_m19.sh > "$$TMP/m19.log" 2>&1; then cat "$$TMP/m19.log"; else cat "$$TMP/m19.log"; echo "FAIL m19 suite"; fail=1; fi; \
	if sh tests/run_m21.sh > "$$TMP/m21.log" 2>&1; then cat "$$TMP/m21.log"; else cat "$$TMP/m21.log"; echo "FAIL m21 suite"; fail=1; fi; \
	if sh tests/run_selfhost.sh > "$$TMP/selfhost.log" 2>&1; then cat "$$TMP/selfhost.log"; else cat "$$TMP/selfhost.log"; echo "FAIL selfhost parity subset"; fail=1; fi; \
	if cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -Iruntime build/m3_proc.c runtime/mou_rt.c -lm -o "$$TMP/m3_proc_asan" 2>"$$TMP/err" && \
	   ASAN_OPTIONS=detect_leaks=0 "$$TMP/m3_proc_asan" > "$$TMP/out" 2>"$$TMP/err" && \
	   grep -q hello-proc "$$TMP/out" && ! grep -qE 'AddressSanitizer|runtime error' "$$TMP/err"; then \
	  echo "PASS m3 proc asan-runtime"; else echo "FAIL m3 proc asan-runtime"; cat "$$TMP/out" "$$TMP/err"; fail=1; fi; \
	exit $$fail

# Full M6 acceptance: A/B byte-identical parity on every file.
selfhost: bootstrap/mouc runtime/mou_rt.o
	sh tests/run_selfhost.sh full

# M10 release form (v1.0): prebuilt mouc + runtime/mou_rt.h +
# runtime/mou_rt.o (runtime/ must stay next to mouc -- that is where
# mouc looks for it, see mn_locate_runtime in selfhost/main.mou),
# docs, SHA256SUMS over every shipped file, and a tarball.
# Linux x86-64 only; ARM64 is unverified (see SPEC_FOR_AI.md).
dist: mouc runtime/mou_rt.o
	rm -rf $(DIST_DIR) dist/$(DIST_NAME).tar.gz
	mkdir -p $(DIST_DIR)/runtime
	cp mouc $(DIST_DIR)/mouc
	cp runtime/mou_rt.h runtime/mou_rt.o $(DIST_DIR)/runtime/
	cp README.md SPEC_FOR_AI.md CHANGELOG.md BENCH.md LICENSE $(DIST_DIR)/
	cd $(DIST_DIR) && sha256sum mouc runtime/mou_rt.h runtime/mou_rt.o \
	  README.md SPEC_FOR_AI.md CHANGELOG.md BENCH.md LICENSE > SHA256SUMS
	cd dist && tar --sort=name --owner=0 --group=0 --numeric-owner \
	  -cf - $(DIST_NAME) | gzip -n > $(DIST_NAME).tar.gz
	@echo "dist: $(DIST_DIR)/ + dist/$(DIST_NAME).tar.gz"
	@cat $(DIST_DIR)/SHA256SUMS

clean:
	rm -f mouc mouc_asan bootstrap/mouc runtime/mou_rt.o
	rm -rf build dist

.PHONY: all runtime test selfhost dist clean
