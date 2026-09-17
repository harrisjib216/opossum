# opossum — remaining work, as a dependency graph

Measured against the tree, not aspirational. Every "missing" entry below was
reproduced by compiling a probe program; every "works" entry has a check in
`compiler/tests/run.sh`.

**Standing constraints**
- The language is finished first. The real kernel is the **very last** step.
- The end state is **C-free**: no clang, no `as`, no `ld`, no libc, and
  eventually no `compiler/src/*.c`.
- `assembler.opo` composes instruction fields with `*`/`+` and masks with a
  positive modulo, because it was written before the self-hosted backend had
  bitwise operators. F11 has since landed, so that code *can* now be simplified.
- ~~**Only one compile may run on the machine at a time.**~~ *(lifted by F24:
  the driver's intermediates are `$TMPDIR/opo_gen_<pid>.*` and the test suite
  works in a per-run `/tmp/opo_test_$$` directory. Two full test runs in
  parallel both finish green. Use `OPO_TMP_PREFIX` when you need to read back
  the emitted C/assembly; give it a unique value per caller.)*

---

## Tier 0 — foundations (unblock the most downstream work)

### F1. Slices & arrays — **done** (bootstrap compiler)
`[N]T` value arrays, `[]T` slices (ptr+len), `a[lo..<hi]` / `a[lo..=hi]`
sub-slices over the same backing store, `.len`, indexing, element writes
through a slice, and passing a sub-slice as a `[]T` argument. Both the C
backend and `opo native` implement it and are asserted byte-identical in
`compiler/tests/run.sh`.
Still open: `opo native` cannot slice a string (`s[0..<5]` is C-backend only),
and native slices are limited to 8-byte scalar/string elements (no slices of
structs, which the C backend does support). The self-hosted backend got arrays
and slices in `cd6d32f` (see F23).
Blocks: F2, F4, F13, F16, the allocator, the kernel.

### F2. Pointers & MMIO  *(done in the C backend)*
Pointer-typed locals (`*T`, `*const T`, `*volatile T`, `[*]T`), `&x`, deref
read and write, pointer params, and the intrinsics `ptrFromInt` / `intFromPtr`
/ `volatileLoad` / `volatileStore` / `fence` / `bitCast`. Volatile accesses go
through a volatile-qualified lvalue so the optimizer cannot drop them.

Landing this needed a parser fix that changes the whole language: **a newline
now ends a statement** (§2), which was specified but never implemented. Before,
an operator starting a line was folded into the previous expression, so
`*p = 9` parsed as a multiply. Operators at the *end* of a line still continue.

**Still open:** the native backend has none of this, so it is C-backend only.
Blocks: F4, F13, the kernel.

### F3. Numeric correctness
- ~~`1_000_000`, `0o755`, `0b1010` lex but emit **invalid C**.~~ *(done: separators
  are stripped and 0o/0b are rewritten to their value in all four backends —
  C, native aarch64, and the two self-hosted ones.)*
- `u8`/`i16`/`u32` are accepted but not enforced — `let c: i16 = 300` compiles.
- Overflow **wraps silently**; the spec says it traps in debug.
- `+%` / `-%` / `*%` and `wrapTruncate` do not exist.
Blocks: F12.

---

## Tier 1 — independent features (parallel-safe once Tier 0 lands)

### F4. Attributes & `packed struct`  *(needs F2)*
`@naked`, `@interrupt`, `@export`, `@align`, `@extern`, `@section`,
`@noreturn`, `@inline`, and `packed struct` bit layout. This is the §15 kernel
toolbox — none of it reaches codegen today.
Blocks: the kernel.

### F5. Inline `asm`
Parses; codegen rejects. Needs the `asm volatile ("…", out: T)` operand form.
Blocks: the kernel.

### F6. `union` codegen
Parses and passes sema; no codegen.

### F7. Generic free functions  *(done)*
`func maxOf<T>(a: T, b: T) -> T` is monomorphized: `mono.c` infers each type
variable from the argument types at the call site and emits one concrete copy
per instantiation (`maxOf_i64`, `firstOf_string`, …), in both backends.
Inference covers literals, annotated `let`s, parameters, binary/unary
expressions, struct and array literals, and the return type of a call (including
a nested call to another generic function). Calls inside struct methods and
inside other specializations are specialized too. What it still can't infer: a
type variable that appears *only* in the return type (`func make<T>() -> T`),
and a type variable reachable only through a struct field or a method-call
result. Those still emit an undefined symbol at link time.
See `examples/generics.opo`.

