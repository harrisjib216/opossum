# opossum — remaining work, as a dependency graph

Measured against the tree, not aspirational. Every "missing" entry below was
reproduced by compiling a probe program; every "works" entry has a check in
`compiler/tests/run.sh`.

**Standing constraints**
- The language is finished first. The real kernel is the **very last** step.
- The end state is **C-free**: no clang, no `as`, no `ld`, no libc, and
  eventually no `compiler/src/*.c`.
- opossum has **no bitwise operators in the self-hosted backend** yet (F11);
  `assembler.opo` composes instruction fields with `*`/`+` and masks with a
  positive modulo. Closing F11 lets that code simplify.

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

### F2. Pointers & MMIO
`*const T`, `*volatile T`, `[*]u8` many-item pointers, deref `*p`,
`volatileLoad`/`volatileStore`/`fence`, `ptrFromInt`/`intFromPtr`, `bitCast`.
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

### F11. Bitwise operators in the native backend
`& | ^ << >>` work in the C backend, are in the spec, and are **rejected by
`selfhost/codegen_arm.opo`**. Small, self-contained, and it lets
`assembler.opo` drop its modulo arithmetic.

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
2. `sh compiler/build.sh` then `sh compiler/tests/run.sh` — **145 checks** must
   all pass. Never commit red.
3. Add a unit test *and* a native compile-and-run check per capability.
4. `tests/run.sh` runs under `set -e`: a `$(… | grep -c …)` that matches zero
   times aborts the suite silently. Guard those.
5. The C backend is the correctness oracle. Nearly every bug in this project
   has been a **silent wrong answer**, not a crash — diff against `opo run`
   rather than eyeballing output.
6. Commit messages: no `Co-Authored-By` line.
