# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
#
# Hints for compile errors. Most mistakes in a new language are habits from another one
# (`def`, `let`, `&&`, `range()`, `append`, `None`, ...). The checker reports what is wrong;
# this module looks at the error and the offending line and, when it recognizes a habit,
# says what to write in Tern instead. It also suggests close spellings for unknown names.
# Nothing here changes what compiles.
import difflib
import re

from .types import BUILTINS, STR_FNS

# unknown function name -> what to write instead
FUNCTIONS = {
    'range': "there is no range(): write `for i in 0..n:` (or `for i in a..b:`; the end is exclusive)",
    'append': "arrays grow with `xs.push(value)`",
    'add': "arrays grow with `xs.push(value)`",
    'extend': "push each element in a loop: `for y in ys: xs.push(y)`",
    'insert': "for a map, `m[k] = v`; arrays grow at the end with `xs.push(v)` (to insert in the middle, rebuild the array in a loop)",
    'set': "for a map, `m[k] = v`; for an array, `xs[i] = v`",
    'put': "for a map, `m[k] = v`",
    'length': "use `len(x)`",
    'size': "use `len(x)`",
    'count': "use `len(x)`, or count matches in a loop",
    'sort': "there is no sort(): `ys = xs.sort_by(fn(x) x)` returns a sorted copy",
    'sorted': "use `xs.sort_by(fn(x) x)` (it returns a sorted copy)",
    'reverse': "there is no reverse(): build a reversed copy with a `while i >= 0:` loop",
    'reversed': "there is no reversed(): build a reversed copy with a `while i >= 0:` loop",
    'enumerate': "write `for i, x in xs:` to get the index and the element",
    'zip': "loop over indices: `for i in 0..len(xs):` and read `xs[i]`, `ys[i]`",
    'sum': "there is no sum(): add in a loop (`t = 0` / `for x in xs: t += x`)",
    'input': "there is no input(): read arguments with `os.args()` or files with `fs.read(path)`",
    'isinstance': "types are checked at compile time; for variants, use `match`",
    'type': "types are checked at compile time; there is no type()",
    'println': "use `print(...)`",
    'printf': "use `print(f\"...{x}...\")`",
    'printfn': "use `print(...)`",
    'format': "use an f-string: `f\"{x} and {y}\"`; for decimals and padding, `import fmt` (fmt.fixed(x, 2))",
    'to_string': "use `str(x)` (int, float, bool) or `json.encode(x)` (anything)",
    'tostring': "use `str(x)` (int, float, bool) or `json.encode(x)` (anything)",
    'parse_int': "use `s.to_int(default)`",
    'parseInt': "use `s.to_int(default)`",
    'atoi': "use `s.to_int(default)`",
    'parse_float': "use `s.to_float(default)`",
    'parseFloat': "use `s.to_float(default)`",
    'strip': "use `s.trim()`",
    'lstrip': "use `s.trim()` (it trims both ends)",
    'rstrip': "use `s.trim()` (it trims both ends)",
    'index': "use `s.find(sub)` for strings; for arrays, search in a loop",
    'index_of': "use `s.find(sub)` for strings; for arrays, search in a loop",
    'indexOf': "use `s.find(sub)` for strings; for arrays, search in a loop",
    'startswith': "use `s.starts_with(prefix)`",
    'endswith': "use `s.ends_with(suffix)`",
    'startsWith': "use `s.starts_with(prefix)`",
    'endsWith': "use `s.ends_with(suffix)`",
    'includes': "use `x in xs` (arrays), `k in m` (maps), or `sub in s` (strings)",
    'has': "use `k in m`",
    'has_key': "use `k in m`",
    'contains_key': "use `k in m`",
    'items': "loop over a map with `for k, v in m:`",
    'toUpperCase': "use `s.upper()`",
    'toLowerCase': "use `s.lower()`",
    'to_upper': "use `s.upper()`",
    'to_lower': "use `s.lower()`",
    'substring': "slice it: `s[a..b]`",
    'substr': "slice it: `s[a..b]`",
    'slice': "slice it: `xs[a..b]`, `xs[a..]`, `xs[..b]`",
    'char_at': "use `s[i]` (a one-byte str) or `s.byte(i)` (an int)",
    'charAt': "use `s[i]` (a one-byte str) or `s.byte(i)` (an int)",
    'ord': "use `s.byte(i)`",
    'clone': "assignment already copies: `b = a` (use `copy(x)` only for `take` parameters)",
    'deepcopy': "assignment already copies: `b = a`",
    'exit': "`import os`, then `os.exit(code)`",
    'open': "`import fs`, then `fs.read(path)` / `fs.write(path, text)`",
    'panic': "there are no exceptions or panics; return a bool or a status enum",
    'assert': "there is no assert(); check with `if` and print, or `os.exit(1)`",
    'round': "`import math`, then `math.round(x)` (it takes and returns a float)",
    'floor': "`import math`, then `math.floor(x)`",
    'ceil': "`import math`, then `math.ceil(x)`",
    'pow': "`import math`, then `math.pow(x, y)` (floats)",
    'lines': "use `s.split(\"\\n\")`",
    'chars': "loop over the string directly, `for c in s:` (one byte at a time), or index `s[i]`",
    'is_empty': "use `len(x) == 0`",
    'isEmpty': "use `len(x) == 0`",
    'empty': "use `len(x) == 0`",
    'collect': "`split`, `map`, and `filter` already return arrays; there are no iterators to collect",
    'iter': "loop directly: `for x in xs:` (or `for i, x in xs:`)",
    'into_iter': "loop directly: `for x in xs:` (or `for i, x in xs:`)",
    'unwrap': "there is no Option/Result to unwrap; values are always present",
    'expect': "there is no Option/Result to unwrap; values are always present",
    'new': "there are no constructors or `new`: build a struct with `Point(1, 2)`, an array with `[]`, a map with `{}`",
    'make': "build an array with `[]` or `[0] * n`, a map with `{}`",
    'spawn': "for concurrency, use a `parallel:` block: each line in it runs as a task, and the block waits for all of them",
    'go': "for concurrency, use a `parallel:` block: each line in it runs as a task, and the block waits for all of them",
    'thread': "for concurrency, use a `parallel:` block, or `parallel for i in 0..n:`",
    'channel': "there are no channels: in a `parallel:` block, each task assigns its own variable; combine them after the block",
    'Println': "use `print(...)`",
    'Printf': "use `print(f\"...{x}...\")`",
    'log': "use `print(...)` (`math.log` is the logarithm)",
    'trim_start': "use `s.trim()` (it trims both ends)",
    'trim_end': "use `s.trim()` (it trims both ends)",
    'push_str': "strings join with `+`: `s += \"more\"`",
    'concat': "strings and arrays: `a + b` for strings; push in a loop for arrays",
    'Some': "there is no Option: declare `enum MaybeInt:` with `Some(v: int)` and `Nothing`, and build `MaybeInt.Some(3)`",
    'Ok': "there is no Result: return a struct with an `ok: bool` field, or declare an enum",
    'Err': "there is no Result: return a struct with an `ok: bool` field, or declare an enum",
}

