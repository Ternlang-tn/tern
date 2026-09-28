# Tern language reference

This is the complete reference for writing Tern programs. It is written so that a
reader who has never seen Tern (a person or an LLM) can write correct code on the first
try. Every ` ```tern ` block below is a complete program that the test suite
(`tern run tests/runner/main.tn -- docs`) compiles and runs; when an ` ```output ` block follows, the
program's output must match it exactly. So the examples here are known to work.

## 0. The short version

Tern looks like Python, but it is statically typed and compiled, and **every value is a
copy**: there are no references, pointers, `None`, classes, or exceptions.

The rules that differ most from Python:

1. Functions are `fn name(a: int, b: str) int:`. Every parameter needs a type. The return
   type comes after the `)` with no arrow (`-> int` is also accepted). No return type = returns nothing.
2. `x = 5` creates a variable. Its type is fixed from then on. `x: float = 0.0` states a type.
   There is no `let` or `var`, and there are no global variables. Top-level `const NAME = value`
   declares a constant (an int, float, str, or bool computed at compile time).
3. The top level of a file may only contain `import`, `from ... import`, `struct`, `enum`,
   `const`, `fn`, `extern`, and `export fn`. The program starts at `fn main():`.
4. Types: `int` (64-bit), `float` (64-bit), `bool`, `str`, `[T]` (array), `{K: V}` (map,
   keys `int` or `str`), structs, enums, tuples `(int, str)`, `fn(int) str` (functions). No
   generics, no optional/nullable types.
5. `true`, `false` (lowercase). Logic is `and`, `or`, `not`. Strings use double quotes only.
6. No implicit conversions: `1 + 2.0` is an error. Write `float(1) + 2.0` or `1 + int(2.0)`.
   `str + int` is an error: write `"n=" + str(n)` or `f"n={n}"`.
7. `/` on two ints is integer division (truncates toward zero). There is no `//`.
8. Parameters are read-only. To let a function change the caller's variable, declare the
   parameter `mut` and pass it with `&`: `fn inc(n: mut int)` is called as `inc(&x)`.
9. Assignment copies: after `b = a`, changing `b` never changes `a` (this includes arrays,
   maps, and structs; the copy is lazy, so it is cheap until one side is written).
10. `for i in 0..n:` loops over `0, 1, ..., n-1`. There is no `range()`.
11. Arrays: `xs.push(v)`, `xs.pop()`, `len(xs)`. `xs.push(name)` hands `name` over to the array
    when it is a string, array, map, or function: push `copy(name)` if you use `name` afterwards. There is no `append`, `sort`, `reverse`,
    list comprehension, or negative index. Use `xs.sort_by(fn(x) x)`, `xs.map(...)`, `xs.filter(...)`.
12. Structs have no methods inside them. Write a function whose first parameter is the
    struct; then `p.area()` calls `area(p)`.
13. Built-in function names (`get`, `find`, `keys`, `values`, `map`, `filter`, `join`,
    `split`, `min`, `max`, `copy`, `len`, ...) can't be reused as your function names. See §20.

A complete program:

```tern
struct Item:
    name: str
    price: float
    qty: int

fn total(items: [Item]) float:
    t = 0.0
    for it in items:
        t += it.price * float(it.qty)
    return t

fn main():
    items: [Item] = []
    items.push(Item("apple", 0.5, 4))
    items.push(Item(name="pear", price=0.75, qty=2))
    print(f"{len(items)} items, total {total(items)}")
    for i, it in items:
        print(i, it.name)
```

```output
2 items, total 3.5
0 apple
1 pear
```

## 1. Running programs

```text
tern run prog.tn             compile and run (needs clang)
tern run prog.tn -- a b      pass arguments (read them with os.args())
tern check prog.tn           type/safety check only; prints "prog.tn: ok"
tern check --json prog.tn    errors as JSON (for tools and agents)
tern test prog_test.tn       run the `test_*` functions (see the `testing` module, §16)
tern fmt prog.tn             reformat the file in place
tern build prog.tn -o prog   make a native binary
tern emit prog.tn            print the generated C
tern guide                   print this reference
tern guide strings           print only the sections about a topic
```

`check --json` prints `{"ok": true, "file": ...}` or `{"ok": false, "errors": [...]}`, where
each error is `{"file", "line", "message", "hint", "source"}` (`hint` is `null` when there is
none; `source` is the offending line).

Compile errors look like `prog.tn:12: error: <message>`, often followed by a
`hint:` line when the code looks like another language. All errors in a file are
reported at once. A runtime error (index out of bounds, missing map key, division by
zero, `pop()` on an empty array) prints `runtime error (line N): <message>` to stderr
(`(util.tn, line N)` when it happened in another file), then the Tern functions it came
through (`  in util.helper <- run <- main`), and exits with status 2.

## 2. Lexical rules

- Comments start with `#` and run to the end of the line. There are no block comments or docstrings.
- Blocks are made by indentation after a `:`, like Python. Use 4 spaces. A block with one
  statement may go on the same line: `if x > 0: print(x)`.
- A line continues while a `(`, `[`, or `{` is open, or after a trailing `\`.
- No semicolons.
- Integers: `42`, `1_000_000`, hex `0xff`, binary `0b1010`, octal `0o17` (`_` may separate
  digits anywhere). A decimal literal must fit in an int (up to `9223372036854775807`); a hex,
  binary, or octal one may use all 64 bits, and above that value it is negative
  (`0xffff_ffff_ffff_ffff` is `-1`), which is handy for hash constants and masks. A literal
  that doesn't fit is a compile error.
- Floats: `1.0`, `0.5`, `1e9`, `2.5e-3`, `6.02E+23` (an exponent makes a float). A dot needs digits
  on both sides: not `1.` or `.5`.
- Strings: double quotes only, one line only. Escapes: `\n \t \r \0 \" \\`. Any other
  backslash is kept as is: `"a\qb"` is the four bytes `a \ q b`.
- F-strings: `f"x = {x}, next = {x + 1}"`. Any expression whose value is an `int`, `float`,
  `bool`, or `str` goes in `{}` (for an array, map, or struct, use `print(label, xs)` or
  `json.encode(xs)`); `{{` and `}}` are literal braces. No format specs (`{x:.2f}` is an error): use the `fmt` module,
  `f"{fmt.fixed(x, 2)}"` (§12).
- Names: letters, digits, `_`. Names starting with `_` are private to their module.
- Keywords: `and break const continue do elif else enum export extern false fn for from if
  import in mut not null or parallel pass return struct take true while`. `match` is a soft keyword.

## 3. Variables and types

