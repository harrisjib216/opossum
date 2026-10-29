# opossum — remaining work, as a dependency graph

Measured against the tree, not aspirational. Re-audited on **2026-10-28** against `main` at
`cc2cf5c` (1106 checks), after the four round-2 lanes: the entries they touched were measured
again, by probe program under each backend named or from the lanes' verified results, and the
rest stand from the audits earlier that day (`83adc1c` to `d98d69b`, 712 checks; `21be81f`,
988 checks). "Covered" means `compiler/tests/run.sh` has a check for it. The probes are short;
each entry quotes enough of one to rebuild it.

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

F29–F32 and F34–F38 were fixed by the Tier 0 lanes, and F33 and F39–F45 by the round-2 lanes
(see Done). F46–F48 are what the round-2 lanes found and did not fix; F49 and F50 turned up
while this audit checked their work.

### F46. `switch` on a string compares pointers
An arm compares the subject's address with its literal's, not their bytes. With
`func pick(s: string) -> string { return switch s { "a" => "matched"  else => "missed" } }`,
`pick(format("{}", "a"))` prints `missed` in C and natively, though `format("{}", "a") == "a"`
is `true`. Natively `pick("a")` misses too; C matches it. A statement `switch` over a string
misses the same way in C and is E9001 natively; the self-hosted backend refuses a string
pattern (E9001).

### F47. Native runs `defer` before it evaluates the `return` value
`var x: i64 = 1`, `defer { x = 5 }`, `return x` returns `5` under `opo native` and `opo obj`,
and `1` in C and the self-hosted backend. `return x + 0` also gives `5`.

### F48. Hosted `%g` keeps trailing zeros on an exact tie
A float prints as `%g`. macOS's `printf` keeps the zeros when rounding to six digits is an
exact tie: `println(1000005.0)` prints `1.00000e+06` under `opo run`, `opo native` and the
self-hosted backend, which all call `printf` (a C program calling `printf("%g", 1000005.0)`
prints the same). `opo elf` and `--free` carry their own `%g` routine and print `1e+06`, which
is what `%g` means. `1000015.0` prints `1.00002e+06` everywhere. The oracle is the one that is
wrong here, so a check comparing bare metal with `opo run` fails on the right answer.

### F49. An array bound without a type is not typed
`let xs = [200, 300]` leaves `xs` without a type in sema, so its elements, its indexes and its
`.len` are not checked. With `func takes8(x: i8) -> i8`, `takes8(xs[0])` prints `-56`; with
`let ys = [10, 20, 30]`, `ys[Color.blue]` prints `30` and `ys[true]` prints `20`. All pass
`opo check` and print the same in both backends. So do typed elements (`[n, 20, 30]` with
`n: i64`), strings, floats and a sub-slice of such an array. With a type,
`let xs: [2]i64 = [200, 300]`, `takes8(xs[0])` is E0012: F39–F41's checks need the array's
type.

### F50. A compound assignment on strings passes sema
`s = s + "b"` is E0011, but `var s = "a"` then `s += "b"` (or `s -= "b"`) passes `opo check`.
C fails in clang (invalid operands); native adds the two pointers and `println(s)` prints
garbage bytes, exit 0.

### Silent cases inside other entries
Each is described under its own heading below.
- **F2**: in C, `*volatile T` locals lose `volatile`, so two MMIO stores fold into one at -O2.
  `volatileStore`/`volatileLoad` are always 64-bit, so a store to a `u32` clobbers the next
  element.
- **F4**: every attribute but `@extern` is accepted and ignored, unknown ones too. `packed
  struct` is not packed. `u10`-style widths are not range-checked natively.
- **F12**: native drops `requires`; `ensures` is dropped everywhere; §17's private field leaks
  through an `if let` binding and through zero-initialization.
- **F17**: `opo test` skips `fuzz` blocks without saying so.
- **F20**: native has no bounds checks at all; C does not check string indexing or slicing.
- **F21**: natively, a `bool` read from an array element prints `1`/`0`.
- **F23/F28**: the self-hosted backend has no semantic layer and still compiles about two dozen
  probe shapes into wrong programs.
