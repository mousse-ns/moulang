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

# git dependencies (v1.13.0): pinned full commit, file:// here so
# the suite stays offline; https takes the same code path
if command -v git >/dev/null 2>&1; then
  mkdir -p "$TMP/libg/sub" "$TMP/libg/lib" "$TMP/gproj"
  cat > "$TMP/libg/greet.mou" <<'EOF'
fn greet() -> Str { return "v1" }
EOF
  cat > "$TMP/libg/sub/deep.mou" <<'EOF'
fn deep() -> Str { return "deep" }
EOF
  cat > "$TMP/libg/lib/only.mou" <<'EOF'
fn only() -> Str { return "only" }
EOF
  echo "not a source" > "$TMP/libg/README.md"
  (cd "$TMP/libg" && git init -q && git add . && \
    git -c user.email=t@t -c user.name=t commit -qm one)
  REV1=$(cd "$TMP/libg" && git rev-parse HEAD)
  echo 'fn greet() -> Str { return "v2" }' > "$TMP/libg/greet.mou"
  (cd "$TMP/libg" && git add . && \
    git -c user.email=t@t -c user.name=t commit -qm two)
  REV2=$(cd "$TMP/libg" && git rev-parse HEAD)
  cd "$TMP/gproj" || exit 1
  printf '{"dependencies": {"libg": {"git": "file://%s/libg", "rev": "%s"}}}' \
    "$TMP" "$REV1" > mou.json
  if "$MOUC" vendor >out.txt 2>err.txt; then ok git-sync; else bad git-sync; cat err.txt; fi
  grep -q '"v1"' vendor/libg/greet.mou && ok git-pinned-rev || bad git-pinned-rev
  [ -f vendor/libg/sub/deep.mou ] && [ ! -e vendor/libg/README.md ] \
    && ok git-copies || bad git-copies
  [ ! -e vendor/.git-tmp-libg ] && ok git-tmp-cleaned || bad git-tmp-cleaned
  grep -q "git+file://$TMP/libg#$REV1" mou.lock.json \
    && ok git-lock-source || bad git-lock-source
  "$MOUC" vendor --check >/dev/null 2>&1 && ok git-check || bad git-check
  # re-pin to the newer commit: content follows the pin
  printf '{"dependencies": {"libg": {"git": "file://%s/libg", "rev": "%s"}}}' \
    "$TMP" "$REV2" > mou.json
  "$MOUC" vendor --check >/dev/null 2>&1 && bad git-check-repin || ok git-check-repin
  "$MOUC" vendor >/dev/null 2>&1
  grep -q '"v2"' vendor/libg/greet.mou && ok git-repin || bad git-repin
  # subdir picks a directory inside the repository
  printf '{"dependencies": {"libg": {"git": "file://%s/libg", "rev": "%s", "subdir": "lib"}}}' \
    "$TMP" "$REV2" > mou.json
  "$MOUC" vendor >/dev/null 2>&1
  [ -f vendor/libg/only.mou ] && [ ! -e vendor/libg/greet.mou ] \
    && ok git-subdir || bad git-subdir
  "$MOUC" vendor --check >/dev/null 2>&1 && ok git-subdir-check || bad git-subdir-check
  # check needs neither the repository nor git
  mv "$TMP/libg" "$TMP/libg-gone"
  "$MOUC" vendor --check >/dev/null 2>&1 && ok git-check-no-source || bad git-check-no-source
  mv "$TMP/libg-gone" "$TMP/libg"
  # manifest refusals: never reach git
  printf '{"dependencies": {"libg": {"git": "ext::sh -c id", "rev": "%s"}}}' "$REV2" > mou.json
  "$MOUC" vendor >/dev/null 2>err.txt && bad git-err-ext \
    || { grep -q E_VENDOR_001 err.txt && ok git-err-ext || bad git-err-ext; }
  printf '{"dependencies": {"libg": {"git": "https://user:secret@example.com/libg.git", "rev": "%s"}}}' "$REV2" > mou.json
  "$MOUC" vendor >/dev/null 2>err.txt && bad git-err-userinfo \
    || { grep -q E_VENDOR_001 err.txt && ok git-err-userinfo || bad git-err-userinfo; }
  printf '{"dependencies": {"libg": {"git": "file://%s/libg", "rev": "main"}}}' "$TMP" > mou.json
  "$MOUC" vendor >/dev/null 2>err.txt && bad git-err-branch \
    || { grep -q E_VENDOR_001 err.txt && ok git-err-branch || bad git-err-branch; }
  printf '{"dependencies": {"libg": {"git": "file://%s/libg"}}}' "$TMP" > mou.json
  "$MOUC" vendor >/dev/null 2>err.txt && bad git-err-norev \
    || { grep -q E_VENDOR_001 err.txt && ok git-err-norev || bad git-err-norev; }
  printf '{"dependencies": {"libg": {"path": "../libg", "git": "file://%s/libg", "rev": "%s"}}}' "$TMP" "$REV2" > mou.json
  "$MOUC" vendor >/dev/null 2>err.txt && bad git-err-both \
    || { grep -q E_VENDOR_001 err.txt && ok git-err-both || bad git-err-both; }
  printf '{"dependencies": {"libg": {"git": "file://%s/libg", "rev": "%s", "subdir": "../libg"}}}' "$TMP" "$REV2" > mou.json
  "$MOUC" vendor >/dev/null 2>err.txt && bad git-err-subdir \
    || { grep -q E_VENDOR_001 err.txt && ok git-err-subdir || bad git-err-subdir; }
  # fetch failures are E_VENDOR_002, temp clone cleaned next run
  printf '{"dependencies": {"libg": {"git": "file://%s/nope", "rev": "%s"}}}' "$TMP" "$REV2" > mou.json
  "$MOUC" vendor >/dev/null 2>err.txt && bad git-err-norepo \
    || { grep -q E_VENDOR_002 err.txt && ok git-err-norepo || bad git-err-norepo; }
  printf '{"dependencies": {"libg": {"git": "file://%s/libg", "rev": "1111111111111111111111111111111111111111"}}}' "$TMP" > mou.json
  "$MOUC" vendor >/dev/null 2>err.txt && bad git-err-badrev \
    || { grep -q E_VENDOR_002 err.txt && ok git-err-badrev || bad git-err-badrev; }
  printf '{"dependencies": {"libg": {"git": "file://%s/libg", "rev": "%s"}}}' "$TMP" "$REV2" > mou.json
  "$MOUC" vendor >/dev/null 2>&1 && [ ! -e vendor/.git-tmp-libg ] \
    && ok git-recover || bad git-recover
  # a planted symlink at the temp path is refused, target intact
  mkdir -p "$TMP/outside" && echo keep > "$TMP/outside/keep.txt"
  ln -s "$TMP/outside" vendor/.git-tmp-libg
  "$MOUC" vendor >/dev/null 2>err.txt && bad git-err-tmp-symlink \
    || { grep -q E_VENDOR_002 err.txt && [ -f "$TMP/outside/keep.txt" ] \
         && ok git-err-tmp-symlink || bad git-err-tmp-symlink; }
  rm vendor/.git-tmp-libg
  # symlinked .mou inside the repository is refused like a path dep
  ln -s greet.mou "$TMP/libg/link.mou"
  (cd "$TMP/libg" && git add . && \
    git -c user.email=t@t -c user.name=t commit -qm three)
  REV3=$(cd "$TMP/libg" && git rev-parse HEAD)
  printf '{"dependencies": {"libg": {"git": "file://%s/libg", "rev": "%s"}}}' "$TMP" "$REV3" > mou.json
  "$MOUC" vendor >/dev/null 2>err.txt && bad git-err-symlink \
    || { grep -q E_VENDOR_002 err.txt && ok git-err-symlink || bad git-err-symlink; }
fi

echo "vendor: $pass PASS, $fail FAIL"
[ "$fail" -eq 0 ]
