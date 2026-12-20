#!/bin/sh
# M3 acceptance: net_bytes budget exceeded -> Err E_BUDGET, exit 1.
# M10: diagnostic expected carries the limit description.
set -eu
cd "$(dirname "$0")/.."
mkdir -p build/www
printf '{"price_cents": 12345}\n' > build/www/price.json
python3 -m http.server 18766 --directory build/www >/dev/null 2>&1 &
server_pid=$!
trap 'kill $server_pid 2>/dev/null || true' EXIT
i=0
until curl -s http://127.0.0.1:18766/price.json >/dev/null 2>&1; do
  i=$((i + 1))
  if [ "$i" -gt 50 ]; then echo "local server did not start" >&2; exit 1; fi
  sleep 0.1
done
./mouc build tests/m3_net_bytes.mou -o build/m3_net_bytes
if ./build/m3_net_bytes 2>build/m3_net_bytes.err; then
  echo "m3_net_bytes unexpectedly succeeded" >&2
  exit 1
else
  code=$?
fi
if [ "$code" -ne 1 ]; then
  echo "m3_net_bytes exit $code, want 1" >&2
  cat build/m3_net_bytes.err >&2
  exit 1
fi
grep -q '"code":"E_BUDGET"' build/m3_net_bytes.err
grep -q '"expected":"net_bytes <= 10"' build/m3_net_bytes.err
echo "m3_net_bytes ok: $(cat build/m3_net_bytes.err)"
