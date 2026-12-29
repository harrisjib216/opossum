# opossum — remaining work, as a dependency graph

Measured against the tree, not aspirational. Re-audited on **2026-10-31** against `main` at
`b2e0198` (1455 checks), after the six round-3 lanes (switch, bounds, sema4, contracts,
sema5, selfhost3): the entries they touched were measured again, by probe program under each
backend named or from the lanes' verified results, and the rest stand from the earlier audits
(`cc2cf5c`, 1106 checks, and `21be81f`, 988 checks, on 2026-10-28; `83adc1c` to `d98d69b`, 712
checks). "Covered" means `compiler/tests/run.sh` has a check for it. The probes are short;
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
check in `run.sh`. Many past ones were in both backends, so the usual C-vs-native diff could not
see them: a check has to assert the right answer.

F29–F32 and F34–F38 were fixed by the Tier 0 lanes, F33 and F39–F45 by the round-2 lanes,
and F46–F50 by the round-3 lanes (see Done). F51–F55 are what this audit found still silent:
F51 and F55 are new, F52 was a clause of F4, and F53 and F54 are what the selfhost3 lane left
of F28's wrong programs.

### F51. A string with a NUL byte has two lengths (C)
A string literal cannot hold a NUL (E0101), but a file can, and `fs.readAll` keeps every byte
and records them all in the string's header. A bounds check reads that header (5fca902);
`.len`, `for c in s`, printing and the string library stop at the first NUL (`strlen`). For
a 5-byte file holding `ab\0cd`, `let s = try ctx.fs.readAll(path)` gives `s.len` = `2` and two
turns of `for c in s`, yet `s[4]` reads `100` (`d`) without a trap, and `s[2..<5].len` is `0`.
Memory-safe, but the program sees two strings. Natively `readAll` and string indexing are
E9001.

### F52. An integer of arbitrary width is not range-checked (native)
§15's `PageEntry` uses `u10` and `u52`, and sema accepts any width as a type, but checks no
constant against one: `let y: i3 = 100`, and `show(4000)` for `func show(x: u10)`, pass
`opo check`, and `opo native` prints `100` and `4000`. C refuses both: E9001 for the `let`
("this variable type"), invalid C for the parameter. Arithmetic on such a value is E0011
(`y + 1`), and a conversion `u10(n)` fails to link natively (`_u10` undefined).

### F53. The self-hosted backend mixes integer types without a word
`codegen_arm.opo` has no semantic layer; selfhost3 taught it E0002, E0016, E0017, E0044,
E0046, E0047, and E0012 where both types are written down (b2e0198), but not E0011, and not
E0012 for an inferred type. `var a: u8 = 5; var b: i64 = 3; println(a + b)` prints `8`;
`var c: i32 = 5; var d: i64 = 7; println(c * d)` prints `35`; with `let a = 300`,
`var b: u8 = a` and `take(a)` for `func take(x: u8) -> u8` both print `300`. C refuses each
(E0011, E0012). Wiring a type checker in (`sema.opo` is 185 unused lines) would retire it.

### F54. `--free` indexes a string unchecked
`let s = "abc"; var k = 5; println(s[k])` under `codegen_arm --free` → `elf.opo` prints `102`
(a byte past the string) over the UART and carries on. The hosted self-hosted backend traps
with C's message (2666472); `opo elf` refuses a string index (E9001), as native does.

### F55. The self-hosted parser takes the token after a `var x: T` for its `=`
A `let`/`var` with a type and no value skips one token as if it were `=` and parses the rest as
the value (`selfhost/parser.opo:572`, older than round 3). `var n: i64`, then
`println("one")`, `println("two")` and `println(n)`, prints `two` and an address
(`4329017281`) under `codegen_arm.opo`, where C prints `one`, `two`, `0`: the first `println`
was skipped and `("one")` became `n`'s value. When the next line cannot be read as a value it
is loud: `var buf: [3]i64` then `buf[1] = 4` is E9001 ("`=` in expression position").

### Silent cases inside other entries
The round-2 list is resolved. F2's dropped `volatile` and 64-bit volatile builtins, F4's
ignored attributes and unpacked `packed struct`, F12's dropped contracts and private-field
holes, F17's skipped fuzz targets, F20's missing native and C-string bounds checks, F21's
`1`/`0` bools and `ctx.bogus` are fixed (see Done); F4's unchecked `u10`-style widths are F52.
F28's two dozen self-hosted wrong programs are fixed or refused but for F53 and F54; F55 is
older than all of them and was never listed. Outside
the pipeline, `selfhost/codegen.opo`, the self-hosted C backend, is still silently wrong (u8
`255 + 1` prints `256`); whether to keep it is an open decision (F23/F28).

---

## Tier 1 — language surface