- **Tier 3**: `ctx.<anything>` passes sema, and C prints `(null)` for `ctx.bogus`.

---

## Tier 1 — language surface

### F1. Slices & arrays — C done, native partial
C implements §11d except string bounds (F20). A fixed array is a value in C and natively
(F30): a `let`/`var`, an assignment and a `[N]T` parameter copy the elements. A returned
`[N]T` goes into storage the caller provides, as C's sret does, so nothing is allocated
(4ecc0af); `opo elf` builds and boots a function returning one. A result that could outlive
the frame as a view still gets a heap copy. Native: scalar, sized, string and bool elements,
sub-slices, `.len`, write-through, `[]T` parameters, returned slices, and `[N]T` locals of the
declared length (4d4633e). Still E9001 natively: array fields, top-level arrays, indexing or
slicing a string, arrays or slices of structs, and returning an array literal
(`return [k, k * 2, k * 3]`; returning a local works). Self-hosted: arrays lower onto
the List runtime, so they are heap-backed and a sub-slice copies: a write through it is lost.
A copy of an array is E9001 there rather than an alias. Reads, `[N]T`, for-in and `.len`
match.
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

### F3. Numeric correctness — done, apart from F49
Both backends, all covered: sized and unsigned integers keep their width; an untyped constant
is exact until it gets a type and must fit that type (E0044, F33), and a literal of any length
reads as written (F43); mixed-type arithmetic and comparison are E0011, and so is a compound
assignment whose operands differ; a value handed to a declared type must have it (E0012, F29);
a length, an `enumerate()` index and `indexOf` are `i64` (F39, F40); an enum value is not a
number (F41); `T(x)`, unary `-`/`~` and an index take numbers only; `+ - *` and unary `-` trap
on overflow and `+% -% *%` wrap; a zero divisor, `MIN / -1` and a shift count that is
negative or ≥ the width trap, and the count may have any integer type; `T(x)` is checked
(`value does not fit in T at file:line:col`) for integer and float sources, NaN and inf
included; `wrapTruncate(T, x)` keeps the low bits; `i128`, `u128` and `f16` are refused rather
than guessed.
Still open: F49 (an array bound without a type is not checked), arbitrary widths
`u3`/`u10`/`u52` (E9001 in C, unchecked natively), and `<<` shifting set bits out (`u8`
`200 << 1` → `144`), which §6 does not decide.

### F4. Attributes & `packed struct` — open, and silent about it
`@naked`, `@interrupt`, `@export`, `@align`, `@section`, `@noreturn` and `@inline` parse and
are ignored, and an unknown `@bogus` is accepted. `@export("kfoo")` keeps the original symbol
name; `@align(4096)` has no effect. `packed struct` gets ordinary layout (`sizeOf` 12 for
`u8`+`u32`+`u16` in C). The spec's `PageEntry` passes `opo check` and the C binary segfaults.
Until each attribute is implemented it should be E9001, not ignored.
`@extern` is done: a body-less `@extern func` calls the external symbol in C and natively
(b33ea79), and is E9001 under `opo elf`, which has no linker to resolve it.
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
element or a conversion; a `[]T` or `Box<T>` parameter; a struct argument; an enum argument
(`id(Color.blue)` for `func id<T>(x: T) -> T` calls an undeclared `id` in C and fails to link
natively). Native also refuses anything that touches `List`. Self-hosted: every generic
function is E9001 (it has no monomorphization).

### F8. `Map<K, V>` — C string→string only, native none
C: `Map<string,string>` with `put`, `get … orelse` and `len`. Any other key or value type is a
clean E9001 (336d895). `keys()`, `contains` and `remove` are E9001; `for k in m` passes check
and emits invalid C; `for k, v in m` is a parse error. Native has no `Map`. Needs a real
generic map.