### F8. `Map<K, V>`
Currently string→string only; `Map<string, i64>` generates invalid C. Needs a
real generic map plus `.keys()` and for-in iteration.

### F9. Struct equality  *(done for value structs)*
`a == b` / `a != b` on two struct values compare field by field: strings by
content, floats by value, recursing into nested struct fields (C backend).
A struct holding a `List`/`Map`/slice/pointer has no structural equality and
sema rejects the comparison (E0014) rather than guessing.
Still missing: the native backend gives every field one 8-byte slot, so it
rejects nested-struct fields and non-local operands (struct literals, call
results) with a diagnostic; and `selfhost/codegen_arm.opo` has no struct
equality at all.

### F10. Dynamic dispatch
Static protocol calls work. `[]Shape` / `List<Shape>` existentials do not —
needs a vtable or fat-pointer representation.

### ~~F11. Bitwise operators in the native backend~~  *(done — 161e9bc)*
`& | ^ << >>`, unary `~` and the compound assigns, in both native backends.
`>>` is arithmetic, matching the C backend's `long long` semantics.

### F12. Contracts & refinement types  *(needs F3)*
`ensures` is parsed and dropped: `half(7)` with `ensures result * 2 == a`
returns 3 and does not trap. (`requires` **does** trap — verified.)
Refinement types in SYNTAX.md §17 are the `NonZero` pattern — a struct whose
only constructor is a `pub func from(...) -> T?` — which needs module-private
fields to forbid a struct literal from outside the module. There is no
`type X = T where …` syntax in the spec; do not add one.

---

## Tier 2 — C-independence (the actual goal)

### F13. Syscall runtime + hosted static ELF  *(needs F1, F2)*
An opossum allocator, formatter, and string runtime over `svc #0`
(write/exit/mmap/openat/close), so hosted programs link through
`assembler.opo` + `elf.opo` with no clang and no libc. This is what finishes
C-independence, and it doubles as a hosted Linux/aarch64 target.

### F14. Mach-O executable emitter  *(alternative to F13 on macOS)*
`obj` emitter exists; needs LC_MAIN, dyld stubs or full static, and ad-hoc
code signing. Only needed if hosted macOS binaries must stay native.

### F15. Concurrency (§16)  *(needs F13)*
`go`, `Channel<T>(buffer:)`, `<-` send/recv, `select`, and a scheduler
multiplexing tasks onto threads. Largest single feature; nothing else depends
on it. **Open spec question first**: channel direction types and full `select`
semantics (§20).

### F16. Stdlib  *(needs F1)*
`std/` contains exactly one file, `math.opo`. Spec references `std.sync`
(Mutex, Atomic), `std.unicode`, net, json. String methods stop at
`split`/`trim`/`indexOf`/`startsWith`/`contains`/`toInt` — no case ops, no
unicode, no grapheme clusters.

### F17. `opo fuzz`
`fuzz` parses; there is no runner, and a fuzz-only file fails to link.

### F18. Drop the C bootstrap  *(needs F13 or F14)*
Check in a prebuilt stage1 so a cold clone never invokes a C compiler.

### F19. Delete `compiler/src/*.c`  *(needs F18 and full parity)*
12,388 lines. Blocked because the C backend is still the **test oracle** —
every self-hosted check asserts equality against `opo run`. The self-hosted
path has to stand alone first.

---

## Tier 2b — correctness debt (found by verification, 2026-09-07)

These were surfaced by an adversarial verify pass rather than by a feature
request. The first two are the project's characteristic failure mode — a wrong
answer with no diagnostic — so they outrank new features.

### F20. Bounds checking  *(done in the C backend; native still unchecked)*
`arr[i]`, `list[i]` and sub-slices `arr[lo..<hi]` / `arr[lo..=hi]` are checked
in the C backend and trap with the index and the length. Runtime helpers
`opo_idx_chk` / `opo_slice_chk` in `src/codegen.c`, wired into `OPO_AT`,
`OPO_LIST_AT` and the ND_RANGE sub-slice path.

