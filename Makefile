CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -O2

mouc: compiler/main.c
	$(CC) $(CFLAGS) -o $@ $<

test: mouc
	@fail=0; \
	for f in examples/price_watch.mou tests/ok_struct.mou tests/ok_option.mou tests/ok_contract.mou tests/ok_effects.mou; do \
	  if ./mouc $$f > /dev/null 2>/tmp/mou_err; then echo "PASS ok  $$f"; \
	  else echo "FAIL ok  $$f"; cat /tmp/mou_err; fail=1; fi; \
	done; \
	check_err() { \
	  if ./mouc $$1 > /dev/null 2>/tmp/mou_err; then echo "FAIL err $$1 (parsed but should not)"; fail=1; \
	  elif grep -q "\"code\":\"$$2\"" /tmp/mou_err; then echo "PASS err $$1 ($$2)"; \
	  else echo "FAIL err $$1 (want $$2)"; cat /tmp/mou_err; fail=1; fi; \
	}; \
	check_err tests/err_lex.mou E_LEX_001; \
	check_err tests/err_string.mou E_LEX_002; \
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
	check_err tests/err_contract.mou E_SEMA_011; \
	check_err tests/err_multi.mou E_SEMA_002; \
	if ./mouc tests/err_undefined.mou 2>&1 >/dev/null | grep -q '"candidates":\["price"\]'; then echo "PASS candidates err_undefined"; else echo "FAIL candidates err_undefined"; fail=1; fi; \
	if [ "$$(./mouc tests/err_multi.mou 2>&1 >/dev/null | grep -c E_SEMA_002)" -ge 2 ]; then echo "PASS multi-error err_multi"; else echo "FAIL multi-error err_multi"; fail=1; fi; \
	exit $$fail

clean:
	rm -f mouc

.PHONY: test clean