### F9. Struct equality — C done, native partial
C compares field by field, recursing into nested structs, for local, literal and call-result
operands. Native handles flat structs and refuses nested fields and non-local operands with
E9001. Both refuse (E0014) a struct with an optional or fixed-array field, though those are
comparable in principle. `==` on two values of an enum with payloads passes `opo check`, emits
invalid C, and is E9001 natively. Self-hosted: matches C on flat structs.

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
`run.sh`'s `opo elf` CPU-exception check relies on native having none: it faults by reading
256 MB past a `[4]i64`. When native gets bounds checks, that check needs another fault.

### F21. Bools print by name natively — one hole left
Calls, methods, comparisons, `!`, struct fields, generic results and `bool? orelse` print
`true`/`false` (fe68efb fixed the optional). A `bool` read from an array or slice element,
`for x in [N]bool` and a loop value built from an element print `1`/`0`:
`let a: [2]bool = [true, false]` then `println(a[0])` prints `1`. C is right everywhere.

### ~~F22. C-vs-native surface mismatches~~ *(done — 42e1077)*

### F27. Spec surface still missing
C backend, unless marked:
- `func(A) -> R` types work as a `let` type and as a parameter (5e0bbac), holding a named
  function or a non-capturing lambda. A capturing lambda passed as one is E9001.
- Brace-body lambdas: E9001, whether bound by `let` or passed as an argument. Sema checks
  them, `return` included, against the function type they meet (03742ca).
- `*Node?` assigned `null`: invalid C as a local, E9001 as a field.
- An `x: T? = null` parameter default: E9001 (left from the named-argument work).
- `ctx.clock`, `ctx.rand`, `fs.create`, `File.writeAll`/`close`, `Context.forTest`: E9001.
- An unannotated `let r = <- ch`: E9001. The annotated form works.
- Property tests, `test … forall (xs: []T)`: invalid C.
- `List.get`: E9001.
- `for (i, v) in list.enumerate()` over a `List`: invalid C. Over an array it works.
- `ctx.args.len` emits `0.len`, which is invalid C.
- A conversion in a top-level initializer, `const A: u8 = u8(200)`: E9001. A call to a user
  function there is fine.
- A user function named after a libc function (`putc`, `labs`, `div`) collides in clang.
- `eprint`/`eprintln` of a value that is not a string (`eprintln(42)`): invalid C, an
  undeclared `opo_eprintln_int`. `ctx.io.eprintln(42)` works, and native prints both.
- A literal passed to a `T?` method parameter (`s.f(5)` for `func f(self, x: i64?)`):
  invalid C; E9001 natively.
- `var l = xs` where `xs: List<P>`: invalid C.
- **Native only**, all E9001 or a link error: `List` and `Map`; reading a top-level `var` or
  `const`; an `if` expression whose branches yield a struct, slice, optional or tagged value
  (scalar ones work, c36c4d8); an optional passed as an argument or stored in a struct field;
  lambdas; string methods such as `trim` and `split`; writes through `self` in a `*T` method;
  returning a struct; channels. `extend` methods are never emitted, so calling one fails to
  link. `assert` is not recognised either: `assert(1 == 1)` passes `opo check` and fails to
  link (`_assert` undefined).

---

## Tier 2 — C-independence (the actual goal)

### F13. Syscall runtime + hosted static ELF *(needs F1, F2)* — open
An opossum allocator, formatter and string runtime over `svc #0` (write, exit, mmap, openat,
read, lseek, close), so hosted programs link through `assembler.opo` + `elf.opo` with no clang
and no libc. This is what finishes C-independence, and it doubles as a hosted Linux/aarch64
target.
- **Bare metal is already clang-free at the last step.** `codegen_arm --free` → `elf.opo`
  boots `hello`, `fib`, `colors` and `kernel/hello_bare` under QEMU with output identical to
  `opo run`. Of the other 27 examples, 24 are refused with E9001 before any assembly, 16 of
  them on `format()`, which has no bare-metal runtime yet; `rect`, `lib/safe_math.opo` and
  `lib/refined.opo` stop in `elf.opo` on `_malloc`.