**Still unchecked: `opo native`.** `arr[1..<99]` on a 3-element array still
prints `98` there — the native backend computes slice bounds inline in
`src/aarch64.c` with no length available at the index site. Same for
`selfhost/codegen_arm.opo`. Until that lands, the memory-safety guarantee holds
only on the C path.

Turning the check on immediately exposed two latent bugs that had been passing
on undefined behaviour, which is the whole argument for it:
- `selfhost/parser.opo`'s `kid()` / `kidCount()` did not guard `i < 0`, while
  `kid()` *returns* -1 and callers chain it — so `nodes[-1]` was routine.
- the "if/else, while, for" test called `q.program()` **twice**; the second call
  re-parses from an exhausted cursor and yields an empty root, so the test was
  steering off `kidCount(-1)` reading heap metadata. It passed by luck.

### ~~F21. bool-returning calls print as `1`/`0` natively~~  *(done — e611814)*

### ~~F22. C-vs-native surface mismatches~~  *(done — 42e1077)*
Bare `print`/`println` without a `Context` and struct-literal re-assignment
now work in both backends.

### F25. Comma-separated struct fields create a phantom field
In the self-hosted parser, `struct P { x: i64, y: i64 }` on one line records
**three** fields: the struct mallocs 24 bytes and puts `y` at offset 16 instead
of 8. Newline-separated fields are correct. Silent — no diagnostic, just a
wrong layout. Found while implementing self-hosted struct equality.

### F23. Port F1/F7/F9 to the self-hosted compiler  *(blocks F19)*
**Done so far:** arrays and slices (literals, `[]T`/`[N]T` locals and params,
indexing, `.len`, for-in, sub-slicing `a[lo..<hi]` / `a[lo..=hi]`), bounds
checks in the List accessors, and field-wise struct equality. Each is asserted
against the C backend, and the fixpoint holds throughout.

Arrays lower onto the **List runtime** rather than getting a separate
`{ptr,len}` representation, which reuses machinery that already worked. The
tradeoff: they are heap-backed, not inline value types as §11d says, and a
sub-slice **copies** where the C backend shares the backing store — so writes
through a sub-slice do not propagate back. Reads match.

**Still open:** generic free functions (needs monomorphization on the
self-hosted path — `maxOf(3, 9)` prints `1024`), and pointers/MMIO
(`bump(&x)` silently leaves `x` unchanged).

### F24. Unique temp paths — **done**
Every intermediate `src/main.c` writes (generated C, generated assembly, our own
object, and the throwaway `run`/`native`/`obj`/`test` binaries) now lives at
`$TMPDIR/opo_gen_<pid>.<ext>` and is removed once the compile succeeds. Set
`OPO_TMP_PREFIX=<p>` to pin them to `<p>.c` / `<p>.s` / `<p>.o` and keep them —
that is how `tests/run.sh` inspects what a backend emitted. The suite also puts
its own scratch files in a per-run `/tmp/opo_test_$$` directory, so two full
test runs execute at the same time and both finish green.

---

## Tier 2c — audit of 2026-09-16

Every entry was reproduced with a probe program under `opo run` (C), `opo
native` and the self-hosted backend. Suite baseline at the time: 198 checks.

### F26. Silent wrong answers
| Program | Result |
|---|---|
| enum `switch` missing an arm, no `else`, called with the missing variant | C and native run the wrong arm (`blue` → `"green"`); self-hosted prints nothing. No exhaustiveness error |
| field default `height: f64 = 2.0`, then `Rect{ width: 3.0 }` | default ignored: area `0` (C, self-hosted), `9.0359e-314` (native) |
| `'\u{1F600}'` | evaluates to `117` (`u`) in C and self-hosted |
| `let a: u64 = 0`, `a - 1`, `a - 1 > 5` | prints `-1`; comparison `false` |
| `10 / d` with `d == 0` | no trap: C `-1`, native `0` |
| `i32` max `+ 1` | C wraps to -2147483648, native 2147483648; no trap |
| `i32(5000000000)` | `705032704`, no trap (spec: checked narrowing) |
| `let c: i16 = 300`; `u8` 255 + 1 | accepted; 300 and 256 |
| `+%` | accepted, behaves like `+`; `wrapTruncate` unsupported |
| `packed struct` of 64 bits | `sizeOf` 24; `@export`/`@inline`/`@noreturn` accepted and ignored |
| import of a non-`pub` function | allowed |
| `self: *T` method called on a `let` | mutates it; spec says compile error |
| top-level `var` mutated by a function | self-hosted prints 0 after two increments; C emits `static const` (clang error) |
| `arr[1..<99]` on 3 elements | native still yields len 98 (F20) |
| `struct P { x: i64, y: i64 }` | self-hosted mallocs 24 bytes (F25) |

