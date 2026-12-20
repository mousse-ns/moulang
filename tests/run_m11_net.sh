#!/bin/sh
# m11 net/narrow acceptance: local HTTP server on 127.0.0.1:18771,
# both backends. Exercises POST+headers, 302/307 redirects,
# redirect-out-of-scope refusal, response headers, header
# injection refusal, and capability narrowing.
set -u
cd "$(dirname "$0")/.." || exit 1
TMP=$(mktemp -d)
python3 - >"$TMP/server.log" 2>&1 <<'PY' &
from http.server import BaseHTTPRequestHandler, HTTPServer

class H(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass
    def _reply(self, code, body=b"", extra=None):
        self.send_response(code)
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)
    def _handle(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n) if n else b""
        if self.path == "/echo":
            auth = self.headers.get("Authorization", "-")
            text = "method=%s auth=%s body=%s" % (
                self.command, auth, body.decode("utf-8", "replace"))
            self._reply(200, text.encode(), {"X-Echo": "yes"})
        elif self.path == "/redir":
            self._reply(302, b"", {"Location": "/echo"})
        elif self.path == "/redir307":
            self._reply(307, b"", {"Location": "/echo"})
        elif self.path == "/redir-out":
            self._reply(302, b"",
                        {"Location": "http://localhost:18771/echo"})
        else:
            self._reply(404, b"nope")
    do_GET = _handle
    do_POST = _handle
    do_HEAD = _handle

HTTPServer(("127.0.0.1", 18771), H).serve_forever()
PY
server=$!
trap 'kill $server 2>/dev/null || true; rm -rf "$TMP"' EXIT
i=0
until curl -s http://127.0.0.1:18771/echo >/dev/null 2>&1; do
  i=$((i + 1))
  if [ "$i" -gt 50 ]; then echo "FAIL m11 net server did not start"; exit 1; fi
  sleep 0.1
done
fail=0
for backend in c asm; do
  mkdir -p "$TMP/run_$backend"
  if ! ./mouc build --backend=$backend tests/m11_net.mou \
      -o "$TMP/run_$backend/prog" >"$TMP/build.log" 2>&1; then
    echo "FAIL m11 net build ($backend)"; cat "$TMP/build.log"; fail=1
    continue
  fi
  (cd "$TMP/run_$backend" && timeout 30 ./prog >out.txt 2>err.txt)
  code=$?
  if [ "$code" -eq 0 ] && grep -q 'm11_net failures=\[\]' \
      "$TMP/run_$backend/out.txt"; then
    echo "PASS m11 net+narrow ($backend)"
  else
    echo "FAIL m11 net ($backend, exit $code)"
    cat "$TMP/run_$backend/out.txt" "$TMP/run_$backend/err.txt"
    fail=1
  fi
done
exit $fail
