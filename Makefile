CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -O2

mouc: compiler/main.c
	$(CC) $(CFLAGS) -o $@ $<

test: mouc
	@fail=0; \
	for f in examples/price_watch.mou tests/ok_struct.mou tests/ok_option.mou; do \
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
	exit $$fail

clean:
	rm -f mouc

.PHONY: test clean