### F1. Slices & arrays — C done, native partial
C implements §11d, string bounds included (F20). A fixed array is a value in C and natively
(F30): a `let`/`var`, an assignment and a `[N]T` parameter copy the elements. A returned
`[N]T` goes into storage the caller provides, as C's sret does, so nothing is allocated
(4ecc0af); `opo elf` builds and boots a function returning one. A result that could outlive
the frame as a view still gets a heap copy. An array literal with no declared type has its
elements' type (F49), and indexing one directly works in C (`[10, 20, 30][1]`, d15f8ea).
Native: scalar, sized, string and bool elements, sub-slices, `.len`, write-through, `[]T`
parameters, returned slices, and `[N]T` locals of the declared length (4d4633e), all
bounds-checked (F20). Still E9001 natively: array fields, top-level arrays, indexing or
slicing a string, indexing an array literal directly, arrays or slices of structs, and
returning an array literal (`return [k, k * 2, k * 3]`; returning a local works).
Self-hosted: arrays lower onto the List runtime, so they are heap-backed; a sub-slice is a
view, so a write through it reaches the array (4030242). A copy of an array, or of a struct
holding one, is E9001 there rather than an alias. Reads, `[N]T`, for-in and `.len` match.
Blocks: F13, F16, the allocator, the kernel.

### F2. Pointers & MMIO — C partial, native open
C: typed pointer locals and parameters, `&x`, `*p` read and write, field writes through `*T`,
`ptrFromInt`/`intFromPtr`; a write through `*const` is E0002. A `*volatile T` local,
parameter, field or result keeps `volatile` in the C (`uint32_t volatile*`), so two stores
through it both happen at -O2, and `volatileStore`/`volatileLoad` access the pointee at its own
width, where they always went through 64 bits and a store to a `u32` overwrote its neighbour
(7092209). Loud in C: an unannotated `let p = &x` emits invalid C; `[*]T` indexing is E9001;
the spec's own top-level `const UART0: *volatile u32 = ptrFromInt(…)` is E9001. Native: `&`,
`*p` and pointer parameters are E9001, and so are `ptrFromInt`, `intFromPtr`, `fence`,
`volatileLoad`, `volatileStore`, `bitCast`, `sizeOf`, `alignOf` and `typeInfo`, each located
(22b7e2f); they went out as `bl _ptrFromInt` and failed at link time with no location.
Self-hosted: `*p` on a scalar pointer is E9001; field writes through a `*Struct` parameter
work.
Blocks: F4, F13, the kernel.

### F3. Numeric correctness — done, apart from F52
Both backends, all covered: sized and unsigned integers keep their width; an untyped constant
is exact until it gets a type and must fit that type (E0044, F33), and a literal of any length
reads as written (F43); an untyped array literal has its elements' type (F49); mixed-type
arithmetic and comparison are E0011, and a compound assignment has its operator's rules
(F50); a value handed to a declared type must have it (E0012, F29); a length, an
`enumerate()` index and `indexOf` are `i64` (F39, F40); an enum value is not a number (F41);
`T(x)` and unary `-` take numbers, an index an integer, and `%`, `& | ^ ~`, the shifts and
`+% -% *%` integers only (E0011; natively `~f` printed `f`); `+ - *` and unary `-` trap
on overflow and `+% -% *%` wrap; a zero divisor, `MIN / -1` and a shift count that is
negative or ≥ the width trap, and the count may have any integer type; `T(x)` is checked
(`value does not fit in T at file:line:col`) for integer and float sources, NaN and inf
included; `wrapTruncate(T, x)` keeps the low bits; `i128`, `u128` and `f16` are refused rather
than guessed.
Still open: F52 (arbitrary widths `u3`/`u10`/`u52`: refused in C, unchecked natively).
`<<` shifting set bits out drops them (`u8` `200 << 1` → `144`), as §6 now says (decided
2026-11-17), and an `f32` compared with a float literal compares as an `f32` (9560a1c).

### F4. Attributes & `packed struct` — open, but loud
An attribute is one of §15's eight; any other (`@bogus`) is E0069 on a top-level item, a
method, a field or a member binding (9dab5c0, 821e2fa). Each backend checks every attribute
before it emits anything, and refuses at the attribute what it does not lower (e240919,
4f74042):
- **lowered**: `@extern` on a function declared without a body, in C and natively (b33ea79;
  E9001 under `opo elf`, which has no linker to resolve it); in C only, `@export("sym")` on a
  function other than `main`, as an asm label (`nm` shows `_kfoo`).
- **accepted**: `@inline` on a function or a method, as a hint; `@noreturn` on a function or
  a method whose result is `never`.
- **E9001**: `@naked`, `@interrupt`, `@align` and `@section`; `@noreturn` on any other
  function; `@export` natively, on `main`, on a method or without a plain symbol; `@extern` on
  a `var` or on a function with a body; `@inline` on anything but a function; any attribute on
  a field or a member binding ("…the `@align` attribute on a field yet"); and a `packed
  struct`, at its name.

