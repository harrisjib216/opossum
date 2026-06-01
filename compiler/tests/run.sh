#!/bin/sh
# Build + run unit tests, then smoke-lex and smoke-parse every example.
set -e
cd "$(dirname "$0")/.."
CC="${CC:-clang}"
CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -O2 -g"
mkdir -p build

echo "== lexer unit tests =="
$CC $CFLAGS -o build/test_lexer src/token.c src/lexer.c tests/test_lexer.c
./build/test_lexer

echo "== parser unit tests =="
$CC $CFLAGS -o build/test_parser src/token.c src/lexer.c src/ast.c src/parser.c \
    tests/test_parser.c
./build/test_parser

echo
echo "== smoke-lex + smoke-parse examples =="
sh build.sh >/dev/null
status=0
for f in $(find ../examples -name '*.opo' | sort); do
  if ./build/opo tokens "$f" >/dev/null 2>&1 && ./build/opo ast "$f" >/dev/null 2>&1; then
    printf "  ok    %s\n" "$f"
  else
    printf "  FAIL  %s\n" "$f"
    status=1
  fi
done

echo
if [ "$status" -eq 0 ]; then
  echo "all good ✅"
else
  echo "some examples failed ❌"
fi
exit $status
