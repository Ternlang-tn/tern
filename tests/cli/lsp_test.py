#!/usr/bin/env python3
"""Drives the Tern language server through a short editing session and checks its replies.

    python3 tests/cli/lsp_test.py                 build selfhost/lsp_main.tn and test it
    python3 tests/cli/lsp_test.py tern lsp        test a given server command

$TERN_LSP_CHECK (default: this checkout's ternc.py check --json) is what the server runs."""
import json
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
failed = 0


def ok(name, cond, detail=''):
    global failed
    print(f"{'ok  ' if cond else 'FAIL'} {name}" + ('' if cond else f": {detail}"))
    failed += not cond


class Client:
    def __init__(self, cmd, env):
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
        self.next_id = 0

    def send(self, obj):
        body = json.dumps(obj).encode()
        self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.p.stdin.flush()

    def read(self):
        n = None
        while True:
            line = self.p.stdout.readline()
            if not line:
                return None
            if line in (b"\r\n", b"\n"):
                break
            if line.lower().startswith(b"content-length:"):
                n = int(line.split(b":")[1])
        return json.loads(self.p.stdout.read(n))

    def request(self, method, params):
        self.next_id += 1
        self.send({"jsonrpc": "2.0", "id": self.next_id, "method": method, "params": params})
        while True:
            m = self.read()
            if m is None or m.get("id") == self.next_id:
                return m

    def notify(self, method, params):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def diagnostics(self):
        m = self.read()
        return m["params"] if m and m.get("method") == "textDocument/publishDiagnostics" else {"diagnostics": None, "raw": m}


def more_features(c, uri, good):
    messy = "fn main():\n  x=1+2\n  print( x )\n"
    c.notify("textDocument/didChange", {"textDocument": {"uri": uri, "version": 3}, "contentChanges": [{"text": messy}]})
    c.diagnostics()
    r = c.request("textDocument/formatting", {"textDocument": {"uri": uri}, "options": {"tabSize": 4, "insertSpaces": True}})
    edits = (r or {}).get("result") or []
    ok("formatting", len(edits) == 1 and edits[0]["newText"] == "fn main():\n    x = 1 + 2\n    print(x)\n"
       and edits[0]["range"]["end"] == {"line": 3, "character": 0}, r)

    src = ("struct Point:\n    x, y: int\n\nenum Shape:\n    Circle(r: float)\n    Empty\n\n"
           "fn outer(p: Point) int:\n    fn inner(n: int) int:\n        return n\n    return inner(p.x)\n\n"
           "fn main():\n    p = Point(1, 2)\n    print(outer(p, ), shapes.area(1, 2))\n    shapes.\n")
    src = "import shapes\n\n" + src
    c.notify("textDocument/didChange", {"textDocument": {"uri": uri, "version": 4}, "contentChanges": [{"text": src}]})
    c.diagnostics()
    r = c.request("textDocument/documentSymbol", {"textDocument": {"uri": uri}})
    syms = (r or {}).get("result") or []
    names = [(x["name"], x["kind"], [k["name"] for k in x["children"]]) for x in syms]
    ok("documentSymbol", names == [("Point", 23, ["x", "y"]), ("Shape", 10, ["Circle", "Empty"]),
                                   ("outer", 12, ["inner"]), ("main", 12, [])], names)
    ok("documentSymbol ranges", syms and syms[2]["range"]["start"]["line"] == 9 and syms[2]["range"]["end"]["line"] == 12
       and syms[2]["selectionRange"]["start"] == {"line": 9, "character": 3}, syms[2:3])

    lines = src.split("\n")
    call = lines[16]
    r = c.request("textDocument/signatureHelp", {"textDocument": {"uri": uri},
                  "position": {"line": 16, "character": call.index("p, )") + 3}})
    sh = (r or {}).get("result") or {}
    ok("signatureHelp in this file", sh.get("activeParameter") == 1 and sh["signatures"][0]["label"] == "fn outer(p: Point) int"
       and [p["label"] for p in sh["signatures"][0]["parameters"]] == ["p: Point"], r)
    r = c.request("textDocument/signatureHelp", {"textDocument": {"uri": uri},
                  "position": {"line": 16, "character": call.index("area(1") + 5}})
    sh = (r or {}).get("result") or {}
    ok("signatureHelp in a module", sh.get("activeParameter") == 0
       and [p["label"] for p in sh["signatures"][0]["parameters"]] == ["w: int", "h: int"], r)

    r = c.request("textDocument/completion", {"textDocument": {"uri": uri}, "position": {"line": 17, "character": 11}})
    items = [i["label"] for i in ((r or {}).get("result") or {}).get("items", [])]
    ok("completion after module.", items == ["area"], items)
    r = c.request("textDocument/completion", {"textDocument": {"uri": uri}, "position": {"line": 14, "character": 4}})
    items = [i["label"] for i in ((r or {}).get("result") or {}).get("items", [])]
    ok("completion of names", all(n in items for n in ["Point", "outer", "main", "shapes", "while", "print"]), items)
    fake = uri.replace("my%20prog.tn", "x.tn")
    c.notify("textDocument/didOpen", {"textDocument": {"uri": fake, "languageId": "tern", "version": 1,
                                      "text": "import math\nimport os\nfn main():\n    math.\n    os.\n"}})
    c.diagnostics()
    r = c.request("textDocument/completion", {"textDocument": {"uri": fake}, "position": {"line": 3, "character": 9}})
    items = [i["label"] for i in ((r or {}).get("result") or {}).get("items", [])]
    ok("completion of a builtin std module", all(n in items for n in ["sqrt", "pow", "pi"]), items)
    r = c.request("textDocument/completion", {"textDocument": {"uri": fake}, "position": {"line": 4, "character": 7}})
    items = [i["label"] for i in ((r or {}).get("result") or {}).get("items", [])]
    ok("completion of os.", all(n in items for n in ["env", "args", "exit"]), items)
    c.notify("textDocument/didClose", {"textDocument": {"uri": fake}})
    c.diagnostics()

    r = c.request("workspace/symbol", {"query": "are"})
    res = (r or {}).get("result") or []
    ok("workspace/symbol", [(s["name"], s["containerName"]) for s in res] == [("area", "shapes.tn")], res)
    c.notify("textDocument/didChange", {"textDocument": {"uri": uri, "version": 5}, "contentChanges": [{"text": good}]})
    c.diagnostics()


