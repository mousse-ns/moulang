#!/bin/sh
# moufmt acceptance (v1.5): over every .mou file in the repository,
# formatting must be idempotent, preserve the exact token sequence
# (comments and f-strings included, checked with an independent
# tokenizer below), and preserve the AST where the original
# compiles. Syntactically invalid files must be refused with a
# single-line JSON diagnostic. Plus CLI behavior: --check exit
# codes, -w write-back, stdin, usage errors.
set -u
cd "$(dirname "$0")/.."
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0
pass_count=0
fail_count=0

note_pass() { echo "PASS fmt $1"; pass_count=$((pass_count + 1)); }
note_fail() {
  echo "FAIL fmt $1"; fail=1; fail_count=$((fail_count + 1))
}

# Independent raw tokenizer: prints one token per line. Comments and
# f-strings are single tokens, mirroring the formatter's contract.
cat > "$TMP/tokens.py" <<'PYEOF'
import sys
src = open(sys.argv[1], encoding="utf-8", errors="surrogateescape").read()
def scan_string(i):
    j = i + 1
    while j < len(src):
        if src[j] == "\\": j += 2; continue
        if src[j] == '"': return j + 1
        j += 1
    return len(src)
def scan_fstring(i):
    j = i + 2
    while j < len(src):
        c = src[j]
        if c == "\\": j += 2; continue
        if c == '"': return j + 1
        if c == "{":
            if j + 1 < len(src) and src[j + 1] == "{": j += 2; continue
            depth = 1; j += 1
            while j < len(src) and depth > 0:
                d = src[j]
                if d == '"': j = scan_string(j); continue
                if d == "f" and j + 1 < len(src) and src[j + 1] == '"' \
                   and not (src[j - 1].isalnum() or src[j - 1] == "_"):
                    j = scan_fstring(j); continue
                if d == "{": depth += 1
                elif d == "}": depth -= 1
                j += 1
            continue
        if c == "}" and j + 1 < len(src) and src[j + 1] == "}":
            j += 2; continue
        j += 1
    return len(src)
MULTI = ["->", "==", "!=", "<=", ">=", "&&", "||", ".."]
i = 0
while i < len(src):
    c = src[i]
    if c in " \t\r\n\x0b\x0c":
        i += 1; continue
    if c == "/" and src[i + 1:i + 2] == "/":
        j = src.find("\n", i)
        if j < 0: j = len(src)
        print(repr(src[i:j].rstrip())); i = j; continue
    if c == '"':
        j = scan_string(i); print(repr(src[i:j])); i = j; continue
    if c.isalpha() or c == "_":
        j = i
        while j < len(src) and (src[j].isalnum() or src[j] == "_"): j += 1
        if src[i:j] == "f" and j < len(src) and src[j] == '"':
            k = scan_fstring(i); print(repr(src[i:k])); i = k; continue
        print(repr(src[i:j])); i = j; continue
    if c.isdigit():
        j = i
        while j < len(src) and (src[j].isdigit() or src[j] == "_"): j += 1
        if j < len(src) and src[j] == "." and j + 1 < len(src) \
           and src[j + 1].isdigit():
            j += 1
            while j < len(src) and src[j].isdigit(): j += 1
        print(repr(src[i:j])); i = j; continue
    for m in MULTI:
        if src.startswith(m, i):
            print(repr(m)); i += len(m); break
    else:
        print(repr(c)); i += 1
PYEOF