# unknown variable name -> what to write instead
VARIABLES = {
    'True': "booleans are lowercase: `true`",
    'False': "booleans are lowercase: `false`",
    'None': "there is no None: use a sentinel (`-1`, `\"\"`), a `found: bool`, or an enum with a `Nothing` variant",
    'nil': "there is no nil: use a sentinel (`-1`, `\"\"`), a `found: bool`, or an enum with a `Nothing` variant",
    'undefined': "there is no undefined: every variable is created with a value",
    'HashMap': "maps are built in: `m: {str: int} = {}`, then `m[k] = v`, `m[k]`, `k in m`, `m.get(k, default)`",
    'Map': "maps are built in: `m: {str: int} = {}`, then `m[k] = v`, `m[k]`, `k in m`, `m.get(k, default)`",
    'dict': "maps are built in: `m: {str: int} = {}` (or `{\"a\": 1}`), then `m[k] = v`, `k in m`",
    'Vec': "arrays are built in: `xs: [int] = []` (or `[1, 2]`), then `xs.push(v)`, `xs[i]`, `len(xs)`",
    'list': "arrays are built in: `xs: [int] = []` (or `[1, 2]`), then `xs.push(v)`, `xs[i]`, `len(xs)`",
    'Array': "arrays are built in: `xs: [int] = []` (or `[1, 2]`), then `xs.push(v)`, `xs[i]`, `len(xs)`",
    'String': "strings are `str` values: `s = \"text\"`; convert with `str(x)`",
    'fmt': "`import fmt` for number formatting; to print, use `print(...)`",
    'sync': "there are no locks or wait groups: use a `parallel:` block (it waits for its tasks)",
    'Math': "`import math`, then `math.sqrt(x)`, `math.pi()`",
    'console': "use `print(...)`",
    'std': "import modules by name: `import math`, `import fs`",
    'self': "there is no `self`: a function takes the struct as a normal first parameter, "
            "`fn area(r: Rect) float:`, and `r.area()` calls it",
    'this': "there is no `this`: a function takes the struct as a normal first parameter, "
            "`fn area(r: Rect) float:`, and `r.area()` calls it",
}