- Both bare-metal paths print integers, bools, floats and plain enums over the UART with
  their own decimal and `%g` routines (8a6612a, 6ff94f3), the same text `opo run` prints
  except on F48's ties. `elf.opo` refuses a float literal outside the range it converts
  exactly (`.double 2.5e-300`), exit 1.
- Both bare-metal paths (`opo elf` and `--free`) turn the FP/SIMD unit on before `main`, and a
  CPU exception prints `opossum: CPU exception: <class> (EC 0x.., ESR_EL1 0x...) at pc 0x...`
  over the UART and halts. A stack overflow traps the same way (F36).
- **Hosted output calls 18 libc symbols:** `write printf snprintf fputc malloc calloc realloc
  strlen strcmp strstr strtoll fopen fread fseek ftell fclose exit abort`. Each needs an
  `svc #0` replacement, plus integer and `%g` float formatters and a Linux `_start` that hands
  argc/argv to `ctx.args`. Nothing in the tree uses `svc` yet. Whether `elf.opo`'s single RWX
  PT_LOAD runs under Linux is untested: there is no Linux or qemu-user on the dev machine.
- The tools themselves still need clang to build, so a cold clone cannot produce any binary
  without a C compiler (F18).

### F14. Mach-O executable emitter *(alternative to F13 on macOS)* — partial
`opo obj` encodes its own Mach-O object (`src/macho.c`, MH_OBJECT only) and links it with
clang. It encodes every instruction `aarch64.c` emits and refuses, naming the line, any
operand it cannot encode. The linked `__text` of 14 whole programs matches clang's, and all
109 `run.sh` probes that compile natively give the same output under `opo obj`. It also takes
`.p2align` up to 11 in `__text`, `mrs`/`msr`/`isb`, and symbol names up to 4,095 characters.
Missing: MH_EXECUTE with `__PAGEZERO`, LC_MAIN, LC_LOAD_DYLINKER, LC_LOAD_DYLIB with stubs
and binding for the 18 imports above, and an ad-hoc LC_CODE_SIGNATURE, which arm64 macOS
requires. There is no Mach-O writer in opossum at all. Only needed if hosted macOS binaries
must stay native.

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
26,121 lines of C, plus 668 of headers (at `cc2cf5c`). Blocked because the C backend is still
the **test oracle**: every self-hosted check asserts equality against `opo run`. The
self-hosted path has to stand alone first.

### F23 / F28. The self-hosted compiler: parity and the refusal contract *(blocks F19)*
The self-hosted pipeline is lexer → parser → `codegen_arm.opo`, whose own verifier issues the
E9001 refusals, → clang; or, with `--free`, → `elf.opo` for bare metal. `sema.opo` (185
lines) is not wired in, so none of the bootstrap's semantic checks run.

**Parity.** Against the C backend on the 31 examples (`opo run`, or `opo test` through
`--test` for a file with no `main`), 13 match, 16 are refused with E9001, 1 is silently wrong
(`lib/arc.opo`: ARC never releases, `live boxes = 2` where C has 0), and `lib/refined.opo`
fails to link exactly as C does. With `--test`, 3 of the 11 files with tests match `opo test`
(arena, safe_math, stdlib). The 2026-09-16 count was 8 of 21, and `generics.opo` (segfault)
and `typesvalues.opo` (no output) are now clean E9001s.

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
Refused with E9001 rather than miscompiled: a name shadowing one in scope, or reusing a
sibling's name at another type, since a name still gets one frame slot per function (F32); a
copy of an array; a `loop` in value position; a frame over 4 KB; and, since optionals got a
presence flag (F45), a scalar `T?` struct field, a `List<T?>`, `?.m()` and a presence test
on a value that is not an optional. A `\u{…}` escape in a string reaches the assembly as
written: clang rejects it, and `assembler.opo` now refuses it too (it assembled the letters
`u{1F600}`).
Also open: whole-module `import a.b` and `as` are E9001; generic functions are E9001; trap
exits are 134 or 101 where C exits 1; the parser reports a literal's column at the next
token; some E9001s name the wrong cause (a capturing lambda reports "the name `k`", and after
a labeled loop, which it refuses, the parser loses its place: `loops.opo` gets 27 lines, most
reporting tokens such as `(` and `format` as redeclared names).