```tern
fn main():
    n = 10                  # int
    ratio = 0.25            # float
    ok = true               # bool
    name = "tern"           # str
    xs = [1, 2, 3]          # [int]
    ages = {"ada": 36}      # {str: int}
    empty: [str] = []       # an empty collection needs a type...
    later = []              # ...or gets it from its first use
    later.push(1.5)
    n = n + 1               # reassigning keeps the type
    print(n, ratio, ok, name, xs, ages, empty, later)
```

```output
11 0.25 true tern [1, 2, 3] {"ada": 36} [] [1.5]
```

- A variable is created by its first assignment and lives until the end of the block it was
  created in. Create it before an `if` if you need it after:

```tern
fn main():
    label = ""
    if 3 > 2:
        label = "big"
    else:
        label = "small"
    print(label)
```

```output
big
```

- There is no declaration without a value (`x: int` alone is an error); use `x = 0`.
- Constants go at the top level: `const NAME = value` or `const NAME: type = value`. The value
  is an int, float, str, or bool computed when compiling, from literals, other constants,
  and operators (including `a if c else b`); no function calls. A constant can be used
  anywhere a value can, including as a `match` pattern, and from other modules
  (`config.PORT`, `from config import PORT`). There are no global variables: constants can't
  change, so every task can read them.

```tern
const MAX_USERS = 100
const NAME = "tern"
const BANNER = NAME + " v2"
const MASK: int = (1 << 12) - 1
const LIMIT = MAX_USERS * 2 if MASK > 0 else 0

fn kind(n: int) str:
    match n:
        MAX_USERS:
            return "full"
        _:
            return "ok"

fn main():
    print(BANNER, LIMIT, MASK, kind(100), kind(7))
```

```output
tern v2 200 4095 full ok
```
- Types can't change: `x = 1` then `x = "a"` is an error.
- Type syntax: `int float bool str`, `[int]`, `[[str]]`, `{str: int}`, `{int: [Point]}`, `(int, str)`,
  `Point`, `http.Request` (a type from a module), `fn(int, str) bool`, `fn(str)` (returns nothing), `ptr` (C pointer).
- Wrong type names from other languages are errors: `string`, `i32`, `i64`, `f64`,
  `list[int]`, `List<int>`, `dict`, `Vec<T>`. (`void` is accepted only as a return type,
  where it means the same as leaving the return type out.)
- Default values when you need one: `0`, `0.0`, `false`, `""`, `[]`, `{}`.

## 4. Operators

| Operator | Works on | Notes |
|---|---|---|
| `+ - * /` | int with int, float with float | `/` on ints truncates toward zero: `7 / 2 == 3`, `-7 / 2 == -3` |
| `%` | int | sign follows the left side: `-7 % 3 == -1` |
| `+` | str with str | concatenation |
| `*` | str with int | repetition: `"ab" * 3` |
| `== !=` | int, float, bool, str, enums without payloads | not structs, arrays, or maps |
| `< <= > >=` | int, float, str | strings compare by bytes |
| `and or not` | bool | short-circuit |
| `in` | `x in xs` (array), `k in m` (map key), `"a" in s` (substring) | |
| `& \| ^` | int with int | bitwise and, or, xor (for bools, use `and` / `or`) |
| `<< >> >>>` | int with int | shifts: `>>` keeps the sign (arithmetic), `>>>` shifts in zeros (logical) |
| `+= -= *= /= %=` | same as the operator | also `&= \|= ^= <<= >>= >>>=`; no `++` or `--` |
| `-x` | int, float | |
| `~x` | int | bitwise not: `~x == -x - 1` |
| `&x` | a variable, field, or element | only as an argument to a `mut` parameter |

