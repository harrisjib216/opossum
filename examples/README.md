# opossum examples

Hand-written sample programs that exercise the v0.4 spec (`../docs/SYNTAX.md`), so you can
see the language in practice. Nothing here compiles yet — there's no compiler — these are the
target look-and-feel.

| File | Profile | What it shows |
|---|---|---|
| [`hello.opo`](hello.opo) | app | the minimal program; `main(ctx: Context)` — **runs natively** |
| [`fib.opo`](fib.opo) | app | recursion, `for`-range, `if/else`, integer printing — **runs natively** |
| [`rect.opo`](rect.opo) | app | structs, methods (value & pointer receivers), field access — **runs natively** |
| [`colors.opo`](colors.opo) | app | plain enums, `switch` expressions, multi-value & range arms — **runs natively** |
| [`optionals.opo`](optionals.opo) | app | optionals (`T?`, `null`, `orelse`, `if let`) and `format(...)` — **runs natively** |
| [`errors.opo`](errors.opo) | app | `error` sets, `throws`/`throw`/`try`/`catch` — **runs natively** |
| [`defer.opo`](defer.opo) | app | `defer` (LIFO at exit) and `errdefer` (error path only) — **runs natively** |
| [`geometry.opo`](geometry.opo) | app | tagged unions + payload-binding `switch` — **runs natively** |
| [`defaults.opo`](defaults.opo) | app | struct field defaults (§9) and zero-initialized fields |
| [`args.opo`](args.opo) | app | named and default arguments (§7) on functions and methods — **runs natively** |
| [`loops.opo`](loops.opo) | app | labeled `break`/`continue` on `for`/`while`/`loop`, `loop` as an expression |
| [`app/todo.opo`](app/todo.opo) | app | capabilities, `throws`/`catch`, optionals, `format`, inline `test`s |
| [`app/worker_pool.opo`](app/worker_pool.opo) | app | Go-style `go` + channels, `<-`, `for`-over-channel, `select` |
| [`lib/ring_buffer.opo`](lib/ring_buffer.opo) | core | generics, mutating vs read methods, explicit allocator, `assert`, `pub` |
| [`lib/shapes.opo`](lib/shapes.opo) | app | tagged unions, `switch` binding, protocols, static vs dynamic dispatch, lambdas |
| [`lib/safe_math.opo`](lib/safe_math.opo) | app | refinement types, `requires`/`ensures` contracts, explicit conversions |
| [`lib/ini.opo`](lib/ini.opo) | app | untrusted-input parser + a `fuzz` target (defensive boundary) |
| [`kernel/uart.opo`](kernel/uart.opo) | core | packed register struct, volatile MMIO, no hidden allocation |
| [`kernel/boot.opo`](kernel/boot.opo) | core | `@naked` boot stub, inline asm, `@export`/`@interrupt`, `never` |

A few idioms to notice across the files:

- **Effects are visible in the signature.** `parseTodos(contents: string)` clearly touches
  nothing; `run(fs, io, path)` clearly reads files and prints. No ambient I/O.
- **Two failure channels.** Expected problems use `throws`/`try`/`catch`; bugs use `assert`.
- **`core` vs `app`.** Kernel code passes allocators and uses `defer`; app code relies on ARC.
- **One obvious way.** `func`, explicit `return`, `T?` optionals, `a..<b` ranges, `switch =>`.