**`codegen.opo` is a toy.** The self-hosted C backend (499 lines) erases every type to
`long long`, never refuses anything, and its output fails to compile for 29 of the 30
examples. Grow it into a real backend or delete it; today it only exercises the front end.

**`assembler.opo` and `elf.opo`** refuse what they cannot encode or link, on stderr with exit
1 (e2de5ed), and encode every mnemonic `codegen_arm.opo` emits, `sxtb`/`sxth`/`sxtw` and
`ucvtf` included (3664ac7).

**What the fixpoint proves.** stage1 (`codegen_arm.opo` run by the C backend) compiles
`codegen_arm.opo` to stage2, clang links it, stage2 compiles itself to stage3, and
stage2.s == stage3.s; `assembler.opo` encodes stage2's `__text` word for word as clang does.
That shows the backend is deterministic and self-consistent on the subset of the language its
own source uses. It says nothing about correctness outside that subset, about data sections or
relocations, or about linking, which is still clang.

### ~~F25. Comma-separated struct fields create a phantom field~~ *(done — 266bc25)*

---

## Tier 3 — toolchain and diagnostics (not on the critical path)

- **`opo check` is not a guarantee.** A `union`, the F7 gaps, `[]Shape`, `for k in m`, an
  unknown struct field (`p.zz`), `ctx.<anything>` and `orelse` on a value that is not an
  optional (`a orelse 3` with `a: i64`) all pass it and then fail in clang, in ld, or not at
  all. Each should become a sema error or an E9001. (A missing return is now E0007, F34.)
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
- **Memory**: strings are reference-counted in C and natively under `profile app` (dfe5709,
  cc2cf5c). A heap string has a 24-byte header (count, length, magic and flags) before its
  bytes, a literal is immortal, and C's counts are atomic. 10M `format()` calls peak under
  2 MB of RSS, where they grew to 323 MB, and the leak tests run clean under AddressSanitizer
  (C) and Guard Malloc (native). A returned `[N]T` no longer touches the heap (F1). Still
  leaking, never dangling: a List that escapes (passed to a function, declared in a loop, held
  in a struct field); the elements of string arrays and slices; enum payloads; unbound struct
  temporaries; locals in `if`/`switch` value blocks; `if let` over a call; channel values
  never received; `go` arguments. 2M iterations of `trim` alone peak under 2 MB; add `split`,
  whose List is declared in the loop, and they reach 323 MB. `profile core` has no ARC, by
  design; the self-hosted backend frees no string and no box; bare metal still refuses
  `format()`.
- **Absent**: `--diagnostics=json`, fix-its (the `Diagnostic` struct has nowhere to put one),
  `opo query`, `opo fuzz` (F17).
- No optimizer (codegen is a stack machine with no register allocation), no DWARF, no
  incremental compilation, no package manager. aarch64 only.

---

## Tier 4 — the OS

**Last.** `examples/kernel/hello_bare.opo` builds with `opo elf` (an 8,648-byte aarch64 image,
entry `_start`) and with the self-hosted `codegen_arm --free` → `elf.opo`, and both print the
right lines under QEMU virt. `uart.opo` fails with 5 E9001s natively (packed volatile fields,
assignment through a pointer, optionals) and emits invalid C under `opo run`; `boot.opo` fails
with 16 (those, plus inline asm, `loop` and `if let`). The self-hosted compiler refuses
`uart.opo` with 10 located, distinct E9001s. Needs F2, F4 and F5 natively.

---

## Done since the 2026-09-16 audit

### The round-2 lanes (2026-10-28, up to `cc2cf5c`)

