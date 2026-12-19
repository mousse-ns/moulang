CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -O2

mouc: compiler/main.c
	$(CC) $(CFLAGS) -o $@ $<

mouc_asan: compiler/main.c
	$(CC) -std=c11 -Wall -Wextra -O1 -g -fsanitize=address,undefined -o $@ $<

test: mouc mouc_asan
	@fail=0; \
	TMP=$$(mktemp -d); \
	trap 'rm -rf "$$TMP"' EXIT; \
	for f in examples/price_watch.mou examples/hello.mou examples/price_watch_local.mou \
	         tests/ok_struct.mou tests/ok_option.mou tests/ok_contract.mou \
	         tests/ok_effects.mou tests/ok_return_path.mou tests/ok_shadow.mou \
	         tests/ok_contract_struct.mou tests/err_cap_scope.mou; do \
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
	check_err tests/err_type.mou E_SEMA_002; \
	check_err tests/err_concat.mou E_SEMA_002; \
	check_err tests/err_effect.mou E_SEMA_004; \
	check_err tests/err_immutable.mou E_SEMA_007; \
	check_err tests/err_arity.mou E_SEMA_003; \
	check_err tests/err_cap.mou E_SEMA_006; \
	check_err tests/err_return.mou E_SEMA_002; \
	check_err tests/err_return_path.mou E_SEMA_012; \
	check_err tests/err_redecl.mou E_SEMA_008; \
	check_err tests/err_contract.mou E_SEMA_011; \
	check_err tests/err_multi.mou E_SEMA_002; \
	if ./mouc tests/err_undefined.mou 2>&1 >/dev/null | grep -q '"candidates":\["price"\]'; then echo "PASS candidates err_undefined"; else echo "FAIL candidates err_undefined"; fail=1; fi; \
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
	for f in examples/price_watch.mou tests/ok_*.mou tests/err_*.mou "$$TMP/long.mou" "$$TMP/big.mou"; do \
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
	   ! ./build/cap_scope 2>"$$TMP/err" && grep -q 'E_CAP_001' "$$TMP/err"; then \
	  echo "PASS runtime cap-scope intercept"; else echo "FAIL runtime cap-scope intercept"; cat "$$TMP/err"; fail=1; fi; \
	if sh tests/run_price_watch_local.sh > "$$TMP/err" 2>&1; then echo "PASS build+run price_watch_local"; else echo "FAIL build+run price_watch_local"; cat "$$TMP/err"; fail=1; fi; \
	exit $$fail

clean:
	rm -f mouc mouc_asan
	rm -rf build

.PHONY: test clean