TYPES = {
    'string': 'str', 'String': 'str', 'char': 'str', 'bytes': 'str',
    'integer': 'int', 'Int': 'int', 'long': 'int', 'i8': 'int', 'i16': 'int', 'i32': 'int', 'i64': 'int',
    'u8': 'int', 'u16': 'int', 'u32': 'int', 'u64': 'int', 'usize': 'int', 'isize': 'int', 'int64': 'int',
    'int32': 'int', 'uint': 'int', 'number': 'int or float',
    'double': 'float', 'Float': 'float', 'f32': 'float', 'f64': 'float', 'float64': 'float', 'float32': 'float',
    'boolean': 'bool', 'Bool': 'bool',
    'list': '[T], e.g. [int]', 'List': '[T], e.g. [int]', 'Vec': '[T], e.g. [int]', 'array': '[T], e.g. [int]',
    'dict': '{K: V}, e.g. {str: int}', 'Dict': '{K: V}, e.g. {str: int}', 'map': '{K: V}, e.g. {str: int}',
    'HashMap': '{K: V}, e.g. {str: int}', 'Map': '{K: V}, e.g. {str: int}',
    'void': 'nothing: leave the return type out', 'None': 'nothing: leave the return type out',
    'Unit': 'nothing: leave the return type out', 'any': 'a specific type (there are no generics)',
    'Any': 'a specific type (there are no generics)', 'object': 'a struct',
    'Result': 'a struct with an `ok: bool` field, or an enum (`enum Parsed:` / `Good(v: int)` / `Bad(msg: str)`); there is no Result type',
    'Option': 'an enum (`Some(v: int)` / `Nothing`), a `found: bool`, or a sentinel; there is no Option type',
    'Optional': 'an enum (`Some(v: int)` / `Nothing`), a `found: bool`, or a sentinel; there is no Optional type',
    'Box': 'the type itself: recursive enums and `[Node]` fields need no Box',
    'Rc': 'the type itself: values are shared copy-on-write automatically',
    'Arc': 'the type itself: values are shared copy-on-write automatically, and `parallel` checks races',
    'Set': 'a map with bool values, `{str: bool}` (there is no set type)', 'set': 'a map with bool values, `{str: bool}`',
    'tuple': 'a struct (there are no tuples)', 'Tuple': 'a struct (there are no tuples)',
}

GLOBAL = r'^[A-Za-z_]\w*\s*(:\s*[\w\[\]{}:, ]+)?\s*=[^=]'
FSPEC = r'f"[^"]*\{[^{}"]*:[^{}"]*\}'
# these look inside string literals; the other patterns only see the code outside strings and comments
RAW_LINE = {FSPEC, r'"""', r'\t'}