def main():
    work = tempfile.mkdtemp(prefix="ternlsp")
    cmd = sys.argv[1:]
    if not cmd:
        cmd = [os.path.join(work, "lsp")]
        subprocess.run([sys.executable, os.path.join(ROOT, "ternc.py"), "build",
                        os.path.join(ROOT, "selfhost", "lsp_main.tn"), "-o", cmd[0]], check=True)
    env = dict(os.environ, TERN_ROOT=ROOT)
    env.setdefault("TERN_LSP_CHECK", f"{sys.executable} {os.path.join(ROOT, 'ternc.py')} check --json")
    helper = os.path.join(work, "shapes.tn")
    with open(helper, "w") as fh:
        fh.write("# The area of a w by h rectangle.\nfn area(w: int, h: int) int:\n    return w * h\n")
    path = os.path.join(work, "my prog.tn")
    good = "import shapes\nimport json\n\nfn main():\n    print(shapes.area(2, 3), json.encode(1))\n"
    bad = good.replace("shapes.area(2, 3)", "shapes.area(2, \"x\")")
    with open(path, "w") as fh:
        fh.write(good)
    uri = "file://" + path.replace(" ", "%20")
    c = Client(cmd, env)

    r = c.request("initialize", {"processId": None, "rootUri": "file://" + work.replace(" ", "%20"), "capabilities": {}})
    caps = (r or {}).get("result", {}).get("capabilities", {})
    ok("initialize", caps.get("textDocumentSync") == 1 and all(caps.get(k) for k in (
        "definitionProvider", "hoverProvider", "documentFormattingProvider", "documentSymbolProvider",
        "workspaceSymbolProvider", "completionProvider", "signatureHelpProvider")), r)
    c.notify("initialized", {})

    c.notify("textDocument/didOpen", {"textDocument": {"uri": uri, "languageId": "tern", "version": 1, "text": bad}})
    d = c.diagnostics()
    ds = d.get("diagnostics") or []
    ok("didOpen reports the error", d.get("uri") == uri and len(ds) == 1 and ds[0]["range"]["start"]["line"] == 4
       and "area" in ds[0]["message"], d)
    ok("unsaved buffer's temp file is removed", not os.path.exists(os.path.join(work, ".my prog.lsp.tn")))

    c.notify("textDocument/didChange", {"textDocument": {"uri": uri, "version": 2}, "contentChanges": [{"text": good}]})
    d = c.diagnostics()
    ok("didChange clears it", d.get("diagnostics") == [], d)

    pos = {"line": 4, "character": good.split("\n")[4].index("area") + 1}
    r = c.request("textDocument/definition", {"textDocument": {"uri": uri}, "position": pos})
    res = (r or {}).get("result") or {}
    ok("definition in an imported module", res.get("uri") == "file://" + helper and res["range"]["start"] == {"line": 1, "character": 3}, r)

    r = c.request("textDocument/hover", {"textDocument": {"uri": uri}, "position": pos})
    val = ((r or {}).get("result") or {}).get("contents", {}).get("value", "")
    ok("hover shows signature and comment", "fn area(w: int, h: int) int:" in val and "The area of" in val, r)

    pos = {"line": 4, "character": good.split("\n")[4].index("encode")}
    r = c.request("textDocument/definition", {"textDocument": {"uri": uri}, "position": pos})
    res = (r or {}).get("result") or {}
    ok("definition in std", res.get("uri", "").endswith("/std/json.tn"), r)

    r = c.request("textDocument/definition", {"textDocument": {"uri": uri}, "position": {"line": 3, "character": 4}})
    res = (r or {}).get("result") or {}
    ok("definition in the same file", res.get("uri") == uri and res["range"]["start"]["line"] == 3, r)

    r = c.request("textDocument/definition", {"textDocument": {"uri": uri}, "position": {"line": 2, "character": 0}})
    ok("nothing under the cursor: null", r is not None and r.get("result") is None, r)

    r = c.request("textDocument/references", {"textDocument": {"uri": uri}, "position": pos})
    ok("unknown request: MethodNotFound", r is not None and r.get("error", {}).get("code") == -32601, r)

    more_features(c, uri, good)

    c.notify("textDocument/didClose", {"textDocument": {"uri": uri}})
    d = c.diagnostics()
    ok("didClose clears diagnostics", d.get("diagnostics") == [], d)

    r = c.request("shutdown", None)
    ok("shutdown", r is not None and "result" in r and r["result"] is None, r)
    c.notify("exit", None)
    code = c.p.wait(timeout=10)
    ok("exit status 0 after shutdown", code == 0, code)
    print(f"lsp: {'all passed' if not failed else f'{failed} failed'}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