- Int arithmetic wraps on overflow (64-bit two's complement). Division or `%` by zero is a runtime error.
- A shift count must be 0 to 63: `1 << 64` is a compile error when the count is written as a
  number, and a runtime error otherwise. `<<` shifts bits out of the top (it wraps like `*`).
- Precedence, lowest first: `or`, `and`, comparisons and `in`, `|`, `^`, `&`, shifts, `+ -`,
  `* / %`, then the unary `-x`, `~x`, and `not x` (so write `not (a == b)`). As in Python (not C),
  `x & 4 == 4` means `(x & 4) == 4`.

```tern
fn fnv1a(s: str) int:                     # a 64-bit hash
    h = 0xcbf2_9ce4_8422_2325
    for c in s:
        h ^= c.byte(0)
        h *= 0x100_0000_01b3
    return h

fn main():
    flags = 0b0101
    flags |= 1 << 3                       # set bit 3
    print(flags, flags & 0b100 != 0, flags >> 1, ~0)
    print(-16 >> 2, -16 >>> 60, 0xff, 0o17, 1e3)
    print(fnv1a("tern"))
```

```output
13 true 6 -1
-4 15 255 15 1000.0
-440267618092719894
```
- `a if cond else b` is a conditional expression (as in Python; there is no `c ? a : b`). Only the
  chosen side is evaluated, both sides have the same type, and it binds loosest of all, so
  `x = n * 2 if n > 0 else 0` means `x = (n * 2) if n > 0 else 0`:

```tern
fn sign(n: int) str:
    return "negative" if n < 0 else "zero" if n == 0 else "positive"

fn main():
    xs = [3, -1, 0]
    print(xs.map(fn(x) sign(x)), [] if len(xs) > 5 else xs[..1])
```

```output
["positive", "negative", "zero"] [3]
```

- There is no `**` (use `math.pow`) or `//`.
- Mixing int and float is always an error; convert with `float(i)` or `int(f)` (truncates toward
  zero; NaN, infinities, and floats outside int's range are a runtime error).

## 5. Control flow

```tern
fn main():
    for i in 0..3:                  # 0, 1, 2 (end is exclusive; no step)
        print("i", i)
    xs = ["a", "b"]
    for x in xs:                    # elements
        print(x)
    for i, x in xs:                 # index and element
        print(i, x)
    m = {"one": 1, "two": 2}
    for k, v in m:                  # key and value, in insertion order
        print(k, v)
    n = 3
    while n > 0:                    # counting down: use while
        n -= 1
        if n == 1:
            continue
        print("n", n)
    x = 7
    if x < 5:
        print("small")
    elif x < 10:                    # `elif`, never `else if`
        print("medium")
    else:
        print("large")
    for i in 0..100:
        if i == 2:
            break
    if x > 0:
        pass                        # an empty block needs `pass`
```

```output
i 0
i 1
i 2
a
b
0 a
1 b
one 1
two 2
n 2
n 0
medium
```

- `for i in a..b` with `a >= b` runs zero times. To count down, use `while`.
- The loop variable can't be assigned, and the array or map being looped over can't be
  changed inside the loop. To change elements while looping, loop over indices:
  `for i in 0..len(xs): xs[i] = xs[i] * 2`.
- `match` is covered in §9. There is no `switch`, `try`, `with`, `goto`, or `do/while`.

## 6. Functions

```tern
fn add(a: int, b: int) int:
    return a + b

fn greet(name: str):                        # no return type: returns nothing
    print("hello " + name)

fn divmod(a: int, b: int, q: mut int, r: mut int):
    q = a / b                               # `mut` parameters write back to the caller
    r = a % b

fn main():
    greet("ada")
    q = 0
    r = 0
    divmod(17, 5, &q, &r)                   # `&` marks each argument that may change
    print(add(2, 3), q, r)
```

```output
hello ada
5 3 2
```

- Every parameter has a type. There are no default values, keyword arguments (named
  arguments are only for building structs), variadic parameters, or overloading.
- A function with a return type must end with a `return` on every path.
- Parameter modes:
  - default: read-only. Assigning to it, or calling `push` on it, is an error.
  - `mut`: the function may change it and the caller sees the change. The caller must write `&x`.
  - `take`: the value moves into the function (no copy). The caller can't use `x` afterwards
    (pass `copy(x)` to keep a copy).
- To return several values, return a tuple: `fn divmod(a: int, b: int) (int, int):` then
  `return q, r`, and the caller writes `q, r = divmod(7, 2)` (§7, Tuples).
- To report failure, return a `bool` and fill a `mut` parameter, or return a struct
  with an `ok` field. There are no exceptions and no `None`.
- Method syntax: `x.f(a, b)` is the same call as `f(x, a, b)`. If the first parameter is
  `mut`, write `x.f(...)` or `f(&x, ...)`. `x.f` also finds `f` in the module where `x`'s type
  is defined, so `d.exec(...)` calls `db.exec(d, ...)`.
- Functions can be defined inside functions (they are closures, §13) and may recurse.
  Top-level functions may be called before they are defined.

## 7. Structs

```tern
struct Point:
    x, y: int                              # several fields of one type

struct Player:
    name: str
    pos: Point
    scores: [int]

fn dist(p: Point) int:                     # "methods" are plain functions
    return abs(p.x) + abs(p.y)

fn move(p: mut Player, dx: int):          # a "mutating method"
    p.pos.x += dx

fn main():
    a = Point(1, 2)                        # positional: fields in order
    b = Point(y=5, x=-3)                   # named: any order; every field is required
    pl = Player("zed", a, [])
    pl.scores.push(10)                     # nested fields and arrays change in place
    pl.move(4)                             # same as move(&pl, 4)
    c = a                                  # a copy
    c.x = 100
    print(a.x, c.x, b.dist(), pl)
```

```output
1 100 8 Player{name: "zed", pos: Point{x: 5, y: 2}, scores: [10]}
```

- All fields must be given when building a struct; there are no default field values.
  Write a constructor function if you want defaults: `fn new_player(name: str) Player:`.
- No `self`, no classes, no inheritance, no interfaces. Structs can't be compared with
  `==`; compare fields, or write `fn same(a: Point, b: Point) bool`.
- A struct may contain an array of itself (`kids: [Node]`) but not itself directly.
  For graphs, store nodes in an array and refer to them by index.
- `print` shows structs as `Name{field: value, ...}`.

### Tuples

A tuple is a fixed group of values of any types, written `(a, b)`; its type is written the
same way, `(int, str)`. It is a value like a struct whose fields have no names: read them
by position with `t.0`, `t.1`. Functions return several values as a tuple, and `a, b = ...`
unpacks one (each name on the left is a new variable, an existing one, a field or element,
or `_` to skip a value).

```tern
fn divmod(a: int, b: int) (int, int):
    return a / b, a % b                   # parentheses are optional after `return` and `=`

fn main():
    q, r = divmod(17, 5)
    print(q, r)
    t = divmod(9, 2)
    print(t, t.0, t.1)
    a = 1
    b = 2
    a, b = b, a                           # swap
    _, rest = divmod(7, 3)
    scores: [(str, int)] = [("ada", 3), ("bob", 5)]
    scores.push(("cy", 4))
    for s in scores:
        print(s.0, s.1)
    print(a, b, rest, scores[1])
```

```output
3 2
(4, 1) 4 1
ada 3
bob 5
cy 4
2 1 1 ("bob", 5)
```

- A tuple has two or more values; there is no one-value tuple. `t.0 = 5` changes one value.
- The number of names on the left of `a, b = ...` must match the tuple.
- Tuples can go anywhere a type can: in arrays, maps, struct fields, and function types.
- `print` shows `(1, "a")`. Tuples can't yet be compared with `==` or turned into JSON.

## 8. Arrays `[T]`

```tern
fn main():
    xs = [3, 1, 2]
    xs.push(5)                     # append at the end
    last = xs.pop()                # remove and return the last element
    print(xs, last, len(xs), xs[0])
    xs[0] = 30
    zeros = [0] * 4                # [value] * n
    grid = [[0] * 3] * 2           # 2 rows of 3 (each row is its own copy)
    grid[1][2] = 7
    print(zeros, grid)
    print(xs[1..], xs[..2], xs[1..2], 2 in xs)   # slices are copies
    ys = xs.sort_by(fn(x) x)       # returns a new sorted array (stable)
    down = xs.sort_by(fn(x) -x)    # descending: negate a number key
    evens = [1, 2, 3, 4].filter(fn(x) x % 2 == 0)
    squares = [1, 2, 3].map(fn(x) x * x)
    print(ys, down, evens, squares, xs)
    words = ["pear", "fig"]
    print(words.sort_by(fn(w) w), words.sort_by(fn(w) len(w)))
```

```output
[3, 1, 2] 5 3 3
[0, 0, 0, 0] [[0, 0, 0], [0, 0, 7]]
[1, 2] [30, 1] [1] true
[1, 2, 30] [30, 2, 1] [2, 4] [1, 4, 9] [30, 1, 2]
["fig", "pear"] ["fig", "pear"]
```

- Slices clamp to the length (`[1, 2, 3][1..10]` is `[2, 3]`), for strings too.
- Indexes start at 0. Out-of-range indexes are runtime errors. There are no negative
  indexes: the last element is `xs[len(xs) - 1]`.
- `sort_by(xs, key)` sorts by a key that is an `int`, `float`, or `str`. It never changes
  `xs`; it returns a new array. There is no `sort()`, `sorted()`, or `reverse()`.
  To sort strings descending, sort ascending and then read it backwards with a `while` loop.
- Other operations you might expect are short loops: sum, `index_of`, `reverse`, `insert`.
  Example: `for i in 0..len(xs): if xs[i] == v: return i`.
- Removing from the middle: build a new array with `filter`, or with a loop.
- `push` takes its argument like a `take` parameter (§6): pushing a variable that holds a
  `str`, array, map, or function moves it into the array without copying, and the variable
  can't be used afterwards. Numbers, bools, and plain values built in the call are unaffected.

```tern
fn main():
    names: [str] = []
    name = "ada"
    names.push(copy(name))         # copy: `name` is still used below
    names.push("bob")              # a literal or a fresh value needs no copy
    print(name, names)
```

```output
ada ["ada", "bob"]
```

- `copy(x)` makes an explicit copy. It is only needed for `push` and `take` parameters.

## 9. Enums and `match`

```tern
import math

enum Shape:
    Circle(radius: float)
    Rect(w: float, h: float)
    Empty

enum Expr:                                   # recursive enums just work
    Num(v: int)
    Add(l: Expr, r: Expr)

fn area(s: Shape) float:
    match s:
        Circle(r):                           # bind payload values by position
            return math.pi() * r * r
        Rect(w, h):
            return w * h
        Empty:
            return 0.0

fn eval(e: Expr) int:
    match e:
        Num(v):
            return v
        Add(l, r):
            return eval(l) + eval(r)

fn describe(code: int) str:
    match code:                              # match on int, str, or bool literals
        200:
            return "ok"
        404:
            return "not found"
        _:                                   # `_` matches anything else
            return "other"

fn main():
    shapes = [Shape.Circle(1.0), Shape.Rect(w=2.0, h=3.0), Shape.Empty]
    for s in shapes:
        print(area(s))
    print(eval(Expr.Add(Expr.Num(2), Expr.Num(3))), describe(404))
    print(shapes[2])
```

```output
3.141592653589793
6.0
0.0
5 not found
Shape.Empty
```

- Build variants as `Enum.Variant(values)` or `Enum.Variant`. In patterns, write the bare
  variant name (`Circle(r)`) or `Shape.Circle(r)`; `_` ignores one value (`Rect(w, _)`).
- A `match` on an enum must cover every variant, or end with `_:`. Missing variants are listed
  in the error. A `match` on an int, str, or bool does **not** have to be complete: if no arm
  matches, nothing runs and execution continues after the `match`. Add a `_:` arm when that
  isn't what you want.
- Enum payloads can only be read with `match` (no `s.radius`). Enums without payloads can
  be compared with `==`.
- Each arm is a block; there is no fallthrough and no `case` keyword, and no guards (`if` inside arm bodies instead).
- To represent "maybe a value", write an enum: `enum MaybeInt:` / `Some(v: int)` / `Nothing`.

## 10. Strings `str`

Strings are UTF-8 bytes. `len`, indexing, and slicing count **bytes**, and `s[i]` is a
one-byte `str`. For ASCII text this is the same as characters.

```tern
fn main():
    s = "Hello, World"
    print(len(s), s[0], s[7..], s[..5], s[7..9])
    print(s.find("o"), s.find("zz"), s.contains("World"), "World" in s)
    print(s.starts_with("He"), s.ends_with("!"), s.upper(), s.lower())
    print(s.replace("l", "L"), "  pad  ".trim(), "ab".repeat(3), "ab" * 2)
    parts = "a,b,,c".split(",")
    print(parts, len(parts), "-".join(parts))
    print("42".to_int(0), "x".to_int(-1), "2.5".to_float(0.0), str(42) + str(2.5) + str(true))
    print(s.byte(0), chr(72), "b" > "a")
    out = ""
    for ch in "abc":                     # one byte at a time
        out = ch + out
    print(out, f"{s.lower()}: {len(s) * 2}")
```

```output
12 H World Hello Wo
4 -1 true true
true false HELLO, WORLD hello, world
HeLLo, WorLd pad ababab abab
["a", "b", "", "c"] 4 a-b--c
42 -1 2.5 422.5true
72 H true
cba hello, world: 24
```

| Function | Result |
|---|---|
| `len(s)` / `s.len()` | length in bytes |
| `s[i]`, `s[a..b]`, `s[a..]`, `s[..b]` | one-byte string, substring |
| `s.find(sub)` | index of the first match, or `-1` |
| `s.contains(sub)`, `sub in s` | bool |
| `s.starts_with(p)`, `s.ends_with(p)` | bool |
| `s.replace(old, new)` | every occurrence replaced |
| `s.trim()` | without leading/trailing whitespace |
| `s.upper()`, `s.lower()` | ASCII case change |
| `s.split(sep)` | `[str]` (empty pieces kept) |
| `sep.join(parts)` | `str` (called on the separator, like Python) |
| `s.to_int(default)`, `s.to_float(default)` | parsed number, or `default` if `s` isn't one (`to_int` doesn't allow spaces; `to_float` allows leading spaces; digits beyond the int range wrap, so check `len(s)` for untrusted input) |
| `s.byte(i)` | the byte at `i` as an `int` |
| `s.repeat(n)`, `s * n` | repeated |
| `str(x)` | `x` must be int, float, bool, or str |
| `chr(n)` | one-byte string from a byte value (0 to 255; anything else is a runtime error) |

- Strings are immutable values: `s[0] = "x"` is an error; build a new string instead.
- `int("42")` is an error (`int()` converts floats). Use `"42".to_int(0)`.
- `str()` of an array or struct is an error; `print` shows any value, and `json.encode` makes text from any value.
- Building a big string in a loop with `+=` is fine (it grows in place).

## 11. Maps `{K: V}`

Keys are `int` or `str`. Iteration order is insertion order.

```tern
fn main():
    ages = {"ada": 36, "bob": 25}
    ages["cy"] = 41                     # insert or overwrite
    ages["bob"] += 1
    print(ages["ada"], "bob" in ages, ages.get("zed", -1), len(ages))
    ages.remove("ada")
    print(ages.keys(), ages.values(), ages)
    counts: {str: int} = {}
    for w in "a b a c a".split(" "):
        counts[w] = counts.get(w, 0) + 1
    print(counts)
    groups: {int: [str]} = {}
    for w in ["hi", "yo", "hey"]:
        if not (len(w) in groups):
            groups[len(w)] = []
        groups[len(w)].push(w)
    print(groups)
```

```output
36 true -1 3
["bob", "cy"] [26, 41] {"bob": 26, "cy": 41}
{"a": 3, "b": 1, "c": 1}
{2: ["hi", "yo"], 3: ["hey"]}
```

- Reading a missing key with `m[k]` is a runtime error; use `k in m` or `m.get(k, default)`.
- `m.remove(k)` does nothing if `k` is missing. `m.keys()` and `m.values()` return arrays.
- `for k, v in m:` loops over pairs; `for k in m:` loops over keys.
- Write `not (k in m)` with the parentheses; there is no `not in` operator.
- A map can't be changed while looping over it. Loop over a copy of its keys instead:
  `for k in m.keys(): m[k] = 0`.

## 12. Printing

`print(a, b, ...)` prints its arguments separated by spaces, then a newline. It accepts any
value. Floats show a decimal point (`2.0`) and use the shortest exact form
(`0.1 + 0.2` prints `0.30000000000000004`); very large or small ones use exponent form (`1e+19`). Strings print raw at the top level and quoted
inside arrays, maps, and structs. There is no `end=` or `sep=`; build a string instead.

F-strings have no format specs. The `fmt` module does fixed decimals, padding, and digit grouping:

```tern
import fmt

fn main():
    price = 1234.5
    cents = 1205
    print(f"total: {fmt.fixed(price, 2)}, ${fmt.cents(cents)}, {fmt.thousands(1234567)}")
    print(fmt.zero_pad(7, 3), "[" + fmt.pad_left("ab", 5, " ") + "]", "[" + fmt.pad_right("ab", 5, ".") + "]")
```

```output
total: 1234.50, $12.05, 1,234,567
007 [   ab] [ab...]
```

## 13. Functions as values (closures)

```tern
struct Button:
    label: str
    on_click: fn(int) str

fn apply_twice(f: fn(int) int, x: int) int:
    return f(f(x))

fn make_adder(k: int) fn(int) int:
    return fn(x) x + k                   # a lambda: `fn(params) expression`

fn main():
    k = 10
    add = fn(x: int) x + k               # captures a copy of k now
    k = 99
    print(add(5), apply_twice(add, 1), make_adder(3)(4))
    b = Button("go", fn(n) f"clicked {n} times")
    print(b.on_click(2))
    fn fact(n: int) int:                 # a nested function: a multi-line closure
        if n <= 1:
            return 1
        return n * fact(n - 1)
    print(fact(5))
```

```output
15 21 7
clicked 2 times
120
```

- A lambda is `fn(params) expression`: one expression, no `:` and no `return`. For more than
  one line, define a nested `fn` and pass it by name.
- Parameter types may be left out when the context says them (a typed parameter, field,
  or variable, or `map`/`filter`/`sort_by`). Otherwise write them: `fn(x: int) x * 2`.
- A closure copies the variables it uses when it is created, and can't change them. To
  accumulate, loop instead, or use a `mut` parameter.

## 14. Values, `mut`, and the safety rules

Tern has no references, so aliasing bugs and data races are compile errors. The rules and
the fix for each:

| You wrote | Error says | Fix |
|---|---|---|
| `n += 1` where `n` is a parameter | can't modify parameter `n` | declare it `n: mut int` and call with `&x`, or return the new value |
| `inc(x)` where `inc` takes `mut` | write `&x` | `inc(&x)` |
| `swap(&a, &a)` or `f(&a, a)` | would see the same value twice | pass a copy: `b = a` then `f(&a, b)` |
| use of `xs` after `f(xs)` where `f` takes `take` | was handed to a `take` parameter | pass `copy(xs)` |
| `xs.push(...)` inside `for x in xs:` | can't modify `xs` while looping over it | `for i in 0..len(xs):`, or build a new array |
| two `parallel` tasks write one variable | data race | give each task its own variable, combine after the block |
| `parallel for` writes a shared total | would race | write `out[i]`, then sum `out` after the loop |

Within one expression, parts run left to right, and a compound assignment evaluates its target
once (`xs[f()] += 1` calls `f` once). Reading `x` and then passing `&x` to a call further
along the same expression (`print(x, bump(&x))`) is a compile error: save `x` first.

Copies are lazy (copy-on-write), so `b = a` is cheap; the copy happens when one of them is
written. `p = ps[i]` copies the element: to change the element itself, write `ps[i].x = 1`
or pass `&ps[i]` to a `mut` parameter.

```tern
struct Account:
    owner: str
    balance: int

fn deposit(a: mut Account, amount: int):
    a.balance += amount

fn main():
    accts = [Account("ada", 10), Account("bob", 0)]
    first = accts[0]              # a copy
    first.balance = 999           # changes only the copy
    deposit(&accts[1], 5)         # changes the element in the array
    accts[0].balance += 1         # so does this
    print(accts, first.balance)
```

```output
[Account{owner: "ada", balance: 11}, Account{owner: "bob", balance: 5}] 999
```

## 15. Parallelism

```tern
fn fib(n: int) int:
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)

fn main():
    c = 0
    parallel:                         # each line is a task; waits for all of them
        a = fib(20)
        b = fib(21)
        do:                           # `do:` groups several lines into one task
            c = fib(5)
            c += 1
    print(a, b, c)
    xs = [0] * 8
    parallel for i in 0..len(xs):     # iterations run across all cores
        xs[i] = i * i                 # iteration i may only write xs[i]
    total = 0
    for x in xs:
        total += x
    print(xs, total)
```

```output
6765 10946 6
[0, 1, 4, 9, 16, 25, 36, 49] 140
```

- A variable created by a one-line task is visible after the block. Variables created
  inside a `do:` group are local to it; create them before the block to use them after.
- The compiler rejects any task that writes a variable another task reads or writes.
- `parallel` needs no threads, locks, or channels. For long-running concurrent work
  (tasks that outlive a block, channels between them, shared state behind a lock), use the
  `task` module; its functions are listed at the top of `library/std/task.tn`.

Tasks (`import task`) are green threads, like Go's goroutines: code in a task looks
blocking, but only the task waits (`ch.recv()`, `h.join()`, `time.sleep`, socket reads),
and its core runs other tasks meanwhile. Copying a `chan`, `task`, or `shared` value
shares it. Values sent through a channel are copied (cheaply: copy-on-write).

```tern
import task

fn fetch(id: int) str:
    task.sleep(10)                    # parks this task only; others keep running
    return f"page {id}"

fn produce(ch: chan[int], n: int):
    for i in 1..n + 1:
        ch.send(i * i)
    ch.close()                        # ends the receiver's `for` loop

fn main():
    hs: [task[str]] = []
    for id in 0..3:
        hs.push(task.spawn(fn() fetch(id)))   # all three run at once
    for h in hs:
        print(h.join())               # waits; an error in the task is raised here

    ch: chan[int] = task.channel(8)   # holds up to 8 values (0: unbounded)
    task.spawn(fn() produce(ch, 5))
    total = 0
    for x in ch:                      # until closed and empty
        total += x
    print(total)

    hits = task.shared(0)             # shared[int]: many tasks, one value
    fn bump(n: mut int):
        n += 1
    ws: [task[void]] = []
    for i in 0..100:
        ws.push(task.spawn(fn() hits.update(bump)))   # one update at a time
    for w in ws:
        w.join()
    print(hits.get())
```

```output
page 0
page 1
page 2
55
100
```

- `task.spawn` takes a function with no parameters; wrap a call in a lambda to pass arguments.
  The task gets copies of what the lambda uses, as with any closure.
- A channel needs its type written: `ch: chan[int] = task.channel(8)`. `ch.recv()` on a
  closed, empty channel is a runtime error; `for x in ch:` and `ch.next(&x)` stop instead.
- A runtime error in a task ends that task; `h.join()` raises it again. Other tasks keep
  running. The program ends when `main` returns; if a task failed and nobody joined it, its
  error is printed and the program exits with status 2 (tasks spawned inside web handlers
  don't count). `h.cancel()` on a task that already failed discards its error.
- Code inside `parallel:` may use channels too; there it waits like a thread.

## 16. Standard library

Import a module with `import name`, then call `name.fn(...)`. Or `from name import fn1, Type`.

| Module | Functions and types |
|---|---|
| `fmt` | `fixed(x: float, digits: int) str` (`"3.14"`), `cents(n: int) str` (`1205` → `"12.05"`), `zero_pad(n, width) str`, `pad_left(s, width, fill) str`, `pad_right(s, width, fill) str`, `thousands(n) str` (`"1,234,567"`) |
| `math` | `sqrt floor ceil round log exp sin cos tan (x: float) float`, `pow(x: float, y: float) float`, `pi() float` |
| `random` | `int(lo: int, hi: int) int` (inclusive), `float() float` in `[0, 1)` |
| `time` | `now() float` (seconds since 1970), `now_ms() int`, `sleep(ms)`, `mono_ns() int`, `mono_ms() int`; `rfc3339(t) str`, `rfc3339_local(t) str`, `parse_rfc3339(s) float`; `format(t, layout) str` / `format_local` (strftime + `%L` ms, `%f` us); `parse(s, layout) float` / `parse_local`; `utc(t) Date`, `local(t) Date` (year month day hour minute second nano weekday yday offset); `date(y, mo, d, h, mi, s) float` (UTC; out-of-range values carry); `offset(t) int`; `duration(secs) str` ("1h2m3.5s"), `parse_duration(s) float`; `error() str` (a failed parse returns 0.0) |
| `os` | `args() [str]` (`args()[0]` is the program), `env(name: str, default: str) str`, `exit(code: int)`, `eprint(s)`, `read_line() str`, `read_all() str`, `run(cmd, args) Output` / `run_input(cmd, args, input)` (status out err), `spawn(cmd, args) Process` / `spawn_with(cmd, args, ProcOpts{dir env out err})`: `p.ok() p.write(s) p.close_input() p.out_line() p.out_all() p.wait() p.wait_ms(ms) p.kill(sig) p.pid()`; `cwd() chdir(dir) setenv(k, v) error()`; `wait_signal() str` (waits, task-friendly, for SIGINT/SIGTERM/SIGHUP/SIGUSR1/SIGUSR2), `flush()`, `cpu_count() int`, `load_avg() float` (-1.0 where unavailable) |
| `fs` | `read(path) str` (`""` if unreadable), `write(path, text) bool`, `append(path, text) bool`, `exists(path) bool`, `remove(path) bool`, `list(dir) [str]`, `mkdir(path) bool`, `rename(a, b) bool`, `stat(path) Info` (exists is_dir size modified), `walk(dir) [str]`, `copy(a, b) bool`, `remove_all(path) bool`, `temp_dir(prefix) str`, `error() str`; files: `open(path) File` / `create` / `open_append`, `f.ok()`, `f.read_line() str`, `f.read_some(max) str`, `f.put(s) bool`, `f.close() bool` |
| `log` | leveled structured logs on stderr: `debug/info/warn/error(msg)`, `debug_with/info_with/warn_with/error_with(msg, fields: {str: str})`; `set_level(name) bool` ("debug" "info" "warn" "error" "off"), `set_format(name) bool` ("logfmt" "json" "text"); env `TERN_LOG_LEVEL`, `TERN_LOG_FORMAT` |
| `json` | `encode(any value) str`, `decode(text: str, out: mut T) bool` (all-or-nothing: on `false`, `out` is unchanged) |
| `db` | SQLite. `open(path) db.Db`; `d.exec(sql, params: [str]) int` (last insert id); `d.query(sql, params) [{str: str}]`; `d.query_into(sql, params, &structs_or_struct) int` (rows read) |
| `task` | `spawn(f: fn() T) task[T]`; `h.join() T`, `h.done() bool`, `h.cancel()`; `channel(n) chan[T]` (give the variable its type; `n = 0`: unbounded); `ch.send(v)`, `ch.recv() T`, `for x in ch:`, `ch.next(&x) bool`, `ch.try_recv(&x) bool`, `ch.recv_timeout(&x, ms) bool`, `ch.close()`, `len(ch)`; `select(chans: [chan[T]], &x, ms) int` (index of the channel x came from; `-1` timed out, `-2` all closed); `shared(v) shared[T]`, `s.get() T`, `s.set(v)`, `s.update(f: fn(mut T) R) R`; `sleep(ms)`, `yield_now()`; `blocking(f: fn() T) T` (runs f on a pool thread: for blocking work like fsync or SQLite) |
| `net` | TCP for tasks. `listen(port) Listener`, `listen_on(host, port) Listener`, `l.accept() Conn`, `l.port() int`, `l.stop()`; `connect(host, port) Conn` (`c.ok()`, else `net.error() str`); `c.read(max) str`, `c.read_line() str` (with its `"\n"`; `""` at the end), `c.read_exact(n) str`, `c.write(s) bool`, `c.close()`, `c.peer() str`; `connect` resolves names off the worker (cached, `TERN_DNS_TTL`=30s) |
| `web` | axum-style framework on tasks. `router() Router`; `r.get/post/put/delete/patch(path, h)`, `r.route(method, path, h)`, `r.any`, `r.nest(prefix, sub)`, `r.fallback(h)`, `r.ws(path, fn(req, ws))`, `r.sse(path, fn(req, out))`, `r.layer(mw)`, `r.wrap(mw)`; `serve(r, port)`, `start(r, port) Server`; handlers `fn(web.Request) web.Response`; `req.param/param_int/query/header/cookie/form/json(&v)`; `text html json status not_found redirect`; middleware `logger cors request_id timeout bearer_auth auth gzip`; client `get(url) post(url, body, type) fetch(ClientRequest)`; `serve_tls(r, port, cert, key)`; `req.peer()`, `req.client_ip()`, `web.trust_proxies(n)`, `rate_limit(per_second, burst)`, `rate_limit_by(per_second, burst, key)`, `r.files(prefix, dir)`, `file_response(path, req)`, `req.parts()` / `req.part(name)`, `r.post_stream` / `r.put_stream` with `req.read_body(max)`, `save_body(path)`, `next_part(&p)`, `read_part(max)`, `save_part(path)`, `r.max_connections(n)`; `r.metrics(path)` (Prometheus), `metric_add/metric_set(name, labels, v)`; validation `check()` with `required/min_len/max_len/between/one_of/email/fail/valid/problems`; SIGINT/SIGTERM make `serve` drain in-flight requests (`TERN_WEB_DRAIN_SEC`=10) and return. See `library/web/web.tn` |
| `crypto` | `sha256(s) str`, `sha512(s) str` (raw bytes), `hmac_sha256(key, msg) str`, `hmac_sha512`; `hash_password(pw) str` (Argon2id PHC string), `verify_password(pw, hash) bool`; `argon2id(pw, salt, t, m_kib, p, len) str`, `pbkdf2_sha256(pw, salt, iters, len) str`; `random_bytes(n) str`, `random_int(lo, hi) int` (OS secure random); `equal(a, b) bool` (constant time); `hex(s)`, `unhex(s)`, `base64(s)`, `base64_decode(s)`, `base64url(s)`, `base64url_decode(s)`; `uuid4() str`, `uuid7() str`; `error() str` (why a decode failed) |
| `tls` | TLS (OpenSSL, linked only when imported); importing it also enables `https://` in `web.get/fetch` and `web.serve_tls(r, port, cert, key)` / `web.start_tls(r, host, port, cert, key) Server`. `connect(host, port) net.Conn` (verified; `c.ok()`, else `tls.error()`), `connect_insecure(host, port)`, `upgrade(c, host) bool` (STARTTLS), `server(cert, key) Server`, `accept(c, s) bool`, `version(c) str`, `trust(ca_file) bool` |
| `testing` | `eq_int eq_float eq_str eq_bool (got, want)`, `eq_ints eq_strs`, `near(got, want, tol)`, `is_true(cond, what)`, `is_false`, `includes(s, sub)`, `fail(msg)`: checks for `tern test` ([cli.md](cli.md#testing)) |
| `queue` | client for the `ternq` broker (`examples/queue/`): `connect(host, port) Client`, `connect_many(["h1:7070,h2:7071"])` (shards; each with failover addresses), `connect_auth(addrs, token)`, `c.publish(q, body) bool`, `c.publish_batch`, `c.subscribe(q, group, prefetch) Sub`, `s.next(&m) bool`, `c.ack(m)`, `c.nack(m)`, `c.fetch(s, max)`, `c.fetch_wait(s, max, ms)`, `c.stats(q)`. See `library/queue/queue.tn` |
| `pg` | PostgreSQL. `pool(url, size) Pool`, `connect(url) Pool`; `p.ok()`, `pg.error() str`; `p.exec(sql, params: [str]) int` (rows; -1 on error); `p.query(sql, params) [{str: str}]`; `p.query_json(sql, params) str` / `p.query_row_json(...)` (typed JSON for `json.decode(…, &structs)`); `p.begin()`, `p.commit()`, `p.rollback()` (transactions bound to the task); `p.close()`. Params are `$1, $2`; `?sslmode=require` needs `import tls` |
| `redis` | Redis client (package). `connect(url) Client` / `pool(url, size)`; `c.ok()`, `redis.error()`; `c.get_str(k) str`, `c.set_str(k, v) bool`, `c.set_ex(k, v, secs)`, `c.set_nx(k, v)`, `c.del(k) int`, `c.exists(k) bool`, `c.incr(k) int`, `c.incr_by(k, n)`, `c.expire(k, secs)`, `c.ttl(k)`, `c.mget(keys) [str]`, `c.publish(ch, msg) int`; `c.cmd(args: [str]) Reply` (kind text num items), `c.pipeline([[str]]) [Reply]`; `c.subscribe(channels) Subscription`, `sub.next(&m) bool`, `sub.unsubscribe()`; `c.close()` |
| `auth` | JWT HS256 and signed-cookie sessions (package). `jwt_for(subject, secret, ttl) str`, `jwt_encode(payload_json, secret) str`, `jwt_verify(token, secret) Token` (ok payload subject error), `require_jwt(secret)` middleware (ctx "jwt.sub"); `session(req, secret) {str: str}`, `set_session(&res, secret, data)`, `set_session_for(&res, secret, data, max_age, attrs)`, `clear_session(&res)` |
| `http` | `serve(port, handler)` / `serve(port, handler, app)` / `serve(port, handler, &app)`; `Request{method, path, query, headers, body}`; `Response{status, content_type, body, headers}`; `text(s) html(s) json(s) status(code, s) not_found() redirect(url)`; `query_param(req, name) str`; `header(req, name) str`; `match(path, "/users/{id}", &params) bool` |

Builtins (no import): `print len push pop copy abs min max sqrt float int str chr` and the
string, map, and array functions in §8 to §11. Two more for web code: `json_quote(s) str`
(`s` as a JSON string literal, quotes and escapes included: `json_quote("a\"b")` is `"a\"b"`
with the quotes) and `url_decode(s) str` (`%20` and `+` become spaces). `min`/`max` take two numbers of the same type.
`abs` takes an int or a float; `sqrt` takes a float (`sqrt(float(n))`).

```tern
import math
import json
import fs

struct Config:
    name: str
    workers: int
    tags: [str]

fn main():
    print(math.sqrt(16.0), math.floor(2.7), math.pow(2.0, 10.0), min(3, 4), max(1.5, 0.5))
    c = Config("svc", 4, ["a"])
    text = json.encode(c)
    print(text)
    back = Config("", 0, [])
    if json.decode(text, &back):
        print(back.workers)
    bad = Config("keep", 1, [])
    print(json.decode("{not json", &bad), bad.name)
    path = "/tmp/tern_doc_test.txt"
    fs.write(path, "line1\nline2\n")
    lines = fs.read(path).trim().split("\n")
    print(lines, fs.exists(path))
    fs.remove(path)
```

```output
4.0 2.0 1024.0 3 1.5
{"name":"svc","workers":4,"tags":["a"]}
4
false keep
["line1", "line2"] true
```

A web server with a database (build with `tern build app.tn -o app`):

```text
import http
import db
import json

struct Todo:
    id: int
    title: str

fn handle(req: http.Request, d: db.Db) http.Response:
    params: {str: str} = {}
    if req.method == "GET" and req.path == "/todos":
        todos: [Todo] = []
        d.query_into("SELECT id, title FROM todos", [], &todos)
        return http.json(json.encode(todos))
    if req.method == "POST" and http.match(req.path, "/todos/{title}", &params):
        id = d.exec("INSERT INTO todos (title) VALUES (?)", [params["title"]])
        return http.json(json.encode(Todo(id, params["title"])))
    return http.not_found()

fn main():
    d = db.open("todos.db")
    d.exec("CREATE TABLE IF NOT EXISTS todos (id INTEGER PRIMARY KEY, title TEXT)", [])
    http.serve(8080, handle, d)
```

- The handler is `fn(req: http.Request) http.Response`, or takes a second parameter `app`
  (shared read-only by all threads), or `app: mut App` with `http.serve(port, handle, &app)`
  (requests that change it run one at a time).
- A runtime error inside a handler becomes a 500 response; the server keeps running.
- SQL parameters are always strings (`[str(id)]`) and are bound safely.
- Each server thread opens its own connection, so `db.open(":memory:")` gives every thread
  a separate, empty database. Servers need a file path.
- A `db.Db` is a handle, so a read-only `d: db.Db` parameter can still run `INSERT`s: the
  database is outside the program's values. "Read-only" is about Tern values only.

## 17. Modules and packages

Every `.tn` file is a module. `import models` looks in the standard library and the
first-party packages (`web`, `queue`, `pg`), then for `models.tn` or `models/` (a directory of
`.tn` files forming one package) next to the main file, then in `deps/`. Use `models.User`, `models.load(...)`, or `from models import User, load`.
Names starting with `_` are private. Third-party packages are git repositories: list them in
a `tern.mod` file next to your program and run `tern get`, which vendors them into `deps/`,
where `import` finds them (see [cli.md](cli.md#packages)).

## 18. Other targets and C

- `--target wasm | ios | ios-sim | android`; `build --lib` makes a C library with a header
  from `export fn` functions; `--shared` makes a `.so`/`.dylib`. On wasm, `--lib` also writes
  a JavaScript loader. Wasm runs `parallel` sequentially; `db` and `http` aren't available there.
- Calling C: an `extern "header.h":` block of `fn` signatures (see README.md, "Calling C").
  Only `int float bool str ptr [int] [float]` and functions of those cross the boundary.
  `ptr` is an opaque C pointer; `null` is the null pointer (`p: ptr = null`) and
  `p.is_null()` tests for it. `null` is only a `ptr`: other types have no null.

## 19. What Tern does not have (and what to write instead)

| From another language | In Tern |
|---|---|
| `def f(x):`, `func`, `function`, `fun` | `fn f(x: int) int:` |
| `class`, methods, `self`, `impl`, interfaces, traits | `struct` + functions taking it first; `x.f()` calls `f(x)` |
| `let x`, `var x`, `const X`, `x := 1`, `auto` | `x = 1` |
| global variables | `const MAX_USERS = 100` for fixed values; pass a struct for state that changes |
| `None`, `null`, `nil`, `Option<T>`, `T?` | an enum (`Some(v: int)` / `Nothing`), a `found: bool`, or a sentinel like `-1` |
| exceptions, `try/except`, `Result`, `?`, `panic` | return a `bool` or a status enum; runtime errors end the program |
| generics, templates, `any` | write the function per type (or use closures) |
| `True`, `False` | `true`, `false` |
| `&&`, `\|\|`, `!` | `and`, `or`, `not` |
| `x++`, `x--` | `x += 1`, `x -= 1` |
| `c ? a : b` | `a if c else b` |
| `//`, `**` | `/` on ints; `math.pow(float, float)` |
| `range(n)`, `range(a, b)`, `enumerate(xs)` | `0..n`, `a..b`, `for i, x in xs:` |
| `xs.append(v)`, `xs.length`, `xs.size()` | `xs.push(v)`, `len(xs)` |
| `sorted(xs)`, `xs.sort()`, `reversed(xs)` | `xs.sort_by(fn(x) x)`; reverse with a loop |
| `[f(x) for x in xs if p(x)]` | `xs.filter(fn(x) p(x)).map(fn(x) f(x))` |
| `lambda x: x + 1`, `x => x + 1`, `\|x\| x + 1` | `fn(x) x + 1` |
| `int("42")`, `parseInt`, `strconv.Atoi` | `"42".to_int(0)` |
| `str(xs)`, `toString()` of a struct | `json.encode(xs)`, or `print(xs)` |
| `f"{x:.2f}"`, `%` formatting, `.format()` | `f"{x}"`; `f"{fmt.fixed(x, 2)}"`, `fmt.zero_pad`, `fmt.pad_left` |
| `'single quotes'`, `"""triple"""`, raw strings | `"double quotes"` with `\n` |
| `else if`, `switch`, `case` | `elif`, `match` |
| `do { } while`, `loop` | `while true:` + `break` |
| `print(x, end="")` | build the whole line in a string, then `print` it |
| `import std.math`, `use`, `#include` | `import math` |
| `a == b` on structs/arrays | compare fields/elements in a loop |

## 20. Reserved names

These builtins can't be used as the names of your own functions (`fn get(...)` is an error),
though they are fine as variable and field names:

```text
print len push pop chr copy float int sqrt abs min max str join split find contains
starts_with ends_with replace trim upper lower to_int to_float byte repeat get remove
keys values is_null map filter sort_by url_decode json_quote
```

Pick another name: `get_user`, `find_item`, `lookup`, `remove_at`, `map_scores`.

## 21. Idioms

```tern
struct Parsed:
    ok: bool
    value: int

fn parse_port(s: str) Parsed:          # failure without exceptions
    n = s.to_int(-1)
    if n < 1 or n > 65535:
        return Parsed(false, 0)
    return Parsed(true, n)

fn index_of(xs: [str], want: str) int:  # search
    for i, x in xs:
        if x == want:
            return i
    return -1

fn reversed(xs: [int]) [int]:
    out: [int] = []
    i = len(xs) - 1
    while i >= 0:
        out.push(xs[i])
        i -= 1
    return out

fn sum(xs: [int]) int:
    t = 0
    for x in xs:
        t += x
    return t

fn main():
    p = parse_port("8080")
    if p.ok:
        print("port", p.value)
    print(parse_port("x").ok, index_of(["a", "b"], "b"), reversed([1, 2, 3]), sum([4, 5]))
    csv = "name,age\nada,36\nbob,25"
    total = 0
    for i, line in csv.split("\n"):
        if i == 0:
            continue
        cols = line.split(",")
        total += cols[1].to_int(0)
    print("total age", total)
    stack: [int] = []
    stack.push(1)
    stack.push(2)
    top = stack.pop()
    queue = [1, 2, 3]
    head = queue[0]
    queue = queue[1..]                   # pop from the front
    print(top, stack, head, queue)
```

```output
port 8080
false 1 [3, 2, 1] 9
total age 61
2 [1] 1 [2, 3]
```

Graphs and trees that need links between nodes use indexes into an array:

```tern
struct Node:
    name: str
    edges: [int]                          # indexes into the nodes array

fn main():
    nodes = [Node("a", [1, 2]), Node("b", [2]), Node("c", [])]
    seen = [false] * len(nodes)
    todo = [0]
    order: [str] = []
    while len(todo) > 0:
        n = todo.pop()
        if seen[n]:
            continue
        seen[n] = true
        order.push(nodes[n].name)
        for e in nodes[n].edges:
            todo.push(e)
    print(order)
```

```output
["a", "c", "b"]
```