Before, all but `@extern` parsed and were ignored: `@export("kfoo")` kept the symbol `foo`,
`@align(4096)` aligned nothing, `packed struct` got the padded layout, and the spec's
`PageEntry` passed `opo check` and the C binary segfaulted. The parser dropped a method's,
a field's and a member binding's attributes without a word, and `opo fmt` dropped a binding's
or a struct's (`@bogus struct S` came back with a field `bogus`); it now prints each where it
was (f3a813b). The self-hosted parser refuses every attribute but `@inline`, and `packed`,
with a located E9001 (7e2b4bf).
Still open: lowering any of them natively or on bare metal, and `packed` anywhere. An
attribute on a protocol method, an enum case or a union field is a parse error, not E0069 or
E9001: `protocol D { @inline func f(self) }` reports "expected method signature (near '@')".
Arbitrary widths are F52.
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
element or a conversion; a `[]T` or `Box<T>` parameter, whatever the argument
(`second([1, 2.5])`, `second(xs[0..<2])` or `second(s)` with `s: []i64`, for
`func second<T>(xs: []T) -> T`, all call an undeclared `second` in C; natively the slice
fails to link and the literal is E9001); a struct argument; an enum argument (`id(Color.blue)`
for `func id<T>(x: T) -> T` calls an undeclared `id` in C and fails to link natively). An
operator on a type variable is checked per instantiation (8dca4c4): `a + b` in `add<T>` was
E0011 for every `T`, and now `add("a", "b")` is E0011 at the call. Native also refuses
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
E9001. Both refuse (E0014) a struct with an optional or fixed-array field, which §9 now says
are comparable (decided 2026-11-17): that is open work in every backend. `==` on an array, a
slice, a collection or a value of an enum with payloads is E0014, and ordering any of those or
a struct is E0011 (e73cf98): the payload enum's `==` emitted invalid C, and natively
`xs < ys` printed `true` and `p < p` `false`.
Self-hosted: follows nested structs and compares float fields as floats (6c530e5); `==` on a
payload enum, which compared addresses, is E9001 (53fdbcd).

### F10. Dynamic dispatch — open
A protocol-typed parameter is monomorphized per caller and works in both backends. `[]Shape`
emits invalid C (C) or an undefined symbol (native); `List<Shape>` is E9001. Needs a vtable or
fat-pointer representation.

### ~~F11. Bitwise operators in the native backend~~ *(done — 161e9bc)*

### F12. Contracts & refinement types — done in C and natively, with refusals
`requires` is checked on entry; `ensures` on every normal return, after the return value is
computed and after the defers have run, so it sees what the caller will. In an `ensures`,
`result` is the returned value at the declared type (for a `T?`, the optional itself). A
throwing function's clauses are checked only when it returns normally. A failed clause traps
with `opossum: requires failed at <file>:<line>:<col>` (or `ensures failed`), naming the
clause in the module it is written in; `opo run`/`native` exit 1 (9c13662, 82cdbb3). Before,
`ensures` was dropped everywhere (`half(7)` with `ensures result * 2 == a` returned 3), native
dropped `requires` too, C named the generated `.c` file, and `requires` on `main` was not
checked. A clause's condition is a `bool` (E0009; C read `requires n` as `n != 0`); `result`
in a `requires`, or in the `ensures` of a function that returns nothing, is E0072; a clause on
a function with no body here (an `@extern` one, a protocol requirement) is E0073, since
nothing would check it: `labs(-5)` ran past `requires n > 0` (bb185d6, 1f418d4). `comp` folds
a call only when every clause holds, so `comp half(7)` traps at run time instead of folding to
3 (4ad84a4).
E9001 in both backends: a `[N]T` result, a throwing function whose result is not a plain named
type, a parameter named `result`, and `ensures` on `main`; natively a struct result. A
top-level `const H = comp half(7)` gets the generic E9001 "a top-level initializer that is
not a compile-time constant", which does not say that a clause failed. Nothing is proven at
compile time (§20).
§17's `NonZero`: from another module a struct literal, a read or write of the private field
(through an `if let` binding too, since 76c5134) and a zero-fill (`var z: NonZero`, a
`[2]NonZero`, a struct holding one, a literal that leaves the field out) are E0047
(f176b58). A private field with a default may be left out, and the module itself may
zero-fill. Self-hosted: `requires` and `ensures` are checked with the same messages,
`ensures` after the defers and not on an error return (a103f06, 66eaf28); on a function
returning an optional it is E9001. There is no `type X = T where …` syntax in the spec; do not
add one.

### F20. Bounds checking — done in C, natively and on bare metal; self-hosted partial
An index, a store, a compound store and a sub-slice are checked in C, natively (`opo native`,
`obj`, `elf`) and, in C, on strings too (32d32b0, 5fca902, 1f47b2c). The trap names the
value, the length and the `.opo` place, an imported module's own file included:
```
opossum: index 5 out of bounds for length 3 at f.opo:5:12
opossum: slice [1..99] out of bounds for length 3 at f.opo:5:12
opossum: repeat count -1 is out of range at f.opo:4:16
```
The column is the `[`; a slice prints its exclusive upper bound, so `a[0..=5]` reads `[0..6]`.
`opo run`, `native` and `obj` exit 1; under `opo elf` the same line goes over the UART and the
image halts. Before, native checked nothing (`arr[1..<99]` on three elements had length `98`)
and C read `"abc"[10]` past the end and clamped `"abc"[1..<40]` to `bc`. A C string's length
for the check is its header's, so `s[i]` costs no `strlen` (F51 is where the two disagree).
Natively 2e9 checked reads took 3.11–3.19 s before and 3.12–3.19 s after: noise. With `hi` at
the `i64` maximum, `xs[lo..=hi]` wraps `hi + 1` (C is built with `-fwrapv`) and traps, printing
the bound as `-9223372036854775808`. Native string indexing and slicing are still E9001.
`run.sh`'s `opo elf` CPU-exception check now patches a `udf #0` into the image instead of
reading past an array. Self-hosted: the same messages on stderr, then an abort (a06149a),
string indexes and slices included when hosted (2666472); `--free` indexes a string unchecked
(F54). It printed `opossum: index out of bounds` on stdout, with neither number, and exited
101.

