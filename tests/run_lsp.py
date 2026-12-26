#!/usr/bin/env python3
"""LSP acceptance client: drives the real ./mouc lsp over stdio.

Covers initialize/capabilities, diagnostics (syntax, semantic,
import, UTF-16 columns incl. astral), didChange clearing,
formatting, documentSymbol, unknown methods, malformed JSON,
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
          and caps.get("documentSymbolProvider") is True, str(r))
    check("initialize-serverinfo",
          r["result"].get("serverInfo", {}).get("version") == "1.8.0",
          str(r))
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

    # unknown request -> -32601; unknown notification ignored;
    # server still alive afterwards (multi-doc survival incl. bad)
    r = c.request("textDocument/hover", {"textDocument": {
        "uri": uri_of(good_path)}, "position": {"line": 0,
                                                "character": 0}})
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
