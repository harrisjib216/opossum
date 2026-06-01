# opossum compiler (`opo`)

The bootstrap compiler for opossum, written in C11 (no dependencies beyond a C
compiler). It will eventually self-host — be rewritten in opossum once the
language can compile itself.

## Build & run

```sh
sh build.sh                       # → compiler/build/opo
./build/opo version
./build/opo tokens ../examples/hello.opo
./build/opo ast ../examples/shapes.opo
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
  main.c     `opo` CLI driver
tests/
  test_lexer.c    lexer unit tests
  test_parser.c   parser unit tests
  run.sh          test runner
```

## Roadmap

The pipeline, milestone by milestone. Each is independently runnable/testable.

- [x] **1. Lexer** — `opo tokens` dumps the token stream; full operator/keyword set.
- [x] **2. Parser + AST** — `opo ast` prints the syntax tree; recursive descent +
      precedence climbing; parses all example files; error recovery (never hangs).
- [ ] **3. Semantic analysis** — name resolution + type checking; the strict rules
      (no implicit coercion, strict bool, capabilities/effects, optionals).
- [ ] **4. Code generation** — emit C, compile with clang → native aarch64 binary
      (`opo build`, `opo run`). Reusing Zig's backend comes later.
- [ ] **5. Tooling** — `opo fmt`, `opo test`, `opo fuzz`, structured diagnostics.

Design source of truth: [`../docs/SYNTAX.md`](../docs/SYNTAX.md).
```
