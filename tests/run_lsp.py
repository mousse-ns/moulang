#!/usr/bin/env python3
"""LSP acceptance client: drives the real ./mouc lsp over stdio.

Covers initialize/capabilities, diagnostics (syntax, semantic,
import, UTF-16 columns incl. astral), didChange clearing,
formatting, documentSymbol, hover/definition (locals,
shadowing, imports, null cases), completion (locals,
shadowing, imports, module members incl. syntax-invalid
documents, degraded token scan), references (fn/struct/
local shadowing/import/includeDeclaration, empty cases),
rename (prepareRename, fn/struct/local/param/for/program/
caps occurrences, shadowing, field/string null,
invalid/keyword newName errors, applied edits parse),
workspace cross-file references/rename (v1.14: rootUri/
workspaceFolders/rootPath, import graph incl. transitive,
shadowing, unsaved open documents, vendor/hidden/symlink
skips, broken files, no-root fallback to current document),
unknown methods, malformed JSON,
multi-document survival, shutdown/exit codes, and a dogfood pass
over selfhost/main.mou. Prints PASS/FAIL per check; exit 1 on any
failure. Run via tests/run_lsp.sh (in make test)."""
import json
import os
import subprocess
import sys
import tempfile
import urllib.parse

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MOUC = os.path.join(ROOT, "mouc")
PASS = 0
FAIL = 0


def check(name, cond, extra=""):
    global PASS, FAIL
    if cond:
        PASS += 1
        print("PASS lsp %s" % name)
    else:
        FAIL += 1
        print("FAIL lsp %s %s" % (name, extra))


class Client:
    def __init__(self):
        self.p = subprocess.Popen([MOUC, "lsp"], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, cwd=ROOT)
        self.buf = b""
        self.next_id = 1
        self.pending = []  # notifications seen while waiting

    def send_raw(self, body):
        if isinstance(body, str):
            body = body.encode("utf-8")
        self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.p.stdin.flush()

    def send(self, obj):
        self.send_raw(json.dumps(obj))

    def read_msg(self, timeout=20):
        import select
        while b"\r\n\r\n" not in self.buf:
            r, _, _ = select.select([self.p.stdout], [], [], timeout)
            if not r:
                raise TimeoutError("no header; buf=%r" % self.buf[:200])
            chunk = os.read(self.p.stdout.fileno(), 65536)
            if not chunk:
                raise EOFError("server closed stdout; buf=%r" % self.buf[:200])
            self.buf += chunk
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        length = None
        for line in head.split(b"\r\n"):
            if line.lower().startswith(b"content-length:"):
                length = int(line.split(b":", 1)[1].strip())
        assert length is not None, head
        while len(self.buf) < length:
            r, _, _ = select.select([self.p.stdout], [], [], timeout)
            if not r:
                raise TimeoutError("no body")
            chunk = os.read(self.p.stdout.fileno(), 65536)
            if not chunk:
                raise EOFError("server closed stdout mid-body")
            self.buf += chunk
        body, self.buf = self.buf[:length], self.buf[length:]
        return json.loads(body.decode("utf-8"))

    def request(self, method, params=None):
        rid = self.next_id
        self.next_id += 1
        self.send({"jsonrpc": "2.0", "id": rid, "method": method,
                   "params": params or {}})
        while True:
            msg = self.read_msg()
            if msg.get("id") == rid:
                return msg
            self.pending.append(msg)

    def notify(self, method, params=None):
        self.send({"jsonrpc": "2.0", "method": method,
                   "params": params or {}})

    def diags_for(self, uri, timeout=20):
        """Wait for a publishDiagnostics for uri (drain pending first)."""
        for i, m in enumerate(self.pending):
            if (m.get("method") == "textDocument/publishDiagnostics"
                    and m["params"]["uri"] == uri):
                return self.pending.pop(i)["params"]
        while True:
            msg = self.read_msg(timeout)
            if (msg.get("method") == "textDocument/publishDiagnostics"
                    and msg["params"]["uri"] == uri):
                return msg["params"]
            self.pending.append(msg)

    def close(self, shutdown=True):
        if shutdown:
            self.request("shutdown")
        self.notify("exit")
        return self.p.wait(timeout=10)


def uri_of(path):
    return "file://" + urllib.parse.quote(path)


def utf16_col(line_text, byte_col_1based):
    """Expected LSP character for a 1-based byte column."""
    prefix = line_text.encode("utf-8")[:byte_col_1based - 1].decode("utf-8")
    return len(prefix.encode("utf-16-le")) // 2


