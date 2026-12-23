#!/usr/bin/env bash
# hosted.sh TERN: the `tern` command itself on Windows (Git Bash; it needs llvm-mingw): compiling,
# running, testing, C code, libraries, packages' tools. (It passes on macOS and Linux too.)
set -u
tern=$1; failed=0
# (where there is one, on another disk than the temporary directory: D: on GitHub's Windows machines)
d=$(mktemp -d -p "${RUNNER_TEMP:-${TMPDIR:-/tmp}}" 2> /dev/null || mktemp -d) && cd "$d" || exit 1
has() {      # has NAME STATUS TEXT command...: the command's exit status, and a line it must print
  name=$1; want=$2; text=$3; shift 3
  out=$("$@" 2>&1 < /dev/null); rc=$?
  if [ $rc = "$want" ] && [[ $out == *"$text"* ]]; then echo "ok   $name"
  else echo "FAIL $name (status $rc, wanted $want and: $text)"; tail -c 1500 <<< "$out"; failed=1
    [ $rc = 139 ] && where "$@"; fi
}
where() {    # an access violation: the same command under llvm-mingw's debugger until it crashes again
  l=$(cygpath -u "$LOCALAPPDATA")/tern/llvm-mingw/bin/lldb.exe
  for i in $(seq 40); do
    t=$(timeout 100 "$l" -b -o run -k "bt all" -k "register read" -k "disassemble --pc" -k "image list tern.exe" -- "$@" 2>&1 < /dev/null)
    if grep -q "Exception 0xc0000005" <<< "$t"; then echo "try $i:"; grep -A150 "Exception 0xc0000005" <<< "$t" | cut -c1-200; return; fi
  done; echo "no crash in 40 runs under the debugger"
}
printf 'import os\nfn main():\n    print(os.args()[1..])\n    os.exit(7)\n' > a.tn
printf 'fn main():\r\n    xs = [1]\r\n    print(xs[len(xs) + 2])\r\n' > crlf.tn
printf 'fn main():\n    print(1 + "a")\n' > bad.tn
printf '#include <stdint.h>\nint64_t f(int64_t);\n' > n.h
printf '#include "n.h"\nint64_t f(int64_t a) { return a * 2; }\n' > n.c
printf 'extern "n.h" source "n.c":\n    fn f(a: int) int\nfn main():\n    print(f(21))\n' > c.tn
printf '#include "n.h"\nint64_t f(int64_t a) { return zork; }\n' > nb.c
sed 's/n\.c/nb.c/' c.tn > cbad.tn
printf 'export fn add(a: int, b: int) int:\n    return a + b\n' > lib.tn
printf 'fn test_ok():\n    assert(1 == 1, "a")\nfn test_bad():\n    assert(1 == 2, "b")\n' > t_test.tn
printf 'import sqlite\nfn main():\n    d = sqlite.open(":memory:")\n    print(d.query("select 41 + 1 as n", []))\n' > db.tn
printf 'import http\nimport tls\nfn main():\n    r = http.get("https://example.com/")\n    print(r)\n' > get.tn
mkdir -p "a dir" && cp a.tn "a dir/b c.tn"
has version 0 "root: " "$tern" version
has run 7 '["x y", "it'"'"'s"]' "$tern" run a.tn -- "x y" "it's"
has "run again (cached)" 7 '["z"]' "$tern" run a.tn -- z
has "names with spaces" 0 "" "$tern" build "a dir/b c.tn" -o "a dir/d e.exe"
has "the built program" 7 '["1"]' "./a dir/d e.exe" 1
has "a runtime error, CRLF source" 2 "crlf.tn:3): index 3 out of bounds" "$tern" run crlf.tn
has "a compile error" 1 "bad.tn:2: error:" "$tern" check bad.tn
has "C code" 0 "42" "$tern" run c.tn
has "a C error" 1 "nb.c:2:31: error: use of undeclared identifier" "$tern" run cbad.tn
has "a library" 0 "" "$tern" build lib.tn --lib -o add.a
has "tests" 1 "1 passed, 1 failed" "$tern" test t_test.tn
has "fmt" 0 "" "$tern" fmt --check a.tn
has "a missing file" 66 "can't open" "$tern" run missing.tn
has "new" 0 "created app" "$tern" new app --template cli --no-git
has "a new project's tests" 0 "2 passed, 0 failed" "$tern" test app
has "search" 0 "auth" "$tern" search session
# the language server, as VS Code talks to it: on Windows a file is file:///c%3A/dir/name
lsp() {
  p=$(cygpath -m "$PWD" 2>/dev/null || pwd); u=file:///$(sed 's,^/,,; s,:,%3A,' <<< "$p")
  for m in '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"rootUri":"'"$u"'","capabilities":{}}}' \
    '{"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"'"$u"'/ed.tn","languageId":"tern","version":1,"text":"import helper\nfn main():\n    print(helper.twice(2) + \"a\")\n"}}}' \
    '{"jsonrpc":"2.0","id":2,"method":"textDocument/definition","params":{"textDocument":{"uri":"'"$u"'/ed.tn"},"position":{"line":2,"character":19}}}' \
    '{"jsonrpc":"2.0","id":3,"method":"shutdown"}' '{"jsonrpc":"2.0","method":"exit"}'; do
    printf 'Content-Length: %d\r\n\r\n%s' ${#m} "$m"
  done | "$tern" lsp | tr '\r' '\n'
}
printf 'fn twice(n: int) int:\n    return n * 2\n' > helper.tn
has "the language server: an unsaved file's error" 0 '"line":2,' lsp
has "the language server: a definition in another file" 0 'helper.tn","range":{"start":{"line":0' lsp
has "SQLite" 0 '"42"' "$tern" run db.tn
other=${TMPDIR:-${TMP:-/tmp}}; [ -w /dev/shm ] && other=/dev/shm        # (on Linux, another disk than this)
has "a web app from the template" 0 "created web" env TMPDIR="$other" "$tern" new web --template web --no-git
has "its packages" 0 "roost" ls web/deps
webtest() { (cd web && "$tern" test); }     # (it finds migrations/ from there)
has "the web app's tests" 0 "3 passed, 0 failed" webtest
has "TLS (aws-lc from source)" 0 "" "$tern" build get.tn -o get.exe
cd / && rm -rf "$d"
exit $failed
