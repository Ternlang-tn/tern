# Generics, Option/Result, and `?`

Status: design, to be implemented in the self-hosted compiler after the Python compiler is
removed. Owner: LANGUAGE. Related: tuples (item 4), structural `==` and hashing (item 7),
and move-on-last-use plus unwind cleanup (item 8), all of which this builds on.

**Goals.** Generic functions, structs and enums; `Option[T]` and `Result[T, E]` in the
prelude; a `?` operator. Generated C is as fast as hand-written code, which means
monomorphization, like C++ templates or Rust. Error messages name the generic and the
instantiation. No traits and no runtime type information; a few built-in constraints only.

## 1. Syntax

```tern
fn first[T](xs: [T]) T:                    # type parameters in [ ] after the name
    return xs[0]

fn largest[T: Ord](xs: [T]) T:            # a built-in constraint
    best = xs[0]
    for x in xs:
        if x > best:
            best = x
    return best

fn count_by[K: Hash, V](xs: [V], key: fn(V) K) {K: int}:
    out: {K: int} = {}
    for x in xs:
        k = key(x)
        out[k] = out.get(k, 0) + 1
    return out

struct Pair[A, B]:
    left: A
    right: B

enum Tree[T]:                              # recursive generic enums are boxed as today
    Leaf
    Node(l: Tree[T], v: T, r: Tree[T])

fn main():
    print(first([3, 1]), largest(["b", "a"]), first[str]([]))  # explicit: f[T](...)
    p = Pair(1, "one")                      # Pair[int, str], inferred from the fields
    q: Pair[int, [str]] = Pair(2, [])      # the expected type fills in [str]
    t = Tree[int].Leaf                      # explicit arguments on an enum
```

