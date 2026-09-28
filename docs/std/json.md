# json

The `json` module converts Tern values to JSON text and back. `json.encode` turns any
struct, array, map, or basic value into compact JSON; `json.decode` fills a typed variable
from JSON text and tells you whether it worked. This page covers exactly how each type maps
to JSON, and what `decode` does with missing keys, unknown keys, `null`, and wrong types.

```tern
import json

struct User:
    name: str
    age: int
    tags: [str]

fn main():
    u = User("ada", 36, ["admin"])
    text = json.encode(u)
    print(text)
    back = User("", 0, [])
    if json.decode(text, &back):
        print(back.name, back.age)
```

```output
{"name":"ada","age":36,"tags":["admin"]}
ada 36
```

There is no reflection in Tern: the compiler writes a dedicated encoder and decoder for each
type you use with `json`, so both are fast and type-checked at compile time.

## How types map to JSON

| Tern type | JSON |
|---|---|
| `int` | a number without a fraction: `42` |
| `float` | a number, always with a fraction or exponent: `2.0`, `0.1`, `1e+20`; NaN and infinity become `null` |
| `bool` | `true` / `false` |
| `str` | a string. `"`, `\`, and control characters are escaped; other bytes (UTF-8 text such as `é`) are written as they are |
| `[T]` | an array |
| `{str: T}` | an object |
| `{int: T}` | an object whose keys are the numbers as strings: `{"1": ...}` |
| a struct | an object with one key per field, in declaration order |

Enums, functions, and `ptr` values can't be converted; using one (or a struct or array
containing one) with `json` is a compile error:

```tern error
import json

enum Status:
    Active
    Banned

struct Account:
    name: str
    status: Status

fn main():
    a = Account("ada", Status.Active)
    print(json.encode(a))
```

```error
13: error: json.encode can't handle Account
```

To send an enum, convert it to a string or int field first (a `match` in a small function).

## encode

```text
fn encode(value: T) str
```

The JSON text of any value whose type is in the table above. The output is compact (no
spaces or newlines) and always valid JSON. Floats use the shortest text that reads back as
the same number, so a `float` round-trips exactly.

```tern
import json

fn main():
    print(json.encode([1, 2, 3]), json.encode({"a": 1.5}), json.encode({7: true}))
    print(json.encode("say \"hi\"\n"), json.encode(0.1 + 0.2), json.encode(1.0 / 0.0))
    empty: [str] = []
    print(json.encode(empty), json.encode([[1], []]), json.encode("café"))
```

```output
[1,2,3] {"a":1.5} {"7":true}
"say \"hi\"\n" 0.30000000000000004 null
[] [[1],[]] "café"
```

For a single string, the builtin [`json_quote`](../builtins.md#json_quote) does the same
as `json.encode` without the import.

## decode

```text
fn decode(text: str, out: mut T) bool
```

Parses `text` as JSON and stores it in `out`, which you pass with `&`. Returns `true` on
success. Decoding is **all-or-nothing**: if it returns `false`, `out` is exactly as it
was, even if part of the text was valid. Whitespace around the value is allowed; anything
else after it makes decoding fail.

Into a struct, it follows these rules:

- **Missing keys keep the current value.** Fill `out` with defaults before decoding, and
  keys the JSON leaves out keep them. This is how you merge a partial update.
- **Unknown keys are ignored**, whatever their value (objects, arrays, anything valid).
- **`null` keeps the current value**, like a missing key.
- **Keys are matched exactly**: `"Name"` does not fill `name`. If a key appears twice,
  the last one wins.
- **A nested struct is merged the same way**: `{"home": {"city": "Rome"}}` changes only
  `home.city`.

Arrays and maps are **replaced**, not merged: `"tags": ["c"]` makes `tags` exactly `["c"]`.

```tern
import json

struct Address:
    city: str
    zip: str

struct Profile:
    name: str
    age: int
    home: Address
    tags: [str]

fn main():
    p = Profile("ada", 36, Address("London", "N1"), ["a", "b"])
    patch = "{\"age\": 37, \"home\": {\"city\": \"Rome\"}, \"tags\": [\"c\"], \"extra\": [1, {\"x\": null}], \"name\": null}"
    print(json.decode(patch, &p))
    print(p)
