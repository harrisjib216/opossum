# opossum — remaining work, as a dependency graph

Measured against the tree, not aspirational. Re-audited on **2026-10-28**, against `main`
from `83adc1c` to `d98d69b` (712 checks): every entry was reproduced with a probe program
under each backend it names, and "covered" means `compiler/tests/run.sh` has a check for it.
The probes are short; each entry quotes enough of one to rebuild it.

**Backends**, as the entries use the words:
- **C**: `opo run` / `build` / `test`. Lowers to C and compiles it with clang. The
  correctness oracle.
- **native**: `opo native`. `src/aarch64.c` emits aarch64 assembly that clang assembles and
  links. `opo obj` (Mach-O object) and `opo elf` (bare-metal image) feed the same assembly
  through our own encoder in `src/macho.c` instead of an external assembler.
- **self-hosted**: the compiler written in opossum, `compiler/selfhost/*.opo`: a front end,
  `codegen.opo` (to C), `codegen_arm.opo` (to aarch64), `assembler.opo` and `elf.opo`. The C
  backend compiles it.

A **loud** failure is a diagnostic, an `error[E9001]` refusal, or a trap with a message. A
**silent** one is a wrong answer with exit 0 and no diagnostic. Loud is acceptable for
unfinished work; silent never is.

**Standing constraints**
- The language is finished first. The real kernel is the **very last** step.
- The end state is **C-free**: no clang, no `as`, no `ld`, no libc, and eventually no
  `compiler/src/*.c`.
- `assembler.opo` composes instruction fields with `*`/`+` and masks with a positive modulo,
  because it was written before the self-hosted backend had bitwise operators. F11 has since
  landed, so that code *can* now be simplified.

---

## Tier 0 — silent wrong answers (these outrank every feature)

Each of these makes a program that `opo check` calls "ok" print the wrong thing. None has a
check in `run.sh`. Several are in both backends, so the usual C-vs-native diff cannot see them:
a check has to assert the right answer.

### F29. Arguments, return values and struct-literal fields are not type-checked
Sema checks `let` and assignment (E0012) and literal ranges (E0044), but never compares an
argument, a `return` value or a struct-literal field against its declared type. §6's "no
implicit numeric coercion" holds inside a function and not across its boundary. Both backends:
- `func takes(x: i32)`, `takes(n)` with `n: i64 = 5000000000` → `705032704`
- `func takeu(x: u8)`, `takeu(m)` with `m: i64 = -1` → `255`; `S{ b: m }` with `b: u8` → `255`
- `func ret32(n: i64) -> i32 { return n }` → `705032704`
- an `f64` argument to an `i64` parameter truncates; a `bool` becomes `0`/`1`
- native only: a `string` passed to an `i64` parameter prints the pointer, and a struct `B`
  passed where `A` is expected prints raw float bits (C fails in clang).

### F30. Fixed arrays are aliased, not copied
§5 and §11d make `[N]T` a value type. In both backends `var ys = xs; ys[0] = 9` changes `xs`
too, and a by-value `[3]i64` parameter copied into a `var` writes through to the caller's
array. Struct copies are correct. `run.sh` only checks the copying of array *fields*.

### F31. Labels on enum-case payloads are not checked
Named and default arguments on functions and methods landed in 7c884e2 (see Done). The same
bug remains on enum cases: the parser discards the payload labels in the enum declaration, so
`Shape.rect(h: 4.0, w: 3.0)` for `rect(w: f64, h: f64)` binds by position and prints
`w=4 h=3` (C; native refuses the payload switch). Also left from that work, all loud: a named
argument on a receiver sema cannot type (a List element, a `for` variable over a List) is
E0050, and a short call there is E9001; an `x: T? = null` default is E9001 in C.

### F32. Codegen looks names up without their block scope
- Native: an inner `let x` overwrites the outer `x` (`if true { let x = 20 }` leaves the outer
  `x` at `20`), including inside a `for` body.
- C: the value is right but the type comes from the last declaration of the name, so an outer
  `string` shadowed by an inner `i64` prints a pointer as an integer, and the reverse
  segfaults.
