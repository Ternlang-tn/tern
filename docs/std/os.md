# os

The `os` module connects a program to the process that runs it: command-line arguments,
environment variables, the exit status, standard input and error, other programs, and
signals. This page covers each and the patterns for small command-line tools.

```tern
import os

fn main():
    args = os.args()
    print(len(args) >= 1)
    print(os.env("APP_GREETING", "hello"))
```

```output
true
hello
```

## args

```text
fn args() [str]
```

The command-line arguments. `args()[0]` is the program itself (the path it was started
with); the arguments you typed start at index 1. With `ternc run`, put the program's
arguments after `--`:

```sh
tern run wc.tn -- notes.txt todo.txt                 # args() == [<binary>, "notes.txt", "todo.txt"]
./wc notes.txt todo.txt                              # after `ternc build wc.tn -o wc`
```

Every call returns a fresh array; call it once and keep the result. Arguments are raw
strings: convert numbers with `to_int` / `to_float` and a default, and check `len` before
indexing, since reading past the end is a runtime error.

```tern
import os

fn main():
    args = os.args()
    count = 3
    if len(args) > 1:
        count = args[1].to_int(3)
    names = args[1..]                         # everything after the program name
    print(count, names)
```

```output
3 []
```

## env

```text
fn env(name: str, default: str) str
```

The value of the environment variable `name`, or `default` if it isn't set. A variable
that is set to the empty string returns `""`, not the default. Names are case-sensitive.
There is no way to set or list variables.

```tern
import os

fn main():
    port = os.env("PORT", "8080").to_int(8080)
    debug = os.env("APP_DEBUG", "0") == "1"
    print(port, debug, os.env("PATH", "") != "")
```

```output
8080 false true
```

## exit

```text
fn exit(code: int)
```

Ends the program at once with exit status `code`: `0` means success, anything else
failure. Standard output is flushed first, so everything already printed appears. Nothing
else runs afterwards: no code after the call, no other tasks. Operating systems keep only
the low 8 bits of the status, so use 0 to 125.

Returning from `main` exits with status 0, and a runtime error exits with status 2, so
`exit` is for reporting failure yourself, or for stopping early from deep inside the program.

```tern
import os

fn main():
    print("checking...")
    ok = true
    if ok:
        os.exit(0)
    print("never printed")
```

```output
checking...
```

## eprint, read_line, read_all

```text
fn eprint(s: str)                    a line to stderr
fn read_line() str                   the next line of stdin, with its "\n" ("" at the end)
fn read_all() str                    the rest of stdin
```

Errors and progress go to stderr with `eprint`, so stdout stays clean for output that is
piped on. In a task, waiting for input parks only the task.

## run

```text
fn run(cmd: str, args: [str]) Output
fn run_input(cmd: str, args: [str], input: str) Output
```

Runs a program (found on `PATH`), waits for it, and returns its exit `status`, what it
printed on stdout (`out`) and on stderr (`err`). `run_input` also feeds it `input` on stdin.
A status of 128 + n means signal n ended it; -1 means it couldn't be started, and then `err`
says why. Arguments are passed as they are, with no shell in between (so no quoting or
injection issues); to use shell features, run `sh` with `-c`. In a task, the wait happens
on the blocking-thread pool, so other tasks keep running.

```tern
import os

fn main():
    r = os.run("sh", ["-c", "echo hi; echo oops >&2; exit 3"])
    print(r.status, r.out.trim(), r.err.trim())
    up = os.run_input("tr", ["a-z", "A-Z"], "shout")
    print(up.out)
    print(os.run("no-such-command", []).status)
```

```output
3 hi oops
SHOUT
-1
```

## wait_signal

```text
fn wait_signal() str
```

Waits for one of SIGINT (Ctrl-C), SIGTERM (what `kill` and container runtimes send),
SIGHUP, SIGUSR1 or SIGUSR2 and returns its name. The first call makes those signals
events for the program instead of ending it, so call it early (from a task) when you want
to clean up before exiting. Each signal goes to one waiter.

```tern check
import os
import task

fn on_signal():
    name = os.wait_signal()
    os.eprint("got " + name + ", saving state")
    os.exit(0)

fn main():
    task.spawn(fn() on_signal())
    # ... the program's work ...
```

`web.serve` handles SIGINT and SIGTERM itself: it stops accepting connections, lets the
requests in progress finish (up to `TERN_WEB_DRAIN_SEC` seconds, default 10), and returns.

## A complete example

A small command-line tool that counts lines, words, and bytes in the files it is given,
and exits with status 1 if any file can't be read (usage: `./wc file...`):

```tern check
import os
import fs

fn main():
    args = os.args()
    if len(args) < 2:
        print("usage: wc FILE...")
        os.exit(64)
    failed = false
    total_lines = 0
    for path in args[1..]:
        if not fs.exists(path):
            print(f"wc: {path}: no such file")
            failed = true
            continue
        text = fs.read(path)
        lines = len(text.split("\n")) - 1
        words = 0
        for w in text.replace("\n", " ").replace("\t", " ").split(" "):
            if w != "":
                words += 1
        total_lines += lines
        print(f"{lines} {words} {len(text)} {path}")
    if len(args) > 2:
        print(f"{total_lines} total")
    if failed:
        os.exit(1)
```