```

```output
true
Profile{name: "ada", age: 37, home: Address{city: "Rome", zip: "N1"}, tags: ["c"]}
```

### Type mismatches

A value of the wrong type makes the whole decode fail:

| Field type | Accepts | Rejects |
|---|---|---|
| `int` | whole numbers, including `4.0` and `1e2` | `4.5`, `"5"`, `true`, numbers beyond 64 bits |
| `float` | any number (`3` becomes `3.0`) | `"3.5"`, `true` |
| `bool` | `true`, `false` | `1`, `"true"` |
| `str` | strings (with `\n`, `\"`, `é`, and surrogate-pair escapes decoded) | numbers, `true` |
| `[T]` | an array whose every element fits `T` | `null` elements, a lone value |
| `{str: T}` | an object | an array |
| `{int: T}` | an object whose keys are whole numbers as strings (`"12"`) | any other key |
| a struct | an object | an array, `null` at the top level |

```tern
import json

struct Item:
    name: str
    qty: int

fn main():
    it = Item("pen", 1)
    print(json.decode("{\"qty\": 4.0}", &it), it.qty)
    print(json.decode("{\"qty\": 4.5}", &it), it.qty)
    print(json.decode("{\"qty\": \"5\"}", &it), it.qty)
    print(json.decode("{\"name\": \"cup\", \"qty\": 2} extra", &it), it.name)
    print(json.decode("{\"name\": \"cup\",}", &it), json.decode("{'name': 'cup'}", &it))
    xs = [9]
    print(json.decode("[1, null]", &xs), xs)
    print(json.decode("[1, 2.0, -3]", &xs), xs)
    ids: {int: str} = {}
    print(json.decode("{\"1\": \"a\", \"22\": \"b\"}", &ids), ids)
```

```output
true 4
false 4
false 4
false pen
false false
false [9]
true [1, 2, -3]
true {1: "a", 22: "b"}
```

The parser is slightly more lenient than the JSON standard about numbers (it accepts `+5`
and `007`), but not about structure: trailing commas, single quotes, comments, and
unquoted keys are all rejected.

### Decoding plain values

`out` can be any JSON-compatible type, not just a struct:

```tern
import json

fn main():
    scores: {str: [int]} = {}
    ok = json.decode("{\"ada\": [90, 85], \"bob\": []}", &scores)
    print(ok, scores["ada"], len(scores["bob"]))
    n = 0
    s = ""
    print(json.decode(" 42 ", &n), n, json.decode("\"caf\\u00e9\"", &s), s)
```

```output
true [90, 85] 0
true 42 true café
```

## Working with JSON of unknown shape

`decode` needs a type to fill, so JSON whose shape varies (a field that is sometimes a
number and sometimes a string) can't be decoded directly. Decode the parts you know into a
struct and let the rest be ignored, or declare the varying field as the most general type
that fits. There is no dynamic "JSON value" type.

## A complete example

Loading a configuration file with defaults, validating it, and saving it back:

```tern
import json
import fs

struct Server:
    host: str
    port: int

struct Config:
    name: str
    workers: int
    debug: bool
    servers: [Server]
    limits: {str: int}

fn defaults() Config:
    return Config("app", 4, false, [Server("localhost", 8080)], {"max_body_mb": 16})

fn load(path: str, cfg: mut Config) str:
    if not fs.exists(path):
        return "no config file; using defaults"
    if not json.decode(fs.read(path), &cfg):
        return "config is not valid JSON for Config; using defaults"
    if cfg.workers < 1:
        cfg.workers = 1
    return "loaded " + path

fn main():
    path = "/tmp/tern_json_config.json"
    fs.write(path, "{\"name\": \"shop\", \"workers\": 0, \"servers\": [{\"host\": \"10.0.0.2\", \"port\": 9000}], \"comment\": \"ignored\"}")
    cfg = defaults()
    print(load(path, &cfg))
    print(cfg.name, cfg.workers, cfg.debug, cfg.servers[0].host, cfg.limits)
    cfg.debug = true
    fs.write(path, json.encode(cfg))
    print(fs.read(path))
    fs.write(path, "{\"workers\": \"many\"}")
    bad = defaults()
    print(load(path, &bad), bad.workers)
    fs.remove(path)
```

```output
loaded /tmp/tern_json_config.json
shop 1 false 10.0.0.2 {"max_body_mb": 16}
{"name":"shop","workers":1,"debug":true,"servers":[{"host":"10.0.0.2","port":9000}],"limits":{"max_body_mb":16}}
config is not valid JSON for Config; using defaults 4
```
