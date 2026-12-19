#!/bin/sh
# M2 acceptance: local HTTP JSON -> Moulang program -> report file.
set -eu
cd "$(dirname "$0")/.."
mkdir -p build/www
printf '{"price_cents": 12345}\n' > build/www/price.json
rm -f build/report_local.md
python3 -m http.server 18765 --directory build/www >/dev/null 2>&1 &
server_pid=$!
trap 'kill $server_pid 2>/dev/null || true' EXIT
i=0
until curl -s http://127.0.0.1:18765/price.json >/dev/null 2>&1; do
  i=$((i + 1))
  if [ "$i" -gt 50 ]; then echo "local server did not start" >&2; exit 1; fi
  sleep 0.1
done
./mouc build examples/price_watch_local.mou -o build/price_watch_local
./build/price_watch_local
grep -q 'price=12345' build/report_local.md
echo "price_watch_local ok: $(cat build/report_local.md)"