- Type parameters are names, capitalized by convention. A parameter that has the same name as
  a real type visible in the module is an error ("`T` is already a type; name the parameter
  something else"). Parameters are visible in the whole declaration: parameter and return
  types, the body's annotations, and lambdas and nested functions inside it.
- A generic type always needs its arguments in type position: a bare `Pair` is an error
  ("`Pair` needs type arguments: `Pair[int, str]`").
- Explicit arguments at a call site are `f[int, str](...)`, `Pair[int, str](...)`, and
  `Tree[int].Leaf`. The parser already reads `name[x]` as an index. The module resolver knows
  which names are generic, so it turns `index(name f, ...)` into a type application and
  converts the bracket contents from expressions into types. Those contents can be names,
  `mod.Name`, `[T]`, `{K: V}`, tuples, and nested applications. Function types can't appear
  there; give the variable a type instead. The parser's postfix `[` accepts a comma list
  (`f[int, str]`), which is only valid as type arguments.
- Grammar additions:
  `fn NAME [ "[" tparam { "," tparam } "]" ] "(" ...`,
  `tparam = NAME [ ":" constraint { "+" constraint } ]`,
  `struct NAME [ "[" NAME { "," NAME } "]" ] ":"`, the same for `enum`, and
  `type = ... | NAME [ "." NAME ] "[" type { "," type } "]"`.

## 2. Representation

- Types stay strings. An applied generic type is `Pair[int,str]` (qualified:
  `util.Pair[int,str]`), in the same shape as the existing handle types `chan[int]`.
  `is_handle` keeps checking its three names first. Two new helpers: `generic_base(t)` gives
  `Pair`, and `generic_args(t)` gives `["int", "str"]`, split with `split_top`.
- A template is a `TypeDecl` or `Func` with `tparams: [str]` and `constraints: [str]`
  (a `Func` field `tparams`, empty for ordinary functions). Templates are never checked
  directly, and they never reach the code generator.
- An instance is an ordinary `TypeDecl` or `Func` named by the template name plus the
  arguments: `Pair[int,str]`, `first[int]`, `util.first[util.Point]`. Its body is a deep copy
  of the template's with the parameters substituted in every type position. Those positions
  are parameter and return types, `Decl` annotations, lambda parameters, nested `fn`
  signatures, explicit type arguments inside the body, `New` struct names, and `Variant`
  enum names.
- Substitution works on type strings: tokenize the identifiers, including dotted ones, and
  replace a whole token that equals a parameter. `util.T` is never touched, only `T`.
- C names use `mangle`: `Pair[int,str]` becomes `SPair__Gi_s_E_t`, and the function
  `first[int]` becomes `tn_first__Gi_E` (`__G` opens the argument list, `_E` closes it, and
  arguments are separated by `_`). Arguments are mangled recursively, so nested applications
  stay unambiguous.

## 3. Monomorphization

- The checker keeps a worklist. When it checks a call to a generic function, it infers the
  arguments (§4), then creates or reuses the instance `f[args]` and appends it to `c.fns`.
  The instance is checked when the worklist reaches it, with the same `check_fn` as any
  function, so empty-collection inference, moves, races and exclusivity all work unchanged.
- `note_type` sees an applied type such as `Pair[int,str]` and creates the struct or enum
  instance on demand. It registers the name before it notes the fields, so recursive types
  terminate. It then runs the boxing analysis (`box_recursive_enums`) and the cycle check
  again for the new instance.
- Instances are created in a deterministic order (first use, in checking order), so the
  C output is stable.
- Constraints are checked when the instance is created (§5). Everything else in the body is
  checked per instance, like a C++ template. An error inside an instance gets a suffix on
  its message: `` `<` needs numbers or strings, not Point (in `largest[Point]`, from line 12) ``.
  The line is the one in the generic body. If two instantiations report the same message,
  both are kept, because their suffixes differ.
- An uninstantiated template gets only a signature check: its types exist, and the
  parameters are used consistently. That keeps errors in unused generic code from hiding
  until someone calls it.
- Code generation doesn't change. Instances are ordinary functions and types, so they get
  `_u` variants, static uniqueness, length hoisting and the other optimizations, and
  `pr_`, `rt_`, `rl_` and JSON helpers per concrete type. **An instance runs exactly like
  the function written by hand for that type.** The benchmark in `bench/generics/` must show
  that: a generic binary heap and a generic merge sort against Rust and against a
  hand-specialized Tern version.

## 4. Inference

At a call `f(a1, ..., an)` of `fn f[T1..Tk](p1: P1, ..., pn: Pn) R`:

1. Check each argument that isn't a lambda or an empty `[]`/`{}` literal without an expected
   type. If `Pi` has no type parameters, use it as the expected type. Unify `Pi` with the
   argument's type. `unify(pattern, t)` walks both type strings structurally
   (`[P]`/`[t]`, `{K:V}`, `(A,B)`, `fn(..)R`, `G[..]`), binding a parameter the first time
   and comparing on later occurrences.
2. If `R` still mentions unbound parameters and the call has an expected type (a typed
   declaration, an assignment target, a `return`, a parameter of an outer call), unify `R`
   with it.
3. Check the lambdas and the empty literals with their parameter types substituted. A
   lambda's result type can bind the remaining parameters, as with `fn(V) K` in `count_by`.
4. A parameter that is still unbound is an error: "can't tell what `T` is in this call to
   `first`; write it: `first[int](...)`". Conflicting bindings are an error too: "`T` is
   int from argument 1 but str from argument 2".

Checking an argument twice (once to infer, once in `check_args`) must not report its errors
twice. Either the inference pass keeps the checked argument and `check_args` reuses it (in
the self-hosted checker, which returns new nodes, this is natural), or errors are
deduplicated as they are today.

Constructors infer the same way. `Pair(1, "a")` unifies the field types. `Some(3)` gives
`Option[int]`. `None` and `Err(e)` need an expected type for the parameters their payload
doesn't fix: `x: Option[int] = None`, or `return None` in a function returning
`Option[int]`. Otherwise the error is "can't tell what kind of `None` this is; give it a
type, e.g. `x: Option[int] = None`".

## 5. Constraints

There are three built-in constraints and no user-defined traits (for now):

| Constraint | Holds for | Enables |
|---|---|---|
| `Eq` | every type except functions, handles, and `ptr` | `==`, `!=`, `in` on arrays |
| `Ord` | `int`, `float`, `str` | `<`, `<=`, `>`, `>=`, `sort_by(fn(x) x)`, `min`, `max` |
| `Hash` | `int`, `str`, `bool`, enums, and structs/tuples of `Hash` fields | map keys `{T: V}` |

- They are checked at instantiation, and the error points at the call: "`largest[Point]`:
  `T` must be Ord (int, float, or str), and Point isn't". For `T: Ord + Hash`, both must hold.
- Without a constraint, the operation is still allowed and gets checked per instance.
  Constraints exist for earlier, clearer errors and as documentation. The standard library
  writes them everywhere.
- Behavior that doesn't fit a constraint is passed as a function value, as today:
  `fn sort_with[T](xs: [T], less: fn(T, T) bool) [T]`.
- `Eq` and `Hash` depend on item 7: `==` and hashing generated per type (`eq_<m>`,
  `hash_<m>`). That is also what lets maps be keyed by structs, enums, tuples and bools.

## 6. Option, Result, and `?`

A prelude module, `std/prelude.tn` (later `library/std/prelude.tn`), is imported
implicitly by every module. Its names are unqualified, and the module's own definitions
shadow them:

```tern
enum Option[T]:
    Some(value: T)
    None

enum Result[T, E]:
    Ok(value: T)
    Err(error: E)

fn unwrap_or[T](o: Option[T], default: T) T       # also for Result
fn unwrap[T](o: Option[T]) T                        # runtime error on None / Err
fn expect[T](o: Option[T], msg: str) T
fn is_some[T](o: Option[T]) bool                    # is_none, is_ok, is_err
fn ok[T, E](r: Result[T, E]) Option[T]
```

- `Some(x)`, `None`, `Ok(x)` and `Err(e)` work bare as expressions, and bare in `match`
  patterns (they already do for any enum). `Option.None` also works.
- **Testing and binding: `is`.** `x is Pattern` is a bool expression. When it is the
  condition of an `if`, `elif` or `while`, or the left side of `and`, the pattern's bindings
  are in scope in the guarded block and on the right of `and`:

  ```tern
  if parse_port(s) is Some(p) and p > 1024:
      serve(p)
  while queue.pop_front() is Some(job):
      run(job)
  ```

  `is` works on every enum, not only Option. It sits at comparison precedence. A binding
  pattern used anywhere else (`b = x is Some(v)`) is an error: "`is Some(v)` binds `v`, so
  use it as an `if`/`while` condition". There is no `if let`; one construct is enough.
- **`?`** is a postfix operator on an `Option[T]` or `Result[T, E]` value. On `Some(v)` or
  `Ok(v)` it gives `v`. On `None` or `Err(e)` it returns early from the enclosing function
  with `None` or `Err(e)`. The function must return `Option[U]` (for an Option operand) or
  `Result[U, E]` with the same `E` (for a Result operand); there is no error conversion. The
  errors are "`?` returns None early, so `parse` must return an Option (it returns int)"
  and "`?` would return Err(str), but `load` returns Result[Config, int]". `?` isn't allowed
  inside `parallel:`, because `return` isn't.
- The prelude can't use `?` or `is` in its own bodies until they exist; it uses `match`.
- Hints to change: "there is no Option/Result/None/Some" (hints.py/hints.tn tables, §0 and
  §19 of the reference) becomes the prelude's names. `unwrap`/`expect` stop being "don't
  exist" hints.

## 7. Values, copy-on-write, moves

- Generics add no new runtime model. `Pair[int,[str]]` is a plain C struct, and
  `Option[[int]]` is a tagged union holding a compressed array reference. Copying one
  retains its heap parts, exactly like a hand-written struct or enum.
- **Move checking must not depend on the instantiation.** Today `xs.push(x)` moves `x`
  only when `x` owns heap data (`owns_heap`), so `push(x); print(x)` would compile for
  `T = int` and fail for `T = str`. Rule: inside an instance, a variable whose declared type
  in the template mentions a type parameter counts as heap-owning for the move and `take`
  checks. The instance keeps a set of such "opaque" types. So the generic body is either
  valid for every `T` or for none. Code generation still uses the real type, so pushing an
  `int` stays a plain store.
- `?` and `is` bindings borrow from, or move out of, the tested value the same way a
  `match` arm's bindings do. `v = o?` moves the payload out of the temporary, and the
  early-return path releases every owned local just as `return` does. With item 8, the
  payload of a temporary that is the last use of a variable is moved without a retain.
- The move-on-last-use analysis (item 8) runs on instances. That is where it matters most:
  `fn push_all[T](xs: [T], ys: [T]) [T]: out = xs; ...; return out` must not copy `xs`
  when the caller's argument is dead afterwards.

## 8. Unwind cleanup (RUNTIME's spec)

- Instances are ordinary C functions with concrete types, so the cleanup rules apply
  unchanged: `TERN_DROPS(tern_ud_<m>, ...)` per concrete refcounted type (`<m>` is the
  instance's mangled name), `__attribute__((cleanup))` on owned locals, and `x = NULL`
  after each move.
- The `?` early return is a return path. It nulls the locals it moves out (the payload of
  `Err(e)` when it is rebuilt into the function's result), then returns.
- Option and Result values held in owned locals use `TERN_DROPS_VAL`, since they are
  by-value tagged unions.

## 9. Implementation order (self-hosted compiler only)

1. Tuples (item 4). Unification and several generic cases need `(A,B)` types.
2. Parser and AST: `tparams` on `Func` and `TypeDecl`, applied types in `parse_type`, and
   comma lists in postfix `[ ]`. AST dump tests.
3. Resolver: qualify type arguments, skip type parameters, and turn type applications in
   expressions into `targs`.
4. Checker: substitution, instance worklist, inference, error suffixes, opaque-type move
   rule. Run tests: generic fns, structs, recursive enum, cross-module generic, lambda
   inference. Reject tests: unbound `T`, conflicting `T`, bare `Pair`, errors inside an
   instance.
5. Constraints `Eq`, `Ord`, `Hash`, plus item 7's `eq_`/`hash_` generation and struct map keys.
6. Prelude: Option, Result, helpers; `is`; `?`. Docs: the reference's §0, a new section, §19
   and §20 (the helper names become reserved), grammar, hints.
7. `bench/generics/` (heap and sort, against Rust and hand-specialized Tern), with losses
   reported too.