def main():
    tmp = tempfile.mkdtemp(prefix="mou-lsp-")
    c = Client()
    # request before initialize -> -32002
    r = c.request("textDocument/documentSymbol",
                  {"textDocument": {"uri": "file:///x.mou"}})
    check("pre-initialize-error",
          r.get("error", {}).get("code") == -32002, str(r))
    r = c.request("initialize", {"processId": None, "rootUri": uri_of(tmp),
                                 "capabilities": {}})
    caps = r.get("result", {}).get("capabilities", {})
    check("initialize-capabilities",
          caps.get("textDocumentSync") == 1
          and caps.get("documentFormattingProvider") is True
          and caps.get("documentSymbolProvider") is True
          and caps.get("hoverProvider") is True
          and caps.get("definitionProvider") is True, str(r))
    check("initialize-serverinfo",
          r["result"].get("serverInfo", {}).get("version") == "1.15.0",
          str(r))
    check("completion-references-capabilities",
          caps.get("completionProvider", {}).get(
              "triggerCharacters") == ["."]
          and caps.get("referencesProvider") is True, str(r))
    check("rename-capability",
          caps.get("renameProvider")
          == {"prepareProvider": True}, str(r))
    c.notify("initialized", {})

    # good document: zero diagnostics
    good_path = os.path.join(tmp, "good.mou")
    good = "fn add(a: Int, b: Int) -> Int { return a + b }\n"
    open(good_path, "w").write(good)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(good_path), "languageId": "moulang",
        "version": 1, "text": good}})
    d = c.diags_for(uri_of(good_path))
    check("open-good-zero-diags",
          d["diagnostics"] == [] and d.get("version") == 1, str(d))

    # syntax error document: code + position
    bad_path = os.path.join(tmp, "bad.mou")
    bad = "fn f( -> Int { return 1 }\n"
    open(bad_path, "w").write(bad)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(bad_path), "languageId": "moulang",
        "version": 1, "text": bad}})
    d = c.diags_for(uri_of(bad_path))
    diags = d["diagnostics"]
    check("open-syntax-diag",
          len(diags) == 1 and diags[0].get("code") == "E_PARSE_001"
          and diags[0]["severity"] == 1
          and diags[0]["range"]["start"] == {"line": 0, "character": 6},
          str(d))

    # semantic error: undefined name, candidates/fix in message
    sem_path = os.path.join(tmp, "sem.mou")
    sem = "fn f() -> Int { return missing_name }\n"
    open(sem_path, "w").write(sem)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(sem_path), "languageId": "moulang",
        "version": 3, "text": sem}})
    d = c.diags_for(uri_of(sem_path))
    diags = d["diagnostics"]
    check("open-semantic-diag",
          len(diags) >= 1 and diags[0].get("code") == "E_SEMA_001"
          and "missing_name" in diags[0]["message"]
          and d.get("version") == 3, str(d))

    # didChange fixes it: diagnostics cleared, version echoed
    fixed = "fn f() -> Int { return 1 }\n"
    c.notify("textDocument/didChange", {
        "textDocument": {"uri": uri_of(sem_path), "version": 4},
        "contentChanges": [{"text": fixed}]})
    d = c.diags_for(uri_of(sem_path))
    check("didchange-clears-diags",
          d["diagnostics"] == [] and d.get("version") == 4, str(d))

    # UTF-16 columns: Chinese (BMP) + astral emoji before the error
    uni_path = os.path.join(tmp, "uni.mou")
    uni = 'fn f() -> Int { let s = "中文\U0001F600x" return nope }\n'
    open(uni_path, "w", encoding="utf-8").write(uni)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(uni_path), "languageId": "moulang",
        "version": 1, "text": uni}})
    d = c.diags_for(uri_of(uni_path))
    byte_col = uni.encode("utf-8").index(b"nope") + 1
    want = utf16_col(uni.rstrip("\n"), byte_col)
    got = d["diagnostics"][0]["range"]["start"]["character"] \
        if d["diagnostics"] else -1
    check("utf16-column-astral", got == want,
          "want %d got %d %s" % (want, got, d))

    # import: error inside imported file published to its URI;
    # main document itself clean
    lib_path = os.path.join(tmp, "lib.mou")
    open(lib_path, "w").write("fn g() -> Int { return undefined_here }\n")
    main_path = os.path.join(tmp, "main.mou")
    main_src = 'import "lib.mou"\nfn f() -> Int { return g() }\n'
    open(main_path, "w").write(main_src)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(main_path), "languageId": "moulang",
        "version": 1, "text": main_src}})
    dmain = c.diags_for(uri_of(main_path))
    dlib = c.diags_for(uri_of(lib_path))
    check("import-diag-uri",
          dmain["diagnostics"] == []
          and len(dlib["diagnostics"]) >= 1
          and dlib["diagnostics"][0].get("code") == "E_SEMA_001",
          "main=%s lib=%s" % (dmain, dlib))

    # Chinese path percent-decoding + import resolution from it
    zh_dir = os.path.join(tmp, "中文目录")
    os.makedirs(zh_dir)
    open(os.path.join(zh_dir, "lib.mou"), "w").write(
        "fn g() -> Int { return 2 }\n")
    zh_main = os.path.join(zh_dir, "主.mou")
    zh_src = 'import "lib.mou"\nfn f() -> Int { return g() }\n'
    open(zh_main, "w").write(zh_src)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(zh_main), "languageId": "moulang",
        "version": 1, "text": zh_src}})
    d = c.diags_for(uri_of(zh_main))
    check("chinese-path-import", d["diagnostics"] == [], str(d))

    # untitled document: checked, imports not resolved (diag)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": "untitled:Untitled-1", "languageId": "moulang",
        "version": 1,
        "text": 'import "lib.mou"\nfn f() -> Int { return 1 }\n'}})
    d = c.diags_for("untitled:Untitled-1")
    check("untitled-import-diag",
          len(d["diagnostics"]) == 1
          and d["diagnostics"][0].get("code") == "E_IMPORT_001", str(d))

    # formatting: single full-document edit, applies + idempotent
    fmt_path = os.path.join(tmp, "fmt.mou")
    ugly = "fn f( a:Int )->Int{return a+1}\n"
    open(fmt_path, "w").write(ugly)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(fmt_path), "languageId": "moulang",
        "version": 1, "text": ugly}})
    c.diags_for(uri_of(fmt_path))
    r = c.request("textDocument/formatting", {
        "textDocument": {"uri": uri_of(fmt_path)},
        "options": {"tabSize": 2, "insertSpaces": True}})
    edits = r.get("result")
    ok = isinstance(edits, list) and len(edits) == 1 \
        and edits[0]["range"]["start"] == {"line": 0, "character": 0} \
        and "return a + 1" in edits[0]["newText"]
    check("formatting-edit", ok, str(r))
    if ok:
        new_text = edits[0]["newText"]
        c.notify("textDocument/didChange", {
            "textDocument": {"uri": uri_of(fmt_path), "version": 2},
            "contentChanges": [{"text": new_text}]})
        c.diags_for(uri_of(fmt_path))
        r2 = c.request("textDocument/formatting", {
            "textDocument": {"uri": uri_of(fmt_path)},
            "options": {"tabSize": 2, "insertSpaces": True}})
        check("formatting-idempotent", r2.get("result") == [], str(r2))
    # formatting a syntax-invalid doc -> empty array (recorded choice)
    r = c.request("textDocument/formatting", {
        "textDocument": {"uri": uri_of(bad_path)},
        "options": {"tabSize": 2, "insertSpaces": True}})
    check("formatting-invalid-empty", r.get("result") == [], str(r))

    # documentSymbol: fn/struct/program with selection ranges
    sym_path = os.path.join(tmp, "sym.mou")
    sym = ("program demo {\n  budget { cpu_ms: 1000 }\n}\n"
           "struct Point { x: Int, y: Int }\n"
           "fn area(p: Point) -> Int { return p.x * p.y }\n")
    open(sym_path, "w").write(sym)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(sym_path), "languageId": "moulang",
        "version": 1, "text": sym}})
    c.diags_for(uri_of(sym_path))
    r = c.request("textDocument/documentSymbol",
                  {"textDocument": {"uri": uri_of(sym_path)}})
    syms = r.get("result") or []
    names = [s["name"] for s in syms]
    kinds = [s["kind"] for s in syms]
    sel_ok = all(
        sym.split("\n")[s["selectionRange"]["start"]["line"]]
        [s["selectionRange"]["start"]["character"]:
         s["selectionRange"]["end"]["character"]] == s["name"]
        for s in syms)
    check("document-symbols",
          names == ["demo", "Point", "area"] and kinds == [2, 23, 12]
          and sel_ok, str(r))

    # hover + definition (v1.10): fn/struct/program/param/let/
    # mut/for, shadowing, import + transitive import, null
    # cases (field/method/string/comment/unknown/unopened),
    # UTF-16 position after Chinese + astral text on the line
    open(os.path.join(tmp, "hovlib2.mou"), "w").write(
        "fn deep(x: Int) -> Int { return x + 1 }\n")
    hovlib_path = os.path.join(tmp, "hovlib.mou")
    open(hovlib_path, "w").write(
        'import "hovlib2.mou"\n'
        "struct Lib { v: Int }\n"
        "fn twice(x: Int) -> Int effects [] requires x > 0 "
        "ensures result > x { return deep(x) + x }\n")
    hov_path = os.path.join(tmp, "hover.mou")
    hov = (
        'import "hovlib.mou"\n'
        "program demo {\n"
        "  budget { cpu_ms: 1000 }\n"
        '  caps { stdout: io.write("/dev/stdout") }\n'
        "}\n"
        "struct Point { x: Int, y: Int }\n"
        "fn area(p: Point, scale: Int) -> Int effects [] "
        "requires scale > 0 ensures result >= 0 {\n"
        "  let base: Int = p.x * p.y\n"
        "  mut total = base * scale\n"
        "  for item in [1, 2] {\n"
        "    total = total + item\n"
        "  }\n"
        '  let msg = "中文中文 area Point base"\n'
        "  let n = msg.len + twice(total) + deep(total)\n"
        '  let zh = "中文\U0001F600中文" return n + base\n'
        "}\n"
        "fn shadow() -> Int {\n"
        "  let x: Int = 1\n"
        "  if x > 0 {\n"
        "    let x: Str = x.str\n"
        "    return x.len\n"
        "  }\n"
        "  return x\n"
        "}\n"
        "fn loop_shadow() -> Int {\n"
        "  let item: Int = 9\n"
        "  for item in [item] {\n"
        "    return item\n"
        "  }\n"
        "  return item\n"
        "}\n"
        "fn main(caps: Caps) -> Result<Unit, Err> "
        "effects [io.write] requires true {\n"
        "  let pt = Point { x: 3, y: 4 }\n"
        "  let v = area(pt, 2)\n"
        "  let lib = Lib { v: v }\n"
        '  caps.stdout.write("hi")?\n'
        "  return ok(unit)\n"
        "}\n"
        "// area Point shadow\n")
    open(hov_path, "w", encoding="utf-8").write(hov)
    hov_uri = uri_of(hov_path)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": hov_uri, "languageId": "moulang",
        "version": 1, "text": hov}})
    c.diags_for(hov_uri)

    def pos_of(needle, occ=1, offset=1):
        seen = 0
        for li, line in enumerate(hov.split("\n")):
            start = 0
            while True:
                j = line.find(needle, start)
                if j < 0:
                    break
                seen += 1
                if seen == occ:
                    prefix = line[:j + offset]
                    return {"line": li, "character":
                            len(prefix.encode("utf-16-le")) // 2}
                start = j + 1
        raise AssertionError("needle %r occ %d" % (needle, occ))

    def hover_at(pos, uri=None):
        r = c.request("textDocument/hover", {
            "textDocument": {"uri": uri or hov_uri},
            "position": pos})
        res = r.get("result")
        if res is None:
            return None
        return res["contents"]["value"]

    def def_at(pos, uri=None):
        r = c.request("textDocument/definition", {
            "textDocument": {"uri": uri or hov_uri},
            "position": pos})
        return r.get("result")

    def rng(line, sc, ec):
        return {"start": {"line": line, "character": sc},
                "end": {"line": line, "character": ec}}

    h = hover_at(pos_of("area", 3))  # call site (decl, string, call)
    check("hover-fn-signature",
          h is not None and "fn area(p: Point, scale: Int) -> Int" in h
          and "effects []" in h and "requires scale > 0" in h
          and "ensures result >= 0" in h, str(h))
    d = def_at(pos_of("area", 3))
    check("definition-fn-same-file",
          d == {"uri": hov_uri, "range": rng(6, 3, 7)}, str(d))
    h = hover_at(pos_of("Point", 2))  # param type annotation
    d = def_at(pos_of("Point", 4))  # struct literal
    check("hover-struct-and-definition-lit",
          h is not None and "struct Point { x: Int, y: Int }" in h
          and d == {"uri": hov_uri, "range": rng(5, 7, 12)},
          "%s %s" % (h, d))
    h = hover_at(pos_of("scale", 3))  # body use (param, requires, use)
    d = def_at(pos_of("scale", 3))
    check("hover-definition-param",
          h is not None and "scale: Int" in h
          and d == {"uri": hov_uri, "range": rng(6, 18, 23)},
          "%s %s" % (h, d))
    h = hover_at(pos_of("base", 2))
    d = def_at(pos_of("base", 2))
    check("hover-definition-let-annotated",
          h is not None and "let base: Int" in h
          and d == {"uri": hov_uri, "range": rng(7, 6, 10)},
          "%s %s" % (h, d))
    h = hover_at(pos_of("total", 2))
    check("hover-mut", h is not None and "mut total" in h, str(h))
    h = hover_at(pos_of("item", 2))
    d = def_at(pos_of("item", 2))
    check("hover-definition-for-var",
          h is not None and "for item" in h
          and d == {"uri": hov_uri, "range": rng(9, 6, 10)},
          "%s %s" % (h, d))
    h = hover_at(pos_of("demo", 1))
    d = def_at(pos_of("demo", 1))
    check("hover-definition-program",
          h is not None and "program demo" in h and "budget" in h
          and d == {"uri": hov_uri, "range": rng(1, 8, 12)},
          "%s %s" % (h, d))
    h = hover_at(pos_of("twice", 1))
    d = def_at(pos_of("twice", 1))
    check("hover-definition-import-fn",
          h is not None and "fn twice(x: Int) -> Int" in h
          and "requires x > 0" in h
          and d == {"uri": uri_of(hovlib_path),
                    "range": rng(2, 3, 8)}, "%s %s" % (h, d))
    d = def_at(pos_of("Lib", 1))
    check("definition-import-struct",
          d == {"uri": uri_of(hovlib_path), "range": rng(1, 7, 10)},
          str(d))
    d = def_at(pos_of("deep", 1))
    check("definition-transitive-import",
          d == {"uri": uri_of(os.path.join(tmp, "hovlib2.mou")),
                "range": rng(0, 3, 7)}, str(d))
    h = hover_at(pos_of("return x.len", 1, 7))
    d = def_at(pos_of("return x.len", 1, 7))
    check("hover-shadow-inner",
          h is not None and "let x: Str" in h
          and d == {"uri": hov_uri, "range": rng(19, 8, 9)},
          "%s %s" % (h, d))
    h = hover_at(pos_of("return x", 2, 7))
    check("hover-shadow-outer",
          h is not None and "let x: Int" in h, str(h))
    h = hover_at(pos_of("x.str", 1, 0))
    check("hover-shadow-initializer-sees-outer",
          h is not None and "let x: Int" in h, str(h))
    h = hover_at(pos_of("[item]", 1, 1))
    check("hover-for-iterable-sees-outer",
          h is not None and "let item: Int" in h, str(h))
    h = hover_at(pos_of("return item", 1, 7))
    check("hover-for-body-var",
          h is not None and "for item" in h, str(h))
    check("hover-field-null",
          hover_at(pos_of("p.x", 1, 2)) is None
          and def_at(pos_of("p.x", 1, 2)) is None)
    check("hover-method-null", hover_at(pos_of("len", 1)) is None)
    check("hover-string-interior-null",
          hover_at(pos_of("area", 2)) is None
          and def_at(pos_of("area", 2)) is None)
    check("hover-comment-interior-null",
          hover_at(pos_of("shadow", 3)) is None)
    # Chinese + astral text before the identifier on the line:
    # position is UTF-16, definition range stays exact
    h = hover_at(pos_of("base", 4))
    d = def_at(pos_of("base", 4))
    check("hover-definition-chinese-line",
          h is not None and "let base: Int" in h
          and d == {"uri": hov_uri, "range": rng(7, 6, 10)},
          "%s %s" % (h, d))
    # unknown symbol / keyword / unopened document -> null,
    # server keeps serving afterwards
    unk_path = os.path.join(tmp, "unk.mou")
    unk = "fn f() -> Int { return nope + 1 }\n"
    open(unk_path, "w").write(unk)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(unk_path), "languageId": "moulang",
        "version": 1, "text": unk}})
    c.diags_for(uri_of(unk_path))
    nope_pos = {"line": 0, "character": unk.index("nope") + 1}
    check("hover-unknown-null",
          hover_at(nope_pos, uri_of(unk_path)) is None
          and def_at(nope_pos, uri_of(unk_path)) is None)
    check("hover-keyword-null",
          hover_at({"line": 0, "character": 1},
                   uri_of(unk_path)) is None)
    ghost = uri_of(os.path.join(tmp, "ghost.mou"))
    check("hover-definition-unopened-null",
          hover_at({"line": 0, "character": 0}, ghost) is None
          and def_at({"line": 0, "character": 0}, ghost) is None)
    h = hover_at(pos_of("area", 3))
    check("alive-after-hover-nulls",
          h is not None and "fn area" in h, str(h))

    # completion + references (v1.11)
    comp_path = os.path.join(tmp, "comp.mou")
    comp = (
        'import "hovlib.mou"\n'
        "struct Point { x: Int, y: Int }\n"
        "fn area(p: Point, scale: Int) -> Int {\n"
        "  let base: Int = p.x * p.y\n"
        "  return base * scale\n"
        "}\n"
        "fn probe() -> Int {\n"
        "  let alpha: Int = 1\n"
        "  let alpine = alpha + 1\n"
        "  if alpha > 0 {\n"
        "    let beta = alpha\n"
        "    return beta + al\n"
        "  }\n"
        "  return be\n"
        "}\n"
        "fn shadow_probe() -> Int {\n"
        "  let item: Int = 9\n"
        "  if item > 0 {\n"
        '    let item: Str = "x"\n'
        "    return item.len + it\n"
        "  }\n"
        "  return item\n"
        "}\n"
        "fn members2() -> Int { return str.fi }\n"
        "fn members3() -> Int { return list.pu }\n"
        "fn shadow_mod() -> Int {\n"
        "  let str: Int = 1\n"
        "  return str.fi\n"
        "}\n"
        "fn field_probe(p: Point) -> Int { return p.x }\n"
        'fn text_probe() -> Str { return "al" }\n'
        "// al\n")
    open(comp_path, "w").write(comp)
    comp_uri = uri_of(comp_path)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": comp_uri, "languageId": "moulang",
        "version": 1, "text": comp}})
    c.diags_for(comp_uri)

    def cpos(text, needle, occ=1, offset=None):
        if offset is None:
            offset = len(needle)
        seen = 0
        for li, line in enumerate(text.split("\n")):
            start = 0
            while True:
                j = line.find(needle, start)
                if j < 0:
                    break
                seen += 1
                if seen == occ:
                    return {"line": li, "character": j + offset}
                start = j + 1
        raise AssertionError("needle %r occ %d" % (needle, occ))

    def comp_at(pos, uri=None):
        r = c.request("textDocument/completion", {
            "textDocument": {"uri": uri or comp_uri},
            "position": pos})
        return r.get("result")

    def labels(items):
        return [i["label"] for i in items or []]

    items = comp_at(cpos(comp, "return beta + al"))
    by_label = {i["label"]: i for i in items or []}
    check("completion-locals-prefix",
          sorted(labels(items)) == ["alpha", "alpine"]
          and by_label["alpha"]["kind"] == 6
          and "let alpha: Int" in by_label["alpha"]["detail"],
          str(items))
    items = comp_at(cpos(comp, "return beta + "))
    labs = labels(items)
    check("completion-scope-and-sources",
          all(x in labs for x in
              ["alpha", "alpine", "beta", "area", "Point",
               "twice", "Lib", "deep", "str", "Int", "return"])
          and len(labs) == len(set(labs)), str(labs))
    items = comp_at(cpos(comp, "return be", 2))  # not "return beta"
    check("completion-out-of-scope", items == [], str(items))
    items = comp_at(cpos(comp, "item.len + it"))
    check("completion-shadow-dedup",
          labels(items) == ["item"]
          and "let item: Str" in items[0]["detail"], str(items))
    items = comp_at(cpos(comp, "str.fi", 1))
    check("completion-module-members-prefix",
          labels(items) == ["find"]
          and items[0]["detail"] == "str.find"
          and items[0]["kind"] == 3, str(items))
    items = comp_at(cpos(comp, "list.pu"))
    check("completion-module-other",
          labels(items) == ["push"], str(items))
    items = comp_at(cpos(comp, "str.fi", 2))
    check("completion-module-shadowed-by-local",
          items == [], str(items))
    items = comp_at(cpos(comp, "return p.x"))
    check("completion-field-empty", items == [], str(items))
    items = comp_at(cpos(comp, '"al"', 1, 3))
    check("completion-string-empty", items == [], str(items))
    items = comp_at(cpos(comp, "// al"))
    check("completion-comment-empty", items == [], str(items))
    check("completion-unopened-empty",
          comp_at({"line": 0, "character": 0}, ghost) == [])

    # just-typed "str." leaves the document syntax-invalid;
    # member completion must still answer in full
    mod_path = os.path.join(tmp, "mod.mou")
    mod_src = "fn members() -> Int {\n  return str.\n}\n"
    open(mod_path, "w").write(mod_src)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(mod_path), "languageId": "moulang",
        "version": 1, "text": mod_src}})
    c.diags_for(uri_of(mod_path))
    items = comp_at(cpos(mod_src, "str."), uri_of(mod_path))
    check("completion-module-members-invalid-doc",
          sorted(labels(items)) == sorted(
              ["find", "rfind", "slice", "byte_at", "intern", "copy",
               "to_int", "split", "trim", "contains", "to_float",
               "join", "replace", "lower", "upper", "starts_with",
               "ends_with", "split_whitespace", "pad_left",
               "pad_right", "repeat", "format", "char_len",
               "char_slice"]), str(items))
    res_path = os.path.join(tmp, "res.mou")
    res_src = "fn members() -> Int {\n  return result.\n}\n"
    open(res_path, "w").write(res_src)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(res_path), "languageId": "moulang",
        "version": 1, "text": res_src}})
    c.diags_for(uri_of(res_path))
    items = comp_at(cpos(res_src, "result."), uri_of(res_path))
    check("completion-result-members",
          sorted(labels(items)) == ["error", "is_ok", "or"],
          str(items))
    # half an identifier at EOF (unclosed fn): degraded token
    # scan still offers top-level declaration names
    deg_path = os.path.join(tmp, "deg.mou")
    deg_src = ("fn helper() -> Int { return 1 }\n"
               "fn f() -> Int { return hel")
    open(deg_path, "w").write(deg_src)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(deg_path), "languageId": "moulang",
        "version": 1, "text": deg_src}})
    c.diags_for(uri_of(deg_path))
    items = comp_at({"line": 1,
                     "character": len(deg_src.split("\n")[1])},
                    uri_of(deg_path))
    check("completion-degraded-top-level",
          "helper" in labels(items), str(items))

    ref_path = os.path.join(tmp, "ref.mou")
    ref = (
        'import "hovlib.mou"\n'
        "struct Point { x: Int, y: Int }\n"
        "fn area(p: Point) -> Int { return p.x * p.y }\n"
        "fn use_area() -> Int {\n"
        "  let pt = Point { x: 3, y: 4 }\n"
        "  return area(pt) + area(pt) + twice(area(pt))\n"
        "}\n"
        "fn shadow_ref() -> Int {\n"
        "  let value: Int = 1\n"
        "  if value > 0 {\n"
        '    let value: Str = "v"\n'
        "    return value.len\n"
        "  }\n"
        "  return value\n"
        "}\n"
        "fn field_ref() -> Int {\n"
        "  let area: Int = 5\n"
        "  let pt = Point { x: area, y: 1 }\n"
        "  return pt.x + area\n"
        "}\n")
    open(ref_path, "w").write(ref)
    ref_uri = uri_of(ref_path)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": ref_uri, "languageId": "moulang",
        "version": 1, "text": ref}})
    c.diags_for(ref_uri)

    def refs_at(pos, include, uri=None):
        r = c.request("textDocument/references", {
            "textDocument": {"uri": uri or ref_uri},
            "position": pos,
            "context": {"includeDeclaration": include}})
        return r.get("result")

    def loc_key(loc):
        return (loc["uri"], loc["range"]["start"]["line"],
                loc["range"]["start"]["character"],
                loc["range"]["end"]["character"])

    def loc_texts(locs, text):
        lines = text.split("\n")
        return [lines[l["range"]["start"]["line"]]
                [l["range"]["start"]["character"]:
                 l["range"]["end"]["character"]]
                for l in locs or [] if l["uri"] == ref_uri]

    decl_pos = cpos(ref, "fn area", 1, 4)
    uses = refs_at(decl_pos, False)
    check("references-fn-uses",
          len(uses or []) == 3
          and loc_texts(uses, ref) == ["area"] * 3
          and all(l["range"]["start"]["line"] == 5
                  for l in uses), str(uses))
    with_decl = refs_at(decl_pos, True)
    check("references-include-declaration",
          len(with_decl or []) == 4
          and (ref_uri, 2, 3, 7) in [loc_key(l)
                                     for l in with_decl],
          str(with_decl))
    from_use = refs_at(cpos(ref, "return area", 1, 8), False)
    check("references-from-use",
          sorted(map(loc_key, from_use or []))
          == sorted(map(loc_key, uses or [])), str(from_use))
    inner = refs_at(cpos(ref, "return value.len", 1, 8), True)
    check("references-local-shadow-inner",
          len(inner or []) == 2
          and sorted(l["range"]["start"]["line"]
                     for l in inner) == [10, 11]
          and loc_texts(inner, ref) == ["value", "value"],
          str(inner))
    outer = refs_at(cpos(ref, "return value", 2, 8), False)
    check("references-local-shadow-outer",
          len(outer or []) == 2
          and sorted(l["range"]["start"]["line"]
                     for l in outer) == [9, 13], str(outer))
    imp = refs_at(cpos(ref, "twice", 1, 2), False)
    imp_decl = refs_at(cpos(ref, "twice", 1, 2), True)
    # v1.14: workspace references -- the use in hover.mou
    # (which also imports hovlib.mou) counts too
    check("references-import-symbol",
          len(imp or []) == 2
          and sorted(l["uri"] for l in imp)
          == sorted([ref_uri, hov_uri])
          and len(imp_decl or []) == 3
          and loc_key(imp_decl[0])
          == (uri_of(hovlib_path), 2, 3, 8),
          "%s %s" % (imp, imp_decl))
    struct_refs = refs_at(cpos(ref, "let pt = Point", 1, 10),
                          False)
    check("references-struct",
          len(struct_refs or []) == 3
          and loc_texts(struct_refs, ref) == ["Point"] * 3,
          str(struct_refs))
    check("references-field-empty",
          refs_at(cpos(ref, "pt.x", 1, 3), True) == [])
    check("references-unknown-empty",
          refs_at(nope_pos, True, uri_of(unk_path)) == [])
    check("references-unopened-empty",
          refs_at({"line": 0, "character": 0}, True, ghost) == [])
    check("references-string-empty",
          refs_at(pos_of("area", 2), True, hov_uri) == [])

    # rename (v1.12): prepareRename {range, placeholder},
    # WorkspaceEdit over the current document only, shadowing
    # never crossed, import symbols and non-symbol positions
    # null, invalid/keyword newName -32602
    def prep_at(pos, uri=None):
        r = c.request("textDocument/prepareRename", {
            "textDocument": {"uri": uri or ref_uri},
            "position": pos})
        return r.get("result")

    def rename_at(pos, new_name, uri=None):
        return c.request("textDocument/rename", {
            "textDocument": {"uri": uri or ref_uri},
            "position": pos, "newName": new_name})

    def edits_of(resp, uri):
        changes = (resp.get("result") or {}).get("changes", {})
        if list(changes.keys()) != [uri]:
            return None
        return [(e["range"]["start"]["line"],
                 e["range"]["start"]["character"],
                 e["range"]["end"]["character"], e["newText"])
                for e in changes[uri]]

    def occs_on(text, name, line_numbers):
        import re as remod
        lines = text.split("\n")
        out = []
        for li in line_numbers:
            for m in remod.finditer(r"\b%s\b" % name, lines[li]):
                out.append((li, m.start(), m.end()))
        return out

    check("prepare-rename-fn-decl",
          prep_at(decl_pos) == {"range": rng(2, 3, 7),
                                "placeholder": "area"},
          str(prep_at(decl_pos)))
    check("prepare-rename-from-use",
          prep_at(cpos(ref, "return area", 1, 8))
          == {"range": rng(5, 9, 13), "placeholder": "area"},
          str(prep_at(cpos(ref, "return area", 1, 8))))
    check("prepare-rename-local",
          prep_at(cpos(ref, "let value: Str", 1, 6))
          == {"range": rng(10, 8, 13), "placeholder": "value"},
          str(prep_at(cpos(ref, "let value: Str", 1, 6))))
    r = rename_at(cpos(ref, "return area", 1, 8), "surface")
    want = [(li, sc, ec, "surface")
            for li, sc, ec in occs_on(ref, "area", [2, 5])]
    check("rename-fn-all-occurrences",
          edits_of(r, ref_uri) == want and len(want) == 4,
          "%s want %s" % (r, want))
    # applying the edits yields a document that still parses
    # and checks clean (the local `area` in field_ref and the
    # import are untouched)
    applied = ref
    for li, sc, ec, new_text in sorted(
            edits_of(r, ref_uri) or [], reverse=True):
        lines = applied.split("\n")
        assert lines[li][sc:ec] == "area", lines[li]
        lines[li] = lines[li][:sc] + new_text + lines[li][ec:]
        applied = "\n".join(lines)
    applied_path = os.path.join(tmp, "ren_applied.mou")
    open(applied_path, "w").write(applied)
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(applied_path), "languageId": "moulang",
        "version": 1, "text": applied}})
    d = c.diags_for(uri_of(applied_path))
    check("rename-applied-parses-clean",
          d["diagnostics"] == []
          and "fn surface(p: Point)" in applied
          and "let area: Int = 5" in applied, str(d))
    r_outer = rename_at(cpos(ref, "return value", 2, 8), "amount")
    r_inner = rename_at(cpos(ref, "return value.len", 1, 8),
                        "text")
    check("rename-local-shadow-not-crossed",
          edits_of(r_outer, ref_uri)
          == [(li, sc, ec, "amount")
              for li, sc, ec in occs_on(ref, "value", [8, 9, 13])]
          and edits_of(r_inner, ref_uri)
          == [(li, sc, ec, "text")
              for li, sc, ec in occs_on(ref, "value", [10, 11])],
          "%s %s" % (r_outer, r_inner))
    r = rename_at(cpos(ref, "let pt = Point", 1, 10), "Coord")
    check("rename-struct-all-occurrences",
          edits_of(r, ref_uri)
          == [(li, sc, ec, "Coord") for li, sc, ec
              in occs_on(ref, "Point", [1, 2, 4, 17])],
          str(r))
    check("rename-struct-lowercase-error",
          rename_at(cpos(ref, "let pt = Point", 1, 10),
                    "coord").get("error", {}).get("code")
          == -32602)
    check("rename-invalid-newname-error",
          all(rename_at(decl_pos, bad).get("error", {})
              .get("code") == -32602
              for bad in ["9x", "has space", "with-dash", ""]))
    check("rename-keyword-newname-error",
          all(rename_at(decl_pos, kw).get("error", {})
              .get("code") == -32602
              for kw in ["fn", "let", "caps", "requires"]))
    check("rename-null-positions",
          prep_at(cpos(ref, "pt.x", 1, 3)) is None
          and rename_at(cpos(ref, "pt.x", 1, 3),
                        "y").get("result") is None
          and prep_at(pos_of("area", 2), hov_uri) is None
          and prep_at(pos_of("shadow", 3), hov_uri) is None
          and prep_at({"line": 0, "character": 1},
                      uri_of(unk_path)) is None
          and prep_at(nope_pos, uri_of(unk_path)) is None)
    check("rename-unopened-null",
          prep_at({"line": 0, "character": 0}, ghost) is None
          and rename_at({"line": 0, "character": 0}, "x",
                        ghost).get("result") is None)
    # v1.14: import-declared symbols rename across the
    # workspace: declaration in hovlib.mou plus uses in
    # hover.mou, ref.mou and ren_applied.mou (opened above)
    r = rename_at(cpos(ref, "twice", 1, 2), "double_it")
    changes = (r.get("result") or {}).get("changes", {})
    check("rename-import-symbol-cross-file",
          prep_at(cpos(ref, "twice", 1, 2))
          == {"range": rng(5, 31, 36), "placeholder": "twice"}
          and sorted(changes.keys()) == sorted(
              [uri_of(hovlib_path), hov_uri, ref_uri,
               uri_of(applied_path)])
          and all(len(v) == 1 and v[0]["newText"] == "double_it"
                  for v in changes.values())
          and changes[uri_of(hovlib_path)][0]["range"]
          == rng(2, 3, 8),
          str(r))
    check("rename-invalid-doc-null",
          prep_at({"line": 0, "character": 3},
                  uri_of(bad_path)) is None
          and rename_at({"line": 0, "character": 3}, "g",
                        uri_of(bad_path)).get("result") is None)
    r = rename_at(pos_of("caps: Caps", 1, 1), "ctx", hov_uri)
    check("rename-caps-param",
          edits_of(r, hov_uri)
          == [(li, sc, ec, "ctx")
              for li, sc, ec in occs_on(hov, "caps", [31, 35])],
          str(r))
    refs_caps = refs_at(pos_of("caps: Caps", 1, 1), True,
                        hov_uri)
    check("references-contextual-name",
          sorted(l["range"]["start"]["line"]
                 for l in refs_caps or []) == [31, 35],
          str(refs_caps))
    r = rename_at(pos_of("demo", 1), "sample", hov_uri)
    check("rename-program",
          edits_of(r, hov_uri) == [(1, 8, 12, "sample")], str(r))
    r = rename_at(pos_of("scale", 1), "factor", hov_uri)
    check("rename-param-with-contracts",
          edits_of(r, hov_uri)
          == [(li, sc, ec, "factor")
              for li, sc, ec in occs_on(hov, "scale", [6, 8])],
          str(r))
    r = rename_at(pos_of("item", 1), "elem", hov_uri)
    check("rename-for-var",
          edits_of(r, hov_uri)
          == [(li, sc, ec, "elem")
              for li, sc, ec in occs_on(hov, "item", [9, 10])],
          str(r))
    # recorded loss (DESIGN v1.12): no semantic conflict
    # detection -- renaming onto an existing same-scope name
    # returns the edits anyway
    r = rename_at(decl_pos, "use_area")
    check("rename-no-conflict-detection",
          edits_of(r, ref_uri) is not None
          and len(edits_of(r, ref_uri)) == 4, str(r))

    # unknown request -> -32601; unknown notification ignored;
    # server still alive afterwards (multi-doc survival incl. bad)
    r = c.request("textDocument/documentHighlight",
                  {"textDocument": {"uri": uri_of(good_path)},
                   "position": {"line": 0, "character": 0}})
    check("unknown-method-error",
          r.get("error", {}).get("code") == -32601, str(r))
    c.notify("workspace/didChangeConfiguration", {"settings": {}})
    c.notify("$/cancelRequest", {"id": 999})
    r = c.request("textDocument/documentSymbol",
                  {"textDocument": {"uri": uri_of(good_path)}})
    check("alive-after-unknown",
          [s["name"] for s in (r.get("result") or [])] == ["add"], str(r))

    # malformed JSON body -> -32700, then server keeps serving
    c.send_raw("{not json")
    msg = c.read_msg()
    check("malformed-json-parse-error",
          msg.get("error", {}).get("code") == -32700
          and msg.get("id") is None, str(msg))
    r = c.request("textDocument/documentSymbol",
                  {"textDocument": {"uri": uri_of(good_path)}})
    check("alive-after-malformed",
          [s["name"] for s in (r.get("result") or [])] == ["add"], str(r))

    # didClose clears diagnostics
    c.notify("textDocument/didClose",
             {"textDocument": {"uri": uri_of(bad_path)}})
    d = c.diags_for(uri_of(bad_path))
    check("didclose-clears", d["diagnostics"] == [], str(d))

    # err corpus: every tests/err_*.mou through capture mode in
    # this same long-lived process; none may hang or kill it
    import glob as globmod
    err_files = sorted(globmod.glob(os.path.join(ROOT, "tests",
                                                 "err_*.mou")))
    for ef in err_files:
        src = open(ef, encoding="utf-8", errors="replace").read()
        c.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri_of(ef), "languageId": "moulang",
            "version": 1, "text": src}})
        c.diags_for(uri_of(ef))
    r = c.request("textDocument/documentSymbol",
                  {"textDocument": {"uri": uri_of(good_path)}})
    check("err-corpus-no-hang-%d" % len(err_files),
          [s["name"] for s in (r.get("result") or [])] == ["add"],
          str(r))

    # dogfood: selfhost/main.mou (real file + imports) zero diags
    dog_path = os.path.join(ROOT, "selfhost", "main.mou")
    dog_src = open(dog_path, encoding="utf-8").read()
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(dog_path), "languageId": "moulang",
        "version": 1, "text": dog_src}})
    d = c.diags_for(uri_of(dog_path), timeout=60)
    r = c.request("textDocument/documentSymbol",
                  {"textDocument": {"uri": uri_of(dog_path)}})
    nsyms = len(r.get("result") or [])
    print("dogfood selfhost/main.mou: diags=%d symbols=%d"
          % (len(d["diagnostics"]), nsyms))
    check("dogfood-main-mou", d["diagnostics"] == [] and nsyms >= 10,
          str(d)[:300])

    # workspace cross-file references + rename (v1.14): a
    # dedicated root with lib + main + other + transitive
    # chain/trans importers, a shadowing local, an unrelated
    # same-name declaration, an unknown-name user, a syntax-
    # broken importer, and vendor/hidden/symlink trees that
    # must not be scanned
    ws = os.path.join(tmp, "ws")
    os.makedirs(os.path.join(ws, "vendor"))
    os.makedirs(os.path.join(ws, ".hidden"))
    lib_src = ("struct Widget { v: Int }\n"
               "fn widget_size(w: Widget) -> Int "
               "{ return w.v }\n"
               "fn helper() -> Int "
               "{ return widget_size(Widget { v: 2 }) }\n")
    ws_main_src = (
        'import "lib.mou"\n'
        "fn run() -> Int {\n"
        "  let w = Widget { v: 3 }\n"
        "  return widget_size(w) + widget_size(w)\n"
        "}\n"
        "fn shadow() -> Int {\n"
        "  let widget_size: Int = 5\n"
        "  return widget_size\n"
        "}\n"
        'fn text() -> Str { return "widget_size Widget" }\n'
        "// widget_size Widget\n")
    ws_other_src = ('import "lib.mou"\n'
                    "fn other() -> Int { return "
                    "widget_size(Widget { v: 1 }) }\n")
    chain_src = ('import "lib.mou"\n'
                 "fn chain() -> Int { return "
                 "widget_size(Widget { v: 9 }) }\n")
    trans_src = ('import "chain.mou"\n'
                 "fn trans() -> Int { return "
                 "widget_size(Widget { v: 4 }) }\n")
    ws_files = {"lib.mou": lib_src, "main.mou": ws_main_src,
                "other.mou": ws_other_src,
                "chain.mou": chain_src, "trans.mou": trans_src,
                "unrelated.mou":
                    "fn widget_size(x: Int) -> Int "
                    "{ return x }\n"
                    "fn u() -> Int { return widget_size(1) }\n",
                "unknown.mou":
                    "fn u() -> Int { return "
                    "widget_size(Widget { v: 1 }) }\n",
                "broken.mou":
                    'import "lib.mou"\n'
                    "fn broken( -> Int { return "
                    "widget_size(Widget { v: 1 }) }\n",
                os.path.join("vendor", "vend.mou"):
                    'import "../lib.mou"\n'
                    "fn vend() -> Int { return "
                    "widget_size(Widget { v: 1 }) }\n",
                os.path.join(".hidden", "hid.mou"):
                    'import "../lib.mou"\n'
                    "fn hid() -> Int { return "
                    "widget_size(Widget { v: 1 }) }\n"}
    for rel, src in ws_files.items():
        open(os.path.join(ws, rel), "w").write(src)
    os.symlink(ws, os.path.join(ws, "loop"))
    os.symlink(os.path.join(ws, "lib.mou"),
               os.path.join(ws, "linkfile.mou"))
    ws_uri = {rel: uri_of(os.path.join(ws, rel))
              for rel in ["lib.mou", "main.mou", "other.mou",
                          "chain.mou", "trans.mou",
                          "unknown.mou", "newfile.mou"]}

    def ws_refs(client, uri, pos, include):
        r = client.request("textDocument/references", {
            "textDocument": {"uri": uri}, "position": pos,
            "context": {"includeDeclaration": include}})
        return r.get("result")

    def ws_prep(client, uri, pos):
        r = client.request("textDocument/prepareRename", {
            "textDocument": {"uri": uri}, "position": pos})
        return r.get("result")

    def ws_rename(client, uri, pos, new_name):
        return client.request("textDocument/rename", {
            "textDocument": {"uri": uri}, "position": pos,
            "newName": new_name})

    def by_uri(locs):
        out = {}
        for loc in locs or []:
            out[loc["uri"]] = out.get(loc["uri"], 0) + 1
        return out

    def change_counts(resp):
        changes = (resp.get("result") or {}).get("changes", {})
        return {u: len(v) for u, v in changes.items()}

    cw = Client()
    cw.request("initialize", {"processId": None,
                              "rootUri": uri_of(ws),
                              "capabilities": {}})
    cw.notify("initialized", {})
    for rel, src in [("main.mou", ws_main_src),
                     ("other.mou", ws_other_src)]:
        cw.notify("textDocument/didOpen", {"textDocument": {
            "uri": ws_uri[rel], "languageId": "moulang",
            "version": 1, "text": src}})
        cw.diags_for(ws_uri[rel])
    size_pos = cpos(ws_main_src, "widget_size(w)", 1, 2)
    uses = ws_refs(cw, ws_uri["main.mou"], size_pos, False)
    check("ws-references-fn-all-importers",
          by_uri(uses) == {ws_uri["lib.mou"]: 1,
                           ws_uri["main.mou"]: 2,
                           ws_uri["other.mou"]: 1,
                           ws_uri["chain.mou"]: 1,
                           ws_uri["trans.mou"]: 1},
          str(uses))
    with_decl = ws_refs(cw, ws_uri["main.mou"], size_pos, True)
    check("ws-references-include-declaration-first",
          len(with_decl or []) == 7
          and loc_key(with_decl[0])
          == (ws_uri["lib.mou"], 1, 3, 14),
          str(with_decl))
    widget_pos = cpos(ws_main_src, "Widget { v: 3 }", 1, 2)
    wuses = ws_refs(cw, ws_uri["main.mou"], widget_pos, False)
    check("ws-references-struct-all-importers",
          by_uri(wuses) == {ws_uri["lib.mou"]: 2,
                            ws_uri["main.mou"]: 1,
                            ws_uri["other.mou"]: 1,
                            ws_uri["chain.mou"]: 1,
                            ws_uri["trans.mou"]: 1},
          str(wuses))
    other_pos = cpos(ws_other_src, "widget_size", 1, 2)
    check("ws-prepare-rename-from-importer",
          ws_prep(cw, ws_uri["other.mou"], other_pos)
          == {"range": rng(1, 27, 38),
              "placeholder": "widget_size"}
          and ws_prep(cw, ws_uri["main.mou"], widget_pos)
          == {"range": rng(2, 10, 16),
              "placeholder": "Widget"},
          str(ws_prep(cw, ws_uri["other.mou"], other_pos)))
    r = ws_rename(cw, ws_uri["other.mou"], other_pos,
                  "widget_extent")
    check("ws-rename-fn-all-files",
          change_counts(r) == {ws_uri["lib.mou"]: 2,
                               ws_uri["main.mou"]: 2,
                               ws_uri["other.mou"]: 1,
                               ws_uri["chain.mou"]: 1,
                               ws_uri["trans.mou"]: 1}
          and all(e["newText"] == "widget_extent"
                  for v in r["result"]["changes"].values()
                  for e in v),
          str(r))
    # applying the edits to every file keeps the project
    # checking clean, the shadowing local untouched, and the
    # symbol consistent (declaration + all uses renamed)
    import re as _re
    applied_dir = os.path.join(tmp, "applied")
    os.makedirs(applied_dir)
    applied_texts = {}
    for rel in ["lib.mou", "main.mou", "other.mou",
                "chain.mou", "trans.mou"]:
        text = ws_files[rel]
        edits = r["result"]["changes"].get(ws_uri[rel], [])
        for e in sorted(edits, key=lambda e: (
                e["range"]["start"]["line"],
                e["range"]["start"]["character"]),
                reverse=True):
            li = e["range"]["start"]["line"]
            sc = e["range"]["start"]["character"]
            ec = e["range"]["end"]["character"]
            lines = text.split("\n")
            assert lines[li][sc:ec] == "widget_size", lines[li]
            lines[li] = lines[li][:sc] + e["newText"] \
                + lines[li][ec:]
            text = "\n".join(lines)
        applied_texts[rel] = text
        open(os.path.join(applied_dir, rel), "w").write(text)
    cw.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(os.path.join(applied_dir, "main.mou")),
        "languageId": "moulang", "version": 1,
        "text": applied_texts["main.mou"]}})
    d = cw.diags_for(uri_of(os.path.join(applied_dir,
                                         "main.mou")))
    check("ws-rename-applied-parses-clean",
          d["diagnostics"] == []
          and "fn widget_extent(w: Widget)"
          in applied_texts["lib.mou"]
          # shadow local (decl+use), string and comment keep
          # the old name; every real use is renamed
          and len(_re.findall(r"\bwidget_size\b",
                              applied_texts["main.mou"])) == 4
          and all("widget_size" not in applied_texts[rel]
                  for rel in ["lib.mou", "other.mou",
                              "chain.mou", "trans.mou"]),
          str(d))
    r = ws_rename(cw, ws_uri["main.mou"], widget_pos, "Gadget")
    check("ws-rename-struct-all-files",
          change_counts(r) == {ws_uri["lib.mou"]: 3,
                               ws_uri["main.mou"]: 1,
                               ws_uri["other.mou"]: 1,
                               ws_uri["chain.mou"]: 1,
                               ws_uri["trans.mou"]: 1},
          str(r))
    check("ws-rename-invalid-newname-error",
          ws_rename(cw, ws_uri["other.mou"], other_pos,
                    "fn").get("error", {}).get("code") == -32602
          and ws_rename(cw, ws_uri["main.mou"], widget_pos,
                        "gadget").get("error", {}).get("code")
          == -32602)
    # locals stay current-document even with a workspace root
    local_pos = cpos(ws_main_src, "return widget_size", 2, 9)
    lrefs = ws_refs(cw, ws_uri["main.mou"], local_pos, True)
    r = ws_rename(cw, ws_uri["main.mou"], local_pos, "size")
    check("ws-local-stays-current-document",
          len(lrefs or []) == 2
          and all(l["uri"] == ws_uri["main.mou"]
                  for l in lrefs)
          and change_counts(r) == {ws_uri["main.mou"]: 2},
          "%s %s" % (lrefs, r))
    field_pos = cpos(ws_other_src, "Widget { v: 1 }", 1, 9)
    check("ws-field-null",
          ws_prep(cw, ws_uri["other.mou"], field_pos) is None
          and ws_refs(cw, ws_uri["other.mou"], field_pos,
                      True) == [])
    cw.notify("textDocument/didOpen", {"textDocument": {
        "uri": ws_uri["unknown.mou"], "languageId": "moulang",
        "version": 1, "text": ws_files["unknown.mou"]}})
    cw.diags_for(ws_uri["unknown.mou"])
    unk_pos = cpos(ws_files["unknown.mou"], "widget_size", 1, 2)
    check("ws-unknown-symbol-null",
          ws_prep(cw, ws_uri["unknown.mou"], unk_pos) is None
          and ws_refs(cw, ws_uri["unknown.mou"], unk_pos,
                      True) == [])
    # unsaved open version wins over disk: an extra use added
    # in the editor (not written) is counted
    unsaved_main = ws_main_src + (
        "fn extra() -> Int { return "
        "widget_size(Widget { v: 7 }) }\n")
    cw.notify("textDocument/didChange", {
        "textDocument": {"uri": ws_uri["main.mou"],
                         "version": 2},
        "contentChanges": [{"text": unsaved_main}]})
    cw.diags_for(ws_uri["main.mou"])
    uses = ws_refs(cw, ws_uri["main.mou"], size_pos, False)
    check("ws-unsaved-document-wins",
          by_uri(uses).get(ws_uri["main.mou"]) == 3
          and len(uses or []) == 7, str(uses))
    # an open document not yet on disk joins the workspace
    new_src = ('import "lib.mou"\n'
               "fn fresh() -> Int { return "
               "widget_size(Widget { v: 5 }) }\n")
    cw.notify("textDocument/didOpen", {"textDocument": {
        "uri": ws_uri["newfile.mou"], "languageId": "moulang",
        "version": 1, "text": new_src}})
    cw.diags_for(ws_uri["newfile.mou"])
    uses = ws_refs(cw, ws_uri["main.mou"], size_pos, False)
    check("ws-open-undisked-document-counted",
          by_uri(uses).get(ws_uri["newfile.mou"]) == 1
          and len(uses or []) == 8, str(uses))
    # unsaved declaration file: a shifted declaration is
    # found at its open-text position, not the disk one
    cw.notify("textDocument/didOpen", {"textDocument": {
        "uri": ws_uri["lib.mou"], "languageId": "moulang",
        "version": 1, "text": "// shifted\n" + lib_src}})
    cw.diags_for(ws_uri["lib.mou"])
    with_decl = ws_refs(cw, ws_uri["other.mou"], other_pos,
                        True)
    r = ws_rename(cw, ws_uri["other.mou"], other_pos,
                  "widget_extent")
    lib_edits = (r.get("result") or {}).get(
        "changes", {}).get(ws_uri["lib.mou"], [])
    check("ws-unsaved-declaration-position",
          len(with_decl or []) == 9
          and loc_key(with_decl[0])
          == (ws_uri["lib.mou"], 2, 3, 14)
          and [e["range"]["start"]["line"]
               for e in lib_edits] == [2, 3],
          "%s %s" % (with_decl, r))
    check("ws-client-clean-exit", cw.close() == 0)

    # no workspace root: v1.12 behavior (current document
    # only, import-declared symbols not renameable)
    cn = Client()
    cn.request("initialize", {"processId": None,
                              "rootUri": None,
                              "capabilities": {}})
    cn.notify("initialized", {})
    cn.notify("textDocument/didOpen", {"textDocument": {
        "uri": ws_uri["main.mou"], "languageId": "moulang",
        "version": 1, "text": ws_main_src}})
    cn.diags_for(ws_uri["main.mou"])
    uses = ws_refs(cn, ws_uri["main.mou"], size_pos, True)
    check("no-root-references-current-only",
          len(uses or []) == 3
          and loc_key(uses[0]) == (ws_uri["lib.mou"], 1, 3, 14)
          and all(l["uri"] == ws_uri["main.mou"]
                  for l in uses[1:]), str(uses))
    check("no-root-rename-import-null",
          ws_prep(cn, ws_uri["main.mou"], size_pos) is None
          and ws_rename(cn, ws_uri["main.mou"], size_pos,
                        "widget_extent").get("result") is None)
    check("no-root-client-clean-exit", cn.close() == 0)

    # workspaceFolders[0].uri as the root
    cf = Client()
    cf.request("initialize", {
        "processId": None, "rootUri": None,
        "workspaceFolders": [{"uri": uri_of(ws),
                              "name": "ws"}],
        "capabilities": {}})
    cf.notify("initialized", {})
    cf.notify("textDocument/didOpen", {"textDocument": {
        "uri": ws_uri["other.mou"], "languageId": "moulang",
        "version": 1, "text": ws_other_src}})
    cf.diags_for(ws_uri["other.mou"])
    uses = ws_refs(cf, ws_uri["other.mou"], other_pos, False)
    check("workspace-folders-root",
          len(uses or []) == 6, str(uses))
    check("workspace-folders-client-clean-exit",
          cf.close() == 0)

    # rootPath as the root
    cp = Client()
    cp.request("initialize", {"processId": None,
                              "rootPath": ws,
                              "capabilities": {}})
    cp.notify("initialized", {})
    cp.notify("textDocument/didOpen", {"textDocument": {
        "uri": ws_uri["other.mou"], "languageId": "moulang",
        "version": 1, "text": ws_other_src}})
    cp.diags_for(ws_uri["other.mou"])
    check("root-path-root",
          ws_prep(cp, ws_uri["other.mou"], other_pos)
          is not None
          and len(ws_refs(cp, ws_uri["other.mou"], other_pos,
                          False) or []) == 6)
    check("root-path-client-clean-exit", cp.close() == 0)

    # shutdown -> null result; request after shutdown -> error;
    # exit after shutdown -> code 0
    r = c.request("shutdown")
    check("shutdown-null", r.get("result") is None and "error" not in r,
          str(r))
    r = c.request("textDocument/documentSymbol",
                  {"textDocument": {"uri": uri_of(good_path)}})
    check("request-after-shutdown-error", "error" in r, str(r))
    c.notify("exit")
    code = c.p.wait(timeout=10)
    check("exit-code-0-after-shutdown", code == 0, "code=%s" % code)

    # exit without shutdown -> code 1
    c2 = Client()
    c2.request("initialize", {"capabilities": {}})
    c2.notify("exit")
    code = c2.p.wait(timeout=10)
    check("exit-code-1-without-shutdown", code == 1, "code=%s" % code)

    # missing Content-Length: prompt nonzero exit, no hang
    c3 = Client()
    c3.p.stdin.write(b"Content-Type: application/vscode-jsonrpc; "
                     b"charset=utf-8\r\n\r\n{}")
    c3.p.stdin.flush()
    try:
        code = c3.p.wait(timeout=10)
        check("missing-content-length-exits", code != 0,
              "code=%s" % code)
    except subprocess.TimeoutExpired:
        c3.p.kill()
        check("missing-content-length-exits", False, "hung")

    # oversized Content-Length: prompt nonzero exit, no hang
    c4 = Client()
    c4.p.stdin.write(b"Content-Length: 99999999\r\n\r\n")
    c4.p.stdin.flush()
    try:
        code = c4.p.wait(timeout=10)
        check("oversized-content-length-exits", code != 0,
              "code=%s" % code)
    except subprocess.TimeoutExpired:
        c4.p.kill()
        check("oversized-content-length-exits", False, "hung")

    print("lsp suite: %d PASS / %d FAIL" % (PASS, FAIL))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