- C: two lambdas with the same local name in sibling blocks, the first one capturing: the
  second call goes through the closure and prints `-6122643556727783411`. (90ed561 fixed the
  neighbouring case, a lambda reading a global instead of a same-named local.)

### F33. Untyped integer literals above the i64 range
`let big = 18446744073709551615` prints `-1` and `big > 0` is `false`;
`format("{}", 9223372036854775808)` prints i64 MIN. Both backends; with a `u64` annotation it
is right. Relatedly, untyped `1 << 63` is i64 MIN, so `u64(1 << 63)` traps although the value
fits, and `let y: u64 = 4611686018427387904 * 2` traps as an i64 overflow. Needs a spec answer
as much as a fix (see Open spec decisions).

### F34. A function can fall off its end
There is no missing-return check. `func f(n: i64) -> i64 { if n > 0 { return 1 } }` returns
garbage for `f(-3)` (C `8475408512`, native `0`). A body-less `func g(n: i64) -> i64` compiles
as an empty function, and so does a body-less `@extern func`, which should link to the external
symbol instead. A `-> never` function that returns lets its caller carry on.

### F35. A `switch` expression used as a value
- C formats every switch expression with `%s`, so int, bool and float arms segfault and
  `opo run` exits 1 with no output, losing earlier unflushed lines too.
- Native prints a pointer for string arms and `1` for bool arms.
- C refuses `let x = switch …` (E9001); native accepts it, with the same pointer for strings.

### F36. Stack frames over 504 bytes
`var a: [80]i64` in a function: `aarch64.c` emits `stp x29, x30, [sp, #-672]!`, outside the
instruction's range. clang rejects it under `opo native` (loud), but our encoder in
`src/macho.c` accepts it and encodes `[sp, #0x160]!`, +352 instead of −672. `opo obj`
binaries segfault, and **`opo elf` reports success** with an image that corrupts its caller's
stack. Both halves need fixing: a prologue that reaches any frame size, and an encoder that
refuses an immediate it cannot encode.

### F37. A function named like a built-in type is never called
`func byte(b: i64) -> i64 { return b * 2 }` passes `opo check`, and `byte(21)` prints `21` in
both backends: the call is taken as the `u8` conversion. The same holds for every built-in type
name. Declaring one should be an error.

### F38. `format()` results share eight static buffers
The C runtime formats into `static char pool[8][1024]` (`src/codegen.c`), and the self-hosted
backend does the same. A string held across eight later `format` calls is overwritten:
`let first = format("first={}", 1)`, eight more calls, then `println(first)` prints `tmp7`.
Every result is cut to 1,023 bytes. Native is worse: `let a = format("{}", "first")`,
`let b = format("{}", "second")` prints `second second`. The oracle has this bug, so no
parity check can find it, and the self-hosted compiler's own diagnostics are probably garbled
by it: unlocated duplicate E9001 lines on `kernel/uart.opo` (not traced).

### Silent cases inside other entries
Each is described under its own heading below.
- **F2**: in C, `*volatile T` locals lose `volatile`, so two MMIO stores fold into one at -O2.
  `volatileStore`/`volatileLoad` are always 64-bit, so a store to a `u32` clobbers the next
  element.
- **F4**: every attribute is accepted and ignored, unknown ones too. `packed struct` is not
  packed. `u10`-style widths are not range-checked natively.
- **F12**: native drops `requires`; `ensures` is dropped everywhere; §17's private field leaks
  through an `if let` binding and through zero-initialization.
- **F17**: `opo test` skips `fuzz` blocks without saying so.
- **F20**: native has no bounds checks at all; C does not check string indexing or slicing.
- **F21**: natively, a `bool` read from an array element or through `orelse` prints `1`/`0`.
- **F23/F28**: the self-hosted backend has no semantic layer and still compiles about two dozen
  probe shapes into wrong programs; `assembler.opo` and `elf.opo` exit 0 on failure.
- **Tier 3**: `ctx.<anything>` passes sema, and C prints `(null)` for `ctx.bogus`.

---

## Tier 1 — language surface

