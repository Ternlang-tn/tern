#!/usr/bin/env python3
"""Hints for habits from other languages (compiler/hints.py).

Each case is a small program with one mistake that people and LLMs new to Tern commonly
make; `ternc check --json` must reject it, and its hint (or, where the checker's own
message already says it, the message) must contain the expected text.

    python3 tests/hints.py
"""
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TERNC = os.path.join(HERE, '..', 'ternc.py')

M = 'fn main():\n'
CASES = [
    # (program, text the hint must contain)
    ('def main():\n    pass\n', '`fn name('),
    ('class P:\n    x: int\n', 'struct Name:'),
    ('function main() {\n}\n', '`fn name('),
    (M + '    let x = 5\n', 'x = 5'),
    (M + '    var x = 5\n', 'x = 5'),
    (M + '    const x = 5\n', 'x = 5'),
    (M + '    x := 5\n', '`x = 5`'),
    ('LIMIT = 5\n' + M + '    pass\n', 'no global variables'),
    (M + '    x = True\n', '`true`'),
    (M + '    x = None\n', 'no None'),
    (M + '    for i in range(3):\n        pass\n', '0..n'),
    (M + '    xs = [1]\n    xs.append(2)\n', 'push'),
    (M + '    xs = [2, 1]\n    xs.sort()\n', 'sort_by'),
    (M + '    xs = [2, 1]\n    ys = sorted(xs)\n', 'sort_by'),
    (M + '    xs = ["a"]\n    for i, x in enumerate(xs):\n        pass\n', 'for i, x in xs'),
    (M + '    m = {"a": 1}\n    for k, v in m.items():\n        pass\n', 'for k, v in m'),
    (M + '    x = 1\n    if x > 0 && x < 5:\n        pass\n', '`and`'),
    (M + '    x = 1\n    if x > 0 || x < 5:\n        pass\n', '`or`'),
    (M + '    x = true\n    if !x:\n        pass\n', 'not x'),
    (M + '    x = 1\n    x++\n', 'x += 1'),
    (M + '    x = 7 // 2\n', '`/` on two ints'),
    (M + '    x = 2 ** 3\n', 'math.pow'),
    (M + '    print(1);\n', '`;`'),
    (M + "    s = 'hi'\n", 'double quotes'),
    (M + '    x = 99999999999999999999\n', 'too big for an int'),
    (M + '    b = true\n    c = b & false\n', 'use `and`'),
    (M + '    x = 1\n    y = x > 0 ? 2 : 3\n', 'a if c else b'),
    (M + '    x = 1\n    y = 2 if x > 0\n', 'needs `else b`'),
    (M + '    xs = [x * 2 for x in [1, 2]]\n', 'comprehension'),
    (M + '    x = 1\n    if x == 1:\n        pass\n    else if x == 2:\n        pass\n', 'elif'),
    (M + '    x = 3.14159\n    print(f"{x:.2f}")\n', 'format specs'),
    (M + '    n = 3\n    s = "n=" + n\n', 'str(n)'),
    (M + '    x = 1 + 2.5\n', 'never mix'),
    (M + '    n = int("42")\n', 'to_int'),
    (M + '    s: string = "a"\n', 'write str'),
    ('fn f(xs: list[int]) int:\n    return 0\n' + M + '    pass\n', '[int]'),
    ('fn f(a: i32) int:\n    return a\n' + M + '    pass\n', 'write int'),
    ('fn add(a int, b int) int:\n    return a + b\n' + M + '    pass\n', '`name: type`'),
    ('fn f() (int, int):\n    return 1, 2\n' + M + '    pass\n', 'struct'),
    ('fn get(k: str) int:\n    return 0\n' + M + '    pass\n', 'rename yours'),
    ('struct P:\n    x: int\n' + M + '    a = P(1)\n    print(a == P(1))\n', 'compare the fields'),
    ('struct P:\n    x: int\n    fn get(self) int:\n        return self.x\n', ''),
    (M + '    x = 1\n    y = lambda z: z + 1\n', 'fn(x) x + 1'),
    (M + '    f = (x) => x + 1\n', 'fn(x) x + 1'),
    (M + '    print("a", end="")\n', 'print takes values only'),
    (M + '    x: int\n    x = 1\n', 'needs a value'),
    (M + '    try:\n        pass\n    except:\n        pass\n', 'no exceptions'),
    (M + '    x = 1\n    switch x:\n        pass\n', 'match'),
    ('import std.math\n' + M + '    pass\n', '`import math`'),
    (M + '    total = 0\n    totl = total + 1\n    print(totel)\n', 'did you mean `totl`'),
    (M + '    xs = [1]\n    print(lenght(xs))\n', 'did you mean `len`'),
    (M + '    xs = [1]\n    print(xs.length)\n', 'len(x)'),
    (M + '    m = {"a": 1}\n    for k in m:\n        m["b"] = 2\n', 'm.keys()'),
    (M + '    s = "a"\n    s2 = s.strip()\n', 's.trim()'),
    (M + '    x = 1\n    if x is 1:\n        pass\n', '`==`'),
    (M + '    print(sqrt(4))\n', 'sqrt(float(n))'),
    (M + '    m = {"a": 1}\n    if not "b" in m:\n        pass\n', 'not (k in m)'),
    (M + '    for (i = 0; i < 3; i++) {\n', '0..n'),
    (M + '    xs = [1]\n    print(f"{xs}")\n', 'json.encode'),
    (M + '    println!("hi")\n', 'no macros'),
    ('fn main() {\n    print(1)\n}\n', 'not braces'),
    ('struct Point:\n    x: int\n' + M + '    p = Pointt(1)\n', 'did you mean `Point`'),
    (M + '    x = 1\n    if x === 1:\n        pass\n', 'only one kind'),
    (M + '    s = `hi`\n', 'double quotes'),
    (M + '    xs = [1]\n    parallel for x in xs:\n        pass\n', 'over a range'),
    (M + '    m = {"a": 1}\n    v, ok = m["a"]\n', 'm.get'),
    ('fn f(xs: []int) int:\n    return 0\n' + M + '    pass\n', '[int]'),
    ('fn f<T>(x: T) T:\n    return x\n' + M + '    pass\n', 'no generics'),
    ('from math import pi\n' + M + '    print(math.sqrt(2.0))\n', 'import math'),
    (M + '    n = "42".to_int()\n', 's.to_int(0)'),
    (M + '    parallel:\n        do:\n            a = 1\n            a += 1\n        b = 2\n    print(a)\n', 'do:'),
    (M + '    xs: [str] = []\n    s = "a"\n    xs.push(s)\n    print(s)\n', 'push `copy(s)`'),
    (M + '    x = 1\n    if x <> 2:\n        pass\n', '`!=`'),
    (M + '    x = 1\n    match x:\n        1 => print(1)\n', 'match arms'),
    (M + '    m = HashMap.new()\n', 'maps are built in'),
    ('fn f(s: str) Result:\n    return 0\n' + M + '    pass\n', 'no Result'),
    ('fn f(s: str) Option:\n    return 0\n' + M + '    pass\n', 'no Option'),
    (M + '    s = "a"\n    for line in s.lines():\n        pass\n', 'split'),
    (M + '    s = "a"\n    b = s.is_empty()\n', 'len(x) == 0'),
    (M + '    m: {str: int} = {}\n    m.insert("a", 1)\n', 'm[k] = v'),
    (M + '    h = spawn work(5)\n', 'parallel:'),
    (M + '    spawn(1)\n', 'parallel:'),
    ('package main\n' + M + '    pass\n', 'no `package`'),
    (M + '    x = Shape::Circle\n', 'Enum.Variant'),
    (M + '    xs = [1]\n    s = str(xs)\n', 'json.encode'),
    (M + '    n = 1\n    n2 = 0\n    fn bump(k: int):\n        k += 1\n    bump(n)\n', 'copy it first'),
]


def main():
    tmp = tempfile.mkdtemp(prefix='ternhints')
    failed = 0
    for n, (src, want) in enumerate(CASES):
        path = os.path.join(tmp, f"h{n}.tn")
        with open(path, 'w') as fh:
            fh.write(src)
        r = subprocess.run([sys.executable, TERNC, 'check', '--json', path], capture_output=True, text=True)
        try:
            res = json.loads(r.stdout)
        except ValueError:
            res = {'ok': None, 'errors': [], 'raw': r.stdout + r.stderr}
        errs = res.get('errors', [])
        found = [(e['hint'] or '') + ' | ' + e['message'] for e in errs]     # the fix may be in either
        ok = res.get('ok') is False and (want == '' or any(want in h for h in found))
        failed += not ok
        first = src.strip().splitlines()[-1].strip()
        if not ok:
            print(f"FAIL {first!r}: want hint with {want!r}\n     got {json.dumps(errs)}{res.get('raw', '')}")
    print(f"{len(CASES) - failed}/{len(CASES)} hint cases pass")
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
