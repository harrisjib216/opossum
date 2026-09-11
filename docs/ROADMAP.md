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
Still open: the self-hosted backend (`selfhost/codegen_arm.opo`) has no array
or slice type at all (it only does *string* substrings), `opo native` is the
mirror image — it cannot slice a string (`s[0..<5]` is C-backend only),
and native slices are limited to 8-byte scalar/string elements (no slices of
structs, which the C backend does support).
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
`type Percent = i64 where 0 <= value && value <= 100` does not parse.
`ensures` is parsed and dropped. (`requires` **does** trap — verified.)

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

### F21. bool-returning calls print as `1`/`0` natively
`func eqi(a: i64, b: i64) -> bool { … }` then `format("{}", eqi(4,4))` gives
`true` under `opo run` and `1` under `opo native`. A bare `4 == 4` formats as
`true` in both, so it is specifically the call-return path losing the bool type
in `src/aarch64.c`. Unguarded by the suite.

### F22. C-vs-native surface mismatches
Both fail loudly, so low severity, but the backends disagree about what the
language *is*, and nothing pins it down:
- bare `print(…)` with `func main()` and no `Context` runs under `opo run`,
  fails at link natively (`Undefined symbols: _print`);
- re-assigning a struct literal (`var m = P{…}` then `m = P{…}`) works under
  `opo run`, rejected natively with E9001.
Decide which form is canonical, make both agree, add checks.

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
self-hosted path — currently prints garbage), and pointers/MMIO.
Slices+arrays, generic free functions and struct equality landed in the **C
bootstrap only**. `selfhost/codegen_arm.opo` has no array or slice type at all
(only string substrings via `_opo_str_slice`) and `selfhost/parser.opo` has no
range/index handling. The self-hosted compiler is now three features further
behind the bootstrap than when this roadmap was written — directly widening the
gap that blocks dropping the C compiler.

### F24. Unique temp paths — **done**
Every intermediate `src/main.c` writes (generated C, generated assembly, our own
object, and the throwaway `run`/`native`/`obj`/`test` binaries) now lives at
`$TMPDIR/opo_gen_<pid>.<ext>` and is removed once the compile succeeds. Set
`OPO_TMP_PREFIX=<p>` to pin them to `<p>.c` / `<p>.s` / `<p>.o` and keep them —
that is how `tests/run.sh` inspects what a backend emitted. The suite also puts
its own scratch files in a per-run `/tmp/opo_test_$$` directory, so two full
test runs execute at the same time and both finish green.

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
2. `sh compiler/build.sh` then `sh compiler/tests/run.sh` — **181 checks** as of
   `6498670`. Never commit red. Measure the baseline yourself before starting;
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
6. Never run a build or the suite while another compile is in flight — see the
   `/tmp` constraint at the top.
7. Commit messages: no `Co-Authored-By` line.
