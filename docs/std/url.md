# url

The `url` module parses, builds and resolves URLs and escapes their parts, by the rules of
Go's `net/url` (RFC 3986). Parsing gives a `Url` struct whose parts are decoded (the path,
user and fragment); the query stays as written until you ask for its pairs.

```tern
import url

fn main():
    u = url.parse("https://ada@example.com:8443/docs/a%20b?q=tern&tag=x&tag=y#intro").unwrap()
    print(u.scheme, u.user, u.host, u.port, u.path, u.raw_query, u.fragment)
    q = u.query()
    print(q.get("q"), q.get_all("tag"), q.has("page"))
    print(url.format(u))
    print(url.join("https://example.com/docs/guide/", "../api?v=2"))
```

```output
https ada example.com 8443 /docs/a b q=tern&tag=x&tag=y intro
tern ["x", "y"] false
https://ada@example.com:8443/docs/a%20b?q=tern&tag=x&tag=y#intro
Ok("https://example.com/docs/api?v=2")
```

## Functions

```text
fn parse(text: str) Result[Url, str]          a URL, absolute or relative
fn format(u: Url) str                         u as text, escaped where needed
fn resolve(base: Url, ref: Url) Url           ref resolved against base (RFC 3986 section 5)
fn join(base: str, ref: str) Result[str, str] the same for text: a link found on a page
fn host_port(u: Url) str                      "example.com:8443", "[::1]:80", "example.com"
fn request_uri(u: Url) str                    an HTTP request line's target: "/docs/a%20b?q=tern"
fn escaped_path(u: Url) str                   the path as format writes it
fn query(u: Url) Query                        the query's pairs (badly escaped ones are skipped)

fn parse_query(raw: str) Result[Query, str]   "a=1&b=x+y" as pairs
fn new_query() Query
fn get(q: Query, key: str) str                the first value ("" if absent)
fn get_all(q: Query, key: str) [str]          every value, in order
fn has(q: Query, key: str) bool
fn add(q: mut Query, key: str, value: str)    another pair
fn set(q: mut Query, key: str, value: str)    the only pair with this key
fn remove(q: mut Query, key: str)
fn encode_query(q: Query) str                 the pairs as a query, in order
fn query_string(pairs: {str: str}) str        a map as a query, keys sorted

fn query_escape(s: str) str                   for a query key or value: space is "+"
fn query_unescape(s: str) Result[str, str]
fn path_escape(s: str) str                    for one path segment: "/" is escaped too
fn path_unescape(s: str) Result[str, str]
```

## The parts

| Field | `https://ada:pw@example.com:8443/a%20b?q=1#top` |
|---|---|
| `scheme` | `"https"` (always lower case) |
| `user`, `password` | `"ada"`, `"pw"` (decoded) |
| `host` | `"example.com"` (an IPv6 address without its brackets: `"::1"`) |
| `port` | `8443` (`0` when the URL has none) |
| `path` | `"/a b"` (decoded) |
| `raw_query` | `"q=1"` (as written; `u.query()` decodes it) |
| `fragment` | `"top"` (decoded) |
| `opaque` | what follows `scheme:` when it is neither `//` nor a path: `mailto:ada@x.org` has `"ada@x.org"` |

`raw_path` and `raw_fragment` hold those parts as written when that isn't how `format` would
write them (`/a%2Fb` decodes to `/a/b`, but must go back out as `%2F`), and `force_query`,
`omit_host` remember a lone `?` and `scheme:/path` without `//`, so that `format(parse(s))`
gives `s` back for any URL Go's `url.Parse` accepts, apart from these: a port above 65535,
a `:` in a host outside brackets, and text before a `[` in the host are errors here, and an
empty or zero port (`x:/`, `x:0`), user (`@x`) or password (`u:@x`) is dropped.

To build a URL, parse its fixed part and set the rest; `format` escapes what needs it:

```tern
import url

fn main():
    u = url.parse("https://api.example.com").unwrap()
    u.path = "/v1/search results"
    q = url.new_query()
    q.add("q", "tern & go")
    q.add("page", "2")
    u.raw_query = url.encode_query(q)
    print(url.format(u))
```

```output
https://api.example.com/v1/search%20results?q=tern+%26+go&page=2
```

## Errors

```tern
import url

fn main():
    for s in ["http://x/%zz", "http://x:99999/", "http://[::1", "http://x\ny", "1http://x"]:
        print(url.parse(s))
```

```output
Err("url: invalid escape "%zz" in "http://x/%zz"")
Err("url: invalid port "99999" in "http://x:99999/"")
Err("url: missing "]" in host in "http://[::1"")
Err("url: invalid control character in "http://x\ny"")
Err("url: first path segment cannot contain a colon in "1http://x"")
```

## Resolving links

`resolve` and `join` follow RFC 3986 section 5, including its dot segments:

```tern
import url

fn main():
    base = "http://a/b/c/d;p?q"
    for r in ["g", "../g", "../../../g", "?y", "#s", "//g", "g;x=1/../y"]:
        print(r, url.join(base, r).unwrap_or(""))
```

```output
g http://a/b/c/g
../g http://a/b/g
../../../g http://a/g
?y http://a/b/c/d;p?y
#s http://a/b/c/d;p?q#s
//g http://g
g;x=1/../y http://a/b/c/y
```

## Queries

A `Query` keeps its pairs in the order given (`q.keys`, `q.vals`), and a key may repeat.
`parse_query` is an `Err` for a bad escape or a `;` (once a separator, and servers still
disagree on it), while `u.query()` skips such pairs, as a server reading a request would:

```tern
import url

fn main():
    print(url.parse_query("tag=a&tag=b&name=Ada+Lovelace&empty="))
    print(url.parse_query("a=1;b=2"))
    print(url.query_string({"q": "a&b", "lang": "en"}))
```

```output
Ok(url.Query{keys: ["tag", "tag", "name", "empty"], vals: ["a", "b", "Ada Lovelace", ""]})
Err("url: invalid ";" in query (use "&" between pairs)")
lang=en&q=a%26b
```

## Speed and memory

`bench/std` does the same work with Go's `net/url` and Rust's `url` crate (WHATWG URLs, which
also normalizes) on a million generated URLs with paths, queries, some escapes, ports, user
info and fragments:

| ns per URL | Tern | Go | Rust |
|---|---|---|---|
| `parse` | **227** | 299 | **227** |
| `format` | 91 | 154 | **25** |
| `resolve` + `format` | 206 | 501 | **119** |
| `query()`, every pair | **84** | 183 | 106 |
| `query_escape` + unescape | **67** | 185 | 256 |
| peak memory (1M parsed) | **455 MB** | 537 MB | 494 MB |

Rust's `Url` is the URL's text plus the positions of its parts, so writing one out is a
copy and `join` is a parse; a Tern `Url` is a struct of its parts, which you read and set as
fields. Escaping is C in the runtime, with a table per kind of part; a part with nothing to
change comes back without a copy. The answers agree with Go's on 200,000 random URL-like
strings, for every field, `format`, `resolve`, both escapes and unescapes, and
`parse_query`, except for the differences listed above.