# (regex on the offending line, hint): for syntax errors, where the message alone says little
LINE_HABITS = [
    (r'^\s*def\s+\w+', "functions are written `fn name(x: int, y: str) int:` (return type after the `)`)"),
    (r'^\s*(func|function|fun|func)\s+\w+', "functions are written `fn name(x: int) int:`"),
    (r'^\s*class\s+\w+', "there are no classes: declare data with `struct Name:` (fields only) and write "
                         "functions that take it first; `p.f()` calls `f(p)`"),
    (r'^\s*(interface|trait|impl|protocol|type)\s+\w+', "there are no interfaces, traits, or impl blocks: "
                                                        "use `struct`, `enum`, and plain functions"),
    (r'^\s*(let|var|const|val|auto|mut)\s+\w+', "variables are created by assigning: `x = 5` (no let/var/const)"),
    (r'^\s*\w+\s*:=', "variables are created with `=`: `x = 5`"),
    (GLOBAL, "there are no global variables; for a value that never changes, write `const LIMIT = 5` (a variable that changes belongs in a function, or in a struct you pass around)"),
    (r'^\s*(try|except|catch|finally|raise|throw)\b', "there are no exceptions: return a bool or a status "
                                                      "enum, and handle it with `if` or `match`"),
    (r'^\s*(switch|case)\b', "use `match value:` with one arm per case (`_:` for the default)"),
    (r'^\s*else\s+if\b', "write `elif cond:`"),
    (r'^\s*(async|await|go|spawn|thread)\b', "for concurrency, use a `parallel:` block (each line is a task) "
                                             "or `parallel for i in 0..n:`"),
    (r'^\s*for\s*\(', "loops are `for i in 0..n:`, `for x in xs:`, or `while cond:`"),
    (r'^\s*for\s+\w+\s+in\s+range\s*\(', "write `for i in 0..n:` (there is no range())"),
    (r'^\s*for\s+\w+\s*,\s*\w+\s+in\s+enumerate\s*\(', "write `for i, x in xs:`"),
    (r'^\s*for\s+\w+\s*,\s*\w+\s+in\s+\w+\.items\s*\(', "write `for k, v in m:`"),
    (r'^\s*import\s+\w+\.', "import standard modules by their name: `import math`, `import http`"),
    (r'^\s*(use|#include|require)\b', "import modules with `import name` or `from name import a, b`"),
    (r'^\s*struct\s+\w+\s*\{', "structs use a colon and indented fields:\n    struct Point:\n        x: int\n        y: int"),
    (r'^\s*(fn|if|elif|else|while|for|struct|enum|match)\b.*\{\s*$', "blocks use `:` and indentation, not braces"),
    (r'^\s*\}', "blocks end by indenting less, not with `}`"),
    (r'\b(list|List|dict|Dict|Vec|HashMap|Map|Set|set|tuple|Tuple|Option|Optional|Array)\s*[\[<(]',
     "array types are `[int]`, map types `{str: int}`; there are no tuple, set, Option, or generic types"),
    (r'^\s*fn\s+\w+\s*\([^)]*\)\s*\(', "return several values in a struct, or through `mut` parameters"),
    (r'^\s*return\s+[^,()\[\]{}]+,', "a function returns one value; return a struct, or use `mut` parameters"),
    (r'^\s*fn\s+\w+\s*\(\s*(self|&self|&mut self)\b', "there is no `self`: take the struct as a normal "
                                                     "parameter, `fn area(r: Rect) float:`"),
    (r'^\s*fn\s+\w+\s*\([^)]*\b\w+\s+(int|float|str|bool|\[)', "parameters are written `name: type`, e.g. `fn f(a: int, b: str)`"),
    (r'^\s*\w+\s*:\s*[\w\[\]{}:, .]+\s*$', "a variable needs a value when it is created: `x: int = 0`"),
    (r'\blambda\b', "lambdas are written `fn(x) x + 1` (one expression)"),
    (r'\|\w+(,\s*\w+)*\|', "lambdas are written `fn(x) x + 1` (one expression)"),
    (r'\?.*:', "there is no `c ? a : b`; write `a if c else b`"),
    (r'\[[^\]]*\bfor\b[^\]]*\bin\b', "there are no comprehensions: `xs.map(fn(x) ...)` and "
                                     "`xs.filter(fn(x) ...)`, or a loop with `push`"),
    (r'\b\w+!\s*[(\[{]', "there are no macros: `print(...)`, `f\"{x}\"` for formatting, `[1, 2]` for arrays"),
    (r'<>', "write `!=`"),
    (r'===|!==', "write `==` / `!=` (there is only one kind of equality)"),
    (r'`', "strings use double quotes, and f-strings interpolate: f\"total: {n}\""),
    (r'^\s*parallel\s+for\s+\w+\s+in\s+[^.]*:\s*$', "`parallel for` loops over a range: `parallel for i in 0..len(xs):`, then use `xs[i]`"),
    (r'^\s*\w+\s*,\s*\w+\s*:?=\s*\w+\[', "a map lookup gives one value: `v = m.get(k, default)`, and `k in m` tests for the key"),
    (r'\[\]\s*[A-Za-z]', "array types are written `[int]`, not `[]int`"),
    (r'\bfn\s+\w+\s*<', "there are no generics; write the function for each type you need"),
    (r'=>', "match arms are `Pattern:` followed by an indented block (or `Pattern: stmt` on one line); "
            "lambdas are `fn(x) x + 1`"),
    (r'::', "there are no paths or associated functions: `import mod` then `mod.f()`; enum variants are `Enum.Variant`"),
    (r'^\s*package\b', "there is no `package` line: every file is a module, and the program starts at `fn main():`"),
    (r'\b(spawn|go|await|async)\s+\w', "for concurrency, use a `parallel:` block: each line runs as a task and "
                                        "the block waits for all of them (`parallel:` / `a = work(1)` / `b = work(2)`)"),
    (r'&&', "write `and`"),
    (r'\|\|', "write `or`"),
    (r'!(?!=)', "write `not x`"),
    (r'//', "`/` on two ints already divides without a remainder; comments start with `#`"),
    (r'\*\*', "`import math`, then `math.pow(x, y)` (floats)"),
    (r'\+\+|--', "write `x += 1` / `x -= 1`"),
    (r';', "statements end at the line end; remove the `;`"),
    (r"'", "strings use double quotes: \"text\""),
    (r'"""', "strings are one line; use `\\n` for line breaks"),
    (FSPEC, "f-strings have no format specs: `import fmt`, then `{fmt.fixed(x, 2)}` (2 decimals), `fmt.zero_pad(n, 3)`, `fmt.pad_left(s, width, \" \")`"),
    (r'\bis\s+(not\s+)?\w', "use `==` / `!=`"),
    (r'\bnot\s+in\b', "write `not (x in xs)`"),
    (r'\bprint\s*\(.*\b(end|sep|file)\s*=', "print takes values only; build the line in a string first"),
    (r'\bfn\s*\([^)]*\)\s*:', "a lambda is one expression with no colon: `fn(x) x * 2`; for more lines, "
                              "define a nested `fn name(...)` and pass `name`"),
    (r'\t', "indent with spaces (4 per level), not tabs"),
]