### ~~F21. Bools print by name natively~~ *(done — 64761e7)*

### ~~F22. C-vs-native surface mismatches~~ *(done — 42e1077)*

### F27. Spec surface still missing
C backend, unless marked:
- `func(A) -> R` types work as a `let` type and as a parameter (5e0bbac), holding a named
  function or a non-capturing lambda. A capturing lambda passed as one is E9001.
- Brace-body lambdas: E9001, whether bound by `let` or passed as an argument. Sema checks
  them, `return` included, against the function type they meet (03742ca).
- `*Node?` assigned `null`: invalid C as a local, E9001 as a field.
- An `x: T? = null` parameter default: E9001 (left from the named-argument work).
- `ctx.clock`, `ctx.rand`, `ctx.alloc`, `fs.create`, `File.writeAll`/`close`,
  `Context.forTest`: E9001.
- An unannotated `let r = <- ch`: E9001. The annotated form works.
- Property tests, `test … forall (xs: []T)`: E9001, since there is no input generator
  (e016a16); they reached clang with their parameters undeclared.
- `List.get`: E9001.
- `for (i, v) in list.enumerate()` over a `List`: invalid C. Over an array it works.
- `ctx.args.len` emits `0.len`, which is invalid C, and is E9001 natively. Of `ctx.args` only
  `get(i)` is implemented (C).
- A conversion in a top-level initializer, `const A: u8 = u8(200)`: E9001. A call to a user
  function there is fine.
- A user function named after a libc function (`putc`, `labs`, `div`) collides in clang.
- `eprint`/`eprintln` of a value that is not a string (`eprintln(42)`, `eprint(3)`): invalid
  C under either profile, an undeclared `opo_eprintln_int`/`opo_eprint_int`.
  `ctx.io.eprintln(42)` works, and native prints both, on stderr since 41ae66b.
- A literal passed to a `T?` method parameter (`s.f(5)` for `func f(self, x: i64?)`):
  invalid C; E9001 natively.
- `var l = xs` where `xs: List<P>`: invalid C.
- A `switch` over a call that returns a plain enum, with bare case names as patterns
  (`switch pick() { red => "r" … }`): invalid C, an undeclared `red`. Over a local it works,
  and `Color.red =>` works in both backends; natively bare case names are E9001 whatever the
  subject.
- An arm of several tagged patterns whose body reads the payload
  (`circle(r), square(r) => r`): E9001 in both backends (194553f). C used to read an outer
  local of that name.
- **Native only**, all E9001 or a link error: `List` and `Map`; reading a top-level `var` or
  `const`; an `if` expression whose branches yield a struct, slice, optional or tagged value
  (scalar ones work, c36c4d8); an optional passed as an argument or stored in a struct field;
  `== null` and `!= null` on an optional; lambdas; string methods such as `trim` and `split`;
  writes through `self` in a `*T` method; returning a struct; channels. `extend` methods are
  never emitted, so calling one fails to link (`_P_twice` undefined). A `switch` statement
  (d8238ae), `assert` and `unreachable` (899c900) are native now: `assert` went out as a call
  to an undefined `_assert`.

---

## Tier 2 — C-independence (the actual goal)

### F13. Syscall runtime + hosted static ELF *(needs F1, F2)* — open
An opossum allocator, formatter and string runtime over `svc #0` (write, exit, mmap, openat,
read, lseek, close), so hosted programs link through `assembler.opo` + `elf.opo` with no clang
and no libc. This is what finishes C-independence, and it doubles as a hosted Linux/aarch64
target.
- **Bare metal is already clang-free at the last step.** `codegen_arm --free` → `elf.opo`
  boots `hello`, `fib`, `colors` and `kernel/hello_bare` under QEMU with output identical to
  `opo run`. Of the other 27 examples, 24 are refused with E9001 before any assembly, 17 of
  them on `format()`, which has no bare-metal runtime yet; `rect` stops in `elf.opo` on
  `_malloc`, and `lib/safe_math.opo` and `lib/refined.opo` on `_opo_dup_NonZero`, the
  struct-copy helper 6c530e5 added, which `--free` does not emit (`elf.opo` calls it libc).
- Both bare-metal paths print integers, bools, floats and plain enums over the UART with
  their own decimal and `%g` routines (8a6612a, 6ff94f3), the same text `opo run` prints,
  now that the hosted backends round F48's ties as `%g` means and both bare-metal paths decide
  a near-tie past 1e22 exactly (84ed857, a02c8ed). Before a02c8ed, `--free` printed
  `4.059205e28` as `4.0592e+28`, on 12 of 140 seven-digit ties between 1e22 and 1e28.
  `elf.opo` refuses a float literal outside the range it converts exactly
  (`.double 2.5e-300`, `.double 1.831975e29`), exit 1.
