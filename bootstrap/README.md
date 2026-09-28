# bootstrap/

`ternc.c` is the Tern compiler (`compiler/main.tn`) translated to C by `tern emit`, with the
runtime inlined. It is "stage 0": a checkout with no `tern` binary builds it with any C compiler,
and it then builds the real compiler from source (`./install.sh` does both).

```text
bootstrap/ternc.c  --cc-->  stage 0  --tern build compiler/main.tn-->  bin/tern
```

It only has to be able to compile the current `compiler/`, not match it, so it is regenerated
only when that stops being true: when the compiler starts using a language feature or builtin
that the seed doesn't know. Add the feature to the compiler first, rebuild `bin/tern`, then
use it in `compiler/` and regenerate:

```text
bin/tern emit compiler/main.tn > bootstrap/ternc.c
```

The test runner's `bootstrap` suite checks that stage 0 still builds the compiler, and that the
compiler reaches a fixed point (it builds itself into a compiler that emits the same C).