### F1. Slices & arrays — C done, native partial
C implements §11d except value semantics (F30) and string bounds (F20). Native: scalar, sized,
string and bool elements, sub-slices, `.len`, write-through, `[]T` parameters, and `[N]T`
locals of the declared length (4d4633e). Still E9001 natively: indexing or slicing a string,
and arrays or slices of structs. Self-hosted: arrays lower onto the List runtime, so they are
heap-backed and a sub-slice copies: a write through it is lost. Reads, `[N]T`, for-in and
`.len` match.
Blocks: F13, F16, the allocator, the kernel.

### F2. Pointers & MMIO — C partial, native open
C: typed pointer locals and parameters, `&x`, `*p` read and write, field writes through `*T`,
`ptrFromInt`/`intFromPtr`; a write through `*const` is E0002. Silent in C: `volatile` is
dropped from `*volatile T` locals, and the volatile intrinsics are always 64-bit (Tier 0). Loud
in C: an unannotated `let p = &x` emits invalid C; `[*]T` indexing is E9001; the spec's own
top-level `const UART0: *volatile u32 = ptrFromInt(…)` is E9001. Native: `&`, `*p` and
pointer parameters are E9001, and `ptrFromInt`/`intFromPtr`/`fence` are not recognised at all,
so they fail at link time with no diagnostic. Self-hosted: `*p` on a scalar pointer is E9001;
field writes through a `*Struct` parameter work.
Blocks: F4, F13, the kernel.

### F3. Numeric correctness — done, apart from F29 and F33
Both backends, all covered: sized and unsigned integers keep their width; a constant must fit
its type (E0044); mixed-type arithmetic and comparison are E0011; `+ - *` and unary `-` trap on
overflow and `+% -% *%` wrap; a zero divisor, `MIN / -1` and a shift count ≥ the width trap;
`T(x)` is checked (`value does not fit in T at file:line:col`) for integer and float sources,
NaN and inf included; `wrapTruncate(T, x)` keeps the low bits; `i128`, `u128` and `f16` are
refused rather than guessed.
Still open: F29 (no checks at call boundaries), F33 (untyped literals past i64), arbitrary
widths `u3`/`u10`/`u52` (E9001 in C, unchecked natively), and `<<` shifting set bits out
(`u8` `200 << 1` → `144`), which §6 does not decide.

### F4. Attributes & `packed struct` — open, and silent about it
`@naked`, `@interrupt`, `@export`, `@align`, `@extern`, `@section`, `@noreturn` and `@inline`
parse and are ignored, and an unknown `@bogus` is accepted. `@export("kfoo")` keeps the
original symbol name; `@align(4096)` has no effect. `packed struct` gets ordinary layout
(`sizeOf` 12 for `u8`+`u32`+`u16` in C). The spec's `PageEntry` passes `opo check` and the C
binary segfaults. Until each attribute is implemented it should be E9001, not ignored.
Blocks: the kernel.

### F5. Inline `asm` — open
The spec's expression form, `return asm volatile ("mrs {out}, CNTFRQ_EL0", out: u64,)`, is a
parse error. The statement form `asm volatile ("nop")` parses and is E9001 in both backends.
Blocks: the kernel.

