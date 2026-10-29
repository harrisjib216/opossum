#!/bin/sh
# Build the opossum compiler (`opo`) with clang. No dependencies.
set -e
cd "$(dirname "$0")"
CC="${CC:-clang}"
# -Wno-overlength-strings: the generated-C runtime prelude is one big string
# literal that exceeds C99's guaranteed limit (clang handles it fine).
CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -Wno-overlength-strings -O2 -g"
mkdir -p build
$CC $CFLAGS -o build/opo src/token.c src/lexer.c src/ast.c src/parser.c \
    src/diag.c src/sema.c src/codegen.c src/mono.c src/aarch64.c src/macho.c src/fmt.c src/num.c src/comptime.c src/main.c
echo "built compiler/build/opo"
