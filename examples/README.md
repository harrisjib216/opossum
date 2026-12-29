# opossum examples

Sample programs that exercise the v0.4 spec (`../docs/SYNTAX.md`), so you can see the
language in practice. `compiler/tests/run.sh` parses, checks and `opo fmt`-round-trips every
one of them, and runs most of them.

The last three columns say what each compiler does with the file, measured on 2026-10-31
against `be0309a`, after the round-3 lanes (see `../docs/ROADMAP.md`):
- **C**: `opo run` (or `opo test` for a test-only file), the C backend and the reference.
- **native**: `opo native`, our own aarch64 code generator.
- **self-hosted**: `compiler/selfhost/codegen_arm.opo`, the compiler written in opossum, run
  by the C backend as `compiler/tests/run.sh` runs it; clang links its assembly. A test-only
  file goes through its `--test` mode and is compared with `opo test`.

**runs** means the output is identical to the C backend's. **E9001** means the compiler
refuses the file with a located "not supported yet" error, which is how an unfinished backend
is supposed to fail.

| File | Profile | What it shows | C | native | self-hosted |
|---|---|---|---|---|---|
| [`hello.opo`](hello.opo) | app | the minimal program; `main(ctx: Context)` | runs | runs | runs |
| [`fib.opo`](fib.opo) | app | recursion on `i64`, `for`-range, `if/else`, integer printing | runs | runs | runs |
| [`rect.opo`](rect.opo) | app | structs, methods (value & pointer receivers), field access | runs | runs | runs |
| [`colors.opo`](colors.opo) | app | plain enums, `switch` expressions, multi-value & range arms | runs | runs | runs |
| [`optionals.opo`](optionals.opo) | app | optionals (`T?`, `null`, `orelse`, `if let`) and `format(...)` | runs | runs | runs |
| [`errors.opo`](errors.opo) | app | `error` sets, `throws`/`throw`/`try`/`catch` | runs | runs | runs |
| [`defer.opo`](defer.opo) | app | `defer` (LIFO at exit) and `errdefer` (error path only) | runs | runs | runs |
| [`geometry.opo`](geometry.opo) | app | tagged unions + payload-binding `switch` | runs | runs | runs |
| [`generics.opo`](generics.opo) | app | generic free functions, inferred and monomorphized | runs | runs | E9001 |
| [`defaults.opo`](defaults.opo) | app | struct field defaults (§9) and zero-initialized fields | runs | E9001 | E9001 |
| [`args.opo`](args.opo) | app | named and default arguments (§7) on functions and methods | runs | runs | E9001 |
| [`globals.opo`](globals.opo) | app | top-level `const` and `var`, including arrays and structs | runs | E9001 | E9001 |
| [`loops.opo`](loops.opo) | app | labeled `break`/`continue` on `for`/`while`/`loop`, `loop` as an expression | runs | runs | E9001 |
| [`matrix.opo`](matrix.opo) | app | nested type arguments, `List<List<i64>>` | runs | E9001 | runs |
| [`app/todo.opo`](app/todo.opo) | app | capabilities, `throws`/`catch`, optionals, `format`, inline `test`s | runs | E9001 | E9001 |
| [`app/worker_pool.opo`](app/worker_pool.opo) | app | Go-style `go` + channels, `<-`, `for`-over-channel, `select` | runs | E9001 | E9001 |
| [`lib/arc.opo`](lib/arc.opo) | app | ARC (§11a): boxes freed when the last reference goes | runs | E9001 | E9001 |
| [`lib/arena.opo`](lib/arena.opo) | core | arena allocation (§11c) | runs | E9001 | runs |
| [`lib/comptime.opo`](lib/comptime.opo) | app | `comp` folding, `comp if`, reflection intrinsics | runs | E9001 | E9001 |
| [`lib/typesvalues.opo`](lib/typesvalues.opo) | app | types as values: a function that returns a type (§13) | runs | runs | E9001 |
| [`lib/language.opo`](lib/language.opo) | app | spot checks: `_ =`, multi-line strings, `?.`, compound field assignment | tests pass | E9001 | E9001 |
| [`lib/modules.opo`](lib/modules.opo) | app | all four import forms (§14) | runs | E9001 | E9001 |
| [`lib/refined.opo`](lib/refined.opo) | app | a module whose private field makes `NonZero` a refinement type (§14, §17); imported, not run | – | – | – |
| [`lib/stdlib.opo`](lib/stdlib.opo) | app | importing `std.math` from `std/` | runs | runs | runs |
| [`lib/ring_buffer.opo`](lib/ring_buffer.opo) | core | generics, mutating vs read methods, explicit allocator, `assert`, `pub` | tests pass | E9001 | E9001 |
| [`lib/shapes.opo`](lib/shapes.opo) | app | tagged unions, `switch` binding, protocols, static vs dynamic dispatch, lambdas | runs | E9001 | E9001 |
| [`lib/safe_math.opo`](lib/safe_math.opo) | app | refinement types, `requires`/`ensures` contracts, explicit conversions | tests pass | E9001 | runs |
| [`lib/ini.opo`](lib/ini.opo) | app | untrusted-input parser + a `fuzz` target (defensive boundary) | tests pass | E9001 | E9001 |
| [`kernel/hello_bare.opo`](kernel/hello_bare.opo) | core | a freestanding program for QEMU `virt`, built with `opo elf` | runs | runs | runs |
| [`kernel/uart.opo`](kernel/uart.opo) | core | packed register struct, volatile MMIO, no hidden allocation | E9001 | E9001 | E9001 |
| [`kernel/boot.opo`](kernel/boot.opo) | core | `@naked` boot stub, inline asm, `@export`/`@interrupt`, `never` | E9001 | E9001 | E9001 |

Three notes. `lib/safe_math.opo` declares `requires` and `ensures` contracts, and `opo test`
checks both (§17). `lib/ini.opo` has a `fuzz` target, which `opo test` runs on 16 fixed inputs
and counts as a test; there is no `opo fuzz` yet to search for more. The kernel files stop at
their attributes, which no backend lowers yet: `uart.opo` at its `packed struct` (7:15), and
`boot.opo` at `@naked`, `@interrupt` and that `packed`, and natively also at its two
`@export`s, which only C lowers.

`kernel/hello_bare.opo` also boots, with the same output, through `opo elf` and through the
self-hosted `codegen_arm --free` → `elf.opo` path, which uses no clang, `as` or `ld` at all.

A few idioms to notice across the files:

- **Effects are visible in the signature.** `parseTodos(contents: string)` clearly touches
  nothing; `run(fs, io, path)` clearly reads files and prints. No ambient I/O.
- **Two failure channels.** Expected problems use `throws`/`try`/`catch`; bugs use `assert`.
- **`core` vs `app`.** Kernel code passes allocators and uses `defer`; app code relies on ARC.
- **One obvious way.** `func`, explicit `return`, `T?` optionals, `a..<b` ranges, `switch =>`.