for f in selfhost/*.mou examples/*.mou scenarios/*.mou tests/*.mou \
         tests/m5_mod/*.mou bench/tasks/*/*.mou; do
  if ./mouc fmt "$f" > "$TMP/out.mou" 2> "$TMP/err"; then
    ok=1
    # idempotence (second pass via stdin)
    ./mouc fmt - < "$TMP/out.mou" > "$TMP/out2.mou" 2>/dev/null \
      || ok=0
    cmp -s "$TMP/out.mou" "$TMP/out2.mou" || ok=0
    # token sequence preserved exactly
    python3 "$TMP/tokens.py" "$f" > "$TMP/tok1" 2>/dev/null || ok=0
    python3 "$TMP/tokens.py" "$TMP/out.mou" > "$TMP/tok2" 2>/dev/null \
      || ok=0
    cmp -s "$TMP/tok1" "$TMP/tok2" || ok=0
    # AST preserved where the original compiles; the formatted copy
    # sits next to the original so imports resolve identically
    if ./mouc "$f" > "$TMP/ast1" 2>/dev/null; then
      dir=$(dirname "$f")
      cp "$TMP/out.mou" "$dir/.fmt_check_tmp.mou"
      if ./mouc "$dir/.fmt_check_tmp.mou" > "$TMP/ast2" 2>/dev/null; then
        sed -i 's|(program_decl [^ ]*|(program_decl X|' \
          "$TMP/ast1" "$TMP/ast2"
        cmp -s "$TMP/ast1" "$TMP/ast2" || ok=0
      else
        ok=0
      fi
      rm -f "$dir/.fmt_check_tmp.mou"
    fi
    if [ $ok -eq 1 ]; then
      note_pass "corpus $f (idempotent, tokens, AST)"
    else
      note_fail "corpus $f"
    fi
  else
    # refused: must be a single-line JSON diagnostic
    if python3 -c 'import json,sys; [json.loads(l) for l in open(sys.argv[1]) if l.strip()]' "$TMP/err" \
       && grep -q '"code":"E_' "$TMP/err"; then
      note_pass "refused $f (JSON diagnostic)"
    else
      note_fail "refused $f (no JSON diagnostic)"; cat "$TMP/err"
    fi
  fi
done

# CLI behavior
mkdir -p "$TMP/cli/sub"
cat > "$TMP/cli/messy.mou" <<'EOF'
// keep this comment
fn  f( x:Int )->Int{return x+1} // trailing
fn g() -> Str { return f"v={f(1)} {{lit}}" }
EOF
if (cd "$TMP/cli" && "$OLDPWD/mouc" fmt --check messy.mou > check.out 2>/dev/null; [ $? -eq 1 ]) \
   && grep -q '^messy.mou$' "$TMP/cli/check.out"; then
  note_pass "cli --check lists dirty file, exit 1"
else
  note_fail "cli --check lists dirty file, exit 1"
fi
if (cd "$TMP/cli" && "$OLDPWD/mouc" fmt -w messy.mou) \
   && (cd "$TMP/cli" && "$OLDPWD/mouc" fmt --check messy.mou) \
   && grep -q '// keep this comment' "$TMP/cli/messy.mou" \
   && grep -q 'f"v={f(1)} {{lit}}"' "$TMP/cli/messy.mou" \
   && grep -q 'fn f(x: Int) -> Int { return x + 1 } // trailing' \
        "$TMP/cli/messy.mou"; then
  note_pass "cli -w write-back, comment/f-string preserved, --check clean"
else
  note_fail "cli -w write-back"; cat "$TMP/cli/messy.mou"
fi
if printf 'fn  h( )->Int{return 7}\n' | ./mouc fmt - \
     | grep -q 'fn h() -> Int { return 7 }'; then
  note_pass "cli stdin"
else
  note_fail "cli stdin"
fi
./mouc fmt --check -w examples/hello.mou > /dev/null 2>&1
[ $? -eq 2 ] && note_pass "cli --check+-w usage exit 2" \
  || note_fail "cli --check+-w usage exit 2"
./mouc fmt > /dev/null 2>&1
[ $? -eq 2 ] && note_pass "cli no files usage exit 2" \
  || note_fail "cli no files usage exit 2"
./mouc fmt --bogus examples/hello.mou > /dev/null 2>&1
[ $? -eq 2 ] && note_pass "cli unknown flag usage exit 2" \
  || note_fail "cli unknown flag usage exit 2"
# write-back outside the working directory is refused (capability)
cp "$TMP/cli/messy.mou" "$TMP/cli/outside.mou"
printf 'fn  z( )->Int{return 1}\n' > "$TMP/cli/outside.mou"
if (cd "$TMP/cli/sub" && "$OLDPWD/mouc" fmt -w ../outside.mou \
      > /dev/null 2> "$TMP/err"); then
  note_fail "cli -w outside cwd refused"
elif grep -q '"code":"E_IO_001"' "$TMP/err"; then
  note_pass "cli -w outside cwd refused (E_IO_001)"
else
  note_fail "cli -w outside cwd refused"; cat "$TMP/err"
fi

echo "fmt: $pass_count passed, $fail_count failed"
exit $fail
