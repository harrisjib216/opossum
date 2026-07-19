#!/bin/sh
# Build the opossum compiler (`opo`) with clang. No dependencies.
set -e
cd "$(dirname "$0")"
CC="${CC:-clang}"
CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -O2 -g"
mkdir -p build
$CC $CFLAGS -o build/opo src/token.c src/lexer.c src/ast.c src/parser.c \
    src/diag.c src/sema.c src/codegen.c src/mono.c src/fmt.c src/main.c
echo "built compiler/build/opo"