def _idents(text):
    return set(re.findall(r'\b[A-Za-z_]\w*\b', text or ''))


def _close(word, candidates):
    found = difflib.get_close_matches(word, sorted(c for c in candidates if c != word), n=1, cutoff=0.6)
    return found[0] if found else None


def _std_modules():
    import os
    std = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'std')
    return {os.path.splitext(f)[0] for f in os.listdir(std)}


def _task_module():
    """The async `task` module (spawn/channels), if this checkout has it."""
    import os
    return os.path.exists(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'std', 'task.tn'))


def hint(msg, line_text, source='', line=0):
    """-> a hint string, or None. `line_text` is the error's source line, `source` the whole
    file, and `line` the error's line number (1-based; 0 if unknown)."""
    line_text = line_text or ''
    prev = (source or '').split('\n')[line - 2] if line > 1 else ''
    if (msg.startswith('expected') or msg.startswith('unexpected')) and re.search(r'\{\s*$', prev) \
            and not re.search(r'\{\s*$', line_text):
        return "blocks use `:` and indentation, not braces"
    m = re.match(r"unknown (function|variable|type) `([\w.]+)`", msg)
    if m:
        kind, name = m.groups()
        base = name.split('.')[-1]
        table = {'function': FUNCTIONS, 'variable': VARIABLES}.get(kind, {})
        if kind == 'type' and name in TYPES:
            return f"write {TYPES[name]}"
        if kind == 'type' and re.search(r'\b(list|List|dict|Dict|Vec|HashMap|Option|Optional)\s*[\[<]', line_text):
            return "array types are `[int]`, map types `{str: int}`; there are no Option/generic types"
        if kind == 'function' and name in ('spawn', 'go', 'thread', 'channel') and _task_module():
            return ("for parallel work, use a `parallel:` block (each line is a task; the block waits for all). "
                    f"For async tasks and channels, `import task`, then `task.{'channel' if name == 'channel' else 'spawn'}(...)`")
        if kind == 'variable' and re.search(r'^\s*do\s*:', source or '', re.M) and \
                re.search(r'^\s+' + name + r'\s*[+\-*/%]?=', source or '', re.M):
            return f"variables created inside a `do:` group stay inside it; create `{name}` before the `parallel:` block"
        if name in table:
            return table[name]
        if base in table:
            return table[base]
        if kind == 'function':      # functions only: a close variable name is no help here
            pool = set(re.findall(r'\b(?:fn|struct|enum)\s+(\w+)', source or '')) | set(BUILTINS) | set(STR_FNS)
            if base[:1].isupper():          # a misspelled struct: suggest only types
                pool = set(re.findall(r'\b(?:struct|enum)\s+(\w+)', source or ''))
        else:
            pool = _idents(source) | {'true', 'false'}
        pool = {p for p in pool if '.' not in p and p not in ('fn', 'struct', 'enum', 'import', 'from', 'return')}
        if kind == 'type':
            pool = {p for p in pool if p[:1].isupper()} | {'int', 'float', 'bool', 'str'}
        guess = _close(base, pool)
        if guess:
            return f"did you mean `{guess}`?"
        if kind == 'function' and re.search(r'\.\s*' + re.escape(base) + r'\s*\(', line_text):
            return "`x.f(...)` calls a function `f(x, ...)`; there is no such function (see `tern guide`)"
        return None
    m = re.match(r"(\S+) has no field `(\w+)`", msg)
    if m:
        t, f = m.groups()
        if f in ('length', 'size', 'len', 'count'):
            return "use `len(x)`"
        if t.startswith('[') or t.startswith('{') or t in ('str', 'int', 'float', 'bool'):
            return f"{t} values have no fields; functions on them are called like `x.f()`, e.g. `len(x)`, `s.upper()`"
        guess = _close(f, set(_struct_fields(source, t)))
        return f"did you mean `{guess}`?" if guess else None
    m = re.match(r"`(\w+)` is a builtin and can't be redefined", msg)
    if m:
        name = m.group(1)
        return f"`{name}` is a built-in function; rename yours (e.g. `{name}_item`, `my_{name}`)"
    m = re.match(r"`[+]` with mismatched types (str and \w+|\w+ and str)", msg)
    if m:
        return "convert with `str(n)` (\"n=\" + str(n)) or use an f-string: f\"n={n}\""
    if re.match(r"`[+\-*/%]` with mismatched types (int and float|float and int)", msg):
        return "ints and floats never mix: `float(i) * x` or `i * int(x)`"
    if msg == 'int() needs a float' and re.search(r'\bint\s*\(\s*"', line_text):
        return "to parse a string, use `s.to_int(default)`, e.g. `\"42\".to_int(0)`"
    if msg == 'int() needs a float' and not re.search(r'\bint\s*\(\s*(true|false)\b', line_text):
        return "`int()` converts a float; to parse text, use `s.to_int(default)`"
    m = re.match(r"`(\w+)` (was handed to a `take` parameter earlier|is handed over inside this loop)", msg)
    if m and re.search(r'(\.push\(\s*|\bpush\(\s*[\w.\[\]]+\s*,\s*)' + m.group(1) + r'\s*\)', source or ''):
        v = m.group(1)
        return (f"`push` moves a str, array, map, or function into the array (no copy), so `{v}` is gone "
                f"afterwards; write `xs.push(copy({v}))` to keep using it")
    m = re.match(r"`(\w+)` takes (\d+) argument\(s\), got (\d+)", msg)
    if m:
        name = m.group(1)
        mod = re.search(r'\b([a-z]\w*)\.' + name + r'\s*\(', line_text)
        if mod and mod.group(1) in _std_modules() and not re.search(r'^\s*import\s+' + mod.group(1) + r'\b', source or '', re.M):
            return f"add `import {mod.group(1)}` at the top of the file"
        if name in ('to_int', 'to_float') and m.group(2) == '2' and m.group(3) == '1':
            return f"`{name}` needs the value to use when the text isn't a number: `s.{name}({'0' if name == 'to_int' else '0.0'})`"
        if name in ('get',) and m.group(3) == '2':
            return "`m.get(key, default)` needs a default value"
    if msg.startswith('f-strings can show'):
        return "pass it to print separately, `print(\"xs =\", xs)`, or `import json` and use `{json.encode(xs)}`"
    if msg.startswith('str() converts'):
        return "`print` shows any value; for text, `import json` and use `json.encode(x)`"
    if msg.startswith('sqrt() needs a float'):
        return "convert first: `sqrt(float(n))`"
    m = re.match(r"`(==|!=)` only compares int, float, bool, or str \(not (.*)\)", msg)
    if m and not m.group(2).startswith('fn('):
        return "compare the fields (or elements, in a loop) one by one, or write an `fn same(a, b) bool`"
    m = re.match(r"can't modify `(\w+)` while looping over it", msg)
    if m and re.search(r'\bfor\s+\w+\s*(,\s*\w+\s*)?in\s+' + m.group(1) + r'\s*:', source or ''):
        v = m.group(1)
        if re.search(r'\b' + v + r'\s*(:\s*\{|=\s*\{)', source or ''):
            return None             # a map: the message already says to loop over its keys
        return f"or build a new array: `out: [T] = []`, push into `out` in the loop, then `{v} = out`"
    if msg == 'named arguments are only for building structs':
        if re.search(r'\bprint\s*\([^()]*\b\w+\s*=[^=]', line_text):
            return "print takes values only; build the line in a string first"
        return "functions take positional arguments only: `f(1, 2)`"
    if msg == '`not` needs a bool' and re.search(r'\bnot\s+[^(\s][^:]*(==|!=|<|>|\bin\b)', line_text):
        return "`not` binds tighter than comparisons and `in`: write `not (a == b)`, `not (k in m)`, or use `!=`"
    m = re.match(r"can't modify parameter `(\w+)`", msg)
    if m:
        v = m.group(1)
        return (f"to change only a local copy, copy it first (`{v}2 = {v}`) and change `{v}2`; to change the "
                f"caller's value, declare `{v}: mut T` and call with `f(&x)` or `x.f()`")
    if msg.startswith("can't tell the type of an empty"):
        return None
    if msg == "expected `fn`, `struct`, `enum`, `const`, or `extern` at the top level" or msg.startswith('expected') \
            or msg.startswith('unexpected') or 'indentation' in msg:
        code = _code_part(line_text)
        for pat, text in LINE_HABITS:
            if pat in RAW_LINE:
                if not re.search(pat, line_text):
                    continue
            elif not re.search(pat, code):
                continue
            if pat == GLOBAL and 'top level' not in msg:
                continue
            return text
        if msg.startswith("expected `=`, found end of line"):
            return "a variable needs a value when it is created: `x: int = 0`"
    if "can't read" in msg and 'f-string' in msg and ':' in msg:
        return "f-strings have no format specs: `import fmt`, then `{fmt.fixed(x, 2)}` (2 decimals), `fmt.zero_pad(n, 3)`, `fmt.pad_left(s, width, \" \")`"
    return None


def _struct_fields(source, t):
    """The field names of `struct T:` as written in source (none if it isn't declared there)."""
    name = t.split('.')[-1]
    out, inside = [], False
    for line in (source or '').split('\n'):
        if not inside:
            inside = line.split('#')[0].rstrip() == f'struct {name}:'
            continue
        code = line.split('#')[0]
        if not code.strip():
            continue
        if code[:1] not in (' ', '\t'):
            break
        if ':' in code:
            out += [x.strip() for x in code.split(':')[0].split(',') if x.strip()]
    return out


def _code_part(line):
    """The line without string contents or comments (so `'` inside "it's" isn't flagged)."""
    out, in_str, i = [], False, 0
    while i < len(line):
        c = line[i]
        if in_str:
            if c == '\\':
                i += 2
                continue
            if c == '"':
                in_str = False
        elif c == '"':
            in_str = True
        elif c == '#':
            break
        else:
            out.append(c)
        i += 1
    return ''.join(out)
