#!/bin/sh
# v1.15 friction cleanup acceptance: result.or, str.rfind,
# Reader.read_some (incl. pipe non-blocking proof against the
# read_chunk contrast), unknown-member diagnostic narrowing.
# Self-checking program on both backends, scratch dirs under
# mktemp, timeout-guarded pipe runs.
set -u
cd "$(dirname "$0")/.."
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0
note() { echo "$1"; }
bad() { echo "FAIL m21 $1"; fail=1; }

for backend in c asm; do
  if ! ./mouc build --backend=$backend tests/m21_friction.mou \
      -o "$TMP/m21_$backend" >"$TMP/build.log" 2>&1; then
    bad "build m21_friction $backend"; cat "$TMP/build.log"; continue
  fi
  work="$TMP/run_$backend"; mkdir -p "$work"
  if (cd "$work" && timeout 15 "$TMP/m21_$backend" > out.txt 2> err.txt) &&
     grep -q 'm21_friction failures=\[\]' "$work/out.txt"; then
    note "PASS m21 friction ($backend)"
  else
    bad "friction $backend"; cat "$work/out.txt" "$work/err.txt"
  fi
  # pipe: writer writes "hello" and holds the pipe open; read_some
  # must return it at once instead of filling max=64
  pwork="$TMP/pipe_$backend"; mkdir -p "$pwork"
  mkfifo "$pwork/pipe.fifo"
  (exec 3>"$pwork/pipe.fifo"; printf 'hello' >&3; sleep 5) &
  writer=$!
  if (cd "$pwork" && timeout 5 "$TMP/m21_$backend" > out.txt 2> err.txt) &&
     grep -q 'm21_friction failures=\[\]' "$pwork/out.txt"; then
    note "PASS m21 read_some pipe non-blocking ($backend)"
  else
    bad "read_some pipe $backend"; cat "$pwork/out.txt" "$pwork/err.txt"
  fi
  kill $writer 2>/dev/null; wait $writer 2>/dev/null
  # contrast: read_chunk(64) on the same pipe shape blocks filling
  if ! ./mouc build --backend=$backend tests/m21_pipe_chunk.mou \
      -o "$TMP/chunk_$backend" >"$TMP/build.log" 2>&1; then
    bad "build m21_pipe_chunk $backend"; cat "$TMP/build.log"; continue
  fi
  cwork="$TMP/chunkpipe_$backend"; mkdir -p "$cwork"
  mkfifo "$cwork/pipe.fifo"
  (exec 3>"$cwork/pipe.fifo"; printf 'hello' >&3; sleep 5) &
  writer=$!
  (cd "$cwork" && timeout 1 "$TMP/chunk_$backend" > out.txt 2> err.txt)
  code=$?
  if [ "$code" -eq 124 ]; then
    note "PASS m21 read_chunk pipe blocks filling ($backend, contrast)"
  else
    bad "read_chunk pipe contrast $backend (exit $code, want timeout)"
    cat "$cwork/out.txt" "$cwork/err.txt"
  fi
  kill $writer 2>/dev/null; wait $writer 2>/dev/null
done

# diagnostics: known module lists only its own members; unknown
# module keeps the full module directory; result.or arity/type
if python3 - "$TMP" <<'PY'
import json, subprocess, sys
tmp = sys.argv[1]
str_members = {"find", "rfind", "slice", "copy", "byte_at", "intern",
               "to_int", "to_float", "split", "trim", "contains",
               "join", "replace", "lower", "upper", "starts_with",
               "ends_with", "split_whitespace", "pad_left",
               "pad_right", "repeat", "format", "char_len",
               "char_slice"}
def diag(src):
    path = tmp + "/diag.mou"
    open(path, "w").write(src)
    r = subprocess.run(["./mouc", path], capture_output=True,
                       text=True)
    lines = [json.loads(l) for l in r.stderr.splitlines() if l.strip()]
    assert lines, (src, r.stderr)
    return lines[0]
d = diag('fn f() -> Int { return str.get("a", "b") }\n')
assert d["code"] == "E_SEMA_006", d
assert d["fix_hint"].startswith("str: "), d
assert "json:" not in d["fix_hint"] and "result:" not in d["fix_hint"], d
assert "find/rfind/" in d["fix_hint"], d
assert set(d["candidates"]) <= str_members, d
d = diag('fn f() -> Int { return str.fnd("a", "b", 0) }\n')
assert d["code"] == "E_SEMA_006", d
assert "find" in d["candidates"], d
assert set(d["candidates"]) <= str_members, d
assert d["fix_hint"].startswith("str: "), d
d = diag("fn f() -> Int { return result.orr(ok(1), 2) }\n")
assert d["code"] == "E_SEMA_006", d
assert d["fix_hint"] == "result: is_ok/error/or", d
assert set(d["candidates"]) <= {"is_ok", "error", "or"}, d
d = diag("fn f() -> Int { return foo.bar(1) }\n")
assert "json/map/str/list/err/option/result" in d["fix_hint"], d
d = diag("fn f() -> Int { return result.or(ok(1)) }\n")
assert d["code"] == "E_SEMA_003", d
d = diag("fn f() -> Int { return result.or(1, 2) }\n")
assert d["code"] == "E_SEMA_002", d
print("diag ok")
PY
then
  note "PASS m21 diagnostic narrowing + result.or arity/type"
else
  bad "diagnostic narrowing"
fi

exit $fail