### F27. Spec surface missing (C backend)
Parse errors: labeled `break :outer` / `continue :outer`; `loop` as an
expression with `break value`; `List<List<i64>>` (`>>` not split).
Rejected or broken: default and named arguments (invalid C); `func(A) -> R`
parameter/return/let types; brace-body lambdas (sema E0006); `for c in string`;
`import std.math` and `import … as m`; `*Node?` assigned `null`; indexing a
top-level `const` array; `var buf: [8]u8` without initializer then indexed;
method calls on a `<T: Protocol>` value; `ctx.clock`, `ctx.rand`, `fs.create`,
`File.writeAll`/`close`, `Context.forTest`; `let r = <- ch` without annotation;
property tests `test … forall (xs: []T)` (invalid C). Tooling:
`--diagnostics=json`, fix-its, `opo query`, `opo fuzz` do not exist. Memory:
strings are never freed — 2M iterations of `split`/`trim` peak at 387 MB.
`opo native` does not resolve imports (`stdlib.opo` → `_clampI` undefined).

### F28. Self-hosted backend parity and diagnostics  *(blocks F19)*
Output matches `opo run` on only 8 of 21 examples (hello fib rect colors
optionals errors defer geometry). `generics.opo` segfaults; `typesvalues.opo`
prints nothing and exits 0; the other 11 fail to assemble or link (duplicate
`_area` for `extend`, undefined `_assert`, `_Channel`, `_FileSystem_readAll`,
`_Allocator_alloc`, `_string_toInt`, `_sizeOf`, no `_main` for test-only files).
Worse, it **never reports an unsupported construct**: pointers, unions and
generic functions over a generic struct compile to empty or wrong programs with
exit 0. `opo native` at least reports E9001.

---

## Tier 3 — toolchain polish (not on the critical path)

- Fix-its and machine-readable diagnostics (only `E0011`-style codes today).
- Compiler-as-library / query API.
- **No optimizer at all** — codegen is a stack machine with no register
  allocation.
- No DWARF, so no debugger.
- No incremental compilation, no package manager, no module layout decision.
- Targets: aarch64 only. No x86-64, no RISC-V.

---

## Tier 4 — the OS

**Last.** Everything today is `examples/kernel/{hello_bare,uart,boot}.opo`.

---

## Open spec decisions (§20)

Two now block real work:
- **Channel direction types + `select` semantics** → blocks F15.
- **Module/package layout** (`mod.opo` vs a manifest) → blocks a package manager.

The rest (grapheme API, how far to push contract proving, the `format`
mini-language, capability granularity, operator overloading) are not blocking.

---

## Working rules for any agent picking this up

1. One feature per change. Land it green before starting the next.
2. `sh compiler/build.sh` then `sh compiler/tests/run.sh` — **198 checks** as of
   `33674cc`. Never commit red. Measure the baseline yourself before starting;
   this number moves every session and a stale one wastes a whole run.
   The full suite takes about **2.5 minutes**. Run it in the FOREGROUND and wait.
   Do not background it and poll its output file — two agents have been killed
   for "no progress" doing exactly that, and neither failure was a real defect.
3. Add a unit test *and* a native compile-and-run check per capability.
4. `tests/run.sh` runs under `set -e`: a `$(… | grep -c …)` that matches zero
   times aborts the suite silently. Guard those.
5. The C backend is the correctness oracle. Nearly every bug in this project
   has been a **silent wrong answer**, not a crash — diff against `opo run`
   rather than eyeballing output. When you land a feature, also check what the
   *baseline* did: F9 and F3 were both hiding silent wrong answers (native
   reported unequal structs as equal; `0o755` and `0b1010` compiled to 0).
6. Concurrent compiles and suite runs are safe (F24), but never build or test a
   working tree another agent is editing — use your own `git worktree`.
7. Commit messages: no `Co-Authored-By` line.
