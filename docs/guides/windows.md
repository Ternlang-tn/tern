# Windows

`tern build app.tn --target windows` makes `app.exe`: one 64-bit file that needs nothing
installed, with tasks, the HTTP server and client, TLS, SQLite and subprocesses as on Linux
and macOS. This guide covers installing, what to know about paths, processes and signals
there, and what is missing.

You can build it from macOS or Linux, or on Windows itself.

> New: Tern's own tests run on Windows Server 2022, but few people have used it there yet.
> Please report what breaks.

## Tern on Windows

In PowerShell:

```powershell
irm https://ternlang.dev/install.ps1 | iex
```

That puts Tern and the C compiler it uses (a pinned
[llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases), a 190 MB download) in
`%LOCALAPPDATA%\tern` and `tern` on your `PATH`, without administrator rights. Run it again to
update. To uninstall, delete that directory and its entry in `PATH`.

Everything works as in the [tour](../tour/01-getting-started.md): `run`, `build`, `test`, `check`,
`fmt`, `new`, `get`, `repl` and the language server. `tern get` and `import tls` need
[Git](https://git-scm.com/downloads/win). Source files may have either kind of line ending;
`tern fmt` writes `\n`. The build cache is in `%LOCALAPPDATA%\tern\cache`.

## Building for Windows from macOS or Linux

Unpack [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases) for your machine (the `ucrt`
archive), then put its `bin` directory on `PATH` or point `LLVM_MINGW_PATH` at the directory you
unpacked.

```sh
export LLVM_MINGW_PATH=$HOME/llvm-mingw
tern build app.tn --target windows -o app.exe
tern run app.tn --target windows              # through Wine, if it's installed
tern build lib.tn --shared --target windows   # a DLL and its C header
```

`import tls` and `import sqlite` each compile a pinned library (aws-lc, SQLite) into the build
cache the first time, on Windows too. That needs the network and takes from a few seconds to a
couple of minutes.

Programs need Windows 10 or later on x86-64 (on Arm, Windows runs them through its emulation).

## Paths

Every function takes `/` and `\`, and gives back `/`: `fs.temp_dir`, `os.cwd` and the like
return `C:/Users/...`. Windows' own calls accept that. The [path](../std/path.md) module knows
drives and network shares:

```tern
import os
import path

fn main():
    if os.name() == "windows":
        print(path.join("C:\\data", "..\\logs"), path.is_abs("D:/x"))     # C:/logs true
    print(path.join("data", "../logs"))
```
```output
logs
```

Names are UTF-8, and paths may be longer than 260 characters. Text files are read and written
byte for byte: no `\n` is turned into `\r\n`. `fs.chmod` can only make a file read-only or
writable.

## Processes and signals

`os.run` and `os.spawn` start programs, not shell commands, and quote each argument so that the
program reads it back unchanged. `.bat` and `.cmd` files have quoting rules of their own; don't
pass them text you don't trust.

| | On Windows |
|---|---|
| `os.wait_signal()`, `roost.serve` stopping | `SIGINT` for Ctrl-C and Ctrl-Break; `SIGTERM` when the console closes, or the user logs off or shuts down (Windows allows a few seconds) |
| `p.kill(15)`, `p.kill(2)` | a Ctrl-Break for the child and what it started: it can finish its work. Ends them at once if they aren't on this program's console |
| `p.kill(9)`, other signals | ends the child and what it started |

An exit status is a program's own; one ended by a signal gives 128 + the signal, as elsewhere.

## TLS

Trusted roots come from Windows' certificate store. `SSL_CERT_FILE` and `tls.trust` work as
[elsewhere](../std/tls.md). aws-lc is built without its assembly here, so bulk encryption is
several times slower than on Linux; put a proxy in front of a busy HTTPS server.

## What's missing

- An Arm64 target.
- `tern x`, the tasks for working on Tern itself, needs a `sh` on `PATH` (Git for Windows has one).
- Running as a Windows service (`os.wait_signal` doesn't see the service manager's stop).
- `pg` and `redis` over a Unix socket: use TCP.
- The server of the `ternq` package: it runs on Linux and macOS only.