19 commits from four lanes (backends, consts, types, arc), 988 → 1106 checks. F33 and
F39–F45, the Tier 0 entries the first run left, are fixed.
- **F33, exact constants:** an untyped constant (literals, `const`s, and the arithmetic,
  bitwise and shift operators over them) is evaluated exactly, an integer to 512 bits and a
  float as an exact fraction (`src/num.c`), and checked only against the type it gets
  (E0044); with none it is an `i64` or `f64`. `let big = 18446744073709551615` is E0044 with a
  hint to annotate `u64`; `u64(1 << 63)` and `let y: u64 = 4611686018427387904 * 2` are right.
  A constant division by zero is E0066 (new).
- **Shift counts:** a count may have any integer type, as in Go, and a negative one traps
  (14d4ffc). §6 and §20 state both rules.
- **F42:** a `comp { }` block's value is an untyped constant, range-checked where it lands
  (E0044). The compile-time interpreter moved to `src/comptime.c` so sema can run it, and
  native now emits comp blocks, which were all E9001.
- **F43:** a numeric literal of any length reads as written, in both backends. The
  self-hosted lexer reads exponents (`2.5e-300` printed `2.5`), and `codegen_arm.opo` refuses
  a literal wider than 64 bits (E9001).
- **F39, F40:** the length of a string, array, slice, List, Map or Channel and an
  `enumerate()` index are `i64`, as Go's `len` is an `int`; `indexOf`/`lastIndexOf` return
  `i64?`. The self-hosted compiler compares with `i32(xs.len)`.
- **F41:** an enum value is its enum's type: handed where a number is declared it is E0012,
  computed with or compared with a number E0011, and `i64(Color.blue)` is E0012.
- **Operands:** an index is an integer (E0012, a float literal E0045); `T(x)` converts a
  number (E0012); a compound assignment's operands have one type (E0011); unary `-` and `~`
  need a number (E0011).
- **F44:** `opo elf` prints integers, bools, floats and enums over the UART with its own
  decimal and `%g` routines. `--free` does the same, and now boots `fib` (F13).
- **F45:** a self-hosted optional has a presence flag of its own: `let k: i64? = 0` holds 0,
  and `f64?`, `f32?` and `bool?` work instead of being refused.
- **What F30 and F38 left:** a returned `[N]T` goes into the caller's storage, a hidden
  `__opo_sret` pointer in C and x8 natively, so it allocates nothing and builds under
  `opo elf`. Strings are reference-counted in C and natively (Tier 3, Memory).

### The Tier 0 lanes (2026-10-28, up to `21be81f`)

48 commits, 712 → 988 checks. Every entry of the earlier Tier 0 but F33 is fixed.
- **F29, values have their declared type:** an argument, a `return` value, a struct-literal
  field, an enum payload, what goes into a `List`/`Map`/`Channel`, and the concrete arguments
  of a generic call must have the declared type (E0012), wherever sema can type the value. It
  now types a `let`/`var` of an untyped constant (`i64`/`f64`, §3), top-level bindings, `self`,
  a generic struct's methods per instance, a lambda's result against its function type,
  elements, loop variables, unwraps, call results and string method results, and the element
  or pointee of a slice, array, optional or pointer. Left open: F39–F42.
- **F30:** a fixed array is a value in C and natively: lets, assignments, parameters and
  returns copy it (a returned one was a heap copy until round 2). The self-hosted backend
  refuses an array copy.
- **F31:** an enum case's payload labels bind like named arguments (E0050–E0052, E0013).
- **F32:** a name resolves to the innermost declaration in scope, in C and natively; C refuses
  (E9001) a `defer` whose names are hidden where it runs, and the self-hosted backend refuses
  shadowing.
- **F34:** a function with a result that can reach its end is E0007; a body-less function
  that is not `@extern` is E0054; a `-> never` function that returns is E0055. A body-less
  `@extern func` calls the external symbol (F4).