- **Hosted output calls 19 libc symbols:** `write printf dprintf snprintf fputc malloc calloc
  realloc strlen strcmp strstr strtoll fopen fread fseek ftell fclose exit abort`; `dprintf`
  joined them for native `eprint`/`eprintln` (41ae66b). Each needs an `svc #0` replacement,
  plus integer and `%g` float formatters and a Linux `_start` that hands argc/argv to
  `ctx.args`. Nothing in the tree uses `svc` yet. Whether `elf.opo`'s single RWX PT_LOAD runs
  under Linux is untested: there is no Linux or qemu-user on the dev machine.
- Both bare-metal paths (`opo elf` and `--free`) turn the FP/SIMD unit on before `main`, and a
  CPU exception prints `opossum: CPU exception: <class> (EC 0x.., ESR_EL1 0x...) at pc 0x...`
  over the UART and halts. A stack overflow traps the same way (F36).
- The tools themselves still need clang to build, so a cold clone cannot produce any binary
  without a C compiler (F18).

### F14. Mach-O executable emitter *(alternative to F13 on macOS)* — partial
`opo obj` encodes its own Mach-O object (`src/macho.c`, MH_OBJECT only) and links it with
clang. It encodes every instruction `aarch64.c` emits and refuses, naming the line, any
operand it cannot encode. The linked `__text` of 14 whole programs matches clang's, and all
109 `run.sh` probes that compile natively give the same output under `opo obj`. It also takes
`.p2align` up to 11 in `__text`, `mrs`/`msr`/`isb`, and symbol names up to 4,095 characters.
Missing: MH_EXECUTE with `__PAGEZERO`, LC_MAIN, LC_LOAD_DYLINKER, LC_LOAD_DYLIB with stubs
and binding for the 19 imports above, and an ad-hoc LC_CODE_SIGNATURE, which arm64 macOS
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

### F17. `opo fuzz` — open; `opo test` runs fuzz targets on fixed inputs
As `go test` runs a target's seed corpus, `opo test` (and `opo run` of a file with no `main`)
runs each `fuzz` target on 16 inputs that are the same every run: ten edge cases (empty, a
NUL, 0xff, `"0"`, `"-1"`, a newline, `"a = b\n"`, plain text, valid and truncated UTF-8) and
six splitmix64 byte strings of 1 to 64 bytes (e016a16). Each input runs in a child process.
Returning or throwing passes; a trap or a crash fails the target and names the input:
```
opossum: assertion failed at fz.opo:3:23
opossum: fuzz input 5 of 16 failed: "-1" (2 bytes)
FAIL never trap
```
A pass reads `ok   <name> (fuzz: 16 inputs)`, and a target counts as one test. A target that
takes anything but one `[]byte` is E9001. Before, `opo test` skipped fuzz blocks without a word
(a body of `assert(false)` reported "all 1 tests passed") and a fuzz-only file did not link.
The self-hosted `--test` refuses a fuzz target (E9001, 9692761); it read the block as
top-level declarations. Still open: `opo fuzz` itself, which generates and mutates inputs and
keeps the ones that fail.

### F18. Drop the C bootstrap *(needs F13 or F14)*
Check in a prebuilt stage1 so a cold clone never invokes a C compiler.

### F19. Delete `compiler/src/*.c` *(needs F18 and full parity)*
28,079 lines of C, plus 698 of headers (at `b2e0198`). Blocked because the C backend is still
the **test oracle**: every self-hosted check asserts equality against `opo run`. The
self-hosted path has to stand alone first.

### F23 / F28. The self-hosted compiler: parity and the refusal contract *(blocks F19)*
The self-hosted pipeline is lexer → parser → `codegen_arm.opo`, whose own verifier issues the
E9001 refusals and, since selfhost3, a share of the bootstrap's semantic errors, → clang; or,
with `--free`, → `elf.opo` for bare metal. `sema.opo` (185 lines) is still not wired in.

**Parity.** Against the C backend on the 31 examples (`opo run`, or `opo test` through
`--test` for a file with no `main`), 14 match, 17 are refused with E9001, and none is wrong
(at `cc2cf5c`: 13, 16, `lib/arc.opo` silently wrong and `lib/refined.opo` failing to link).
`lib/arc.opo` is now refused, since `arcLive()` and `rcOf()` are E9001 here (f38e496), and
`lib/refined.opo` says `no tests to run`, as C does. With `--test`, 3 of the 11 files with
tests match `opo test` (arena, safe_math, stdlib).

**The F28 contract: met but for F53–F55.** The selfhost3 lane (20 commits, `eac2e4e` to
`b2e0198`) fixed or refused every wrong program the last audit listed, with checks in run.sh,
most in its "the self-hosted backend answers right or refuses, never wrong" section:
- integers compute at their own width and trap with C's messages on overflow, a zero divisor,
  `MIN / -1`, a negative or too-wide shift count and `-` of a minimum (`u8` 255 + 1 traps; it
  printed `256`); a `u64` prints, compares, divides and shifts unsigned (193cb55);
