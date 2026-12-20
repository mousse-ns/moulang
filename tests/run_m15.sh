#!/bin/sh
# m15 net session/pager acceptance: local synthetic flaky +
# paginated API on 127.0.0.1:18772, both backends, offline.
# Flaky 500/500/200, dropped connections, Retry-After, rate-limit
# spacing, deadline/@limit/net_bytes budgets, cursor + page
# pagination, cursor-loop refusal, max_pages/max_bytes budgets.
set -u
cd "$(dirname "$0")/.." || exit 1
TMP=$(mktemp -d)
python3 - >"$TMP/server.log" 2>&1 <<'PY' &
import json, time
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import urlparse, parse_qs

counts = {}
arrivals = {}

def bump(key):
    counts[key] = counts.get(key, 0) + 1
    return counts[key]

class H(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass
    def _reply(self, code, body=b"", extra=None):
        if isinstance(body, str):
            body = body.encode()
        self.send_response(code)
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
    def _handle(self):
        u = urlparse(self.path)
        q = {k: v[0] for k, v in parse_qs(u.query).items()}
        run = q.get("run", "?")
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n) if n else b""
        path = u.path
        if path == "/flaky":
            c = bump("flaky-" + run)
            if c < 3:
                self._reply(500, "boom")
            else:
                self._reply(200, '{"ok":true}')
        elif path == "/drop":
            c = bump("drop-" + run)
            if c < 3:
                self.connection.close()  # curl: empty reply
            else:
                self._reply(200, '{"ok":true}')
        elif path == "/flaky-post":
            c = bump("flaky-post-" + run)
            if c < 2:
                self._reply(503, "busy")
            else:
                self._reply(200, "method=%s body=%s" % (
                    self.command, body.decode("utf-8", "replace")))
        elif path == "/retry-after":
            c = bump("retry-after-" + run)
            if c < 2:
                self._reply(429, "slow down", {"Retry-After": "1"})
            else:
                self._reply(200, '{"ok":true}')
        elif path == "/always500":
            bump("always500-" + run)
            self._reply(500, "always")
        elif path == "/big500":
            bump("big500-" + run)
            self._reply(500, "x" * 100)
        elif path == "/count404":
            bump("count404-" + run)
            self._reply(404, "nope")
        elif path == "/count":
            self._reply(200, str(counts.get(q.get("key", ""), 0)))
        elif path == "/tick":
            arrivals.setdefault(run, []).append(time.monotonic())
            self._reply(200, str(bump("tick-" + run)))
        elif path == "/items":
            cur = q.get("cursor", "")
            pages = {
                "": {"items": [1, 2], "next_cursor": "a+b/c="},
                "a+b/c=": {"items": [3], "next_cursor": "z"},
                "z": {"items": [4, 5], "next_cursor": None},
            }
            if cur in pages:
                self._reply(200, json.dumps(pages[cur]))
            else:
                self._reply(400, "bad cursor %r" % cur)
        elif path == "/intcursor":
            cur = q.get("cursor", "")
            pages = {
                "0": {"items": [1], "meta": {"next": 1}},
                "1": {"items": [2], "meta": {"next": None}},
            }
            self._reply(200, json.dumps(pages.get(cur, {"items": []})))
        elif path == "/loop":
            cur = q.get("cursor", "")
            nxt = "x"  # "" -> x -> x -> ... loop
            self._reply(200, json.dumps(
                {"items": [1], "next_cursor": nxt}))
        elif path == "/pages":
            page = int(q.get("page", "0"))
            data = {1: [10, 20], 2: [30]}
            self._reply(200, json.dumps(
                {"items": data.get(page, [])}))
        elif path == "/pages-loop":
            self._reply(200, '{"items":[1]}')
        elif path == "/top":
            page = int(q.get("page", "0"))
            self._reply(200, "[7,8]" if page == 1 else "[]")
        else:
            self._reply(404, "nope")
    do_GET = _handle
    do_POST = _handle

HTTPServer(("127.0.0.1", 18772), H).serve_forever()
PY
server=$!
trap 'kill $server 2>/dev/null || true; rm -rf "$TMP"' EXIT
i=0
until curl -s "http://127.0.0.1:18772/count?key=ping" >/dev/null 2>&1; do
  i=$((i + 1))
  if [ "$i" -gt 50 ]; then echo "FAIL m15 server did not start"; exit 1; fi
  sleep 0.1
done
fail=0
for backend in c asm; do
  if ! ./mouc build --backend=$backend tests/m15_net_session.mou \
      -o "$TMP/prog_$backend" >"$TMP/build.log" 2>&1; then
    echo "FAIL m15 build ($backend)"; cat "$TMP/build.log"; fail=1
    continue
  fi
  timeout 60 "$TMP/prog_$backend" "$backend" >"$TMP/out.txt" 2>"$TMP/err.txt"
  code=$?
  cat "$TMP/out.txt"
  if [ "$code" -eq 0 ] && grep -q 'm15_net_session failures=\[\]' \
      "$TMP/out.txt"; then
    echo "PASS m15 net session+pager ($backend)"
  else
    echo "FAIL m15 ($backend, exit $code)"
    cat "$TMP/err.txt"
    fail=1
  fi
  if ! ./mouc build --backend=$backend tests/m15_net_bytes.mou \
      -o "$TMP/bytes_$backend" >"$TMP/build.log" 2>&1; then
    echo "FAIL m15 net_bytes build ($backend)"; cat "$TMP/build.log"
    fail=1
    continue
  fi
  timeout 30 "$TMP/bytes_$backend" "$backend" >"$TMP/out.txt" 2>"$TMP/err.txt"
  code=$?
  cat "$TMP/out.txt"
  if [ "$code" -eq 0 ] && grep -q 'm15_net_bytes code=E_BUDGET' \
      "$TMP/out.txt"; then
    echo "PASS m15 net_bytes retry budget ($backend)"
  else
    echo "FAIL m15 net_bytes ($backend, exit $code)"
    cat "$TMP/err.txt"
    fail=1
  fi
done
exit $fail