### F6. `union` codegen — open
`union Word { u: u32  f: f32 }` passes `opo check`, emits invalid C ("undeclared identifier
'Word'"), and is E9001 natively.

### F7. Generic free functions — partial
Both backends infer from literals, locals, parameters, operator results, struct and array
literals, call results and nested generic calls (`examples/generics.opo`), and 38733de keeps
a generic argument's own type arguments. Not inferred, each passing `opo check` and then
failing in clang or ld without an opossum diagnostic: a type variable only in the return type
(`func make<T>() -> T`); an argument that is a field access, a method-call result, an array
element or a conversion; a `[]T` or `Box<T>` parameter; a struct argument. Native also refuses
anything that touches `List`. Self-hosted: every generic function is E9001 (it has no
monomorphization).

### F8. `Map<K, V>` — C string→string only, native none
C: `Map<string,string>` with `put`, `get … orelse` and `len`. Any other key or value type is a
clean E9001 (336d895). `keys()`, `contains` and `remove` are E9001; `for k in m` passes check
and emits invalid C; `for k, v in m` is a parse error. Native has no `Map`. Needs a real
generic map.

### F9. Struct equality — C done, native partial
C compares field by field, recursing into nested structs, for local, literal and call-result
operands. Native handles flat structs and refuses nested fields and non-local operands with
E9001. Both refuse (E0014) a struct with an optional or fixed-array field, though those are
comparable in principle. Self-hosted: matches C on flat structs.

### F10. Dynamic dispatch — open
A protocol-typed parameter is monomorphized per caller and works in both backends. `[]Shape`
emits invalid C (C) or an undefined symbol (native); `List<Shape>` is E9001. Needs a vtable or
fat-pointer representation.

### ~~F11. Bitwise operators in the native backend~~ *(done — 161e9bc)*

### F12. Contracts & refinement types — partial
`requires` traps in C (the message names the generated `.c` file, not the `.opo`) and is
**dropped natively**. `ensures` is dropped everywhere: `half(7)` with
`ensures result * 2 == a` returns 3. Neither has a check in `run.sh`.
With `pub` in place (9ae6c66) the §17 `NonZero` pattern can be written: a struct literal from
another module, and a private-field access through a typed parameter, are E0047. Two holes
remain: another module can read **and write** the private field through an `if let` binding,
and `var z: NonZero` zero-initializes it, bypassing `from`. There is no `type X = T where …`
syntax in the spec; do not add one.

### F20. Bounds checking — C done for arrays, slices and List; native open
C traps on an out-of-range index, sub-slice, inverted slice or List index, naming the index and
the length. It does not check strings: `"abc"[10]` reads past the end and `"abc"[1..<40]` is
clamped to `bc`. Native checks nothing: `arr[1..<99]` on three elements has length `98`,
`arr[5]` reads `0`, and an out-of-bounds write exits 0. Self-hosted: traps, but prints
`opossum: index out of bounds` on stdout, without the index or the length, and exits 101.

### F21. Bools print by name natively — partly regressed
Calls, methods, comparisons, `!`, struct fields and generic results print `true`/`false`. A
`bool` read from an array or slice element, `for x in [N]bool`, a loop value built from an
element, and `bool? orelse` print `1`/`0`. C is right everywhere.

### ~~F22. C-vs-native surface mismatches~~ *(done — 42e1077)*

### F27. Spec surface still missing
C backend, unless marked:
- `func(A) -> R` types: E9001 as a `let` type, invalid C as a parameter type.
- Brace-body lambdas: a `return` inside one is attributed to the enclosing function.
- `*Node?` assigned `null`: invalid C as a local, E9001 as a field.
- `ctx.clock`, `ctx.rand`, `fs.create`, `File.writeAll`/`close`, `Context.forTest`: E9001.
- An unannotated `let r = <- ch`: E9001. The annotated form works.
- Property tests, `test … forall (xs: []T)`: invalid C.
- `List.get` and `let x = switch …`: E9001.
- `ctx.args.len` emits `0.len`, which is invalid C.
- A conversion in a top-level initializer, `const A: u8 = u8(200)`: E9001. A call to a user
  function there is fine.
- A user function named after a libc function (`putc`, `labs`, `div`) collides in clang.
- `var l = xs` where `xs: List<P>`: invalid C.
- **Native only**, all E9001 or a link error: `List` and `Map`; reading a top-level `var` or
  `const`; `if` expressions; lambdas; string methods such as `trim` and `split`; writes through
  `self` in a `*T` method; returning a struct; channels. `extend` methods are never emitted, so
  calling one fails to link.

---

## Tier 2 — C-independence (the actual goal)

### F13. Syscall runtime + hosted static ELF *(needs F1, F2)* — open
An opossum allocator, formatter and string runtime over `svc #0` (write, exit, mmap, openat,
read, lseek, close), so hosted programs link through `assembler.opo` + `elf.opo` with no clang
and no libc. This is what finishes C-independence, and it doubles as a hosted Linux/aarch64
target.
- **Bare metal is already clang-free at the last step.** `codegen_arm --free` → `elf.opo`
  boots `hello`, `colors` and `kernel/hello_bare` under QEMU with output identical to
  `opo run`. Ten more examples stop in `elf.opo` on a missing runtime symbol (`_malloc`,
  `_opo_fmt_buf`, `_opo_err`, `_opo_box_new`, `_opo_list_zeros`).
- **Hosted output calls 18 libc symbols:** `write printf snprintf fputc malloc calloc realloc
  strlen strcmp strstr strtoll fopen fread fseek ftell fclose exit abort`. Each needs an
  `svc #0` replacement, plus integer and `%g` float formatters and a Linux `_start` that hands
  argc/argv to `ctx.args`. Nothing in the tree uses `svc` yet. Whether `elf.opo`'s single RWX
  PT_LOAD runs under Linux is untested: there is no Linux or qemu-user on the dev machine.
- The tools themselves still need clang to build, so a cold clone cannot produce any binary
  without a C compiler (F18).

### F14. Mach-O executable emitter *(alternative to F13 on macOS)* — partial
`opo obj` encodes its own Mach-O object (`src/macho.c`, MH_OBJECT only) and links it with
clang. Missing: MH_EXECUTE with `__PAGEZERO`, LC_MAIN, LC_LOAD_DYLINKER, LC_LOAD_DYLIB with
stubs and binding for the 18 imports above, and an ad-hoc LC_CODE_SIGNATURE, which arm64
macOS requires. There is no Mach-O writer in opossum at all. Only needed if hosted macOS
binaries must stay native. See F36 before trusting the encoder.

### F15. Concurrency (§16) *(needs F13 for the C-free version)*
The C backend runs `go`, `Channel<T>`, `<-` and `for v in ch` on host threads
(`examples/app/worker_pool.opo`). Native and self-hosted have none of it. A scheduler that
multiplexes tasks onto threads without libc is the real work. **Open spec question first**:
channel direction types and full `select` semantics (§20).

### F16. Stdlib *(needs F1)*
`std/` still holds one file, `math.opo`. The C runtime's string surface is now `split`,
`splitLines`, `trim`/`trimStart`/`trimEnd`, `indexOf`/`lastIndexOf`, `startsWith`/`endsWith`,
`contains`, `replace`, `repeat`, ASCII `toUpper`/`toLower`, `join`, `toInt` and `toFloat`
(8b92f2f), all byte-oriented and all E9001 natively. Missing: `std.sync` (Mutex, Atomic),
`std.unicode` and grapheme clusters, net, json.

### F17. `opo fuzz` — open
There is no runner. `opo test` on a fuzz-only file fails to link (no `_main`), and in a file
with both kinds of block it **silently skips** the fuzz block: a fuzz body of `assert(false)`
still reports "all 1 tests passed".

### F18. Drop the C bootstrap *(needs F13 or F14)*
Check in a prebuilt stage1 so a cold clone never invokes a C compiler.

### F19. Delete `compiler/src/*.c` *(needs F18 and full parity)*
18,064 lines of C, plus 497 of headers. Blocked because the C backend is still the **test
oracle**: every self-hosted check asserts equality against `opo run`. The self-hosted path has
to stand alone first.

### F23 / F28. The self-hosted compiler: parity and the refusal contract *(blocks F19)*
The self-hosted pipeline is lexer → parser → `codegen_arm.opo`, whose own verifier issues the
E9001 refusals, → clang; or, with `--free`, → `elf.opo` for bare metal. `sema.opo` (185
lines) is not wired in, so none of the bootstrap's semantic checks run.

**Parity.** Against `opo run` on the 30 examples, 13 match, 15 are refused with E9001, 1 is
silently wrong (`lib/arc.opo`: ARC never releases, `live boxes = 2` where C has 0), and
`lib/refined.opo` fails to link exactly as C does. With `--test`, 3 of the 11 files with tests
match `opo test` (arena, safe_math, stdlib). The 2026-09-16 count was 8 of 21, and
`generics.opo` (segfault) and `typesvalues.opo` (no output) are now clean E9001s.

**The F28 contract is not met.** Most unsupported constructs are refused, but these still
compile to wrong programs that exit 0 (each checked against `opo run`):
- no overflow traps at any width (`u8` 255 + 1 → `256`, i32 max + 1 → `2147483648`), no range
  check on literals (`let d: u8 = 256` → `256`), u64 printed and compared as signed,
  `10 / 0` → `0`, `10 % 0` → `10`, `1 << 64` → `1`;
- `'\u{1F600}'` → `117`; field defaults ignored (`0`);
- no mutability or visibility rules: a `self: *T` method mutates a `let`, and importing a
  non-`pub` function works;
- struct assignment aliases (`var b = a; b.x = 99` changes `a`), and so do struct returns,
  struct parameters copied into a `var`, and list elements;
- a write through a sub-slice is lost;
- an unnamed float enum payload reads garbage (`circle(f64)` → `6.36784e+37`);
- string `a + b`, which C rejects with E0011, crashes with SIGBUS and no message.

Three causes cover nearly all of it: no semantic layer, structs and slices as shared heap
references, and no ARC release. Wiring a type checker into the self-hosted path retires the
first group at once.
Also open: whole-module `import a.b` and `as` are E9001; generic functions are E9001; trap
exits are 134 or 101 where C exits 1; some E9001s name the wrong cause (a capturing lambda
reports "the name `k`").

**`codegen.opo` is a toy.** The self-hosted C backend (497 lines) erases every type to
`long long`, never refuses anything, and its output fails to compile for 29 of the 30
examples. Grow it into a real backend or delete it; today it only exercises the front end.

**`assembler.opo` and `elf.opo` exit 0 on failure.** They print the error to stdout
(`asm: cannot encode …`, `elf: undefined symbol …`) and write no file, so a script that checks
`$?` sees success.

**What the fixpoint proves.** stage1 (`codegen_arm.opo` run by the C backend) compiles
`codegen_arm.opo` to stage2, clang links it, stage2 compiles itself to stage3, and
stage2.s == stage3.s; `assembler.opo` encodes stage2's `__text` word for word as clang does.
That shows the backend is deterministic and self-consistent on the subset of the language its
own source uses. It says nothing about correctness outside that subset, about data sections or
relocations, or about linking, which is still clang.

### ~~F25. Comma-separated struct fields create a phantom field~~ *(done — 266bc25)*

---

## Tier 3 — toolchain and diagnostics (not on the critical path)

- **`opo check` is not a guarantee.** A `union`, the F7 gaps, `[]Shape`, `for k in m`, a
  missing return, an unknown struct field (`p.zz`) and `ctx.<anything>` all pass it and then
  fail in clang, in ld, or not at all. Each should become a sema error or an E9001.
- **Crashes are mute.** When the compiled program segfaults, `opo run` and `opo native` print
  nothing (not even "segmentation fault") and exit 1, and unflushed earlier output is lost.
- **Trap locations.** C bounds and `requires` traps name the generated
  `opo_gen_<pid>.c:<line>`; a trap inside an imported module names the importing file with the
  imported file's line:col. Overflow and conversion traps are right.
- **`opo test`**: a trap in one test aborts the whole runner, so later tests never run and the
  failing test is not named. A file with no tests fails to link (`_main` undefined) instead of
  reporting zero tests.
- **Finding `std`**: it is searched for upward from the importing file, so a program outside
  the repo gets a clang or ld "undeclared `clampI`" instead of "module not found".
- **Memory**: strings are never freed. 2M iterations of `trim` + `split` grow linearly to
  260–290 MB, about 130 bytes per iteration.
- **Absent**: `--diagnostics=json`, fix-its (the `Diagnostic` struct has nowhere to put one),
  `opo query`, `opo fuzz` (F17).
- No optimizer (codegen is a stack machine with no register allocation), no DWARF, no
  incremental compilation, no package manager. aarch64 only.

---

## Tier 4 — the OS

**Last.** `examples/kernel/hello_bare.opo` builds with `opo elf` (a 4,272-byte aarch64 image,
entry `_start`) and with the self-hosted `codegen_arm --free` → `elf.opo`, and both print the
right lines under QEMU virt. `uart.opo` fails with 5 E9001s natively (packed volatile fields,
assignment through a pointer, optionals) and emits invalid C under `opo run`; `boot.opo` fails
with 16 (those, plus inline asm, `loop` and `if let`). Needs F2, F4 and F5 natively, and F36
fixed before any kernel code with a large frame can be trusted.

---

## Done since the 2026-09-16 audit

79 commits, 198 → 712 checks.
- **Numbers (F3):** sized and unsigned widths in both backends, f32 as single precision,
  overflow and divide traps, wrapping operators, checked `T(x)` including float↔integer,
  `wrapTruncate`, constants that must fit their type; `orelse`, `switch` and `catch` keep their
  numeric type.
- **Control flow:** enum `switch` exhaustiveness (E0015) and a trap when no arm matches;
  labeled `break`/`continue`; `loop` as an expression with `break value`.
- **Data:** struct field defaults and zero-initialization; unicode escapes; `for c in string`;
  string comparison and the rest of the C string library; fixed-size array fields stored
  inline; array locals and parameters; top-level arrays and structs with real storage, visible
  in lambdas and test blocks; nested type arguments (`List<List<i64>>`); a `Map` of anything
  but strings refused instead of miscompiled; C keywords escaped as identifiers.
- **Modules (§14):** whole-module `import a.b`, `as` aliases, selective imports,
  `pub import` re-export, `pub` visibility (E0046/E0047), and `opo native`/`obj`/`elf` resolve
  imports.
- **Mutation rules:** `let`, parameters and pointer receivers (E0016).
- **Named and default arguments (§7):** sema binds every call it can resolve, reorders named
  arguments and copies in defaults, so both backends see a positional call
  (`examples/args.opo`). Misuse is E0050–E0053; the self-hosted compiler refuses both forms
  with E9001.
- **Self-hosted:** comma-separated struct fields (F25); file:line:col on tokens and AST nodes;
  unsupported constructs refused with E9001; 32-bit `ldr`/`str` encoding; wide literals via
  `movz`/`movk` (our assembler had kept only the low 16 bits); test blocks and a `--test`
  runner; `assert`/`unreachable`; static methods; `requires`; checked `T(x)` with the C
  backend's exact message, and `wrapTruncate`; wrapping operators at sized widths; string
  `toInt`/`contains`; dotted imports.
- **Infrastructure:** unique temp paths, so suites and compiles run concurrently (F24).
- From the 2026-09-16 table, the enum-switch, field-default, unicode-escape, u64, divide,
  i32-overflow, conversion, `+%`, private-import, `self: *T` on a `let`, top-level `var` and
  one-line-struct rows are all fixed or now loud. (The `let c: i16 = 300` row was never a bug:
  300 fits in an `i16`.)

---

## Open spec decisions (§20)

Blocking real work:
- **Channel direction types + `select` semantics** → F15.
- **Module/package layout** (`mod.opo` vs a manifest) → a package manager. Imports themselves
  are settled and implemented.

Raised by the 2026-10-28 audit:
- What type an untyped integer constant takes when it does not fit `i64` (F33).
- Whether `<<` that shifts set bits out traps, like other integer overflow (F3).
- Whether structs with optional or fixed-array fields get structural `==` (F9).

Not blocking: the grapheme API, how far to push contract proving, the `format`
mini-language, capability granularity, operator overloading.

---

## Working rules for any agent picking this up

1. One feature per change. Land it green before starting the next.
2. `sh compiler/build.sh` then `sh compiler/tests/run.sh`: **712 checks** as of
   `d98d69b`. Never commit red. Measure the baseline yourself before starting; this number
   moves every session and a stale one wastes a whole run.
   The full suite takes about **3.5 minutes**. Run it in the FOREGROUND and wait.
   Do not background it and poll its output file: two agents have been killed for "no
   progress" doing exactly that, and neither failure was a real defect.
3. Add a unit test *and* a native compile-and-run check per capability.
4. `tests/run.sh` runs under `set -e`: a `$(… | grep -c …)` that matches zero times aborts the
   suite silently. Guard those.
5. The C backend is the correctness oracle, but Tier 0 shows it is wrong too where both
   backends share a front end. Nearly every bug in this project has been a **silent wrong
   answer**, not a crash: assert the expected output, don't just diff the backends against
   each other. When you land a feature, also check what the *baseline* did.
6. Concurrent compiles and suite runs are safe (F24), but never build or test a working tree
   another agent is editing: use your own `git worktree`. The stash stack is shared between
   worktrees, so never use a bare `git stash` / `git stash pop` in one.
7. New error codes: take the next free number in `src/sema.h` on current `main`. On
   2026-09-23 a lane and `main` both claimed E0046.
8. Commit messages: no `Co-Authored-By` line.
