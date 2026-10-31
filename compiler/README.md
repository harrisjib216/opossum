# opossum compiler (`opo`)

The bootstrap compiler for opossum, written in C11 (no dependencies beyond a C
compiler). It will eventually self-host — be rewritten in opossum once the
language can compile itself.

## Build & run

```sh
sh build.sh                       # → compiler/build/opo
./build/opo version
./build/opo tokens ../examples/hello.opo
./build/opo ast ../examples/lib/shapes.opo
./build/opo check ../examples/lib/safe_math.opo
./build/opo run ../examples/hello.opo      # → compiles to a native binary and runs
```

## Test

```sh
sh tests/run.sh                   # unit tests + smoke-lex every example
```

## Layout

```
src/
  token.h    token kinds (X-macro) + Token struct
  token.c    kind names + keyword lookup
  lexer.h    TokenList
  lexer.c    source bytes → tokens
  ast.h      node kinds (X-macro) + Node struct
  ast.c      node alloc/free + pretty printer
  parser.h   ParseResult
  parser.c   tokens → AST (recursive descent + precedence climbing)
  diag.h     Diagnostic / Diagnostics
  diag.c     structured diagnostics (codes, locations) + printer
  sema.h     sema_analyze + diagnostic codes
  sema.c     name resolution + structural/effect checks
  codegen.h  codegen_c
  codegen.c  AST → C source (backend phase A)
  main.c     `opo` CLI driver
tests/
  test_lexer.c    lexer unit tests
  test_parser.c   parser unit tests
  test_sema.c     sema unit tests
  run.sh          test runner
```

## Roadmap

The pipeline, milestone by milestone. Each is independently runnable/testable.

- [x] **1. Lexer** — `opo tokens` dumps the token stream; full operator/keyword set.
- [x] **2. Parser + AST** — `opo ast` prints the syntax tree; recursive descent +
      precedence climbing; parses all example files; error recovery (never hangs).
- [~] **3. Semantic analysis** — `opo check` + a structured-diagnostics engine.
  - [x] slice 1: name resolution; duplicate defs; assign-to-immutable; break/continue
        placement; throw/try effect checking; return-value correctness.
  - [x] slice 2: an expression typer enforcing the flagship "no-magic" rules — conditions
        must be `bool` (no truthiness), `&&`/`||`/`!` operands must be `bool`, no implicit
        numeric coercion (untyped literals adapt; `T(x)` converts explicitly), and typed
        `let`/`var` init + assignment compatibility. Inference is conservative: anything it
        can't resolve is `unknown` and never errors (so all 16 examples stay clean).
  - [ ] slice 3: fully resolve struct/enum/fn types (field, method, return, and call-arg
        typing) — needs a prelude/stdlib for the larger library examples.
- [~] **4. Code generation** — backend "phase A": emit C, compile with clang.
  - [x] slice 1: `opo build` / `opo run`; `hello.opo` → native arm64 binary
        (funcs, params, print/println, literals, arithmetic, return).
  - [x] slice 2a: control flow (`if`/`else`, `while`, `for`-range, `loop`, `break`/
        `continue`), recursion, and integer/float/bool printing via backend type
        inference. `fib.opo` runs natively.
  - [x] slice 2b: structs, struct literals, field access, and methods (value &
        pointer receivers, with auto-ref/deref). `rect.opo` runs natively.
  - [x] slice 2c: plain enums + `switch` (lowered to `?:` / if-else chains; multi-value
        and range arms, `else`). `colors.opo` runs natively.
  - [x] slice 2d: optionals (`T?`, `null`, `orelse`, `if let`) lowered to a tagged
        `Opt_<T>` struct, plus the `format(...)` builtin (`{}` → typed printf specs).
        `optionals.opo` runs natively.
  - [x] slice 2e: error handling — `error` sets, `throws`, `throw`, `try` (propagate),
        `catch` (by-value & by-binding). Throwing fns lower to a `Res_<T>{int err; T value;}`
        result (or `int` for void). `errors.opo` runs natively.
  - [x] slice 2f: `defer` / `errdefer` — registered LIFO, emitted at every scope exit
        (after the return value is captured); `errdefer` only on the error path. `defer.opo`
        runs natively. (Function-level scoping for now.)
  - [x] slice 2g: tagged unions — `enum` variants with payloads lower to a
        `{ Tag tag; union {...} u; }` struct; constructors to compound literals; payload-
        binding `switch` arms to a statement-expression that binds each field. `geometry.opo`
        runs natively.
  - [ ] slice 2h: optional chaining (`?.`), string ops, slices/arrays, generics/protocols
        → the remaining bigger examples (todo, safe_math, shapes).
  - later: backend phase B (emit aarch64 assembly), phase C (our own native backend).
- [~] **5. Tooling** — `opo fmt`, `opo test`, `opo fuzz`, structured diagnostics.
  - [x] `opo fmt` — the canonical formatter (`src/fmt.c`). Re-emits the AST in one
        style (2-space indent, same-line braces, one statement per line, minimal
        precedence-driven parens). Comments and blank-line grouping are recovered from
        the source by line number (the lexer drops them as trivia). Guarantees:
        `ast(fmt(x)) == ast(x)` and `fmt(fmt(x)) == fmt(x)` — both checked on all 16
        examples in `tests/run.sh`. `opo fmt <file>` prints; `-w` rewrites in place.
        (Known limit: the parser discards enum *payload labels*, so `circle(radius: f32)`
        formats as `circle(f32)`.)
  - [x] `opo test` — runs each `test` block, and each `fuzz` target on 16 fixed inputs, in a
        process of its own, so a trap fails that test by name and the rest still run.
  - [ ] `opo fuzz` (an input-searching runner); richer diagnostics (fix-its).

Design source of truth: [`../docs/SYNTAX.md`](../docs/SYNTAX.md).
```