- **F35:** a `switch` expression is a value of its arms' type, in all three backends.
- **F36:** native frames up to 16 MB (larger is E9001), probed a page at a time past 4 KB so an
  overflow hits the guard page; self-hosted frames up to 4 KB (larger is E9001). On bare metal
  (`opo elf` and `--free`) every prologue checks `sp` against `_opo_stack_bottom` and traps
  with a UART message; a frame over 1.5 MB is E9001 under `opo elf`. Our encoder and
  `assembler.opo` refuse an operand they cannot encode instead of masking it. Left open: the
  `--free` check reserves a fixed 1 KB for a body's temporaries, and the hosted probe is
  tested only by walking the emitted assembly.
- **F37:** a top-level name that a built-in type has is E0056.
- **F38:** every `format()` result is its own heap string (freed since round 2); on bare metal
  (`opo elf`, `--free`) `format()` is E9001. The self-hosted compiler's E9001s on
  `kernel/uart.opo`, which it kept as `format()` results, are now located and distinct.
- **Expressions:** `if`-expression and `catch`-handler blocks run every statement and yield
  their last expression (a value-less handler read for its value is E9001); a call returning
  `T?` copies whole into a `T?` let, assignment or return; native `if` in value position;
  switch-arm and `break` values typed with their own locals; native `f64?`/`f32?`,
  `string?`, `bool?` and `u64?` payloads keep their type, and an optional read as a plain
  value is E9001 rather than its presence flag; a `loop` value keeps its `break` value's sized
  type; `opt == v` compares the payload in every backend.
- **Errors:** an error value is `error.X`; `ErrorSet.X` is E0057.
- **C:** a function-typed parameter is a C function pointer.
- **Bare metal:** `opo elf` and `--free` turn FP/SIMD on and report a CPU exception (F13).
- **Names:** function labels of any length natively, symbol names up to 4,095 characters in
  our encoder, and generic specializations keep their whole name.
- **Encoder (`src/macho.c`):** `ucvtf`/`fcvtzu`, `cbnz`, `mrs`/`msr`/`isb`, `.p2align` up to
  11; W-register forms, `ldp` pre-index, `blr`/`br` and branches to undefined labels are
  encoded or refused correctly (F14); a double free on refusal is gone.
- **Self-hosted:** an operator that starts a line begins the next statement; `throws -> T`
  keeps its type; `assembler.opo` and `elf.opo` exit 1 on failure, read `.double 1e10`
  exactly, refuse a `.quad` of a missing label, and encode `sxtb`/`sxth`/`sxtw`/`ucvtf`.

### From the 2026-09-16 audit to `d98d69b`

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

Raised by the 2026-10-28 audits:
- Whether `<<` that shifts set bits out traps, like other integer overflow (F3).
- Whether structs with optional or fixed-array fields get structural `==` (F9).
- Whether an enum declared with an integer type (`enum Reg: u32`) converts to that type with
  `u32(Reg.status)`. §9 defines no enum → integer conversion, so today `i64(Color.blue)` is
  E0012 and §9's own `Reg` values cannot be used as register offsets.

Not blocking: the grapheme API, how far to push contract proving, the `format`
mini-language, capability granularity, operator overloading.

---

## Working rules for any agent picking this up

1. One feature per change. Land it green before starting the next.
2. `sh compiler/build.sh` then `sh compiler/tests/run.sh`: **1106 checks** as of
   `cc2cf5c`. Never commit red. Measure the baseline yourself before starting; this number
   moves every session and a stale one wastes a whole run. Count passes with
   `grep -c '^  ok'`; a bare `FAIL` also matches check names that mention one.
   The full suite takes about **6.5 minutes** (6:23 at `cc2cf5c`). Run it in the FOREGROUND
   and wait.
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
7. New error codes: take a free number in `src/sema.h` on current `main`. At `cc2cf5c` the
   highest in use is E0066; E0018–E0039, E0049, E0058, E0059 and E0065 are unused, and any of
   them is free too. On 2026-09-23 a lane and `main` both claimed E0046.
8. Commit messages: no `Co-Authored-By` line.