- a constant must fit its integer type (E0044, 196089d), and a declared integer handed to
  another declared integer type is E0012 (b2e0198): F53 is what is left;
- `'\u{1F600}'` is `128512`, and an unnamed float payload (`circle(f64)`) reads right
  (53fdbcd); a struct literal fills each field from its value, its default or its zero
  (bc3900c);
- a `let`, a parameter and a loop variable are immutable (E0002, E0016, E0017; cdc1372), and
  only `pub` crosses a module boundary (E0046, E0047; 1194bd6), in the bootstrap's words;
- a struct is a value: binding, assigning, returning or storing one copies it (6c530e5); a
  sub-slice is a view, so a write through it reaches the array (4030242);
- string `<` compares contents; string `+` and `+=` (SIGBUS before) and a non-string `Map` key
  are E9001 (eac2e4e);
- an index, a slice and, hosted, a string index are bounds-checked with C's message on stderr
  (a06149a, 2666472); `requires`, `ensures` (after the defers, not on an error return; dropped
  before), `assert` and `unreachable` trap as C words them (a103f06, 66eaf28); a trap aborts
  (134, as C's own binary does);
- `--test` runs each test in a child process (ac0137b) and refuses a `fuzz` target, which it
  read as top-level declarations (9692761); `--free` decides a `%g` near-tie as `opo elf` does
  (a02c8ed).

Refused with E9001 rather than miscompiled: a name shadowing one in scope, or reusing a
sibling's name at another type, since a name still gets one frame slot per function (F32); a
copy of an array, and of a struct holding an array field (an array is a shared list here, so
it cannot be told from a slice); `loop` in value position; a frame over 4 KB; `arcLive()` and
`rcOf()`; an `ensures` on a function returning an optional; leaving an array or payload-enum
field out of a struct literal; `==` on an enum with payloads; and, since F45, a scalar `T?`
struct field, a `List<T?>`, `?.m()` and a presence test on a value that is not an optional. A
`\u{…}` escape in a string reaches the assembly as written: clang and `assembler.opo` reject
it.
Also open: whole-module `import a.b` and `as`, generic functions and labeled loops are E9001.
Some E9001s still name the wrong cause: `lib/modules.opo`'s whole-module import reports
"reading field `math` off a value of type `i32`", and `let s = Shape.circle(2.5)` then a
statement `switch s { circle(r) => … }` reports "the pattern `circle`, which is not a variant
of `i32`" (the expression form works). `loops.opo` now gets 6 accurate E9001s, where the parser
lost its place and printed 27 (a70e1a4).
Memory: no box and no string is ever released (there is no ARC release), so `strLive()` is
undefined here (E9001) as `arcLive()` is refused.

**`codegen.opo` is a toy, and its future is undecided.** The self-hosted C backend (499
lines, untouched since 12f15da) erases every type to `long long`, never refuses anything (it
has no E9001 mechanism), and is silently wrong: under `profile core`, u8 `255 + 1` prints
`256`; with `main(ctx: Context)` its output does not compile. It fails for 29 of the 30
examples (at `cc2cf5c`) and only exercises the front end. The selfhost3 lane recommends
deleting it; growing it into a real backend is the other way. The user has not decided (see
Open spec decisions).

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

- **`opo check` is not a guarantee.** A `union`, the F7 gaps (`second([1, 2.5])`), `[]Shape`,
  `for k in m`, `ctx.args.len`, `eprintln(42)` and a `switch` over an enum-returning call with
  bare case names all pass it and then fail in clang or in ld. So does `opo run` or
  `opo build` of a file with no `main`, tests or fuzz targets: ld reports `_main` undefined,
  with no location. Each should become a sema error or an E9001. Round 3 closed the rest of
  this list: an undeclared call, value or type name is E0070, an unknown struct member E0040
  (`p.zz`), an unknown `ctx` member E0067, `orelse` on a value that is never null E0068, an
  unknown attribute E0069, a non-constant array length E0071 and an unknown enum case E0080.
  What a pointer points at may stay undeclared, on purpose (`frame: *TrapFrame` in §15).
- **Crashes are mute** under `opo run` and `opo native`: when the compiled program segfaults
  they print nothing and exit 1, and unflushed earlier output is lost (`print("before ")`
  then a stack overflow prints nothing). `opo test` reports one (`opossum: the test crashed:
  Segmentation fault: 11`).
- **Trap locations** are done: every trap names the `.opo` file:line:col (see Done), though a
  module's file is printed as the import found it (`./m2.opo:9:3`).
- **`opo test`** runs each test in a child process, one at a time; a trap or a crash fails
  that test by name and the rest still run, and a file with no tests prints `no tests to run`
  and exits 0 (e9ce4ed, 4ad172a). §18's runner is parallel; this one is not.
- **Streams**: `eprint`/`eprintln` write to stderr in C and, since 41ae66b, natively, where
  they wrote to stdout (`opo native f.opo 2>/dev/null` still printed them). Bare metal has one
  UART for both.
- **A string's `.len` is a `strlen`** in C each time it is evaluated, though the header holds
  the length (F51 depends on the difference). clang hoists it out of a plain
  `while i < s.len` loop (400,000 bytes: 0.08 s either way), but where it cannot, a loop over
  a string is quadratic: `assembler.opo` measured its whole source once per byte and took over
  half an hour on `codegen_arm.opo`'s output, until 7fbd55f measured it once (0.5 s).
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
  design; the self-hosted backend frees no string and no box, so `arcLive()` and `rcOf()`
  are E9001 there (f38e496); bare metal still refuses `format()`. Natively a string a
  contract clause makes is released on return, as the body's are (82cdbb3).
- **Absent**: `--diagnostics=json`, fix-its (the `Diagnostic` struct has nowhere to put one),
  `opo query`, `opo fuzz` (F17).
- No optimizer (codegen is a stack machine with no register allocation), no DWARF, no
  incremental compilation, no package manager. aarch64 only.

---

## Tier 4 — the OS

**Last.** `examples/kernel/hello_bare.opo` builds with `opo elf` (an 8,648-byte aarch64 image,
entry `_start`) and with the self-hosted `codegen_arm --free` → `elf.opo`, and both print the
right lines under QEMU virt. `uart.opo` stops at one E9001 under `opo run` and natively, its
`packed struct` at 7:15, since both backends check attributes and `packed` before emitting
anything; it emitted invalid C under `opo run`. Without `packed`, C compiles it (it has no
`main`, so ld stops) and natively 7 more E9001s follow (`ptrFromInt`, access and assignment
through a pointer, `&`). `boot.opo` stops at 3 under `opo run` (`@naked`, `@interrupt` and
uart's `packed`) and 5 natively (its two `@export`s besides); natively it had 16. `opo check`
passes both. The self-hosted compiler refuses `uart.opo` with 11 located E9001s, its
`packed struct` among them (7e2b4bf); it had 10. Needs F2, F4 and F5 natively.

---

## Done since the 2026-09-16 audit

### The round-3 lanes (2026-10-31, up to `b2e0198`)

66 commits from six lanes (switch, bounds, sema4, contracts and sema5 up to `d15f8ea`, 1371
checks; then selfhost3), 1106 → 1455 checks. F46–F50 are fixed, and so is every silent
case the round-2 audit listed inside other entries, except F4's arbitrary widths (now F52);
F28's self-hosted wrong programs are down to F53 and F54, and this audit found F55.
- **F46, string `switch`:** an arm compares contents (`opo_streq` in C, `strcmp` natively), in
  an expression or a statement and for each value of a multi-value arm (b91dd7c). A bare-metal
  image carries its own `strcmp`, so string `==`, ordering and `switch` build under `opo elf`
  (0749af6).
- **Switch:** the subject is evaluated once; both backends evaluated it again for each arm,
  twice for a range (d8238ae). Natively a float subject compares with `fcmp`, an unsigned
  range with unsigned conditions (a `u64` compared signed), and a statement `switch` is no
  longer E9001. Every pattern of a tagged multi-pattern arm is tested; natively only the first
  was, so `square(s), tri(s)` trapped on a `tri` (194553f).
- **F47:** natively a `return` computes its value (retaining a string) before the defers run,
  for a slice and a `[N]T` too (1acb1fa), and a failing `try` runs the defers and errdefers it
  used to skip (0ef4402).
- **F48:** a hosted float prints as `%g` means: libc's digits, without the zeros macOS keeps on
  an exact tie, through `opo_g` in C, `_opo_g` natively and `_opo_gstr` self-hosted (bd94d0f,
  61f3209). On 67,708 doubles macOS and Python differ on 119, all such ties, and on none once
  the zeros are dropped; a frozen oracle of 172 doubles plus inf, -inf and nan runs under
  `run`, `native`, `obj` and QEMU. `opo elf`'s own `%g` had the sixth digit wrong on 209 of 582
  seven-digit near-ties past 1e22 (`9.999995e299` printed `1e+300`); it decides them exactly
  now, with 40-limb integers (84ed857).
- **F49:** an array literal with no declared type has its elements' type: constants alone
  make `[N]i64`, or `[N]f64` with a float among them; otherwise the first element with a type
  decides, and the others must have it (E0012) and fit it (E0044, E0045). Sema writes the type
  into the declaration, so both backends build what was checked (b91e921). `[1, 2.5]` was an
  `i64` array in C. A typed context checks each element: `let a: []i8 = [m, n]` truncated an
  `i64` `n`.
- **F50:** `t op= v` has `t op v`'s rules: `s += "b"`, `b |= false`, `o += 1` on an optional
  and `p += p` on a struct are E0011. `%`, `& | ^ ~` and `+% -% *%` take integers ("`&` takes
  integers, not `f64` (§6)"). An operator on a type variable is checked per instantiation
  (8dca4c4).
- **F2, F4, F12, F17, F20, F21:** as their entries say: `volatile` kept and the volatile
  builtins at the pointee's width, attributes E0069 or E9001 unless lowered, contracts checked,
  fuzz targets run, bounds checked natively and on C strings, bools printed by name natively.
- **Names (sema4, sema5):** a call, a value and a type name must be declared, E0070 (natively
  `let x: Foo = 3` printed `3`); a `Context` member is one of its eight, E0067 (C printed
  `(null)` for `ctx.bogus`, and `ctx.bogus.println("hi")` printed `hi`); a struct value has
  only its fields and methods, E0040; `orelse` needs an optional, E0068; an enum member is one
  of its cases, E0080; a member path starts at a declared name; an array type's length is a
  constant, E0071 (`var w = 3` then `[w]i64` was an empty array in C).
- **Comparisons:** ordering an array, a slice, a collection, a payload enum or a struct is
  E0011, and `==` on one with no equality E0014 (natively `xs < ys` printed `true`).
- **Traps name the `.opo`:** bounds, `repeat`, overflow, division, shift and conversion traps
  name the source file:line:col, and an imported module its own file (32d32b0); so do
  `assert`, `unreachable` (899c900), `requires`/`ensures` and "no switch arm matched"
  (10d82ad), which named the generated `opo_gen_<pid>.c`.
- **`opo test`:** each test runs in its own process, so a trap fails only that test and a
  crash reads `opossum: the test crashed: <signal>` (e9ce4ed); a file with no tests prints
  `no tests to run`, exit 0 (4ad172a); `_ = f() catch {}` discards, as the statement does
  (bded2ef).
- **Output:** native `eprint`/`eprintln` write to stderr, not stdout (41ae66b); `opo fmt`
  prints every attribute where it was (f3a813b); C passes an array literal to a macro as one
  argument, so `println([10, 20, 30][1])` prints `20` (d15f8ea).
- **Self-hosted (selfhost3, 20 commits):** the F28 list, as F23/F28 says: integers at their own
  width with C's traps, E0044, E0012 between declared types, E0002/E0016/E0017, E0046/E0047,
  structs as values, sub-slices as views, field defaults, char scalars, float payloads,
  `ensures`, bounds and contract traps in C's words, a child process per test, the `--free`
  `%g` near-tie, and `assembler.opo` linear in its input (7fbd55f). Parity is 14 match, 17
  E9001, 0 wrong.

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
- **Channel direction types + `select` semantics** → F15. Left open until F15 starts.

Decided on 2026-11-17 (written into SYNTAX.md); each but the first is now work to do:
- **`<<` drops the bits it shifts out, no trap** (§6). Both backends already do this
  (`u8` `200 << 1` → `144`); what is missing is a check in `run.sh` that asserts it in every
  backend, so it cannot change unnoticed.
- **A `defer`/`errdefer` inside a loop runs at the end of each turn**, as in Zig (§10): on the
  body's end, `continue`, `break`, `return` or an error, last-registered first, before the
  function's own; an `errdefer` only when an error leaves the function during that turn. Today
  it is E0074 everywhere (6f6f719); implementing it retires E0074. C, native and self-hosted.
- **An enum declared with an integer type converts to that type, and only that type**:
  `u32(Reg.status)` is `0x04`, `i64(Reg.status)` stays an error (§9). Today E0012. Needed for
  §9's own `Reg` and for MMIO register offsets (F2, F4, the kernel).
- **Structs with optional or fixed-array fields get structural `==`** (§9): optionals equal
  when both are `null` or both hold equal values, arrays element by element. Today E0014
  (`field_eq_ok` in `src/sema.c`). See F9.
- **A package is a folder with a JSON manifest**, in the style of npm's `package.json`, not
  a `mod.opo` (§14). Its file name and fields are settled when a package manager is built.

Settled since the 2026-10-31 audit, before the list above: a float constant that meets an
`f32` is an `f32`, so `f == 0.1` holds (§6, 9560a1c), and `selfhost/codegen.opo`, the
silently wrong self-hosted C backend, is deleted (a7f506d).

Not blocking: the grapheme API, how far to push contract proving, the `format`
mini-language, capability granularity, operator overloading, the manifest's name and fields.

---

## Working rules for any agent picking this up

1. One feature per change. Land it green before starting the next.
2. `sh compiler/build.sh` then `sh compiler/tests/run.sh`: **1970 checks** as of
   `14d8c14`. Never commit red. Measure the baseline yourself before starting; this number
   moves every session and a stale one wastes a whole run. Count passes with
   `grep -c '^  ok'`; a bare `FAIL` also matches check names that mention one.
   The full suite takes about **14.5 minutes** (14:30 at `14d8c14`). Run it in the FOREGROUND
   and wait; if the tool moves it to the background, wait for its notification. Keep the
   machine awake (`caffeinate -dims sh tests/run.sh`): an idle sleep mid-run once stretched a
   timing to 2 h 50 min, and on 2026-11-17 `caffeinate -i` alone did not stop a system sleep
   that held a run to 357 checks in 40 minutes.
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
7. New error codes: take a free number in `src/sema.h` on current `main`. At `14d8c14` sema
   uses E0001–E0017, E0040–E0048, E0050–E0057, E0060–E0064, E0066–E0076 and E0080;
   E0018–E0039, E0049, E0058, E0059, E0065, E0077–E0079 and E0081–E0100 are free. E0101–E0104
   are the lexer's (`src/lexer.h`). On 2026-09-23 a lane and `main` both claimed E0046, and in
   round 3 the contracts and sema5 lanes collided in `sema.h`.
8. Commit messages: no `Co-Authored-By` line.
