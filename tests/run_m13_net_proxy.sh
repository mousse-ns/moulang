#!/bin/sh
# m13 net proxy-egress acceptance (round 5): local origin on
# 127.0.0.1:18772, HTTP proxies A (18773, requires basic auth
# user:secretpw) and B (18774), self-signed TLS origin (18775).
# Target hosts are *.example.test -- they do not resolve locally,
# so only a declared proxy capability can reach the origin; the
# proxy logs prove which egress each run actually used.
set -u
cd "$(dirname "$0")/.." || exit 1
TMP=$(mktemp -d)
openssl req -x509 -newkey rsa:2048 -nodes -days 1 \
  -keyout "$TMP/key.pem" -out "$TMP/cert.pem" \
  -subj "/CN=api.example.test" \
  -addext "subjectAltName=DNS:api.example.test" >/dev/null 2>&1 || {
  echo "FAIL m13 proxy fixture cert"; exit 1; }
M13_TMP="$TMP" python3 - >"$TMP/server.log" 2>&1 <<'PY' &
import base64, os, select, socket, ssl, threading
from http.server import BaseHTTPRequestHandler, HTTPServer

TMP = os.environ["M13_TMP"]

class Origin(BaseHTTPRequestHandler):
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
        elif self.path == "/redir-in":
            self._reply(302, b"", {"Location": "/echo"})
        elif self.path == "/redir-out":
            self._reply(302, b"", {
                "Location": "http://evil.example.com:18772/echo"})
        elif self.path == "/redir-file":
            self._reply(302, b"", {"Location": "file:///etc/passwd"})
        else:
            self._reply(404, b"nope")
    do_GET = _handle
    do_POST = _handle
    do_HEAD = _handle

def serve_origin():
    HTTPServer(("127.0.0.1", 18772), Origin).serve_forever()

def serve_tls_origin():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(TMP + "/cert.pem", TMP + "/key.pem")
    srv = HTTPServer(("127.0.0.1", 18775), Origin)
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    srv.serve_forever()

def log(name, line):
    with open(os.path.join(TMP, name), "a") as f:
        f.write(line + "\n")

def relay(a, b):
    socks = [a, b]
    while True:
        r, _, _ = select.select(socks, [], [], 10)
        if not r:
            break
        done = False
        for s in r:
            try:
                data = s.recv(65536)
            except OSError:
                data = b""
            if not data:
                done = True
                break
            (b if s is a else a).sendall(data)
        if done:
            break
    for s in socks:
        try:
            s.close()
        except OSError:
            pass

def handle_proxy(conn, name, need_auth):
    try:
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = conn.recv(65536)
            if not chunk:
                conn.close()
                return
            buf += chunk
        head, _, rest = buf.partition(b"\r\n\r\n")
        lines = head.decode("iso-8859-1").split("\r\n")
        method, target = lines[0].split(" ")[0], lines[0].split(" ")[1]
        headers = {}
        for line in lines[1:]:
            if ":" in line:
                k, v = line.split(":", 1)
                headers[k.strip().lower()] = v.strip()
        if need_auth:
            want = "Basic " + base64.b64encode(
                b"user:secretpw").decode()
            if headers.get("proxy-authorization") != want:
                log(name, "AUTH-FAIL %s %s" % (method, target))
                conn.sendall(b"HTTP/1.1 407 Proxy Authentication "
                             b"Required\r\nContent-Length: 0\r\n\r\n")
                conn.close()
                return
        if method == "CONNECT":
            log(name, "CONNECT %s" % target)
            # every CONNECT maps to the local TLS origin
            upstream = socket.create_connection(("127.0.0.1", 18775))
            conn.sendall(b"HTTP/1.1 200 Connection established\r\n\r\n")
            if rest:
                upstream.sendall(rest)
            relay(conn, upstream)
            return
        # absolute-form http://host:port/path -> origin-form
        log(name, "%s %s" % (method, target))
        path = target.split("/", 3)[3] if target.count("/") >= 3 else ""
        n = int(headers.get("content-length") or 0)
        body = rest
        while len(body) < n:
            body += conn.recv(65536)
        upstream = socket.create_connection(("127.0.0.1", 18772))
        out = ["%s /%s HTTP/1.1" % (method, path)]
        for line in lines[1:]:
            k = line.split(":", 1)[0].strip().lower()
            if k in ("proxy-authorization", "proxy-connection",
                     "connection"):
                continue
            out.append(line)
        out.append("Connection: close")
        upstream.sendall(("\r\n".join(out) + "\r\n\r\n").encode(
            "iso-8859-1") + body[:n])
        relay(conn, upstream)
    except Exception as e:  # fixture bug must be visible in the log
        log(name, "FIXTURE-ERROR %r" % (e,))
        try:
            conn.close()
        except OSError:
            pass

def serve_proxy(port, name, need_auth):
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(50)
    while True:
        conn, _ = srv.accept()
        threading.Thread(target=handle_proxy,
                         args=(conn, name, need_auth),
                         daemon=True).start()

