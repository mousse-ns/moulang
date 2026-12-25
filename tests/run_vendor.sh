#!/bin/sh
# Vendor acceptance: mou.json manifest -> vendor/<name>/ copies +
# mou.lock.json content-hash lock; --check verifies the vendored
# tree against the lock without needing the sources present.
set -u
MOUC=${MOUC:-$PWD/mouc}
REPO=$PWD
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
pass=0; fail=0
ok() { pass=$((pass+1)); echo "PASS vendor $1"; }
bad() { fail=$((fail+1)); echo "FAIL vendor $1"; }

mkdir -p "$TMP/libx/sub" "$TMP/proj"
cat > "$TMP/libx/greet.mou" <<'EOF'
import "sub/deep.mou"
fn greet() -> Str { return "hi-" + deep() }
EOF
cat > "$TMP/libx/sub/deep.mou" <<'EOF'
fn deep() -> Str { return "deep" }
EOF
echo "not a source" > "$TMP/libx/README.md"
cat > "$TMP/proj/mou.json" <<'EOF'
{"dependencies": {"libx": {"path": "../libx"}}}
EOF
cat > "$TMP/proj/main.mou" <<'EOF'
import "vendor/libx/greet.mou"
program main { caps { out: io.write("/dev/stdout") } }
fn main(caps: Caps) -> Result<Unit, Err> effects [io.write] requires true {
  caps.out.write(greet() + "\n")?
  return ok(unit)
}
EOF

cd "$TMP/proj" || exit 1
if "$MOUC" vendor >out.txt 2>err.txt; then ok sync; else bad sync; cat err.txt; fi
[ -f vendor/libx/greet.mou ] && [ -f vendor/libx/sub/deep.mou ] && ok copies || bad copies
[ ! -e vendor/libx/README.md ] && ok mou-only || bad mou-only
h=$(sha256sum vendor/libx/greet.mou | cut -d' ' -f1)
grep -q "$h" mou.lock.json && ok lock-hash || bad lock-hash
cp mou.lock.json lock1.json
"$MOUC" vendor >/dev/null 2>&1 && cmp -s mou.lock.json lock1.json \
  && ok idempotent || bad idempotent
"$MOUC" vendor --check >/dev/null 2>&1 && ok check-clean || bad check-clean
# vendored import builds and runs (asm backend needs runtime object:
# run from repo root instead, sources are self-contained)
if (cd "$REPO" && "$MOUC" build --backend=c "$TMP/proj/main.mou" -o "$TMP/prog" >/dev/null 2>&1) \
   && [ "$("$TMP/prog")" = "hi-deep" ]; then ok import-runs; else bad import-runs; fi

echo "// tamper" >> vendor/libx/greet.mou
if "$MOUC" vendor --check >out.txt 2>err.txt; then bad check-tamper
elif grep -q "greet.mou" err.txt; then ok check-tamper; else bad check-tamper; cat err.txt; fi
"$MOUC" vendor >/dev/null 2>&1
echo "fn extra() -> Int { return 1 }" > vendor/libx/extra.mou
"$MOUC" vendor --check >/dev/null 2>&1 && bad check-extra || ok check-extra
"$MOUC" vendor >/dev/null 2>&1
[ ! -e vendor/libx/extra.mou ] && ok stale-removed || bad stale-removed
rm vendor/libx/sub/deep.mou
"$MOUC" vendor --check >/dev/null 2>&1 && bad check-missing || ok check-missing
"$MOUC" vendor >/dev/null 2>&1
# check must not need sources present (CI clone of the project alone)
mv "$TMP/libx" "$TMP/libx-gone"
"$MOUC" vendor --check >/dev/null 2>&1 && ok check-no-source || bad check-no-source
mv "$TMP/libx-gone" "$TMP/libx"
# dep dropped from manifest: vendor dir cleaned, lock emptied
echo '{"dependencies": {}}' > mou.json
"$MOUC" vendor >/dev/null 2>&1
[ ! -e vendor/libx/greet.mou ] && ok dep-removed || bad dep-removed
"$MOUC" vendor --check >/dev/null 2>&1 && ok check-empty || bad check-empty

# errors: bad name, missing manifest, missing source, symlink source
echo '{"dependencies": {"Bad Name": {"path": "../libx"}}}' > mou.json
"$MOUC" vendor >/dev/null 2>err.txt && bad err-name \
  || { grep -q E_VENDOR_001 err.txt && ok err-name || bad err-name; }
echo '{"dependencies": {"libx": {"path": "../nope"}}}' > mou.json
"$MOUC" vendor >/dev/null 2>err.txt && bad err-source \
  || { grep -q E_VENDOR_002 err.txt && ok err-source || bad err-source; }
ln -s greet.mou "$TMP/libx/link.mou"
echo '{"dependencies": {"libx": {"path": "../libx"}}}' > mou.json
"$MOUC" vendor >/dev/null 2>err.txt && bad err-symlink \
  || { grep -q E_VENDOR_002 err.txt && ok err-symlink || bad err-symlink; }
rm "$TMP/libx/link.mou" mou.json
"$MOUC" vendor >/dev/null 2>err.txt && bad err-manifest \
  || { grep -q E_VENDOR_001 err.txt && ok err-manifest || bad err-manifest; }
"$MOUC" vendor --bogus >/dev/null 2>&1; [ $? -eq 2 ] && ok usage || bad usage

echo "vendor: $pass PASS, $fail FAIL"
[ "$fail" -eq 0 ]