threading.Thread(target=serve_origin, daemon=True).start()
threading.Thread(target=serve_tls_origin, daemon=True).start()
threading.Thread(target=serve_proxy, args=(18774, "proxy_b.log", False),
                 daemon=True).start()
serve_proxy(18773, "proxy_a.log", True)
PY
server=$!
trap 'kill $server 2>/dev/null || true; rm -rf "$TMP"' EXIT
i=0
until curl -s --noproxy '*' http://127.0.0.1:18772/echo >/dev/null 2>&1; do
  i=$((i + 1))
  if [ "$i" -gt 50 ]; then
    echo "FAIL m13 proxy fixture did not start"; cat "$TMP/server.log"
    exit 1
  fi
  sleep 0.1
done
fail=0
PROXY_A="http://user:secretpw@127.0.0.1:18773"
PROXY_B="http://127.0.0.1:18774"
count() { c=$(grep -c "$2" "$TMP/$1" 2>/dev/null); echo "${c:-0}"; }
run_prog() { # binary, mode, env assignments...
  bin=$1; mode=$2; shift 2
  env -i PATH="$PATH" "$@" timeout 30 "$bin" "$mode" \
    >"$TMP/out.txt" 2>"$TMP/err.txt"
  code=$?
  if [ "$code" -eq 0 ] && grep -q 'm13_net_proxy failures=\[\]' \
      "$TMP/out.txt"; then
    return 0
  fi
  echo "FAIL m13 net proxy mode=$mode (exit $code)"
  cat "$TMP/out.txt" "$TMP/err.txt"
  return 1
}
for backend in c asm; do
  if ! ./mouc build --backend=$backend tests/m13_net_proxy.mou \
      -o "$TMP/prog_$backend" >"$TMP/build.log" 2>&1; then
    echo "FAIL m13 net proxy build ($backend)"; cat "$TMP/build.log"
    fail=1; continue
  fi
  # main: env proxy A + NO_PROXY naming the target (must not bypass)
  if run_prog "$TMP/prog_$backend" main \
      http_proxy="$PROXY_A" https_proxy="$PROXY_A" \
      HTTP_PROXY="$PROXY_A" HTTPS_PROXY="$PROXY_A" \
      NO_PROXY="api.example.test" no_proxy="api.example.test"; then
    echo "PASS m13 net proxy main ($backend)"
  else fail=1; fi
done
BIN="$TMP/prog_asm"
# proxy A saw the in-scope requests (both backends), never the
# out-of-scope redirect target, and auth never failed
if [ "$(count proxy_a.log 'api.example.test')" -ge 10 ] && \
   [ "$(count proxy_a.log 'evil')" -eq 0 ] && \
   [ "$(count proxy_a.log 'AUTH-FAIL')" -eq 0 ] && \
   [ "$(count proxy_b.log '.')" -eq 0 ]; then
  echo "PASS m13 proxy log scope+auth (A only, no evil hop)"
else
  echo "FAIL m13 proxy log"; cat "$TMP/proxy_a.log" "$TMP/proxy_b.log" 2>/dev/null
  fail=1
fi
# literal proxy ignores env: env points at B, request must hit A
before_a=$(count proxy_a.log '.'); before_b=$(count proxy_b.log '.')
if run_prog "$BIN" literal http_proxy="$PROXY_B" https_proxy="$PROXY_B" && \
   [ "$(count proxy_a.log '.')" -eq $((before_a + 1)) ] && \
   [ "$(count proxy_b.log '.')" -eq "$before_b" ]; then
  echo "PASS m13 literal proxy ignores env"
else echo "FAIL m13 literal proxy ignores env"; fail=1; fi
# env proxy missing / malformed: fail closed, nothing reaches a proxy
before_a=$(count proxy_a.log '.')
if run_prog "$BIN" env-missing && \
   run_prog "$BIN" env-bad http_proxy="socks5://127.0.0.1:18773" \
     https_proxy="socks5://127.0.0.1:18773" && \
   [ "$(count proxy_a.log '.')" -eq "$before_a" ]; then
  echo "PASS m13 env proxy fail-closed (missing/malformed)"
else echo "FAIL m13 env proxy fail-closed"; fail=1; fi
# https via proxy: CONNECT to the scoped host, TLS still verified
if run_prog "$BIN" https-tls https_proxy="$PROXY_A" && \
   grep -q 'CONNECT api.example.test:443' "$TMP/proxy_a.log"; then
  echo "PASS m13 https CONNECT + TLS verification"
else echo "FAIL m13 https CONNECT/TLS"; cat "$TMP/proxy_a.log"; fail=1; fi
# diagnostics never carry proxy credentials
if run_prog "$BIN" redact http_proxy="$PROXY_A" https_proxy="$PROXY_A" && \
   ! grep -q 'secretpw' "$TMP/out.txt"; then
  echo "PASS m13 diagnostics redact proxy credentials"
else echo "FAIL m13 diagnostics redaction"; cat "$TMP/out.txt"; fail=1; fi
exit $fail
