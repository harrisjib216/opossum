#!/bin/sh
# Build + run unit tests, then smoke-lex and smoke-parse every example.
set -e
cd "$(dirname "$0")/.."
CC="${CC:-clang}"
CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -O2 -g"
mkdir -p build

# F24: every scratch file this suite writes lives in a per-run directory, and
# the compiler's own intermediates are per-process, so two test runs (or a test
# run and a hand compile) never overwrite each other's files. Set
# OPO_KEEP_SCRATCH=1 to keep the directory for post-mortems.
SCRATCH="/tmp/opo_test_$$"
rm -rf "$SCRATCH"; mkdir -p "$SCRATCH"
trap '[ "${OPO_KEEP_SCRATCH:-0}" = "1" ] || rm -rf "$SCRATCH"' EXIT
# GEN pins the driver's intermediates (see OPO_TMP_PREFIX in src/main.c) so the
# checks below can read back the C / assembly a backend actually emitted.
GEN="$SCRATCH/gen"
# This script runs under `set -e`, so a bare command that exits non-zero kills
# the run mid-section with no FAIL line — indistinguishable from a crash. The
# self-hosted compilers legitimately exit non-zero now (error[E9001] on a
# construct they cannot lower), so every bare `./build/opo run|build selfhost/…`
# ends in `|| true` and the check that follows it reports the empty output.

echo "== lexer unit tests =="
$CC $CFLAGS -o build/test_lexer src/token.c src/lexer.c tests/test_lexer.c
./build/test_lexer

echo "== parser unit tests =="
$CC $CFLAGS -o build/test_parser src/token.c src/lexer.c src/ast.c src/parser.c \
    tests/test_parser.c
./build/test_parser

echo "== sema unit tests =="
$CC $CFLAGS -o build/test_sema src/token.c src/lexer.c src/ast.c src/parser.c \
    src/diag.c src/sema.c src/num.c src/comptime.c tests/test_sema.c
./build/test_sema

echo
echo "== smoke check examples (lex + parse + analyze) =="
sh build.sh >/dev/null
status=0
for f in $(find ../examples -name '*.opo' | sort); do
  if ./build/opo tokens "$f" >/dev/null 2>&1 && ./build/opo ast "$f" >/dev/null 2>&1 \
     && ./build/opo check "$f" >/dev/null 2>&1; then
    printf "  ok    %s\n" "$f"
  else
    printf "  FAIL  %s\n" "$f"
    status=1
  fi
done

echo
echo "== opo fmt: round-trip (ast stable) + idempotent =="
for f in $(find ../examples -name '*.opo' | sort); do
  ./build/opo fmt "$f" > build/_f1.opo 2>/dev/null
  ./build/opo fmt build/_f1.opo > build/_f2.opo 2>/dev/null
  # idempotent: formatting twice is a fixed point
  if ! diff -q build/_f1.opo build/_f2.opo >/dev/null 2>&1; then
    printf "  FAIL  %s (not idempotent)\n" "$(basename "$f")"; status=1; continue
  fi
  # round-trip: formatting preserves the parse tree (allow the one known benign
  # diff: a dropped redundant paren shows up only as an ARG node's first token)
  ./build/opo ast "$f" >build/_a0 2>/dev/null
  ./build/opo ast build/_f1.opo >build/_a1 2>/dev/null
  d=$(diff build/_a0 build/_a1 | grep -c '^[<>]' || true)
  if [ "$d" -le 2 ]; then
    printf "  ok    %s\n" "$(basename "$f")"
  else
    printf "  FAIL  %s (ast changed: %s lines)\n" "$(basename "$f")" "$d"; status=1
  fi
done
rm -f build/_f1.opo build/_f2.opo build/_a0 build/_a1

echo
echo "== codegen end-to-end (opo run) =="
out=$(./build/opo run ../examples/hello.opo 2>/dev/null)
if [ "$out" = "hello from opossum 🐀" ]; then
  printf "  ok    hello.opo compiles and prints correctly\n"
else
  printf "  FAIL  hello.opo output was: %s\n" "$out"
  status=1
fi
fibout=$(./build/opo run ../examples/fib.opo 2>/dev/null | tail -1)
if [ "$fibout" = "fib(9) = 34" ]; then
  printf "  ok    fib.opo runs (recursion, for-range, if, integer printing)\n"
else
  printf "  FAIL  fib.opo last line was: %s\n" "$fibout"
  status=1
fi
rectout=$(./build/opo run ../examples/rect.opo 2>/dev/null | tail -1)
if [ "$rectout" = "scaled area = 48" ]; then
  printf "  ok    rect.opo runs (structs, methods, value & pointer receivers)\n"
else
  printf "  FAIL  rect.opo last line was: %s\n" "$rectout"
  status=1
fi
colorout=$(./build/opo run ../examples/colors.opo 2>/dev/null | tr '\n' ' ')
if [ "$colorout" = "green zero small medium big " ]; then
  printf "  ok    colors.opo runs (enums, switch expressions, ranges)\n"
else
  printf "  FAIL  colors.opo output was: %s\n" "$colorout"
  status=1
fi
optout=$(./build/opo run ../examples/optionals.opo 2>/dev/null | tr '\n' ' ')
if [ "$optout" = "maybe = 7 none = -1 if-let bound 7 half(4) = 2 half(3) = -1 mixed: 42 true hi " ]; then
  printf "  ok    optionals.opo runs (T?, null, orelse, if-let, format)\n"
else
  printf "  FAIL  optionals.opo output was: %s\n" "$optout"
  status=1
fi
errout=$(./build/opo run ../examples/errors.opo 2>/dev/null | tr '\n' ' ')
if [ "$errout" = "compute(10) = 25 checkedHalf(-4) = -1 compute(-2) failed: Negative " ]; then
  printf "  ok    errors.opo runs (throws, throw, try-propagate, catch)\n"
else
  printf "  FAIL  errors.opo output was: %s\n" "$errout"
  status=1
fi
deferout=$(./build/opo run ../examples/defer.opo 2>/dev/null | grep -cE "defer \(always\)|errdefer \(error only\)|main defer")
if [ "$deferout" = "4" ]; then
  printf "  ok    defer.opo runs (defer LIFO + errdefer on error path)\n"
else
  printf "  FAIL  defer.opo emitted %s cleanup lines (expected 4)\n" "$deferout"
  status=1
fi
geoout=$(./build/opo run ../examples/geometry.opo 2>/dev/null | tr '\n' ' ')
if [ "$geoout" = "circle area = 12.5664 rectangle area = 12 triangle area = 3 " ]; then
  printf "  ok    geometry.opo runs (tagged unions, payload-binding switch)\n"
else
  printf "  FAIL  geometry.opo output was: %s\n" "$geoout"
  status=1
fi
smout=$(./build/opo run ../examples/lib/safe_math.opo 2>/dev/null | grep -c "^ok  ")
if [ "$smout" = "5" ]; then
  printf "  ok    safe_math.opo tests pass (slices, string.toInt, optional-of-struct, contracts, wrapping operators, wrapTruncate, test runner)\n"
else
  printf "  FAIL  safe_math.opo passed %s/5 tests\n" "$smout"
  status=1
fi
iniout=$(./build/opo run ../examples/lib/ini.opo 2>/dev/null | tr '\n' '|')
if [ "$iniout" = "ok   parse reads key/value pairs and ignores comments|ok   ini parser survives arbitrary bytes (fuzz: 16 inputs)|all 2 tests passed|" ]; then
  printf "  ok    ini.opo test and fuzz target pass (Map, string split/slice/indexOf, if-let, optional compares)\n"
else
  printf "  FAIL  ini.opo printed: %s\n" "$iniout"
  status=1
fi
arout=$(./build/opo test ../examples/lib/arena.opo 2>/dev/null | grep -c "^ok  ")
if [ "$arout" = "1" ]; then
  printf "  ok    arena.opo tests pass (Arena.init/alloc/deinit — §11c memory model)\n"
else
  printf "  FAIL  arena.opo passed %s/1 tests\n" "$arout"
  status=1
fi
langout=$(./build/opo test ../examples/lib/language.opo 2>/dev/null | grep -c "^ok  ")
if [ "$langout" = "1" ]; then
  printf "  ok    language.opo tests pass (discard, multi-line, optional chaining, compound assign, arg coercion, capturing closures)\n"
else
  printf "  FAIL  language.opo passed %s/1 tests\n" "$langout"
  status=1
fi
ctout=$(./build/opo test ../examples/lib/comptime.opo 2>/dev/null | grep -c "^ok  ")
if [ "$ctout" = "1" ]; then
  printf "  ok    comptime.opo tests pass (comp expr folding, const refs, pure-fn eval, comp if — §13)\n"
else
  printf "  FAIL  comptime.opo passed %s/1 tests\n" "$ctout"
  status=1
fi
tvout=$(./build/opo test ../examples/lib/typesvalues.opo 2>/dev/null | grep -c "^ok  ")
if [ "$tvout" = "2" ]; then
  printf "  ok    typesvalues.opo tests pass (types-as-values: type-functions → generic structs — §13)\n"
else
  printf "  FAIL  typesvalues.opo passed %s/2 tests\n" "$tvout"
  status=1
fi
stdout=$(./build/opo test ../examples/lib/stdlib.opo 2>/dev/null | grep -c "^ok  ")
if [ "$stdout" = "1" ]; then
  printf "  ok    stdlib.opo tests pass (multi-file import: std.math compiled in from std/math.opo)\n"
else
  printf "  FAIL  stdlib.opo passed %s/1 tests\n" "$stdout"
  status=1
fi
arcout=$(./build/opo test ../examples/lib/arc.opo 2>/dev/null | grep -c "^ok  ")
if [ "$arcout" = "4" ]; then
  printf "  ok    arc.opo tests pass (ARC boxes + weak fields + weak-nil-on-dealloc + auto-free — §11a)\n"
else
  printf "  FAIL  arc.opo passed %s/4 tests\n" "$arcout"
  status=1
fi
rbout=$(./build/opo run ../examples/lib/ring_buffer.opo 2>/dev/null | grep -c "^ok  ")
if [ "$rbout" = "1" ]; then
  printf "  ok    ring_buffer.opo tests pass (generics/monomorphization, throwing methods, allocator)\n"
else
  printf "  FAIL  ring_buffer.opo passed %s/1 tests\n" "$rbout"
  status=1
fi
shout=$(./build/opo run ../examples/lib/shapes.opo 2>/dev/null | tr '\n' ' ')
if [ "$shout" = "circle has area 12.5664 rectangle has area 12 triangle has area 3 largest: 12 total:   27.5664 " ]; then
  printf "  ok    shapes.opo runs (protocols, extend, generic fns, closures/map/max)\n"
else
  printf "  FAIL  shapes.opo output was: %s\n" "$shout"
  status=1
fi
todoout=$(./build/opo test ../examples/app/todo.opo 2>/dev/null | grep -c "^ok  ")
if [ "$todoout" = "2" ]; then
  printf "  ok    todo.opo tests pass (capabilities: Console/FileSystem + fakes, args, opo test)\n"
else
  printf "  FAIL  todo.opo passed %s/2 tests\n" "$todoout"
  status=1
fi
# worker_pool: real threads → job order varies, so compare sorted output
wpout=$(./build/opo run ../examples/app/worker_pool.opo 2>/dev/null | sort | tr '\n' '|')
wpexp="all jobs complete|job 0 → 200 (19 bytes)|job 1 → 200 (24 bytes)|job 2 → 200 (24 bytes)|"
if [ "$wpout" = "$wpexp" ]; then
  printf "  ok    worker_pool.opo runs (channels, go, select, for-over-channel, Net stub)\n"
else
  printf "  FAIL  worker_pool.opo output was: %s\n" "$wpout"
  status=1
fi

echo
echo "== §17 contracts: requires / ensures / assert =="
# A contract condition is a bool, as an `if` condition is: `requires n` and
# `assert(n)` on an integer passed `opo check`, and C read them as "n is
# nonzero". `result` is the value an `ensures` clause's function returns, of
# its return type; a `requires`, or the `ensures` of a function that returns
# nothing, has no result to name: E0072 (the backends handed clang an
# undeclared `result`). Outside an `ensures`, `result` is an ordinary name.
contract_rejects() {  # $1 = label, $2 = line:col, $3 = code, $4 = text, $5 = program
  printf '%s\n' "$5" > $SCRATCH/opo_ctr.opo
  set +e
  ./build/opo check $SCRATCH/opo_ctr.opo > $SCRATCH/ctr.txt 2>&1; crc=$?
  set -e
  if [ "$crc" != "0" ] && grep -qF "opo_ctr.opo:$2: error[$3]: $4" $SCRATCH/ctr.txt &&
     grep -q ': 1 error(s)' $SCRATCH/ctr.txt; then
    printf "  ok    %s is error[%s] at %s\n" "$1" "$3" "$2"
  else
    printf "  FAIL  %s: expected only error[%s] at %s, got (rc %s): %s\n" "$1" "$3" "$2" "$crc" \
           "$(tr '\n' ' ' < $SCRATCH/ctr.txt)"; status=1
  fi
}
contract_rejects "requires on an integer" 3:12 E0009 '`requires` condition must be `bool`' \
'profile app
func f(n: i64) -> i64
  requires n
{ return n }
func main(ctx: Context) { ctx.io.println(format("{}", f(1))) }'
contract_rejects "ensures on an integer" 3:18 E0009 '`ensures` condition must be `bool`' \
'profile app
func f(n: i64) -> i64
  ensures result + 1
{ return n }
func main(ctx: Context) { ctx.io.println(format("{}", f(1))) }'
contract_rejects "assert on an integer" 3:12 E0009 '`assert` condition must be `bool`' \
'profile app
func f(n: i64) {
  assert(n - 1)
}
func main(ctx: Context) { f(2) }'
contract_rejects "result in a requires" 3:3 E0072 '`result` is the value `f` returns; a `requires` clause is checked before there is one' \
'profile app
func f(n: i64) -> i64
  requires result > 0
{ return n }
func main(ctx: Context) { ctx.io.println(format("{}", f(1))) }'
contract_rejects "result in the ensures of a function returning nothing" 3:3 E0072 '`result` is the value a function returns, and `f` returns nothing' \
'profile app
func f(n: i64)
  ensures result > 0
{ }
func main(ctx: Context) { f(1) }'
contract_rejects "result read in a body, outside any ensures" 3:10 E0070 '`result` is not declared: no binding, function, import or built-in has this name' \
'profile app
func f(n: i64) -> i64 {
  return result
}
func main(ctx: Context) { ctx.io.println(format("{}", f(1))) }'
contract_rejects "result of the wrong type" 3:18 E0011 'operator needs numeric operands' \
'profile app
func f(n: i64) -> i64
  ensures result == "x"
{ return n }
func main(ctx: Context) { ctx.io.println(format("{}", f(1))) }'
# a clause on a function with no body here was dropped unchecked by both
# backends: `@extern func labs(n: i64) -> i64 requires n > 0` ran labs(-5)
contract_rejects "requires on an @extern function" 3:3 E0073 'a `requires` clause on `labs` would never be checked: a clause is checked in its function'"'"'s body, and `labs` has none here (an `@extern` function or a protocol requirement)' \
'profile app
@extern func labs(n: i64) -> i64
  requires n > 0
func main(ctx: Context) { ctx.io.println(format("{}", labs(0 - 5))) }'
contract_rejects "ensures on a protocol requirement" 4:5 E0073 'an `ensures` clause on `area` would never be checked: a clause is checked in its function'"'"'s body, and `area` has none here (an `@extern` function or a protocol requirement)' \
'profile app
protocol Shape {
  func area(self) -> f64
    ensures result >= 0.0
}
func main(ctx: Context) { ctx.io.println("x") }'
printf 'profile app\nfunc f(n: i64, ok: bool) -> bool\n  requires n >= 0 && ok\n  ensures result == (n > 2)\n{ return n > 2 }\nfunc main(ctx: Context) {\n  assert(f(3, true))\n  ctx.io.println(format("{}", f(1, true)))\n}\n' > $SCRATCH/opo_ctr_ok.opo
if ./build/opo check $SCRATCH/opo_ctr_ok.opo >/dev/null 2>&1; then
  printf "  ok    bool contracts, a bool result and assert of a bool call pass opo check\n"
else
  printf "  FAIL  well-typed contracts were refused: %s\n" \
         "$(./build/opo check $SCRATCH/opo_ctr_ok.opo 2>&1 | tr '\n' ' ')"; status=1
fi
# A failed `requires`, `assert` or `unreachable` named the generated C file
# (`opo_gen_<pid>.c:<line>`), not the opossum source; a `requires` said only
# "assertion failed". Each now names its kind and the .opo file:line:col — an
# imported function's clause its own module.
ctrap() {  # $1 = backend (run|native), $2 = label, $3 = stdout before the trap, $4 = stderr line, $5 = program
  printf '%s\n' "$5" > $SCRATCH/opo_ctrap.opo
  set +e
  { ./build/opo "$1" $SCRATCH/opo_ctrap.opo > $SCRATCH/ctrap.out 2> $SCRATCH/ctrap.err; trc=$?; } 2>/dev/null
  set -e
  tout=$(tr '\n' ' ' < $SCRATCH/ctrap.out)
  if [ "$trc" != "0" ] && [ "$tout" = "$3" ] && grep -qxF "$4" $SCRATCH/ctrap.err; then
    printf "  ok    %s: %s traps: %s\n" "$1" "$2" "$4"
  else
    printf "  FAIL  %s: %s: rc %s, out '%s', err '%s' (want '%s' then '%s')\n" "$1" "$2" "$trc" \
           "$tout" "$(tr '\n' ' ' < $SCRATCH/ctrap.err)" "$3" "$4"; status=1
  fi
}
req_prog='profile app
func clampTo(x: i64, lo: i64, hi: i64) -> i64
  requires lo <= hi
{
  if x < lo { return lo }
  if x > hi { return hi }
  return x
}
func main(ctx: Context) {
  ctx.io.println(format("{}", clampTo(5, 0, 10)))
  ctx.io.println(format("{}", clampTo(5, 10, 0)))
  ctx.io.println("never")
}'
req_main_prog='profile app
const LIMIT = 3
func main(ctx: Context)
  requires LIMIT > 5
{ ctx.io.println("never") }'
mkdir -p $SCRATCH/ctrmod
printf 'profile app\npub func halve(a: i64) -> i64\n  requires a >= 0\n{\n  return a / 2\n}\n' > $SCRATCH/ctrmod/cmod.opo
printf 'profile app\nimport { halve } from cmod\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", halve(8)))\n  ctx.io.println(format("{}", halve(0 - 2)))\n}\n' > $SCRATCH/ctrmod/cmain.opo
opo_bin=$(pwd)/build/opo
req_all() {  # $1 = backend
  ctrap "$1" "a violated requires" "5 " "opossum: requires failed at $SCRATCH/opo_ctrap.opo:3:3" "$req_prog"
  ctrap "$1" "a violated requires on main" "" "opossum: requires failed at $SCRATCH/opo_ctrap.opo:4:3" \
        "$req_main_prog"
  set +e
  { (cd $SCRATCH/ctrmod && "$opo_bin" "$1" cmain.opo > out.txt 2> err.txt); mrc=$?; } 2>/dev/null
  set -e
  if [ "$mrc" != "0" ] && [ "$(cat $SCRATCH/ctrmod/out.txt)" = "4" ] &&
     grep -qxF "opossum: requires failed at ./cmod.opo:3:3" $SCRATCH/ctrmod/err.txt; then
    printf "  ok    %s: a requires in an imported module names that module: ./cmod.opo:3:3\n" "$1"
  else
    printf "  FAIL  %s: imported requires: rc %s out '%s' err '%s'\n" "$1" "$mrc" \
           "$(tr '\n' ' ' < $SCRATCH/ctrmod/out.txt)" "$(tr '\n' ' ' < $SCRATCH/ctrmod/err.txt)"; status=1
  fi
}
req_all run
# `ensures` was dropped everywhere: `half(7)` with `ensures result * 2 == a`
# returned 3. Each clause is now checked on every normal return, with `result`
# the value being returned, after the body's defers have run (the clause sees
# what the caller will); a `throws` function's clauses are not checked when it
# throws. Methods, generic functions, `extend` methods, and results that are
# strings, optionals, floats, bools, structs and thrown-or-returned values.
cat > $SCRATCH/opo_ens_base.opo <<'PROG'
profile app
error E { Neg }
struct Acc {
  total: i64
  func add(self: *Acc, n: i64) -> i64
    requires n >= 0
    ensures result == self.total
  {
    self.total = self.total + n
    if n == 7 { return 0 }
    return self.total
  }
  func bump(self: *Acc, k: i64) -> i64
    ensures self.total == 5
  {
    defer { self.total = k }
    self.total = 1
    return 7
  }
}
struct P {
  x: i64
  y: i64
  func sum(self) -> i64
    ensures result == self.x + self.y
  {
    if self.x == 9 { return 0 }
    return self.x + self.y
  }
}
func half(a: i64) -> i64
  ensures result * 2 == a
{
  if a == 4 { return 2 }
  return a / 2
}
func name(n: i64) -> string
  ensures result.len > 0
{
  if n == 0 { return "" }
  return format("n{}", n)
}
func find(n: i64) -> i64?
  ensures (result orelse 0) > 0
{
  if n > 0 { return n }
  return null
}
func parse(n: i64) throws -> i64
  ensures result > 0
{
  if n < 0 { throw error.Neg }
  return n
}
func setTo(n: i64) throws
  ensures n != 13
{
  if n < 0 { throw error.Neg }
}
func ratio(a: f64) -> f64
  ensures result < 10.0
{ return a / 2.0 }
func biggest<T>(a: T, b: T, wrong: bool) -> T
  ensures result >= a && result >= b
{
  if wrong { return b }
  if a > b { return a }
  return b
}
func check(b: bool) -> bool
  ensures result
{ return b }
PROG
ens_main() {  # $1 = main's body -> $SCRATCH/opo_ens.opo
  { cat $SCRATCH/opo_ens_base.opo; printf 'func main(ctx: Context) {\n  var acc = Acc{ total: 1 }\n  let nine = P{ x: 9, y: 1 }\n%s\n}\n' "$1"; } \
    > $SCRATCH/opo_ens.opo
}
ens_ok() {  # $1 = backend, $2 = expected stdout (lines joined by spaces)
  ens_main '  ctx.io.println(format("{} {} {} {}", acc.add(2), half(4), half(6), name(3)))
  let p = P{ x: 2, y: 5 }
  ctx.io.println(format("{} {} {}", p.sum(), find(2) orelse 0, parse(5) catch 0))
  ctx.io.println(format("{}", parse(0 - 5) catch 0 - 1))
  setTo(0 - 13) catch {}
  setTo(4) catch {}
  ctx.io.println(format("{} {} {} {}", ratio(3.0), biggest(1, 2, false), biggest(2.5, 0.5, false), check(true)))
  ctx.io.println(format("{} {}", acc.bump(5), acc.total))'
  set +e
  { ./build/opo "$1" $SCRATCH/opo_ens.opo > $SCRATCH/ens.out 2> $SCRATCH/ens.err; erc=$?; } 2>/dev/null
  set -e
  eout=$(tr '\n' ' ' < $SCRATCH/ens.out)
  if [ "$erc" = "0" ] && [ "$eout" = "$2" ]; then
    printf "  ok    %s: every kept ensures passes, on each return path and shape: %s\n" "$1" "$eout"
  else
    printf "  FAIL  %s: kept ensures: rc %s, out '%s', err '%s'\n" "$1" "$erc" "$eout" \
           "$(tr '\n' ' ' < $SCRATCH/ens.err)"; status=1
  fi
}
ens_trap() {  # $1 = backend, $2 = the call, $3 = the clause's line:col
  ens_main "  ctx.io.println(\"start\")
  ctx.io.println(format(\"{}\", $2))
  ctx.io.println(\"never\")"
  set +e
  { ./build/opo "$1" $SCRATCH/opo_ens.opo > $SCRATCH/ens.out 2> $SCRATCH/ens.err; erc=$?; } 2>/dev/null
  set -e
  want="opossum: ensures failed at $SCRATCH/opo_ens.opo:$3"
  if [ "$erc" != "0" ] && [ "$(tr '\n' ' ' < $SCRATCH/ens.out)" = "start " ] &&
     grep -qxF "$want" $SCRATCH/ens.err; then
    printf "  ok    %s: a broken ensures traps: %s -> ensures failed at %s\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: %s: rc %s, out '%s', err '%s' (want '%s')\n" "$1" "$2" "$erc" \
           "$(tr '\n' ' ' < $SCRATCH/ens.out)" "$(tr '\n' ' ' < $SCRATCH/ens.err)" "$want"; status=1
  fi
}
ens_all() {  # $1 = backend
  ens_ok "$1" "3 2 3 n3 7 2 5 -1 1.5 2 2.5 true 7 5 "
  ens_trap "$1" "half(7)" 32:3
  ens_trap "$1" "acc.add(7)" 7:5
  ens_trap "$1" "nine.sum()" 25:5
  ens_trap "$1" "name(0)" 38:3
  ens_trap "$1" "find(0) orelse 0" 44:3
  ens_trap "$1" "parse(0) catch 0" 50:3
  ens_trap "$1" "ratio(30.0)" 61:3
  ens_trap "$1" "biggest(500, 2, true)" 64:3
  ens_trap "$1" "check(false)" 71:3
  ens_trap "$1" "acc.bump(4)" 14:5
  ens_main '  setTo(13) catch {}
  ctx.io.println("never")'
  set +e
  { ./build/opo "$1" $SCRATCH/opo_ens.opo > $SCRATCH/ens.out 2> $SCRATCH/ens.err; erc=$?; } 2>/dev/null
  set -e
  if [ "$erc" != "0" ] && [ ! -s $SCRATCH/ens.out ] &&
     grep -qxF "opossum: ensures failed at $SCRATCH/opo_ens.opo:56:3" $SCRATCH/ens.err; then
    printf "  ok    %s: a throws-void function's ensures is checked when it returns\n" "$1"
  else
    printf "  FAIL  %s: setTo(13): rc %s, out '%s', err '%s'\n" "$1" "$erc" \
           "$(tr '\n' ' ' < $SCRATCH/ens.out)" "$(tr '\n' ' ' < $SCRATCH/ens.err)"; status=1
  fi
}
ens_all run
# a struct result and an `extend` method, in C (native has neither yet)
ens_c_extra() {  # $1 = main's body
  ens_main "$1"
  cat >> $SCRATCH/opo_ens.opo <<'PROG'
func origin(k: i64) -> P
  ensures result.x == k
{
  if k == 3 { return P{ x: 0, y: 0 } }
  return P{ x: k, y: 0 }
}
extend Acc {
  func twice(self) -> i64
    ensures result == self.total * 2
  {
    if self.total == 9 { return 0 }
    return self.total * 2
  }
}
PROG
  set +e
  { ./build/opo run $SCRATCH/opo_ens.opo > $SCRATCH/ens.out 2> $SCRATCH/ens.err; erc=$?; } 2>/dev/null
  set -e
}
ens_c_extra '  ctx.io.println(format("{} {}", origin(4).x, acc.twice()))
  ctx.io.println(format("{}", origin(3).x))'
if [ "$erc" != "0" ] && [ "$(tr '\n' ' ' < $SCRATCH/ens.out)" = "4 2 " ] &&
   grep -qxF "opossum: ensures failed at $SCRATCH/opo_ens.opo:80:3" $SCRATCH/ens.err; then
  printf "  ok    run: an ensures on a struct result is checked: origin(3) traps\n"
else
  printf "  FAIL  run: struct result: rc %s, out '%s', err '%s'\n" "$erc" \
         "$(tr '\n' ' ' < $SCRATCH/ens.out)" "$(tr '\n' ' ' < $SCRATCH/ens.err)"; status=1
fi
ens_c_extra '  acc.total = 9
  ctx.io.println(format("{}", acc.twice()))'
if [ "$erc" != "0" ] && [ ! -s $SCRATCH/ens.out ] &&
   grep -qxF "opossum: ensures failed at $SCRATCH/opo_ens.opo:87:5" $SCRATCH/ens.err; then
  printf "  ok    run: an ensures on an extend method is checked\n"
else
  printf "  FAIL  run: extend method: rc %s, out '%s', err '%s'\n" "$erc" \
         "$(tr '\n' ' ' < $SCRATCH/ens.out)" "$(tr '\n' ' ' < $SCRATCH/ens.err)"; status=1
fi
# shapes the wrapper cannot express yet are refused, not run unchecked
ens_refuses() {  # $1 = backend, $2 = label, $3 = line:col, $4 = program
  printf '%s\n' "$4" > $SCRATCH/opo_ensr.opo
  set +e
  ./build/opo "$1" $SCRATCH/opo_ensr.opo > $SCRATCH/ensr.txt 2>&1; rrc=$?
  set -e
  if [ "$rrc" != "0" ] && grep -q "opo_ensr.opo:$3: error\[E9001\]" $SCRATCH/ensr.txt; then
    printf "  ok    %s: %s is E9001 at %s\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: %s: rc %s: %s\n" "$1" "$2" "$rrc" "$(tr '\n' ' ' < $SCRATCH/ensr.txt)"; status=1
  fi
}
ens_refuses run "ensures on a [N]T result" 2:6 'profile app
func three(k: i64) -> [3]i64
  ensures result.len == 3
{ return [k, k, k] }
func main(ctx: Context) { let a = three(1)
 ctx.io.println(format("{}", a[0])) }'
ens_refuses run "a parameter named result" 2:8 'profile app
func f(result: i64) -> i64
  ensures result > 0
{ return result }
func main(ctx: Context) { ctx.io.println(format("{}", f(1))) }'
ens_refuses run "ensures on main" 2:6 'profile app
func main(ctx: Context)
  ensures true
{ ctx.io.println("ran") }'
# Natively `requires` was dropped too, and so was `ensures`: the same checks,
# with the same messages, under opo native and through our own Mach-O
# encoder (opo obj). A struct result is E9001 there, as returning one is.
req_all native
ens_all native
ens_refuses native "ensures on a [N]T result" 2:6 'profile app
func three(k: i64) -> [3]i64
  ensures result.len == 3
{ return [k, k, k] }
func main(ctx: Context) { let a = three(1)
 ctx.io.println(format("{}", a[0])) }'
ens_refuses native "a parameter named result" 2:8 'profile app
func f(result: i64) -> i64
  ensures result > 0
{ return result }
func main(ctx: Context) { ctx.io.println(format("{}", f(1))) }'
ens_refuses native "ensures on main" 2:6 'profile app
func main(ctx: Context)
  ensures true
{ ctx.io.println("ran") }'
ens_refuses native "ensures on a struct result" 3:6 'profile app
struct P { x: i64 }
func mk(k: i64) -> P
  ensures result.x == k
{ return P{ x: k } }
func main(ctx: Context) { ctx.io.println(format("{}", mk(1).x)) }'
# a string a clause makes is freed natively as the body's are: the count of
# live strings is what it is with the clauses taken out, and what C counts
# (each statement releases its temporaries, so the printed tag(i) is gone)
cat > $SCRATCH/opo_ctrstr.opo <<'PROG'
profile app
func tag(n: i64) -> string
  requires format("{}", n) != "13"
  ensures result == format("t{}", n) && result.len > 1
{
  return format("t{}", n)
}
func main(ctx: Context) {
  var i = 0
  while i < 3 {
    ctx.io.println(tag(i))
    i += 1
  }
  ctx.io.println(format("live {}", strLive()))
}
PROG
sed -e '/requires/d' -e '/ensures/d' $SCRATCH/opo_ctrstr.opo > $SCRATCH/opo_ctrstr2.opo
cs1=$(./build/opo native $SCRATCH/opo_ctrstr.opo 2>&1 | tr '\n' ' ')
cs2=$(./build/opo native $SCRATCH/opo_ctrstr2.opo 2>&1 | tr '\n' ' ')
if [ "$cs1" = "$cs2" ] && [ "$cs1" = "t0 t1 t2 live 0 " ] &&
   [ "$(./build/opo run $SCRATCH/opo_ctrstr.opo 2>&1 | tr '\n' ' ')" = "$cs1" ]; then
  printf "  ok    native: strings a contract makes are freed: %s\n" "$cs1"
else
  printf "  FAIL  native: contract strings: '%s' (without the clauses '%s')\n" "$cs1" "$cs2"; status=1
fi
ctrap obj "a violated requires" "5 " "opossum: requires failed at $SCRATCH/opo_ctrap.opo:3:3" "$req_prog"
ens_ok obj "3 2 3 n3 7 2 5 -1 1.5 2 2.5 true 7 5 "
ens_trap obj "half(7)" 32:3
ens_trap obj "parse(0) catch 0" 50:3
# `comp` evaluated a contracted function past its contract: `comp half(7)`
# folded to 3, so C printed 3 where native trapped. A call folds only when
# each clause holds; otherwise it is left to run, and its check traps (a
# top-level const that cannot fold is E9001).
cat > $SCRATCH/opo_ctcomp.opo <<'PROG'
profile app
func half(a: i64) -> i64
  requires a >= 0
  ensures result * 2 == a
{
  return a / 2
}
func main(ctx: Context) {
  let L = comp half(10)
  ctx.io.println(format("{}", L))
  let M = comp half(7)
  ctx.io.println(format("{}", M))
}
PROG
for be in run native; do
  set +e
  { ./build/opo $be $SCRATCH/opo_ctcomp.opo > $SCRATCH/ctcomp.out 2> $SCRATCH/ctcomp.err; ccrc=$?; } 2>/dev/null
  set -e
  if [ "$ccrc" != "0" ] && [ "$(tr '\n' ' ' < $SCRATCH/ctcomp.out)" = "5 " ] &&
     grep -qxF "opossum: ensures failed at $SCRATCH/opo_ctcomp.opo:4:3" $SCRATCH/ctcomp.err; then
    printf "  ok    %s: comp folds a call whose contract holds, and leaves a broken one to trap\n" "$be"
  else
    printf "  FAIL  %s: comp and contracts: rc %s out '%s' err '%s'\n" "$be" "$ccrc" \
           "$(tr '\n' ' ' < $SCRATCH/ctcomp.out)" "$(tr '\n' ' ' < $SCRATCH/ctcomp.err)"; status=1
  fi
done
printf 'profile app\nfunc half(a: i64) -> i64\n  requires a >= 0\n{\n  return a / 2\n}\nconst H = comp half(8)\nfunc main(ctx: Context) { ctx.io.println(format("{}", H)) }\n' > $SCRATCH/opo_ctcomp2.opo
cc1=$(./build/opo run $SCRATCH/opo_ctcomp2.opo 2>&1 || true)
sed -i.bak 's/comp half(8)/comp half(0 - 2)/' $SCRATCH/opo_ctcomp2.opo
set +e
./build/opo run $SCRATCH/opo_ctcomp2.opo > $SCRATCH/ctcomp2.txt 2>&1; cc2rc=$?
set -e
if [ "$cc1" = "4" ] && [ "$cc2rc" != "0" ] && grep -q "opo_ctcomp2.opo:7:7: error\[E9001\]" $SCRATCH/ctcomp2.txt; then
  printf "  ok    run: a top-level comp call folds when its requires holds (4), is E9001 when not\n"
else
  printf "  FAIL  top-level comp past a requires: rc %s: %s\n" "$cc2rc" "$(tr '\n' ' ' < $SCRATCH/ctcomp2.txt)"; status=1
fi
# `assert` and `unreachable` named the generated C file too; they name the
# .opo file:line:col of the `assert` or `unreachable` now. Natively `assert`
# lowered to `bl _assert`, which nothing defines (the program did not link),
# and `unreachable` was E9001; both trap with the same message now.
asrt_prog='profile app
func check(n: i64) {
  assert(n > 99)
}
func main(ctx: Context) {
  ctx.io.println("before")
  check(500)
  check(5)
  ctx.io.println("never")
}'
unr_prog='profile app
func sign(x: i64) -> i64 {
  if x > 0 { return 1 }
  unreachable
}
func main(ctx: Context) {
  ctx.io.println(format("{}", sign(2)))
  ctx.io.println(format("{}", sign(0)))
}'
unr_or_prog='profile app
func find(k: i64) -> string? {
  if k > 0 { return "s" }
  return null
}
func main(ctx: Context) {
  ctx.io.println(find(1) orelse unreachable)
  ctx.io.println(find(0) orelse unreachable)
}'
for be in run native obj; do
  ctrap $be "a failed assert" "before " "opossum: assertion failed at $SCRATCH/opo_ctrap.opo:3:3" "$asrt_prog"
  ctrap $be "unreachable as a statement" "1 " \
        "opossum: reached unreachable code at $SCRATCH/opo_ctrap.opo:4:3" "$unr_prog"
  ctrap $be "orelse unreachable" "s " \
        "opossum: reached unreachable code at $SCRATCH/opo_ctrap.opo:8:33" "$unr_or_prog"
done

echo
echo "== opo test: each test in a process of its own =="
# A trap in one test aborted the whole runner: the tests after it never ran,
# and nothing named the one that failed. Each test now runs in a child
# process; a trap (which has printed its own message) or a crash fails that
# test, by name, and the runner goes on. The summary lines are unchanged.
cat > $SCRATCH/opo_tiso.opo <<'PROG'
profile app
error E { Bad }
func rec(n: i64) -> i64 { return rec(n + 1) + 1 }
func boom() throws -> i64 { throw error.Bad }
test "first" { assert(1 + 1 == 2) }
test "traps" {
  assert(1 + 1 == 3)
}
test "recurses forever" { assert(rec(0) > 0) }
test "throws" {
  let v = try boom()
  assert(v == 0)
}
test "overflows" {
  var x: u8 = 255
  x = x + 1
  assert(x == 0)
}
test "last" { assert(true) }
PROG
set +e
./build/opo test $SCRATCH/opo_tiso.opo > $SCRATCH/tiso.out 2> $SCRATCH/tiso.err; tirc=$?
./build/opo test $SCRATCH/opo_tiso.opo > $SCRATCH/tiso.both 2>&1
set -e
tiout=$(tr '\n' '|' < $SCRATCH/tiso.out)
tierr=$(grep -v '^opossum: the test crashed: ' $SCRATCH/tiso.err | tr '\n' '|')
tiwant="opossum: assertion failed at $SCRATCH/opo_tiso.opo:7:3|FAIL traps|FAIL recurses forever|FAIL throws|opossum: integer overflow in \`+\` on u8 at $SCRATCH/opo_tiso.opo:16:9|FAIL overflows|4 test(s) failed|"
if [ "$tirc" = "1" ] && [ "$tiout" = "ok   first|ok   last|" ] && [ "$tierr" = "$tiwant" ] &&
   [ "$(grep -c '^opossum: the test crashed: ' $SCRATCH/tiso.err || true)" = "1" ]; then
  printf "  ok    a trap, a crash, a throw and an overflow each fail their own test; the rest run\n"
else
  printf "  FAIL  isolated tests: rc %s out '%s' err '%s'\n" "$tirc" "$tiout" \
         "$(tr '\n' '|' < $SCRATCH/tiso.err)"; status=1
fi
# the same run with both streams in one file keeps the order things happened in
tiboth=$(grep -v '^opossum: the test crashed: ' $SCRATCH/tiso.both | tr '\n' '|')
if [ "$tiboth" = "ok   first|opossum: assertion failed at $SCRATCH/opo_tiso.opo:7:3|FAIL traps|FAIL recurses forever|FAIL throws|opossum: integer overflow in \`+\` on u8 at $SCRATCH/opo_tiso.opo:16:9|FAIL overflows|ok   last|4 test(s) failed|" ]; then
  printf "  ok    interleaved output stays in order (2>&1)\n"
else
  printf "  FAIL  interleaved runner output: %s\n" "$tiboth"; status=1
fi
# a file without `main` runs the same runner under opo run
set +e
./build/opo run $SCRATCH/opo_tiso.opo > $SCRATCH/tiso_r.out 2>/dev/null; trrc=$?
set -e
if [ "$trrc" = "1" ] && [ "$(tr '\n' '|' < $SCRATCH/tiso_r.out)" = "ok   first|ok   last|" ]; then
  printf "  ok    opo run of a test-only file isolates its tests too\n"
else
  printf "  FAIL  opo run of the test-only file: rc %s out '%s'\n" "$trrc" \
         "$(tr '\n' '|' < $SCRATCH/tiso_r.out)"; status=1
fi

# A file with no tests failed to link (no `main` for the runner); it says so.
printf 'profile app\npub func twice(n: i64) -> i64 { return n * 2 }\n' > $SCRATCH/opo_tnone.opo
printf 'profile app\nfunc main(ctx: Context) { ctx.io.println("main") }\n' > $SCRATCH/opo_tnone2.opo
set +e
tn1=$(./build/opo test $SCRATCH/opo_tnone.opo 2>&1); tn1rc=$?
tn2=$(./build/opo test $SCRATCH/opo_tnone2.opo 2>&1); tn2rc=$?
set -e
if [ "$tn1" = "no tests to run" ] && [ "$tn1rc" = "0" ] && [ "$tn2" = "no tests to run" ] && [ "$tn2rc" = "0" ]; then
  printf "  ok    opo test of a file with no tests: \"no tests to run\", exit 0 (library or program)\n"
else
  printf "  FAIL  no tests: '%s' rc %s, '%s' rc %s\n" "$tn1" "$tn1rc" "$tn2" "$tn2rc"; status=1
fi

echo
echo "== _ = f() catch {} discards (C) =="
# A discarded call whose handler yields nothing — what a fuzz target writes,
# `_ = parse(text) catch {}` (examples/lib/ini.opo) — was E9001 ("a catch
# handler block that ends without a value"); nothing reads the value, so it
# is the statement `parse(text) catch {}`. `_ = try f()` likewise.
cat > $SCRATCH/opo_disc.opo <<'PROG'
profile app
error E { Bad }
var seen: i64 = 0
func parse(n: i64) throws -> i64 {
  seen = seen + 1
  if n < 0 { throw error.Bad }
  return n * 2
}
func both() throws {
  _ = try parse(3)
  _ = try parse(0 - 1)
  seen = seen + 100
}
func main(ctx: Context) {
  _ = parse(1) catch {}
  _ = parse(0 - 1) catch {}
  _ = parse(0 - 1) catch (e) { ctx.io.println(format("caught {}", e)) }
  both() catch {}
  ctx.io.println(format("seen {}", seen))
}
PROG
dgot=$(./build/opo run $SCRATCH/opo_disc.opo 2>&1 | tr '\n' ' ')
if [ "$dgot" = "caught Bad seen 5 " ]; then
  printf "  ok    _ = f() catch {} and _ = try f() run for effect: %s\n" "$dgot"
else
  printf "  FAIL  discarded catch/try printed: %s\n" "$dgot"; status=1
fi

echo
echo "== opo test runs fuzz targets on a fixed set of inputs =="
# `opo test` skipped `fuzz` blocks without a word: a body of `assert(false)`
# still reported "all 1 tests passed", and a fuzz-only file did not link (no
# `main`). Like `go test` running a fuzz target's seed corpus, each target
# now runs on 16 fixed inputs (ten edge cases, six seeded pseudo-random byte
# strings), each in a process of its own, and counts as a test. Returning
# or throwing is fine (§18); a trap or a crash fails it, naming the input.
printf 'profile app\ntest "plain" { assert(true) }\nfuzz "never true" (input: []byte) {\n  assert(false)\n}\n' > $SCRATCH/opo_fz1.opo
set +e
./build/opo test $SCRATCH/opo_fz1.opo > $SCRATCH/fz1.out 2> $SCRATCH/fz1.err; fz1rc=$?
set -e
if [ "$fz1rc" = "1" ] && [ "$(tr '\n' '|' < $SCRATCH/fz1.out)" = "ok   plain|" ] &&
   [ "$(tr '\n' '|' < $SCRATCH/fz1.err)" = "opossum: assertion failed at $SCRATCH/opo_fz1.opo:4:3|opossum: fuzz input 1 of 16 failed: \"\" (0 bytes)|FAIL never true|1 test(s) failed|" ]; then
  printf "  ok    a fuzz body of assert(false) fails, on the empty input, by name\n"
else
  printf "  FAIL  assert(false) fuzz: rc %s out '%s' err '%s'\n" "$fz1rc" \
         "$(tr '\n' '|' < $SCRATCH/fz1.out)" "$(tr '\n' '|' < $SCRATCH/fz1.err)"; status=1
fi
# the inputs are the same every run: their lengths, and their byte sums
printf 'profile core\nfuzz "lengths" (input: []byte) {\n  println(input.len)\n}\nfuzz "sums" (input: []byte) {\n  var sum: u64 = 0\n  for b in input { sum = sum + u64(b) }\n  println(sum)\n}\n' > $SCRATCH/opo_fz2.opo
fz2=$(./build/opo test $SCRATCH/opo_fz2.opo 2>&1 | tr '\n' ' ')
if [ "$fz2" = "0 1 1 1 2 1 6 12 5 1 11 30 4 64 63 6 ok   lengths (fuzz: 16 inputs) 0 0 255 48 94 10 330 1160 892 195 1220 3564 636 8169 8453 551 ok   sums (fuzz: 16 inputs) all 2 tests passed " ]; then
  printf "  ok    a fuzz-only file builds and runs every target on the same 16 inputs\n"
else
  printf "  FAIL  fuzz inputs: %s\n" "$fz2"; status=1
fi
# the failing input is named, escaped
printf 'profile app\nfuzz "minus one" (input: []byte) {\n  if input.len == 2 && input[0] == 45 { assert(false) }\n}\nfuzz "eleven" (input: []byte) {\n  assert(input.len != 11)\n}\n' > $SCRATCH/opo_fz3.opo
set +e
./build/opo test $SCRATCH/opo_fz3.opo > $SCRATCH/fz3.out 2> $SCRATCH/fz3.err; fz3rc=$?
set -e
if [ "$fz3rc" = "1" ] && [ ! -s $SCRATCH/fz3.out ] &&
   grep -qxF 'opossum: fuzz input 5 of 16 failed: "-1" (2 bytes)' $SCRATCH/fz3.err &&
   grep -qxF 'opossum: fuzz input 11 of 16 failed: "F=\x08\xc8\xfa\xe5=(=\x80p" (11 bytes)' $SCRATCH/fz3.err &&
   grep -qx 'FAIL minus one' $SCRATCH/fz3.err && grep -qx '2 test(s) failed' $SCRATCH/fz3.err; then
  printf "  ok    the first input that traps is reported, bytes escaped\n"
else
  printf "  FAIL  failing fuzz input report: rc %s err '%s'\n" "$fz3rc" "$(tr '\n' '|' < $SCRATCH/fz3.err)"; status=1
fi
# throwing is an outcome a fuzz target may have; and opo run of a file with
# no main runs its fuzz targets as well
printf 'profile app\nerror E { Bad }\nfunc no(b: []byte) throws -> i64 { throw error.Bad }\nfuzz "always throws" (input: []byte) {\n  let v = try no(input)\n  assert(v == 0)\n}\n' > $SCRATCH/opo_fz4.opo
fz4t=$(./build/opo test $SCRATCH/opo_fz4.opo 2>&1 | tr '\n' '|')
fz4r=$(./build/opo run $SCRATCH/opo_fz4.opo 2>&1 | tr '\n' '|')
if [ "$fz4t" = "ok   always throws (fuzz: 16 inputs)|all 1 tests passed|" ] && [ "$fz4r" = "$fz4t" ]; then
  printf "  ok    a fuzz target that throws on every input passes (opo test and opo run)\n"
else
  printf "  FAIL  throwing fuzz target: test '%s' run '%s'\n" "$fz4t" "$fz4r"; status=1
fi
# what the runner cannot run yet is refused, not skipped: a fuzz target that
# takes anything but one []byte, and a property-based `forall` test (it
# reached clang with its parameters undeclared)
fz_refuses() {  # $1 = label, $2 = line:col, $3 = text, $4 = program
  printf '%s\n' "$4" > $SCRATCH/opo_fzr.opo
  set +e
  ./build/opo test $SCRATCH/opo_fzr.opo > $SCRATCH/fzr.txt 2>&1; frc=$?
  set -e
  if [ "$frc" != "0" ] && grep -qF "opo_fzr.opo:$2: error[E9001]: code generation does not support $3 yet" $SCRATCH/fzr.txt; then
    printf "  ok    %s is E9001 at %s\n" "$1" "$2"
  else
    printf "  FAIL  %s: rc %s: %s\n" "$1" "$frc" "$(tr '\n' ' ' < $SCRATCH/fzr.txt)"; status=1
  fi
}
fz_refuses "a fuzz target taking a string" 2:6 'a fuzz target that does not take one `[]byte` input' 'profile app
fuzz "takes a string" (s: string) {
  assert(s.len >= 0)
}'
fz_refuses "a forall test" 2:6 'a property-based `forall` test' 'profile app
test "prop" forall (xs: []i32) {
  assert(xs.len >= 0)
}'

echo
echo "== eprint / eprintln write to stderr in every backend =="
# Natively `eprintln` and `eprint` wrote to stdout (gen_print ignored the
# stream), so `2>/dev/null` kept a line C sends to stderr. They write to
# stderr now, every kind of value, as C does.
cat > $SCRATCH/opo_eprint.opo <<'PROG'
profile app
func main(ctx: Context) {
  ctx.io.eprintln("to stderr")
  ctx.io.println("to stdout")
  ctx.io.eprintln(42)
  ctx.io.eprint(2.5)
  ctx.io.eprintln(true)
  let u: u64 = 18446744073709551615
  ctx.io.eprintln(u)
  ctx.io.eprintln(1000005.0)
  ctx.io.println(7)
}
PROG
for be in run native obj; do
  ./build/opo $be $SCRATCH/opo_eprint.opo > $SCRATCH/ep.out 2> $SCRATCH/ep.err || true
  epo=$(tr '\n' '|' < $SCRATCH/ep.out); epe=$(tr '\n' '|' < $SCRATCH/ep.err)
  if [ "$epo" = "to stdout|7|" ] && [ "$epe" = "to stderr|42|2.5true|18446744073709551615|1e+06|" ]; then
    printf "  ok    %s: eprint/eprintln go to stderr, println to stdout\n" "$be"
  else
    printf "  FAIL  %s: stdout '%s' stderr '%s'\n" "$be" "$epo" "$epe"; status=1
  fi
done

echo
echo "== native aarch64 backend (opo native) =="
# nd_runs <label> <want> <file> <backend>...: under each backend (run, native,
# obj) the program prints exactly <want> (its lines joined by |)
nd_runs() {
  ndl="$1"; ndw="$2"; ndf="$3"; shift 3
  for ndb in "$@"; do
    ndo=$(./build/opo "$ndb" "$ndf" 2>&1 | tr '\n' '|') || true
    if [ "$ndo" = "$ndw" ]; then
      printf "  ok    %s: %s\n" "$ndb" "$ndl"
    else
      printf "  FAIL  %s: %s printed %s (want %s)\n" "$ndb" "$ndl" "$ndo" "$ndw"; status=1
    fi
  done
}
# ndrefuse <label> <line:col> <message> <program>: native refuses it there
ndrefuse() {  # $1 = label, $2 = line:col, $3 = message, $4 = program
  printf '%s\n' "$4" > $SCRATCH/opo_nd_bad.opo
  if ./build/opo native $SCRATCH/opo_nd_bad.opo > $SCRATCH/nd_bad.txt 2>&1; then
    printf "  FAIL  native: %s was accepted\n" "$1"; status=1
  elif grep -qF "opo_nd_bad.opo:$2: error[E9001]: native backend does not support $3" $SCRATCH/nd_bad.txt; then
    printf "  ok    native: %s is E9001 at %s\n" "$1" "$2"
  else
    printf "  FAIL  native: %s: %s\n" "$1" "$(head -2 $SCRATCH/nd_bad.txt | tr '\n' ' ')"; status=1
  fi
}
# nd_elf <label> <want> <file>: `opo elf` builds it and, under QEMU, the UART
# says exactly <want> (lines joined by |) before the image halts
nd_elf() {
  if ! ./build/opo elf "$3" -o $SCRATCH/nd_elf.elf >$SCRATCH/nd_elf.txt 2>&1; then
    printf "  FAIL  opo elf: %s did not build: %s\n" "$1" "$(tr '\n' ' ' < $SCRATCH/nd_elf.txt)"; status=1
    return
  fi
  if ! command -v qemu-system-aarch64 >/dev/null 2>&1; then
    printf "  ok    opo elf: %s builds (no QEMU to boot it)\n" "$1"
    return
  fi
  qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/nd_elf.elf >$SCRATCH/nd_elf_q.txt 2>&1 &
  ndq=$!
  sleep 3
  kill "$ndq" >/dev/null 2>&1; wait "$ndq" 2>/dev/null
  ndo=$(grep -v '^qemu-system-aarch64: terminating' $SCRATCH/nd_elf_q.txt | tr -d '\r' | tr '\n' '|')
  if [ "$ndo" = "$2" ]; then
    printf "  ok    opo elf: %s, on QEMU\n" "$1"
  else
    printf "  FAIL  opo elf: %s printed %s on QEMU (want %s)\n" "$1" "$ndo" "$2"; status=1
  fi
}
nhello=$(./build/opo native ../examples/hello.opo 2>/dev/null)
if [ "$nhello" = "hello from opossum 🐀" ]; then
  printf "  ok    hello.opo native (string printing via emitted aarch64)\n"
else
  printf "  FAIL  hello.opo native output was: %s\n" "$nhello"
  status=1
fi
nfib=$(./build/opo native ../examples/fib.opo 2>/dev/null | tr '\n' ' ')
if [ "$nfib" = "fib(0) = 0 fib(1) = 1 fib(2) = 1 fib(3) = 2 fib(4) = 3 fib(5) = 5 fib(6) = 8 fib(7) = 13 fib(8) = 21 fib(9) = 34 " ]; then
  printf "  ok    fib.opo native (recursion, loops, if, arithmetic via emitted aarch64)\n"
else
  printf "  FAIL  fib.opo native output was: %s\n" "$nfib"
  status=1
fi
ncolors=$(./build/opo native ../examples/colors.opo 2>/dev/null | tr '\n' ' ')
if [ "$ncolors" = "green zero small medium big " ]; then
  printf "  ok    colors.opo native (enums + switch expressions via emitted aarch64)\n"
else
  printf "  FAIL  colors.opo native output was: %s\n" "$ncolors"
  status=1
fi
nrect=$(./build/opo native ../examples/rect.opo 2>/dev/null | tr '\n' ' ')
if [ "$nrect" = "area = 12 scaled area = 48 " ]; then
  printf "  ok    rect.opo native (structs, methods, value & pointer receivers via emitted aarch64)\n"
else
  printf "  FAIL  rect.opo native output was: %s\n" "$nrect"
  status=1
fi
# real floating point: fractional results must be exact (not integer-truncated)
cat > $SCRATCH/opo_fp_test.opo <<'FPEOF'
func half(v: f64) -> f64 { return v / 2.0 }
func main(ctx: Context) {
  ctx.io.println(half(7.0))
  ctx.io.println(1.0 + 0.5)
}
FPEOF
nfp=$(./build/opo native $SCRATCH/opo_fp_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$nfp" = "3.5 1.5 " ]; then
  printf "  ok    native floating point (fractional f64: division + add via s/d registers)\n"
else
  printf "  FAIL  native fp output was: %s\n" "$nfp"
  status=1
fi
# slices: array literals, .len, indexing, for-over-slice, slice fn args. (`[10,
# 20, 30, 40]` is a `[4]i64` (F49): handed to a `[]i32` it is E0012, and C summed
# its i64s read as i32s to 30.)
cat > $SCRATCH/opo_slice_test.opo <<'SLEOF'
func sumSlice(xs: []i64) -> i64 { var s: i64 = 0; for v in xs { s += v } return s }
func main(ctx: Context) {
  let xs = [10, 20, 30, 40]
  ctx.io.println(xs.len)
  ctx.io.println(xs[2])
  ctx.io.println(sumSlice(xs))
}
SLEOF
nsl=$(./build/opo native $SCRATCH/opo_slice_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$nsl" = "4 30 100 " ]; then
  printf "  ok    native slices (array literal, .len, index, for-over-slice, slice args)\n"
else
  printf "  FAIL  native slice output was: %s\n" "$nsl"
  status=1
fi
# §11d fixed arrays + slicing: `[N]T` value arrays, `a[lo..<hi]` / `a[lo..=hi]`
# sub-slices (a view over the same backing store), .len, indexing, nested
# re-slicing, for-over-sub-slice and passing a sub-slice as a []T argument.
cat > $SCRATCH/opo_arrslice_test.opo <<'ASEOF'
func sumSlice(xs: []i64) -> i64 {
  var s = 0
  for v in xs { s += v }
  return s
}
func main(ctx: Context) {
  let arr: [6]i64 = [1, 2, 3, 4, 5, 6]
  ctx.io.println(arr.len)
  let mid: []i64 = arr[1..<5]
  ctx.io.println(mid.len)
  ctx.io.println(mid[0])
  ctx.io.println(mid[3])
  let inner = mid[1..<3]
  ctx.io.println(inner.len)
  ctx.io.println(inner[0])
  ctx.io.println(sumSlice(arr[2..=4]))
  ctx.io.println(sumSlice(arr[0..<arr.len]))
  for v in arr[3..<6] { ctx.io.println(v) }
  let names: []string = ["a", "bb", "ccc", "dddd"]
  let ns = names[1..<3]
  ctx.io.println(ns.len)
  ctx.io.println(ns[1])
  let fs: []f64 = [1.5, 2.5, 3.5, 4.5]
  let gs = fs[1..=2]
  ctx.io.println(gs.len)
  ctx.io.println(gs[1])
}
ASEOF
asexp="6 4 2 5 2 3 12 21 4 5 6 2 ccc 2 3.5 "
cas=$(./build/opo run $SCRATCH/opo_arrslice_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$cas" = "$asexp" ]; then
  printf "  ok    C backend fixed arrays + a[lo..<hi] / a[lo..=hi] sub-slices (§11d)\n"
else
  printf "  FAIL  C backend array/slice output was: %s\n" "$cas"; status=1
fi
nas=$(./build/opo native $SCRATCH/opo_arrslice_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$nas" = "$cas" ] && [ "$nas" = "$asexp" ]; then
  printf "  ok    native fixed arrays + sub-slices match the C backend exactly\n"
else
  printf "  FAIL  native array/slice: got '%s' want '%s'\n" "$nas" "$cas"; status=1
fi
# a slice is a view: writing through it (or through a []T parameter) is visible
# in the array it was cut from, for int, float and string elements alike
cat > $SCRATCH/opo_slicewrite_test.opo <<'SWEOF'
func scale(xs: []i64) {
  var i = 0
  while i < xs.len {
    xs[i] = xs[i] * 10
    i += 1
  }
}
func main(ctx: Context) {
  var arr: [5]i64 = [1, 2, 3, 4, 5]
  scale(arr)
  for v in arr { ctx.io.println(v) }
  var sub = arr[1..<4]
  sub[0] -= 5
  sub[1] |= 1
  ctx.io.println(arr[1])
  ctx.io.println(arr[2])
  var fs: []f64 = [1.0, 2.0, 3.0]
  fs[1] += 0.5
  fs[2] *= 2.0
  ctx.io.println(fs[1])
  ctx.io.println(fs[2])
  var ns: []string = ["a", "b", "c"]
  ns[1] = "zz"
  ctx.io.println(ns[1])
}
SWEOF
swexp="10 20 30 40 50 15 31 2.5 6 zz "
csw=$(./build/opo run $SCRATCH/opo_slicewrite_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$csw" = "$swexp" ]; then
  printf "  ok    C backend slice element writes alias the backing array\n"
else
  printf "  FAIL  C backend slice-write output was: %s\n" "$csw"; status=1
fi
nsw=$(./build/opo native $SCRATCH/opo_slicewrite_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$nsw" = "$csw" ] && [ "$nsw" = "$swexp" ]; then
  printf "  ok    native slice element writes match the C backend exactly\n"
else
  printf "  FAIL  native slice-write: got '%s' want '%s'\n" "$nsw" "$csw"; status=1
fi
# a sub-slice must not be mistaken for one of its elements: slicing a []string
# yields a slice (not a string), slicing a slice-of-structs yields a slice
cat > $SCRATCH/opo_slicekind_test.opo <<'SKEOF'
struct P { x: i64  y: i64 }
func main(ctx: Context) {
  let ps = [P{x:1,y:2}, P{x:3,y:4}, P{x:5,y:6}]
  let qs = ps[1..=2]
  ctx.io.println(qs.len)
  ctx.io.println(qs[0].x)
  for p in qs { ctx.io.println(p.y) }
}
SKEOF
csk=$(./build/opo run $SCRATCH/opo_slicekind_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$csk" = "2 3 4 6 " ]; then
  printf "  ok    C backend sub-slices of a struct slice keep their element type\n"
else
  printf "  FAIL  C backend struct sub-slice output was: %s\n" "$csk"; status=1
fi
# strings as values: locals, params, struct fields, equality
cat > $SCRATCH/opo_str_test.opo <<'STEOF'
struct P { name: string  age: i32 }
func greet(who: string) -> string { return who }
func main(ctx: Context) {
  let p = P{ name: "Ada", age: 36 }
  ctx.io.println(greet(p.name))
  if p.name == "Ada" { ctx.io.println("eq") } else { ctx.io.println("ne") }
}
STEOF
nst=$(./build/opo native $SCRATCH/opo_str_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$nst" = "Ada eq " ]; then
  printf "  ok    native strings-as-values (locals/params/fields/equality)\n"
else
  printf "  FAIL  native string output was: %s\n" "$nst"
  status=1
fi
# bitwise: & | ^ << >> ~ and the compound assigns, against the C oracle.
# `-8 >> 2` is the asr-vs-lsr trap: >> is arithmetic, so it must print -2.
cat > $SCRATCH/opo_bit_test.opo <<'BWEOF'
func mix(a: i64, b: i64) -> i64 { return (a & b) | (a ^ b) }
func main(ctx: Context) {
  let a = 6
  let b = 3
  ctx.io.println(a & b)
  ctx.io.println(a | b)
  ctx.io.println(a ^ b)
  ctx.io.println(a << 2)
  ctx.io.println(a >> 1)
  ctx.io.println(~a)
  ctx.io.println(-8 >> 2)
  ctx.io.println(mix(a, b))
  var m = 1
  m |= 8
  m &= 12
  m ^= 5
  m <<= 3
  m >>= 1
  ctx.io.println(m)
}
BWEOF
cbw=$(./build/opo run $SCRATCH/opo_bit_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$cbw" = "2 7 5 24 3 -7 -2 7 52 " ]; then
  printf "  ok    C backend bitwise & | ^ << >> ~ + compound assigns\n"
else
  printf "  FAIL  C backend bitwise output was: %s\n" "$cbw"; status=1
fi
nbw=$(./build/opo native $SCRATCH/opo_bit_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$nbw" = "$cbw" ] && [ "$nbw" = "2 7 5 24 3 -7 -2 7 52 " ]; then
  printf "  ok    native bitwise & | ^ << >> ~ + compound assigns match the C compiler\n"
else
  printf "  FAIL  native bitwise: got '%s' want '%s'\n" "$nbw" "$cbw"
  status=1
fi
# struct equality: `a == b` / `a != b` compare field by field. String fields
# compare by content (each literal has its own address), floats by value.
cat > $SCRATCH/opo_structeq_test.opo <<'SEEOF'
struct Item { id: i64  price: f64  name: string  ok: bool }
func main(ctx: Context) {
  let a = Item{ id: 1, price: 2.5, name: "widget", ok: true }
  let b = Item{ id: 1, price: 2.5, name: "widget", ok: true }
  let c = Item{ id: 1, price: 2.5, name: "widgex", ok: true }
  let d = Item{ id: 1, price: 9.5, name: "widget", ok: true }
  let e = Item{ id: 2, price: 2.5, name: "widget", ok: false }
  ctx.io.println(format("eq {} {} {} {}", a == b, a == c, a == d, a == e))
  ctx.io.println(format("ne {} {} {} {}", a != b, a != c, a != d, a != e))
  if a == b { ctx.io.println("same") } else { ctx.io.println("diff") }
  if a != c { ctx.io.println("differ") } else { ctx.io.println("equal") }
}
SEEOF
cse=$(./build/opo run $SCRATCH/opo_structeq_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$cse" = "eq true false false false ne false true true true same differ " ]; then
  printf "  ok    C backend struct equality (== / != field-wise: int, float, string, bool)\n"
else
  printf "  FAIL  C backend struct equality output was: %s\n" "$cse"; status=1
fi
nse=$(OPO_TMP_PREFIX=$GEN ./build/opo native $SCRATCH/opo_structeq_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$nse" = "$cse" ] && [ "$nse" = "eq true false false false ne false true true true same differ " ]; then
  printf "  ok    native struct equality matches the C backend exactly\n"
else
  printf "  FAIL  native struct equality: got '%s' want '%s'\n" "$nse" "$cse"; status=1
fi
# the string field must be compared by content, not by pointer (by its whole
# length: _opo_str_cmp, since strcmp stopped at a 0 byte inside a string)
nsecmp=$(grep -c "bl	_opo_str_cmp" $GEN.s 2>/dev/null || true)
if [ "$nsecmp" -ge 1 ]; then
  printf "  ok    native struct equality compares string fields by content (_opo_str_cmp)\n"
else
  printf "  FAIL  native struct equality did not emit a string comparison for its string field\n"; status=1
fi
# nested structs: equality recurses into a struct-typed field
cat > $SCRATCH/opo_structeq_nested.opo <<'SNEOF'
struct Name { first: string  last: string }
struct Person { who: Name  age: i64 }
func main(ctx: Context) {
  let a = Person{ who: Name{ first: "Ada", last: "Lovelace" }, age: 36 }
  let b = Person{ who: Name{ first: "Ada", last: "Lovelace" }, age: 36 }
  let c = Person{ who: Name{ first: "Ada", last: "Byron" }, age: 36 }
  let d = Person{ who: Name{ first: "Ada", last: "Lovelace" }, age: 37 }
  ctx.io.println(format("{} {} {}", a == b, a == c, a == d))
  ctx.io.println(format("{} {} {}", a != b, a != c, a != d))
}
SNEOF
cns=$(./build/opo run $SCRATCH/opo_structeq_nested.opo 2>/dev/null | tr '\n' ' ')
if [ "$cns" = "true false false false true true " ]; then
  printf "  ok    C backend struct equality recurses into nested struct fields\n"
else
  printf "  FAIL  C backend nested struct equality output was: %s\n" "$cns"; status=1
fi
# natively a nested struct had no storage of its own, and its equality was
# E9001; a nested struct is laid out inline now, and compared field by field
for b in native obj; do
  nns=$(./build/opo $b $SCRATCH/opo_structeq_nested.opo 2>&1 | tr '\n' ' ') || true
  if [ "$nns" = "true false false false true true " ]; then
    printf "  ok    %s struct equality recurses into nested struct fields\n" "$b"
  else
    printf "  FAIL  %s nested struct equality printed: %s\n" "$b" "$nns"; status=1
  fi
done
# and either side may be any struct value: a call's result, a literal, a
# field, an element (natively only two locals could be compared). A float
# field compares as a float: 0.0 == -0.0, and NaN is not equal to itself.
cat > $SCRATCH/opo_structeq_any.opo <<'SNEOF'
profile app
enum Kind { a, b }
struct Name {
  first: string
  last: string
}
struct Person {
  who: Name
  age: i64
  k: Kind = Kind.a
  w: f64 = 0.0
}
func mk(first: string, age: i64) -> Person {
  return Person{ who: Name{ first: first, last: "L" }, age: age }
}
func main(ctx: Context) {
  let a = mk("Ada", 36)
  let b = mk(format("A{}", "da"), 36)
  ctx.io.println(format("{} {} {}", a == b, a == mk("Ada", 37), mk("x", 1) == mk("x", 1)))
  ctx.io.println(format("{} {}", a.who == b.who, a.who != Name{ first: "Ada", last: "M" }))
  let ps = [a, mk("Bo", 2)]
  ctx.io.println(format("{} {} {}", ps[0] == a, ps[1] == a, ps[1] != mk("Bo", 2)))
  let n = Person{ who: Name{ first: "Ada", last: "L" }, age: 36, k: Kind.b }
  ctx.io.println(format("{} {}", n == a, n.k == Kind.b))
  let z1 = Person{ who: a.who, age: 1, w: 0.0 }
  let z2 = Person{ who: a.who, age: 1, w: -0.0 }
  let zero = a.w
  let nan = zero / zero
  let z3 = Person{ who: a.who, age: 1, w: nan }
  ctx.io.println(format("{} {}", z1 == z2, z3 == z3))
}
SNEOF
nd_runs "struct equality on calls, literals, fields and elements; float fields as floats" "true false true|true true|true false false|false true|true false|" $SCRATCH/opo_structeq_any.opo run native obj
printf 'profile core\nstruct In {\n  s: string\n  n: i64\n}\nstruct Out {\n  i: In\n  f: f64\n}\nfunc mk(n: i64) -> Out {\n  return Out{ i: In{ s: "k", n: n }, f: 1.5 }\n}\nfunc main() {\n  println(mk(1) == mk(1))\n  println(mk(1) == mk(2))\n  println(mk(3).i != In{ s: "j", n: 3 })\n}\n' > $SCRATCH/opo_structeq_bare.opo
nd_runs "nested struct equality on a core profile" "true|false|true|" $SCRATCH/opo_structeq_bare.opo run native obj
nd_elf "nested struct equality (its own strcmp)" "true|false|true|" $SCRATCH/opo_structeq_bare.opo
# a struct holding a List has no structural equality — sema says so, clearly
cat > $SCRATCH/opo_structeq_reject.opo <<'SREOF'
struct Bag { items: List<i64>  label: string }
func main(ctx: Context) {
  var a = Bag{ items: List<i64>{}, label: "x" }
  var b = Bag{ items: List<i64>{}, label: "x" }
  if a == b { ctx.io.println("same") }
}
SREOF
crj=$(./build/opo check $SCRATCH/opo_structeq_reject.opo 2>&1 | tr '\n' ' ')
crjn=$(printf '%s' "$crj" | grep -c "has no structural equality" || true)
if [ "$crjn" -ge 1 ]; then
  printf "  ok    sema rejects == on a struct with a List field (clear diagnostic)\n"
else
  printf "  FAIL  struct-with-List equality was not rejected: %s\n" "$crj"; status=1
fi
rrj=$(./build/opo run $SCRATCH/opo_structeq_reject.opo 2>&1 | tr '\n' ' ')
nrj=$(./build/opo native $SCRATCH/opo_structeq_reject.opo 2>&1 | tr '\n' ' ')
rrjn=$(printf '%s' "$rrj" | grep -c "has no structural equality" || true)
nrjn=$(printf '%s' "$nrj" | grep -c "has no structural equality" || true)
if [ "$rrjn" -ge 1 ] && [ "$nrjn" -ge 1 ]; then
  printf "  ok    both backends refuse to compile that comparison (identically)\n"
else
  printf "  FAIL  backends disagreed on the rejection: run='%s' native='%s'\n" "$rrj" "$nrj"; status=1
fi
# generic FREE functions: `func maxOf<T>(a: T, b: T) -> T` is a template. T is
# inferred from the argument types at each call site and one concrete copy is
# emitted per distinct instantiation (maxOf_i64, firstOf_string, ...).
cat > $SCRATCH/opo_genfn_test.opo <<'GFEOF'
func maxOf<T>(a: T, b: T) -> T {
  if a > b { return a }
  return b
}
func firstOf<T>(a: T, b: T) -> T {
  return a
}
func lastOf<T>(a: T, b: T) -> T {
  return firstOf(b, a)
}
struct Tagged {
  n: i64
  func tag(self: Tagged) -> string { return firstOf("tag", "untag") }
}
func viaParams(ctx: Context, a: i64, s: string) {
  ctx.io.println(format("{} {}", maxOf(a, 7), lastOf(s, "zzz")))
}
func idOf<T>(a: T) -> T { return a }
func doubled(n: i64) -> i64 { return n * 2 }
func main(ctx: Context) {
  ctx.io.println(format("{} {}", maxOf(3, 9), maxOf(41, 17)))
  ctx.io.println(format("{} {}", firstOf("apple", "pear"), lastOf("apple", "pear")))
  let s: string = firstOf("annotated", "other")
  let n: i64 = lastOf(1, 2)
  ctx.io.println(format("{} {}", s, n))
  let t = Tagged{ n: 1 }
  ctx.io.println(format("{} {}", maxOf(1.5, 2.25), t.tag()))
  viaParams(ctx, 12, "param")
  // every argument is itself a call: T is inferred through the return types
  ctx.io.println(format("{} {}", idOf(idOf(5)), maxOf(doubled(4), idOf(3))))
}
GFEOF
cgf=$(./build/opo run $SCRATCH/opo_genfn_test.opo 2>/dev/null | tr '\n' ' ')
want_gf="9 41 apple pear annotated 2 2.25 tag 12 zzz 5 8 "
if [ "$cgf" = "$want_gf" ]; then
  printf "  ok    C backend monomorphizes generic free functions (i64, f64, string)\n"
else
  printf "  FAIL  C backend generic functions: got '%s' want '%s'\n" "$cgf" "$want_gf"; status=1
fi
ngf=$(./build/opo native $SCRATCH/opo_genfn_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$ngf" = "$cgf" ] && [ "$ngf" = "$want_gf" ]; then
  printf "  ok    native generic free functions match the C backend exactly\n"
else
  printf "  FAIL  native generic functions: got '%s' want '%s'\n" "$ngf" "$cgf"; status=1
fi
# two distinct instantiations of one template must become two distinct symbols,
# and no unspecialized `maxOf`/`firstOf` may survive into the emitted C
OPO_TMP_PREFIX=$GEN ./build/opo run $SCRATCH/opo_genfn_test.opo >/dev/null 2>&1
gfi=$(grep -c "maxOf_i64" $GEN.c 2>/dev/null || true)
gfs=$(grep -c "firstOf_string" $GEN.c 2>/dev/null || true)
gff=$(grep -c "maxOf_f64" $GEN.c 2>/dev/null || true)
gfbare=$(grep -cE '\b(maxOf|firstOf|lastOf)\(' $GEN.c 2>/dev/null || true)
if [ "$gfi" -ge 2 ] && [ "$gfs" -ge 2 ] && [ "$gff" -ge 2 ] && [ "$gfbare" -eq 0 ]; then
  printf "  ok    each instantiation is a separate symbol; no generic template is emitted\n"
else
  printf "  FAIL  monomorphization symbols: i64=%s string=%s f64=%s bare=%s\n" \
    "$gfi" "$gfs" "$gff" "$gfbare"; status=1
fi
OPO_TMP_PREFIX=$GEN ./build/opo native $SCRATCH/opo_genfn_test.opo >/dev/null 2>&1
ngfsym=$(grep -cE '^_(maxOf_i64|maxOf_f64|firstOf_string|firstOf_i64):' $GEN.s 2>/dev/null || true)
if [ "$ngfsym" -ge 4 ]; then
  printf "  ok    native emits one aarch64 function body per instantiation\n"
else
  printf "  FAIL  native monomorphized symbol count was %s (want >= 4)\n" "$ngfsym"; status=1
fi
cgex=$(./build/opo run ../examples/generics.opo 2>/dev/null | tr '\n' ' ')
ngex=$(./build/opo native ../examples/generics.opo 2>/dev/null | tr '\n' ' ')
want_gex="i64  9 41 f64  2.25 9.25 str  apple x str  annotated meth tagged widest 30 call 8 "
if [ "$cgex" = "$want_gex" ] && [ "$ngex" = "$want_gex" ]; then
  printf "  ok    generics.opo agrees across both backends (nested + method-body calls)\n"
else
  printf "  FAIL  generics.opo: run='%s' native='%s'\n" "$cgex" "$ngex"; status=1
fi
nopt=$(./build/opo native ../examples/optionals.opo 2>/dev/null | tr '\n' ' ')
if [ "$nopt" = "maybe = 7 none = -1 if-let bound 7 half(4) = 2 half(3) = -1 mixed: 42 true hi " ]; then
  printf "  ok    optionals.opo native (T?/null/orelse/if-let + format)\n"
else
  printf "  FAIL  optionals.opo native output was: %s\n" "$nopt"
  status=1
fi
nerr=$(./build/opo native ../examples/errors.opo 2>/dev/null | tr '\n' ' ')
if [ "$nerr" = "compute(10) = 25 checkedHalf(-4) = -1 compute(-2) failed: Negative " ]; then
  printf "  ok    errors.opo native (throws/throw/try/catch, error names)\n"
else
  printf "  FAIL  errors.opo native output was: %s\n" "$nerr"
  status=1
fi
ndef=$(./build/opo native ../examples/defer.opo 2>/dev/null | grep -cE "defer|errdefer|caught|begin|got")
if [ "$ndef" = "8" ]; then
  printf "  ok    defer.opo native (defer/errdefer LIFO on success + error paths)\n"
else
  printf "  FAIL  defer.opo native emitted %s tracked lines (expected 8)\n" "$ndef"
  status=1
fi
ngeo=$(./build/opo native ../examples/geometry.opo 2>/dev/null | tr '\n' ' ')
if [ "$ngeo" = "circle area = 12.5664 rectangle area = 12 triangle area = 3 " ]; then
  printf "  ok    geometry.opo native (tagged unions + payload-binding switch)\n"
else
  printf "  FAIL  geometry.opo native output was: %s\n" "$ngeo"
  status=1
fi

echo
echo "== F47: a return value is computed before the defers run (C, native, obj, self-hosted) =="
# Natively `return x` ran the defers first and then read x: `var x = 1`,
# `defer { x = 5 }`, `return x` returned 5 (and `return x + 0`, a float, a u8
# and a returned [3]i64 the same way), and a returned string that a defer
# reassigned came back as the new one. C and the self-hosted backend returned
# 1. The value is computed first now, then the defers run; a string keeps the
# reference it took, so nothing leaks and nothing is freed early.
cat > $SCRATCH/opo_f47.opo <<'PROG'
profile app
error Bad { no }
func a1() -> i64 {
  var x: i64 = 1
  defer { x = 5 }
  return x
}
func a2() -> i64 {
  var x: i64 = 1
  defer { x = 5 }
  return x + 0
}
func a3(i: i64) -> string {
  var s = format("keep {}", i)
  defer { s = format("gone {}", i) }
  return s
}
func a4() -> i64? {
  var x: i64 = 1
  defer { x = 5 }
  return x
}
func a5() -> f64 {
  var x: f64 = 1.5
  defer { x = 5.5 }
  return x
}
func a6(ctx: Context, fail: bool) throws -> i64 {
  var x: i64 = 1
  defer { x = 5 }
  errdefer { ctx.io.println("errdefer ran") }
  if fail { throw error.no }
  return x
}
func a7(i: i64) -> string? {
  var s = format("opt {}", i)
  defer { s = "gone" }
  return s
}
func a9() -> [3]i64 {
  var xs: [3]i64 = [1, 2, 3]
  defer { xs[0] = 9 }
  return xs
}
func a10() -> u8 {
  var b: u8 = 7
  defer { b = 200 }
  return b
}
func a11(i: i64) throws -> string {
  var s = format("thr {}", i)
  defer { s = "gone" }
  return s
}
func work(ctx: Context) {
  ctx.io.println(a1())
  ctx.io.println(a2())
  ctx.io.println(a3(1))
  ctx.io.println(a4() orelse 0)
  ctx.io.println(a5())
  ctx.io.println(a6(ctx, false) catch 0)
  ctx.io.println(a6(ctx, true) catch 0)
  ctx.io.println(a7(2) orelse "none")
  let xs = a9()
  ctx.io.println(xs[0])
  ctx.io.println(a10())
  ctx.io.println(a11(3) catch "bad")
}
func main(ctx: Context) {
  let start = strLive()
  work(ctx)
  ctx.io.println(format("live {}", strLive() - start))
}
PROG
f47exp="1|1|keep 1|1|1.5|1|errdefer ran|0|opt 2|1|7|thr 3|live 0|"
for b in run native obj; do
  f47o=$(OPO_TMP_PREFIX=$SCRATCH/f47_$b ./build/opo $b $SCRATCH/opo_f47.opo 2>&1 | tr '\n' '|' || true)
  if [ "$f47o" = "$f47exp" ]; then
    printf "  ok    %s: return computes its value before the defers change it\n" "$b"
  else
    printf "  FAIL  %s return vs defer: %s (want %s)\n" "$b" "$f47o" "$f47exp"; status=1
  fi
done
# the returned string outlives the defer that releases the variable's: no
# use-after-free (Guard Malloc unmaps freed memory)
if [ -s $SCRATCH/f47_native.s ] && [ -f /usr/lib/libgmalloc.dylib ] && \
   clang -o $SCRATCH/f47_gm $SCRATCH/f47_native.s >/dev/null 2>&1; then
  f47g=$(DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib $SCRATCH/f47_gm 2>/dev/null | tr '\n' '|' || true)
  if [ "$f47g" = "$f47exp" ]; then
    printf "  ok    native: the same program runs clean under Guard Malloc\n"
  else
    printf "  FAIL  native return vs defer under Guard Malloc: %s\n" "$f47g"; status=1
  fi
else
  printf "  --    skipped the Guard Malloc run (no libgmalloc here)\n"
fi
cat > $SCRATCH/opo_f47sh.opo <<'PROG'
profile app
func a1() -> i64 {
  var x: i64 = 1
  defer { x = 5 }
  return x
}
func a2() -> i64 {
  var x: i64 = 1
  defer { x = 5 }
  return x + 0
}
func a5() -> f64 {
  var x: f64 = 1.5
  defer { x = 5.5 }
  return x
}
func main(ctx: Context) {
  ctx.io.println(format("{} {} {}", a1(), a2(), a5()))
}
PROG
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_f47sh.opo > $SCRATCH/opo_f47sh.s 2>/dev/null || true
f47s=$(clang $SCRATCH/opo_f47sh.s -o $SCRATCH/opo_f47sh 2>/dev/null && $SCRATCH/opo_f47sh 2>&1 || true)
if [ "$f47s" = "1 1 1.5" ]; then
  printf "  ok    self-hosted aarch64: return computes its value before the defers\n"
else
  printf "  FAIL  self-hosted aarch64 return vs defer: %s (want 1 1 1.5)\n" "$f47s"; status=1
fi

echo
echo "== a \`try\` that propagates runs the defers and errdefers (C, native, obj) =="
# Natively a failing `try f()` branched straight to the epilogue: the error
# came back but no defer or errdefer registered before it ran, so cleanup
# was silently skipped. C and the self-hosted backend ran them.
cat > $SCRATCH/opo_trydefer.opo <<'PROG'
profile app
error E { bad }
func inner(fail: bool) throws -> i64 {
  if fail { throw error.bad }
  return 7
}
func outer(ctx: Context, fail: bool) throws -> i64 {
  var x: i64 = 1
  defer { ctx.io.println("defer") }
  errdefer { ctx.io.println("errdefer") }
  let v = try inner(fail)
  x = v
  return x * 2
}
func strs(fail: bool) throws -> string {
  var s = format("s{}", 1)
  errdefer { s = "gone" }
  let v = try inner(fail)
  return format("{}{}", s, v)
}
func work(ctx: Context) {
  ctx.io.println(outer(ctx, false) catch -1)
  ctx.io.println(outer(ctx, true) catch -1)
  ctx.io.println(strs(false) catch "caught")
  ctx.io.println(strs(true) catch "caught")
}
func main(ctx: Context) {
  let start = strLive()
  work(ctx)
  ctx.io.println(format("live {}", strLive() - start))
}
PROG
for b in run native obj; do
  tdo=$(./build/opo $b $SCRATCH/opo_trydefer.opo 2>&1 | tr '\n' '|' || true)
  if [ "$tdo" = "defer|14|errdefer|defer|-1|s17|caught|live 0|" ]; then
    printf "  ok    %s: a propagating try runs the errdefers and defers before it returns\n" "$b"
  else
    printf "  FAIL  %s try/defer: %s (want defer|14|errdefer|defer|-1|s17|caught|live 0|)\n" "$b" "$tdo"; status=1
  fi
done

echo
echo "== numeric literals: separators, octal, binary (both backends agree) =="
# `1_000_000` used to reach C verbatim ("invalid suffix"); 0o755/0b1010 used to
# reach the native backend as a silent 0 (strtoll base-0 stops at 'o'/'b').
cat > $SCRATCH/opo_numlit_test.opo <<'NUMEOF'
enum Perm { none = 0b001, read = 0o7, write = 1_0 }
func permVal(p: Perm) -> i64 {
  return switch p {
    Perm.none => 1
    Perm.read => 7
    Perm.write => 10
  }
}
func main(ctx: Context) {
  ctx.io.println(1_000_000)
  ctx.io.println(0o755)
  ctx.io.println(0b1010)
  ctx.io.println(0xFF)
  ctx.io.println(0b1111_0000)
  ctx.io.println(0xFF_FF)
  ctx.io.println(0o10 * 0b11)
  ctx.io.println(1_000.5)
  ctx.io.println(permVal(Perm.write))
}
NUMEOF
numexp="1000000 493 10 255 240 65535 24 1000.5 10 "
cnum=$(./build/opo run $SCRATCH/opo_numlit_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$cnum" = "$numexp" ]; then
  printf "  ok    numeric literals C backend (1_000_000=1000000, 0o755=493, 0b1010=10)\n"
else
  printf "  FAIL  numeric literal C-backend output was: %s\n" "$cnum"
  status=1
fi
nnum=$(./build/opo native $SCRATCH/opo_numlit_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$nnum" = "$numexp" ]; then
  printf "  ok    numeric literals native (underscore/octal/binary values match)\n"
else
  printf "  FAIL  numeric literal native output was: %s\n" "$nnum"
  status=1
fi
if [ "$cnum" = "$nnum" ]; then
  printf "  ok    numeric literals: native output is identical to the C backend\n"
else
  printf "  FAIL  numeric literal backends disagree: C=%s native=%s\n" "$cnum" "$nnum"
  status=1
fi
# no raw `_`, `0o` or `0b` may survive into the emitted C
OPO_TMP_PREFIX=$GEN ./build/opo build $SCRATCH/opo_numlit_test.opo -o $SCRATCH/opo_numlit_bin >/dev/null 2>&1 || true
badlit=$(grep -cE "[^0-9A-Za-z_][0-9][0-9_]*_[0-9]|[^0-9A-Za-z_]0[oO][0-7]|[^0-9A-Za-z_]0[bB][01]" $GEN.c 2>/dev/null || true)
if [ "${badlit:-0}" = "0" ]; then
  printf "  ok    emitted C carries no raw opossum literal syntax (_ / 0o / 0b)\n"
else
  printf "  FAIL  emitted C still contains %s raw opossum numeric literals\n" "$badlit"
  status=1
fi
# the SELF-HOSTED backend must agree with the bootstrap on the same literals.
# (values stay under 65536: the self-hosted aarch64 backend still emits a single
#  `mov #imm`, so wider immediates are a separate gap.)
cat > $SCRATCH/opo_numlit_shrun.opo <<'NUMEOF'
func main(ctx: Context) { ctx.io.println(1_000 + 0o755 + 0b1010 + 0xFF) }
NUMEOF
shnumwant=$(./build/opo run $SCRATCH/opo_numlit_shrun.opo 2>/dev/null)
if command -v clang >/dev/null 2>&1; then
  cat > $SCRATCH/opo_numlit_sharm.opo <<'NUMEOF'
profile app
func run() { println(1_000 + 0o755 + 0b1010 + 0xFF) }
NUMEOF
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_numlit_sharm.opo > $SCRATCH/opo_numlit_sh.s 2>/dev/null || true
  clang $SCRATCH/opo_numlit_sh.s -o $SCRATCH/opo_numlit_shasm 2>/dev/null
  set +e; shnumgot=$($SCRATCH/opo_numlit_shasm 2>/dev/null); set -e
  if [ "$shnumgot" = "$shnumwant" ]; then
    printf "  ok    self-hosted aarch64 backend agrees on the same literals (%s)\n" "$shnumgot"
  else
    printf "  FAIL  self-hosted aarch64 numeric literals: got %s (expected %s)\n" "$shnumgot" "$shnumwant"
    status=1
  fi
else
  printf "  skip  clang not installed — self-hosted aarch64 literals not exercised\n"
fi

# F43: a numeric literal of any length reads as written. Each backend copied
# the token into a fixed buffer, so `0x` + 90 zeros + `ff` printed 0 and `1.` +
# 90 zeros + `e5` printed 1 (the exponent fell off the end), with no diagnostic.
z90=000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000
cat > $SCRATCH/opo_longlit.opo <<LLEOF
func main() {
  println(0x${z90}ff)
  println(1.${z90}e5)
  println(${z90}42)
  println(0.${z90}25e93)
  let u: u64 = 0x${z90}FFFF_FFFF_FFFF_FFFF
  println(u)
  println(0b${z90}101)
}
LLEOF
llwant="255 100000 42 250 18446744073709551615 5 "
for nb in run native; do
  llgot=$(./build/opo $nb $SCRATCH/opo_longlit.opo 2>&1 | tr '\n' ' ')
  if [ "$llgot" = "$llwant" ]; then
    printf "  ok    F43: long literals (90 leading zeros, a 90-digit fraction) read in full (opo %s)\n" "$nb"
  else
    printf "  FAIL  F43: long literals in opo %s printed: %s (want %s)\n" "$nb" "$llgot" "$llwant"; status=1
  fi
done
# the self-hosted lexer read no exponent at all (`2.5e3` was `2.5` then a name
# `e3`), its backends took `1e5` for an integer, and the aarch64 one kept the
# low 64 bits of a literal wider than that
if command -v clang >/dev/null 2>&1; then
  cat > $SCRATCH/opo_longlit_sh.opo <<LLEOF
profile app
func run() {
  println(0x${z90}ff)
  let f = 1.${z90}e5
  println(f)
  let g = 2.5e3
  println(g)
  let h = 1e2
  println(h)
}
LLEOF
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_longlit_sh.opo > $SCRATCH/opo_longlit_sh.s 2>/dev/null || true
  rm -f $SCRATCH/opo_longlit_shbin
  clang $SCRATCH/opo_longlit_sh.s -o $SCRATCH/opo_longlit_shbin 2>/dev/null || true
  set +e; llsh=$($SCRATCH/opo_longlit_shbin 2>/dev/null | tr '\n' ' '); set -e
  if [ "$llsh" = "255 100000 2500 100 " ]; then
    printf "  ok    F43: self-hosted aarch64 reads long literals and exponents (255 100000 2500 100)\n"
  else
    printf "  FAIL  F43: self-hosted aarch64 long literals/exponents printed: %s\n" "$llsh"; status=1
  fi
  printf 'profile app\nfunc run() {\n  println(0x1_0000_0000_0000_0005)\n}\n' > $SCRATCH/opo_widelit_sh.opo
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_widelit_sh.opo > $SCRATCH/opo_widelit_sh.out 2>&1 || true
  if grep -qF "opo_widelit_sh.opo:3:" $SCRATCH/opo_widelit_sh.out &&
     grep -qF 'error[E9001]: self-hosted backend does not support the integer literal `0x1_0000_0000_0000_0005` (wider than 64 bits)' $SCRATCH/opo_widelit_sh.out; then
    printf "  ok    F43: self-hosted aarch64 refuses a literal wider than 64 bits (E9001, located)\n"
  else
    printf "  FAIL  F43: self-hosted aarch64 on a 65-bit literal: %s\n" "$(head -c 300 $SCRATCH/opo_widelit_sh.out)"; status=1
  fi
fi

echo
echo "== F3: sized and unsigned integers keep their width and signedness =="
# Every integer used to be a signed 64-bit value in the operators and printing:
# `let a: u64 = 0; a -% 1` printed -1, `u8` 255 +% 1 printed 256, and a `[]u8`
# array literal was laid out as 8-byte words while being read back as bytes.
# One probe per type, each at its minimum and maximum; the expected values
# were computed independently (two's-complement wraparound at the type width,
# truncating division, arithmetic >> for signed, logical >> for unsigned).
# Anything that leaves the type is written with the wrapping operators, which is
# the only way to ask for wraparound now that + - * trap (SYNTAX.md 6).
sized_prog=$SCRATCH/opo_sized.opo
printf 'profile app\n\n' > $sized_prog
while read -r st slo shi; do
  sed -e "s/@T@/$st/g" -e "s/@LO@/$slo/g" -e "s/@HI@/$shi/g" >> $sized_prog <<'SZEOF'
func t_@T@(ctx: Context) {
  let lo: @T@ = @LO@
  let hi: @T@ = @HI@
  let one: @T@ = 1
  let three: @T@ = 3
  ctx.io.println(lo)
  ctx.io.println(hi)
  ctx.io.println(format("@T@ {} {} {} {} {} {} {} {}", lo, hi, hi +% one, lo -% one, hi *% 2, hi / three, hi % 7, lo % three))
  ctx.io.println(format("{} {} {} {} {} {} {} {}", hi >> 1, lo >> 1, hi << 1, one << 3, ~lo, ~hi, 0 -% one, hi & 0x5A))
  ctx.io.println(format("{} {} {} {} {} {} {} {} {} {}", lo < hi, hi > lo, hi - one > 5, lo -% one > 5, hi == lo -% one, lo <= one, ~one < one, ~one >> 1 > one, lo / three < one, hi / three >= hi))
  let d = lo -% one
  ctx.io.println(d)
  var x: @T@ = hi
  x = x +% one
  ctx.io.println(x)
  x = x -% 1
  x >>= 1
  ctx.io.println(x)
  ctx.io.println(add_@T@(hi, one))
}
func add_@T@(a: @T@, b: @T@) -> @T@ { return a +% b }

SZEOF
done <<'TYEOF'
i8 -128 127
i16 -32768 32767
i32 -2147483648 2147483647
i64 -9223372036854775808 9223372036854775807
isize -9223372036854775808 9223372036854775807
u8 0 255
u16 0 65535
u32 0 4294967295
u64 0 18446744073709551615
usize 0 18446744073709551615
byte 0 255
TYEOF
printf 'func main(ctx: Context) {\n' >> $sized_prog
for st in i8 i16 i32 i64 isize u8 u16 u32 u64 usize byte; do
  printf '  t_%s(ctx)\n' "$st" >> $sized_prog
done
printf '}\n' >> $sized_prog
cat > $SCRATCH/opo_sized.exp <<'SZEXP'
-128
127
i8 -128 127 -128 127 -2 42 1 -2
63 -64 -2 8 127 -128 -1 90
true true true true true true true false true false
127
-128
63
-128
-32768
32767
i16 -32768 32767 -32768 32767 -2 10922 0 -2
16383 -16384 -2 8 32767 -32768 -1 90
true true true true true true true false true false
32767
-32768
16383
-32768
-2147483648
2147483647
i32 -2147483648 2147483647 -2147483648 2147483647 -2 715827882 1 -2
1073741823 -1073741824 -2 8 2147483647 -2147483648 -1 90
true true true true true true true false true false
2147483647
-2147483648
1073741823
-2147483648
-9223372036854775808
9223372036854775807
i64 -9223372036854775808 9223372036854775807 -9223372036854775808 9223372036854775807 -2 3074457345618258602 0 -2
4611686018427387903 -4611686018427387904 -2 8 9223372036854775807 -9223372036854775808 -1 90
true true true true true true true false true false
9223372036854775807
-9223372036854775808
4611686018427387903
-9223372036854775808
-9223372036854775808
9223372036854775807
isize -9223372036854775808 9223372036854775807 -9223372036854775808 9223372036854775807 -2 3074457345618258602 0 -2
4611686018427387903 -4611686018427387904 -2 8 9223372036854775807 -9223372036854775808 -1 90
true true true true true true true false true false
9223372036854775807
-9223372036854775808
4611686018427387903
-9223372036854775808
0
255
u8 0 255 0 255 254 85 3 0
127 0 254 8 255 0 255 90
true true true true true true false true true false
255
0
127
0
0
65535
u16 0 65535 0 65535 65534 21845 1 0
32767 0 65534 8 65535 0 65535 90
true true true true true true false true true false
65535
0
32767
0
0
4294967295
u32 0 4294967295 0 4294967295 4294967294 1431655765 3 0
2147483647 0 4294967294 8 4294967295 0 4294967295 90
true true true true true true false true true false
4294967295
0
2147483647
0
0
18446744073709551615
u64 0 18446744073709551615 0 18446744073709551615 18446744073709551614 6148914691236517205 1 0
9223372036854775807 0 18446744073709551614 8 18446744073709551615 0 18446744073709551615 90
true true true true true true false true true false
18446744073709551615
0
9223372036854775807
0
0
18446744073709551615
usize 0 18446744073709551615 0 18446744073709551615 18446744073709551614 6148914691236517205 1 0
9223372036854775807 0 18446744073709551614 8 18446744073709551615 0 18446744073709551615 90
true true true true true true false true true false
18446744073709551615
0
9223372036854775807
0
0
255
byte 0 255 0 255 254 85 3 0
127 0 254 8 255 0 255 90
true true true true true true false true true false
255
0
127
0
SZEXP
if ./build/opo run $sized_prog > $SCRATCH/opo_sized.c.out 2>$SCRATCH/opo_sized.c.err &&
   diff $SCRATCH/opo_sized.exp $SCRATCH/opo_sized.c.out > $SCRATCH/opo_sized.c.diff; then
  printf "  ok    i8..i64, isize, u8..u64, usize, byte at min/max: every operator matches (C backend)\n"
else
  printf "  FAIL  sized integers (C backend) differ from the expected values:\n"
  head -8 $SCRATCH/opo_sized.c.diff; status=1
fi
# the audit's exact reproductions (F26): each printed a wrong answer before
cat > $SCRATCH/opo_sized_audit.opo <<'SAEOF'
profile app
func main(ctx: Context) {
  let a: u64 = 0
  ctx.io.println(a -% 1)
  ctx.io.println(a -% 1 > 5)
  let m: i32 = 2147483647
  ctx.io.println(m +% 1)
  let b: u8 = 255
  ctx.io.println(b +% 1)
  let f: u64 = 18446744073709551615
  ctx.io.println(format("{} {} {}", f, f >> 60, f / 3))
}
SAEOF
saexp="18446744073709551615 true -2147483648 0 18446744073709551615 15 6148914691236517205 "
sac=$(./build/opo run $SCRATCH/opo_sized_audit.opo 2>$SCRATCH/opo_sized_audit.err | tr '\n' ' ')
if [ "$sac" = "$saexp" ]; then
  printf "  ok    u64 0 -%% 1 is 18446744073709551615 (was -1) and > 5; i32 max +%% 1 wraps; u8 255 +%% 1 is 0 (C)\n"
else
  printf "  FAIL  audit reproductions (C backend) printed: %s\n" "$sac"; status=1
fi
if grep -q "warning" $SCRATCH/opo_sized_audit.err; then
  printf "  FAIL  a u64 literal above INT64_MAX still draws a C warning: %s\n" "$(head -1 $SCRATCH/opo_sized_audit.err)"; status=1
else
  printf "  ok    18446744073709551615 reaches C as an unsigned literal (no warning)\n"
fi
# sized values inside aggregates: struct fields, method returns, typed array
# literals, compound assignment through an index, and explicit conversions
cat > $SCRATCH/opo_sized_agg.opo <<'SGEOF'
profile app

struct Px {
  r: u8
  g: u8
  count: u32
  off: i16

  func bump(self: *Px) -> u8 { return self.r +% 1 }
}

func mk() -> u64 { return 18446744073709551615 }

func main(ctx: Context) {
  var p = Px{ r: 255, g: 16, count: 4294967295, off: -32768 }
  ctx.io.println(format("{} {} {} {}", p.r +% 1, p.count +% 1, p.off -% 1, p.g << 4))
  p.count = p.count +% 2
  ctx.io.println(p.count)
  ctx.io.println(p.bump())
  let big = mk()
  ctx.io.println(big)
  ctx.io.println(big / 2)
  ctx.io.println(big > 1)
  let xs: []u8 = [250, 5, 128]
  ctx.io.println(xs[0] +% xs[1] +% 1)
  var ys: []i8 = [127, -128]
  ys[0] = ys[0] +% 1
  ctx.io.println(ys[0])
  ys[1] = ys[1] -% 1
  ctx.io.println(ys[1])
  let w: i64 = -1
  ctx.io.println(wrapTruncate(u64, w))
  ctx.io.println(wrapTruncate(u32, w))
  ctx.io.println(wrapTruncate(i8, u8(200)))
  let q: u16 = 65535
  ctx.io.println(i32(q) + 1)
  ctx.io.println(wrapTruncate(u16, i32(q) + 1))
  for x in xs {
    ctx.io.println(x >> 1)
  }
}
SGEOF
sgexp="0 0 32767 0 1 0 18446744073709551615 9223372036854775807 true 0 -128 127 18446744073709551615 4294967295 -56 65536 0 125 2 64 "
sgc=$(./build/opo run $SCRATCH/opo_sized_agg.opo 2>/dev/null | tr '\n' ' ')
if [ "$sgc" = "$sgexp" ]; then
  printf "  ok    sized fields, method returns, []u8 / []i8 literals and conversions keep their width (C)\n"
else
  printf "  FAIL  sized aggregates (C backend) printed: %s\n" "$sgc"; status=1
fi

echo
echo "== F3 (native): opo native computes in the declared width too =="
# opo native used to compute every integer as a signed 64-bit value: `let a:
# u64 = 0` then `a - 1` printed -1 there, the largest i32 plus 1 was
# 2147483648 (it is -2147483648 in C), a u8 255 + 1 was 256, and `>>` was
# always arithmetic. The C backend is the oracle: the probes above run through
# both backends and must print byte-identical output, and the native output is
# also diffed against the same independently computed expected values.
if ./build/opo native $sized_prog > $SCRATCH/opo_sized.n.out 2>$SCRATCH/opo_sized.n.err &&
   diff $SCRATCH/opo_sized.exp $SCRATCH/opo_sized.n.out > $SCRATCH/opo_sized.n.diff; then
  printf "  ok    i8..i64, isize, u8..u64, usize, byte at min/max: every operator matches (native)\n"
else
  printf "  FAIL  sized integers (native) differ from the expected values:\n"
  head -8 $SCRATCH/opo_sized.n.diff; status=1
fi
if diff $SCRATCH/opo_sized.c.out $SCRATCH/opo_sized.n.out > /dev/null 2>&1; then
  printf "  ok    the two backends agree line for line on all 11 sized types\n"
else
  printf "  FAIL  opo run and opo native disagree on the sized-integer probe\n"; status=1
fi
# the audit's exact reproductions again, this time natively
san=$(./build/opo native $SCRATCH/opo_sized_audit.opo 2>/dev/null | tr '\n' ' ')
if [ "$san" = "$saexp" ]; then
  printf "  ok    u64 0 -%% 1 is 18446744073709551615 (was -1) and > 5; i32 max +%% 1 wraps; u8 255 +%% 1 is 0 (native)\n"
else
  printf "  FAIL  audit reproductions (native) printed: %s\n" "$san"; status=1
fi
sgn=$(./build/opo native $SCRATCH/opo_sized_agg.opo 2>/dev/null | tr '\n' ' ')
if [ "$sgn" = "$sgexp" ]; then
  printf "  ok    sized fields, method returns, []u8 / []i8 literals and conversions keep their width (native)\n"
else
  printf "  FAIL  sized aggregates (native) printed: %s\n" "$sgn"; status=1
fi
# the corners where an x-register backend goes wrong quietly: a shift count up
# to one below the width; the most negative value taken modulo -1; a value
# truncated by a conversion, by a call and by arithmetic; and an unsigned
# comparison against an all-bits-set u32, which must read as 4294967295 and not
# as -1. Expected values computed by hand. (The out-of-range spellings of these
# corners -- `neg - 300` on a u8, `c > -1` on a u32 -- are error[E0044] now, so
# the widths are exercised with values the types can hold; F26 covers the
# refusals. A conversion that means to truncate says so with wrapTruncate now:
# `u8(300)` is a compile error and `u8(n)` on an out-of-range n traps.
# A count at or past the width, and MIN / -1, now trap -- see the trap
# section -- so the counts here stay inside the width, and the subtraction that
# leaves a u8 asks for wrapping with -% instead of trapping -.)
cat > $SCRATCH/opo_sized_edge.opo <<'SEEOF'
profile app

struct Box { n: u32 }

func idu(x: u8) -> u8 { return x }
func mkusz() -> usize { return 18446744073709551615 }
func mku32() -> u32 { return 4294967295 }

func main(ctx: Context) {
  let a: u8 = 200
  let b: i8 = -100
  ctx.io.println(format("{} {} {} {}", a << 1, a >> 1, a << 7, a >> 7))
  ctx.io.println(format("{} {} {} {}", b << 1, b >> 1, b << 7, b >> 7))
  let u: u64 = 18446744073709551615
  ctx.io.println(format("{} {} {} {}", u >> 63, u << 63, u >> 1, u << 1))
  let s: i64 = -9223372036854775808
  ctx.io.println(format("{} {} {} {}", s >> 63, s >> 1, s / 3, s % 3))
  let m1: i64 = -1
  let m8: i8 = -128
  let n1: i8 = -1
  ctx.io.println(format("{} {} {} {}", s % m1, m8 % n1, s / 2, m8 / 2))
  let big = wrapTruncate(u8, 300)
  let neg: u8 = 0
  ctx.io.println(format("{} {}", big, neg -% 44))
  let z = mkusz()
  ctx.io.println(format("{} {} {}", z, z / 2, z > 1))
  ctx.io.println(idu(wrapTruncate(u8, 511)))
  var bx = Box{ n: 4294967295 }
  bx.n = bx.n +% 5
  ctx.io.println(bx.n)
  bx.n = bx.n / 3
  ctx.io.println(bx.n)
  let p: i32 = -7
  let q: i32 = 2
  ctx.io.println(format("{} {} {} {}", p / q, p % q, -p / q, -p % q))
  let c: u32 = 1
  let d = mku32()
  ctx.io.println(format("{} {} {}", c > d, c < d, c == 1))
}
SEEOF
cat > $SCRATCH/opo_sized_edge.exp <<'SEEXP'
144 100 0 1
56 -50 0 -1
1 9223372036854775808 9223372036854775807 18446744073709551614
-1 -4611686018427387904 -3074457345618258602 -2
0 0 -4611686018427387904 -64
44 212
18446744073709551615 9223372036854775807 true
255
4
1
-3 -1 3 1
false true true
SEEXP
./build/opo run $SCRATCH/opo_sized_edge.opo > $SCRATCH/opo_sized_edge.c.out 2>$SCRATCH/opo_sized_edge.c.err || true
./build/opo native $SCRATCH/opo_sized_edge.opo > $SCRATCH/opo_sized_edge.n.out 2>/dev/null || true
if diff $SCRATCH/opo_sized_edge.exp $SCRATCH/opo_sized_edge.c.out > $SCRATCH/opo_sized_edge.c.diff &&
   diff $SCRATCH/opo_sized_edge.exp $SCRATCH/opo_sized_edge.n.out > $SCRATCH/opo_sized_edge.n.diff; then
  printf "  ok    shift counts up to the width, i64 min %% -1, truncating conversions and calls: both backends\n"
else
  printf "  FAIL  sized-integer corners differ (C then native):\n"
  head -6 $SCRATCH/opo_sized_edge.c.diff; head -6 $SCRATCH/opo_sized_edge.n.diff; status=1
fi
if grep -q "warning" $SCRATCH/opo_sized_edge.c.err; then
  printf "  FAIL  the generated C draws a warning: %s\n" "$(head -1 $SCRATCH/opo_sized_edge.c.err)"; status=1
else
  printf "  ok    the C the corners lower to compiles without a single warning\n"
fi

echo
echo "== divide-by-zero and out-of-range shifts trap (SYNTAX.md 6, 17) =="
# Nothing trapped: `10 / 0` printed -1 in the C backend and 0 natively, `10 % 0`
# printed -1 and 10, i8 -128 / -1 printed -128, and a shift by the type's width
# or more answered 0 (or the sign fill). A divide-by-zero from a logic error is a
# bug, not a value (SYNTAX.md 17), so every one of these now aborts with a
# diagnostic naming the opossum file:line:col and a non-zero exit. Traps are
# unconditional — there is no release mode that removes them.
# $1 = label, $2 = message fragment that must appear, $3 = the body
num_trap() {
  printf 'profile app\n%s\nfunc main(ctx: Context) {\n  %s\n}\n' "$4" "$3" > $SCRATCH/opo_ntrap.opo
  for nb in run native; do
    if ./build/opo $nb $SCRATCH/opo_ntrap.opo >$SCRATCH/nt.txt 2>&1; then
      printf "  FAIL  %s did NOT trap in opo %s (printed: %s)\n" \
        "$1" "$nb" "$(tr '\n' ' ' < $SCRATCH/nt.txt)"; status=1
    elif grep -qF "$2" $SCRATCH/nt.txt; then
      printf "  ok    %s traps in opo %s\n" "$1" "$nb"
    else
      printf "  FAIL  %s failed in opo %s without the expected diagnostic: %s\n" \
        "$1" "$nb" "$(tr '\n' ' ' < $SCRATCH/nt.txt)"; status=1
    fi
  done
}
num_trap "10 / 0 (untyped int)" 'divide by zero in `/` on i64' \
  'let z = 0  ctx.io.println(10 / z)'
num_trap "10 % 0 (untyped int)" 'divide by zero in `%` on i64' \
  'let z = 0  ctx.io.println(10 % z)'
num_trap "u8 / 0" 'divide by zero in `/` on u8' \
  'let z: u8 = 0  let a: u8 = 10  ctx.io.println(a / z)'
num_trap "i32 % 0" 'divide by zero in `%` on i32' \
  'let z: i32 = 0  let a: i32 = 10  ctx.io.println(a % z)'
num_trap "x /= 0 on a local" 'divide by zero in `/` on i32' \
  'let z: i32 = 0  var a: i32 = 10  a /= z  ctx.io.println(a)'
num_trap "i8 min / -1" 'integer overflow in `/` on i8' \
  'let m: i8 = -128  let n: i8 = -1  ctx.io.println(m / n)'
num_trap "i64 min / -1" 'integer overflow in `/` on i64' \
  'let m: i64 = -9223372036854775808  let n: i64 = -1  ctx.io.println(m / n)'
# a shift count may have any integer type (§6), so these count with an i64,
# as they did before a count had to have the left operand's type
num_trap "u8 << 8 (count at the width)" 'out of range for u8 (width 8)' \
  'let a: u8 = 200  let n = 8  ctx.io.println(a << n)'
num_trap "u8 >> 8 (count at the width)" 'out of range for u8 (width 8)' \
  'let a: u8 = 200  let n = 8  ctx.io.println(a >> n)'
num_trap "i16 << 70 (count past the width)" 'out of range for i16 (width 16)' \
  'let a: i16 = 3  let n = 70  ctx.io.println(a << n)'
num_trap "i64 >> 64 (count at the width)" 'out of range for i64 (width 64)' \
  'let a: i64 = -8  let n = 64  ctx.io.println(a >> n)'
num_trap "u32 << -1 (negative count)" 'out of range for u32 (width 32)' \
  'let a: u32 = 1  let n = 0 - 1  ctx.io.println(a << n)'
num_trap "x <<= 32 on a local" 'out of range for u32 (width 32)' \
  'var a: u32 = 1  let n = 32  a <<= n  ctx.io.println(a)'
num_trap "u8 >> an i8 count of -3" 'out of range for u8 (width 8)' \
  'let a: u8 = 1  let n: i8 = -3  ctx.io.println(a >> n)'
num_trap "u8 << a u64 count of 2^32 + 8 (not read short)" 'out of range for u8 (width 8)' \
  'let a: u8 = 1  let n: u64 = 4294967304  ctx.io.println(a << n)'
num_trap "1 << n at a u8 shifts a u8" 'out of range for u8 (width 8)' \
  'let n = 9  let y: u8 = 1 << n  ctx.io.println(y)'
# the C message says which count it was; it read a negative one as unsigned
printf 'func main() {\n  let a: i32 = 1\n  let n = 0 - 1\n  println(a << n)\n}\n' > $SCRATCH/opo_negcount.opo
set +e; ./build/opo run $SCRATCH/opo_negcount.opo > $SCRATCH/negcount.txt 2>&1; set -e
if grep -qF 'shift count -1 out of range for i32 (width 32) at ' $SCRATCH/negcount.txt &&
   grep -qF 'opo_negcount.opo:4:13' $SCRATCH/negcount.txt; then
  printf "  ok    C: a negative i64 count of an i32 shift traps as -1, located\n"
else
  printf "  FAIL  C negative shift count: %s\n" "$(tr '\n' ' ' < $SCRATCH/negcount.txt)"; status=1
fi
# what a count of another type computes, in both backends
cat > $SCRATCH/opo_shiftmix.opo <<'SMEOF'
func main() {
  let a: u8 = 1
  let n: i64 = 7
  let b: u64 = 1
  let k: u8 = 63
  let c: i32 = -256
  let m: u16 = 4
  var d: u32 = 1
  let s: i8 = 31
  d <<= s
  let x = 1 << k
  let y: u8 = 1 << n
  let z: u64 = 3 << k
  println(format("{} {} {} {}", a << n, b << k, c >> m, d))
  println(format("{} {} {} {}", x, y, z, a << 3))
}
SMEOF
smwant="128 9223372036854775808 -16 2147483648|-9223372036854775808 128 9223372036854775808 8|"
for nb in run native; do
  set +e; smgot=$(./build/opo $nb $SCRATCH/opo_shiftmix.opo 2>&1 | tr '\n' '|'); set -e
  if [ "$smgot" = "$smwant" ]; then
    printf "  ok    a shift count of any integer type; the result has the shifted type (opo %s)\n" "$nb"
  else
    printf "  FAIL  mixed shift counts in opo %s printed: %s (want %s)\n" "$nb" "$smgot" "$smwant"; status=1
  fi
done
# what a shift may not be: a float shifted or counting, a negative constant count
shift_rejects() {  # $1 = label, $2 = expected diagnostic fragment, $3 = body
  printf 'func main() {\n  %s\n}\n' "$3" > $SCRATCH/opo_shbad.opo
  set +e; ./build/opo check $SCRATCH/opo_shbad.opo > $SCRATCH/shbad.txt 2>&1; rc=$?; set -e
  if [ "$rc" -ne 0 ] && grep -qF "$2" $SCRATCH/shbad.txt; then
    printf "  ok    %s is refused (%s)\n" "$1" "$2"
  else
    printf "  FAIL  %s: %s\n" "$1" "$(tr '\n' ' ' < $SCRATCH/shbad.txt)"; status=1
  fi
}
shift_rejects "a float shifted" 'opo_shbad.opo:2:35: error[E0011]: only an integer can be shifted' \
  'let f = 1.5  let n = 2  println(f << n)'
shift_rejects "a float count" 'opo_shbad.opo:2:44: error[E0011]: a shift count is an integer, of any integer type' \
  'let a: u8 = 1  let f = 2.5  println(a << f)'
shift_rejects "a negative constant count" 'opo_shbad.opo:2:31: error[E0044]: a constant shift count must be 0 or more' \
  'let a: u8 = 1  println(a << -1)'
shift_rejects "a constant that does not fit the type of its shift" 'opo_shbad.opo:2:31: error[E0044]: 300 does not fit in `u8`' \
  'let n: i64 = 2  let w: u8 = 300 << n  println(w)'
# i8 -128 % -1 is 0, not an overflow, and a divisor of 1 or 3 still divides
cat > $SCRATCH/opo_ntrap_ok.opo <<'NTOEOF'
profile app
func main(ctx: Context) {
  let m: i8 = -128
  let n: i8 = -1
  let one: i8 = 1
  let three: i64 = 3
  let sh: u8 = 7
  let w: u8 = 200
  ctx.io.println(format("{} {} {} {} {}", m % n, m / one, 100 / three, 100 % three, w >> sh))
}
NTOEOF
ntoexp="0 -128 33 1 1"
ntoc=$(./build/opo run $SCRATCH/opo_ntrap_ok.opo 2>&1)
ntonat=$(./build/opo native $SCRATCH/opo_ntrap_ok.opo 2>&1)
if [ "$ntoc" = "$ntoexp" ] && [ "$ntonat" = "$ntoexp" ]; then
  printf "  ok    min %% -1, / 1, / 3, %% 3 and a shift one below the width do not trap (both backends)\n"
else
  printf "  FAIL  legal division/shifts trapped or printed wrong: C=%s native=%s\n" "$ntoc" "$ntonat"; status=1
fi

echo
echo "== + - * trap on overflow; +% -% *% wrap (SYNTAX.md 6) =="
# Every sized integer wrapped silently: the largest i32 plus 1 was
# -2147483648, a u8 255 + 1 was 0, a u64 0 - 1 was the largest u64, and -(-128)
# on an i8 was -128 again. SYNTAX.md 6 says overflow traps and wraps only with
# the explicit +%% -%% *%% operators, so each of these now aborts with a
# diagnostic naming the operator, the type and the opossum file:line:col.
# Traps are unconditional: there is no release mode that removes them.
# num_trap() (defined above) runs each probe through opo run AND opo native.
num_trap "i32 max + 1" 'integer overflow in `+` on i32' \
  'let a: i32 = 2147483647  ctx.io.println(a + 1)'
num_trap "i8 min - 1" 'integer overflow in `-` on i8' \
  'let a: i8 = -128  ctx.io.println(a - 1)'
num_trap "u8 255 + 1" 'integer overflow in `+` on u8' \
  'let a: u8 = 255  ctx.io.println(a + 1)'
num_trap "u8 0 - 1 (unsigned underflow)" 'integer overflow in `-` on u8' \
  'let a: u8 = 0  ctx.io.println(a - 1)'
num_trap "i16 max * 2" 'integer overflow in `*` on i16' \
  'let a: i16 = 32767  ctx.io.println(a * 2)'
num_trap "u16 max * 2" 'integer overflow in `*` on u16' \
  'let a: u16 = 65535  ctx.io.println(a * 2)'
num_trap "u32 max + 1" 'integer overflow in `+` on u32' \
  'let a: u32 = 4294967295  ctx.io.println(a + 1)'
num_trap "i64 max + 1" 'integer overflow in `+` on i64' \
  'let a: i64 = 9223372036854775807  ctx.io.println(a + 1)'
num_trap "i64 min - 1" 'integer overflow in `-` on i64' \
  'let a: i64 = -9223372036854775808  ctx.io.println(a - 1)'
num_trap "u64 0 - 1 (unsigned underflow)" 'integer overflow in `-` on u64' \
  'let a: u64 = 0  ctx.io.println(a - 1)'
num_trap "u64 max + 1" 'integer overflow in `+` on u64' \
  'let a: u64 = 18446744073709551615  ctx.io.println(a + 1)'
num_trap "i64 4e9 * 4e9 (64-bit signed product)" 'integer overflow in `*` on i64' \
  'let a: i64 = 4000000000  ctx.io.println(a * a)'
num_trap "u64 4e12 * 4e12 (64-bit unsigned product)" 'integer overflow in `*` on u64' \
  'let a: u64 = 4000000000000  ctx.io.println(a * a)'
num_trap "x += 1 at i32 max (compound assign)" 'integer overflow in `+` on i32' \
  'var a: i32 = 2147483647  a += 1  ctx.io.println(a)'
num_trap "x *= 2 at u32 max (compound assign)" 'integer overflow in `*` on u32' \
  'var a: u32 = 4294967295  a *= 2  ctx.io.println(a)'
num_trap "x -= 1 at u8 0 (compound assign)" 'integer overflow in `-` on u8' \
  'var a: u8 = 0  a -= 1  ctx.io.println(a)'
num_trap "-x at i8 min (unary minus)" 'integer overflow in `-` on i8' \
  'let a: i8 = -128  ctx.io.println(-a)'
num_trap "-x at i64 min (unary minus)" 'integer overflow in `-` on i64' \
  'let a: i64 = -9223372036854775808  ctx.io.println(-a)'
num_trap "-x on a non-zero u8 (unary minus)" 'integer overflow in `-` on u8' \
  'let a: u8 = 5  ctx.io.println(-a)'
num_trap "overflow through a struct field" 'integer overflow in `+` on u32' \
  'var p = Q{ n: 4294967295 }  p.n = p.n + 1  ctx.io.println(p.n)' \
  'struct Q { n: u32 }'
num_trap "overflow through a slice element" 'integer overflow in `+` on i8' \
  'var ys: []i8 = [127]  ys[0] += 1  ctx.io.println(ys[0])'
num_trap "overflow inside a function's return" 'integer overflow in `*` on i32' \
  'let a: i32 = 100000  ctx.io.println(sq(a))' \
  'func sq(x: i32) -> i32 { return x * x }'
# an untyped integer is an i64 (SYNTAX.md 5), so it traps like a declared one
num_trap "untyped int max + 1" 'integer overflow in `+` on i64' \
  'let a = 9223372036854775807  ctx.io.println(a + 1)'
num_trap "untyped int min - 1" 'integer overflow in `-` on i64' \
  'let a = -9223372036854775808  ctx.io.println(a - 1)'
num_trap "untyped int 4e9 * 4e9" 'integer overflow in `*` on i64' \
  'let a = 4000000000  ctx.io.println(a * a)'
num_trap "untyped int x += 1 at max" 'integer overflow in `+` on i64' \
  'var a = 9223372036854775807  a += 1  ctx.io.println(a)'
num_trap "-x on the untyped int minimum" 'integer overflow in `-` on i64' \
  'let a = -9223372036854775808  ctx.io.println(-a)'
# the wrapping operators wrap at the type's width, at every width and both
# signednesses. Every line here would trap with + - *; expected values computed
# by hand (two's complement, modulo 2^width).
cat > $SCRATCH/opo_wrapops.opo <<'WOEOF'
profile app
func main(ctx: Context) {
  let i8hi: i8 = 127
  let i8lo: i8 = -128
  ctx.io.println(format("{} {} {}", i8hi +% 1, i8lo -% 1, i8hi *% 2))
  let u8hi: u8 = 255
  let u8lo: u8 = 0
  ctx.io.println(format("{} {} {}", u8hi +% 1, u8lo -% 1, u8hi *% 3))
  let i16hi: i16 = 32767
  ctx.io.println(format("{} {} {}", i16hi +% 1, i16hi *% 2, i16hi *% i16hi))
  let u32hi: u32 = 4294967295
  ctx.io.println(format("{} {} {}", u32hi +% 1, u32hi *% 2, u32hi *% u32hi))
  let i64hi: i64 = 9223372036854775807
  let i64lo: i64 = -9223372036854775808
  ctx.io.println(format("{} {} {}", i64hi +% 1, i64lo -% 1, i64hi *% 2))
  let u64hi: u64 = 18446744073709551615
  ctx.io.println(format("{} {} {}", u64hi +% 1, u64hi -% u64hi, u64hi *% 2))
  // precedence and associativity: *% binds tighter, both are left-associative
  ctx.io.println(format("{} {} {}", 2 +% 3 *% 4, 1 -% 2 -% 3, 0 -% u8hi))
}
WOEOF
cat > $SCRATCH/opo_wrapops.exp <<'WOEXP'
-128 127 -2
0 255 253
-32768 -2 1
0 4294967294 1
-9223372036854775808 9223372036854775807 -2
0 0 18446744073709551614
14 -4 1
WOEXP
for wb in run native; do
  ./build/opo $wb $SCRATCH/opo_wrapops.opo > $SCRATCH/opo_wrapops.$wb.out 2>&1 || true
  if diff -q $SCRATCH/opo_wrapops.exp $SCRATCH/opo_wrapops.$wb.out >/dev/null 2>&1; then
    printf "  ok    +%% -%% *%% wrap at i8/u8/i16/u32/i64/u64 width in opo %s\n" "$wb"
  else
    printf "  FAIL  wrapping operators in opo %s:\n" "$wb"
    diff $SCRATCH/opo_wrapops.exp $SCRATCH/opo_wrapops.$wb.out | head -6; status=1
  fi
done
# the values that must NOT trap: a negative literal is the type's minimum, not
# an overflow, and ordinary arithmetic well inside the range is untouched
cat > $SCRATCH/opo_nowrap.opo <<'NWEOF'
profile app
func main(ctx: Context) {
  let i8min: i8 = -128
  let i64min: i64 = -9223372036854775808
  let umin = -9223372036854775808
  let five = 5
  let b: u8 = 200
  ctx.io.println(format("{} {} {}", i8min, i64min, umin))
  ctx.io.println(format("{} {} {} {}", five + 1, five * 3, -five, b + 55))
  ctx.io.println(format("{} {} {}", i64min + 1, i8min + 1, 0 - five))
}
NWEOF
nwexp="-128 -9223372036854775808 -9223372036854775808 6 15 -5 255 -9223372036854775807 -127 -5 "
nwc=$(./build/opo run $SCRATCH/opo_nowrap.opo 2>&1 | tr '\n' ' ')
nwn=$(./build/opo native $SCRATCH/opo_nowrap.opo 2>&1 | tr '\n' ' ')
if [ "$nwc" = "$nwexp" ] && [ "$nwn" = "$nwexp" ]; then
  printf "  ok    a negative literal minimum and in-range arithmetic do not trap (both backends)\n"
else
  printf "  FAIL  in-range arithmetic trapped or printed wrong: C=%s native=%s\n" "$nwc" "$nwn"; status=1
fi
# a `comp` fold must not launder an overflow past the trap: the C backend folded
# `comp i64max + 1` to -9223372036854775808 and printed it, while opo native
# (which does not fold) trapped — the two backends disagreed, and the C answer
# was wrong. A constant expression is now exact (F33), so each of these is a
# compile error, located, in every backend: the value does not fit the i64 a
# `let` gives it, or it divides by zero.
const_compile_err() {  # $1 = label, $2 = expected diagnostic fragment, $3 = body
  printf 'profile app\nfunc main(ctx: Context) {\n  %s\n}\n' "$3" > $SCRATCH/opo_cerr.opo
  for nb in run native; do
    if ./build/opo $nb $SCRATCH/opo_cerr.opo >$SCRATCH/cerr.txt 2>&1; then
      printf "  FAIL  %s compiled in opo %s (printed: %s)\n" "$1" "$nb" "$(tr '\n' ' ' < $SCRATCH/cerr.txt)"; status=1
    elif grep -qF "$2" $SCRATCH/cerr.txt; then
      printf "  ok    %s is a compile error in opo %s\n" "$1" "$nb"
    else
      printf "  FAIL  %s in opo %s, without the expected diagnostic: %s\n" "$1" "$nb" "$(tr '\n' ' ' < $SCRATCH/cerr.txt)"; status=1
    fi
  done
}
const_compile_err "comp i64 max + 1" 'opo_cerr.opo:3:16: error[E0044]: 9223372036854775808 does not fit in `i64`' \
  'let x = comp 9223372036854775807 + 1  ctx.io.println(x)'
const_compile_err "comp 10 / 0" 'opo_cerr.opo:3:19: error[E0066]: division by zero in a constant expression' \
  'let x = comp 10 / 0  ctx.io.println(x)'
const_compile_err "comp 1 << 64" 'opo_cerr.opo:3:16: error[E0044]: 18446744073709551616 does not fit in `i64`' \
  'let x = comp 1 << 64  ctx.io.println(x)'
# the folds that are values, not overflows, still fold — and `comp -i64min` used
# to fold to -9223372036854775807 in the C backend (strtoll saturated)
cat > $SCRATCH/opo_compfold.opo <<'CFEOF'
profile app
func main(ctx: Context) {
  let m = comp -9223372036854775808
  ctx.io.println(format("{} {} {} {}", m, comp 1 << 10, comp 9223372036854775807 +% 1, comp 0 -% 1))
}
CFEOF
cfexp="-9223372036854775808 1024 -9223372036854775808 -1"
cfc=$(./build/opo run $SCRATCH/opo_compfold.opo 2>$SCRATCH/cf.err)
cfn=$(./build/opo native $SCRATCH/opo_compfold.opo 2>/dev/null)
if [ "$cfc" = "$cfexp" ] && [ "$cfn" = "$cfexp" ]; then
  printf "  ok    comp folds the i64 minimum and the wrapping operators, identically in both backends\n"
else
  printf "  FAIL  comp folding: C=%s native=%s want=%s\n" "$cfc" "$cfn" "$cfexp"; status=1
fi
if grep -q "warning" $SCRATCH/cf.err; then
  printf "  FAIL  a folded i64 minimum still draws a C warning: %s\n" "$(head -1 $SCRATCH/cf.err)"; status=1
else
  printf "  ok    a folded i64 minimum reaches C without a too-large-literal warning\n"
fi
# the spec lists no compound wrapping forms, so `+%=` must not quietly work
printf 'profile app\nfunc main(ctx: Context) {\n  var a: u8 = 1\n  a +%%= 2\n  ctx.io.println(a)\n}\n' > $SCRATCH/opo_wpcteq.opo
if ./build/opo check $SCRATCH/opo_wpcteq.opo >$SCRATCH/wpcteq.txt 2>&1; then
  printf "  FAIL  a +%%= 2 was accepted; the spec lists no compound wrapping operators\n"; status=1
else
  printf "  ok    a +%%= 2 is a parse error (no +%%= -%%= *%%= in the spec)\n"
fi
# a tagged-union payload carries its declared width too: the payload used to be
# stored and read back as a raw 64-bit word, so a u8 255 + 1 was 256 and a u64
# 0 - 1 was -1. (The C backend cannot infer the type of a tagged switch used as
# an expression at all — it reports E9001 — so the values here were computed by
# hand from the widths, and both native and our own object emitter must match.)
cat > $SCRATCH/opo_sized_tagged.opo <<'STEOF'
profile app
enum Val {
  small(v: u8)
  wide(w: u64)
  off(o: i16)
}
func main(ctx: Context) {
  let s = Val.small(255)
  let b = Val.wide(0)
  let c = Val.off(-32768)
  ctx.io.println(switch s { small(v) => v +% 1, wide(w) => w, off(o) => o })
  ctx.io.println(switch b { small(v) => v, wide(w) => w -% 1, off(o) => o })
  ctx.io.println(switch c { small(v) => v, wide(w) => w, off(o) => o -% 1 })
}
STEOF
stexp="0 18446744073709551615 32767 "
stn=$(./build/opo native $SCRATCH/opo_sized_tagged.opo 2>/dev/null | tr '\n' ' ')
sto=$(./build/opo obj $SCRATCH/opo_sized_tagged.opo 2>/dev/null | tr '\n' ' ')
if [ "$stn" = "$stexp" ] && [ "$sto" = "$stexp" ]; then
  printf "  ok    tagged-union payloads keep their width (u8 255 +%% 1 is 0, u64 0 -%% 1 is unsigned)\n"
else
  printf "  FAIL  tagged payload widths: native '%s' obj '%s' want '%s'\n" "$stn" "$sto" "$stexp"; status=1
fi
# the same payload name bound to two different types across arms: each binding
# is its own local (F32), so each arm reads its payload at its own width. The
# native backend used to give a name one frame slot and answer with the last
# arm's type, and then refused the program instead.
cat > $SCRATCH/opo_sized_tagged_clash.opo <<'SCEOF'
profile app
enum Val {
  small(v: u8)
  wide(v: u64)
}
func main(ctx: Context) {
  let s = Val.small(200)
  ctx.io.println(switch s { small(v) => v + 1, wide(v) => v })
  let w = Val.wide(18446744073709551615)
  ctx.io.println(switch w { small(v) => v + 1, wide(v) => v })
}
SCEOF
scc=$(./build/opo run $SCRATCH/opo_sized_tagged_clash.opo 2>&1 | tr '\n' '|' || true)
scout=$(./build/opo native $SCRATCH/opo_sized_tagged_clash.opo 2>&1 | tr '\n' '|' || true)
if [ "$scc" = "201|18446744073709551615|" ] && [ "$scout" = "$scc" ]; then
  printf "  ok    one payload name bound at two widths reads each arm's own (C and native)\n"
else
  printf "  FAIL  payload name at two widths: C '%s' native '%s'\n" "$scc" "$scout"; status=1
fi

# `x /= n` and `x %= n` on a local were not in the native backend's compound
# assignment table at all — it reported E9001 — and a hex / binary literal with
# a declared width, or a countdown loop on an unsigned counter, had nowhere to
# get the width from. All three emitters must now agree with the C backend.
cat > $SCRATCH/opo_sized_compound.opo <<'SXEOF'
profile app
func main(ctx: Context) {
  let h: u8 = 0xFF
  let o: u16 = 0b1111_1111_1111_1111
  ctx.io.println(format("{} {} {} {}", h, h +% 1, o, o +% 1))
  var m: u8 = 200
  m %= 7
  ctx.io.println(m)
  var w: u32 = 4294967295
  w /= 3
  ctx.io.println(w)
  var n: i8 = -128
  n /= 1
  ctx.io.println(n)
  let u: usize = 0
  var i: usize = 3
  while i > u {
    i -= 1
  }
  ctx.io.println(i)
}
SXEOF
sxexp="255 0 65535 0 4 1431655765 -128 0 "
sxc=$(./build/opo run $SCRATCH/opo_sized_compound.opo 2>/dev/null | tr '\n' ' ')
sxn=$(./build/opo native $SCRATCH/opo_sized_compound.opo 2>/dev/null | tr '\n' ' ')
sxo=$(./build/opo obj $SCRATCH/opo_sized_compound.opo 2>/dev/null | tr '\n' ' ')
if [ "$sxc" = "$sxexp" ] && [ "$sxn" = "$sxexp" ] && [ "$sxo" = "$sxexp" ]; then
  printf "  ok    /= and %%= on a sized local, 0x/0b literals and an unsigned countdown: all three emitters\n"
else
  printf "  FAIL  sized compound assigns: C '%s' native '%s' obj '%s' want '%s'\n" "$sxc" "$sxn" "$sxo" "$sxexp"; status=1
fi

echo
echo "== §5: i128, u128 and f16 are refused, not quietly computed in 64 bits =="
# opo native used to compute `let a: i128 = 5` as a plain 64-bit value and emit
# a call to an undefined `_i128` for the conversion form (the link failed with
# "Undefined symbols: _i128"); an `f16` 1.5 printed 1. The C backend flagged
# only the `let`, letting a u128 parameter and return through as long long. Both
# now report error[E9001] with a position for every use, before emitting a line.
cat > $SCRATCH/opo_wide.opo <<'WDEOF'
profile app
struct S { v: i128 }
func f(x: u128) -> i128 { return 1 }
func main(ctx: Context) {
  let a: i128 = 5
  let b: f16 = 1.5
  ctx.io.println(f(2))
  ctx.io.println(i128(7))
  ctx.io.println(a)
  ctx.io.println(b)
}
WDEOF
# 6 uses: the field, the param, the return, two lets, and the i128(7) conversion
for be in run native obj; do
  wout=$(./build/opo $be $SCRATCH/opo_wide.opo 2>&1 || true)
  wn=$(printf '%s' "$wout" | grep -c "error\[E9001\]" || true)
  if [ "$wn" -eq 6 ] && ! printf '%s' "$wout" | grep -q "^1$"; then
    printf "  ok    opo %s reports all 6 i128/u128/f16 uses and emits nothing\n" "$be"
  else
    printf "  FAIL  opo %s on i128/u128/f16 gave %s diagnostics: %s\n" "$be" "$wn" \
      "$(printf '%s' "$wout" | head -1)"; status=1
  fi
done
if ./build/opo run $SCRATCH/opo_wide.opo 2>&1 | grep -q "opo_wide.opo:2:.*error\[E9001\]: i128 "; then
  printf "  ok    the diagnostic names the type and points at file:line:col\n"
else
  printf "  FAIL  the i128 diagnostic does not name the type with a position\n"; status=1
fi
# the types stay part of the language: check accepts them and fmt round-trips
if ./build/opo check $SCRATCH/opo_wide.opo >/dev/null 2>&1; then
  printf "  ok    opo check still accepts i128/u128/f16 (a backend gap, not a type error)\n"
else
  printf "  FAIL  opo check rejects i128/u128/f16\n"; status=1
fi
./build/opo fmt $SCRATCH/opo_wide.opo > $SCRATCH/opo_wide.fmt.opo 2>/dev/null || true
./build/opo ast $SCRATCH/opo_wide.opo > $SCRATCH/opo_wide.ast1 2>/dev/null || true
./build/opo ast $SCRATCH/opo_wide.fmt.opo > $SCRATCH/opo_wide.ast2 2>/dev/null || true
if diff $SCRATCH/opo_wide.ast1 $SCRATCH/opo_wide.ast2 >/dev/null; then
  printf "  ok    i128/u128/f16 round-trip through opo fmt unchanged\n"
else
  printf "  FAIL  opo fmt does not round-trip i128/u128/f16\n"; status=1
fi

echo
echo "== F3 (native): f32 is single precision, not a double in disguise =="
# The native backend keeps floats in d-registers, so an f32 used to be computed
# and stored as a double: `let a: f32 = 0.1; a == 0.1` was true there and false
# in C, an f32 1e20 squared was 1e+40 instead of inf, and 1/3 in f32 times 3 was
# exactly 1. An f32 is now held as the double a C `float` promotes to — every
# f32 result and every store into an f32 local, param, field, payload, slice
# element or return value rounds through single precision. The C backend is the
# oracle; f64 must be untouched (the last line squares 1e20 in f64 and stays
# 1e+40), and our own object emitter has to encode the new fcvt pair too.
# Since §6 makes a float constant that meets an f32 an f32 (decided
# 2026-11-01), `a == 0.1` compares two f32s and is true in every backend.
# An unannotated `let q = one / three` is the f32 sema types it: both backends
# declared it a double, so `q * three == one` and `q + q + q == one` multiplied
# and added in double precision and were false. In f32 both are true (as C's
# `float q = 1.0f / 3.0f` gives), so lines 5 and 6 read true.
cat > $SCRATCH/opo_f32.opo <<'F3EOF'
profile app
func mk(x: f32) -> f32 { return x * x }
struct P { u: f32 }
func main(ctx: Context) {
  let t: f32 = 1.0e20
  ctx.io.println(t * t)
  ctx.io.println(mk(t))
  let a: f32 = 0.1
  ctx.io.println(a == 0.1)
  let one: f32 = 1.0
  let three: f32 = 3.0
  let q = one / three
  ctx.io.println(q)
  ctx.io.println(q * three == one)
  ctx.io.println(q + q + q == one)
  var p = P{ u: 0.1 }
  ctx.io.println(p.u == 0.1)
  p.u = 1.0e20
  ctx.io.println(p.u * p.u)
  var fs: []f32 = [0.1, 1.0e20]
  ctx.io.println(fs[0] == 0.1)
  ctx.io.println(fs[1] * fs[1])
  var acc: f32 = 1.0e20
  acc *= acc
  ctx.io.println(acc)
  let dd: f64 = 1.0e20
  ctx.io.println(dd * dd)
}
F3EOF
cat > $SCRATCH/opo_f32.exp <<'F3EXP'
inf
inf
true
0.333333
true
true
true
inf
true
inf
inf
1e+40
F3EXP
./build/opo run $SCRATCH/opo_f32.opo > $SCRATCH/opo_f32.c.out 2>/dev/null || true
./build/opo native $SCRATCH/opo_f32.opo > $SCRATCH/opo_f32.n.out 2>/dev/null || true
./build/opo obj $SCRATCH/opo_f32.opo > $SCRATCH/opo_f32.o.out 2>/dev/null || true
if diff $SCRATCH/opo_f32.exp $SCRATCH/opo_f32.c.out > $SCRATCH/opo_f32.c.diff; then
  printf "  ok    f32 overflows to inf, and equals the f32 0.1 (C backend, the oracle)\n"
else
  printf "  FAIL  f32 (C backend) differs:\n"; head -6 $SCRATCH/opo_f32.c.diff; status=1
fi
if diff $SCRATCH/opo_f32.exp $SCRATCH/opo_f32.n.out > $SCRATCH/opo_f32.n.diff; then
  printf "  ok    native rounds f32 through single precision in locals, fields, slices and returns\n"
else
  printf "  FAIL  f32 (native) differs from the C backend:\n"; head -6 $SCRATCH/opo_f32.n.diff; status=1
fi
if diff $SCRATCH/opo_f32.exp $SCRATCH/opo_f32.o.out > $SCRATCH/opo_f32.o.diff; then
  printf "  ok    the fcvt pair encodes in our own Mach-O object (f32 through opo obj)\n"
else
  printf "  FAIL  f32 (obj) differs from the C backend:\n"; head -6 $SCRATCH/opo_f32.o.diff; status=1
fi

echo
echo "== self-hosting: a compiler component written in opossum =="
shlex=$(./build/opo test selfhost/lexer.opo 2>/dev/null | grep -c "^ok  ")
if [ "$shlex" = "4" ]; then
  printf "  ok    selfhost/lexer.opo — full opossum tokenizer (multi-char ops, floats/hex, chars, raw asm, file:line:col)\n"
else
  printf "  FAIL  selfhost/lexer.opo tests: %s/4 passed\n" "$shlex"; status=1
fi
# reads a real .opo file from disk and tokenizes it (FileSystem capability),
# matching the C lexer's count exactly
./build/opo build selfhost/lexer.opo -o $SCRATCH/opo_lexer >/dev/null 2>&1 || true
filetoks=$($SCRATCH/opo_lexer ../examples/fib.opo 2>/dev/null | grep -cE "^(kw|ident|int|float|str|char|op)	")
cfib=$(./build/opo tokens ../examples/fib.opo 2>/dev/null | grep -vE "EOF_|tokens," | grep -c .)
if [ "$filetoks" = "$cfib" ]; then
  printf "  ok    opossum lexer reads fib.opo from disk and matches the C lexer (%s tokens)\n" "$filetoks"
else
  printf "  FAIL  lexer on fib.opo produced %s tokens (C lexer: %s)\n" "$filetoks" "$cfib"; status=1
fi
shpar=$(./build/opo test selfhost/parser.opo 2>/dev/null | grep -c "^ok  ")
if [ "$shpar" = "11" ]; then
  printf "  ok    selfhost/parser.opo — real AST: control flow, struct/enum, struct literals, member/index, positions\n"
else
  printf "  FAIL  selfhost/parser.opo tests: %s/11 passed\n" "$shpar"; status=1
fi
# lexer → parser is a real self-hosted front-end pipeline (imports the lexer)
ppipe=$(./build/opo run selfhost/parser.opo ../examples/fib.opo 2>/dev/null | grep -c "AST nodes")
if [ "$ppipe" = "1" ]; then
  printf "  ok    parser imports the lexer and parses a real file end-to-end (lexer→parser)\n"
else
  printf "  FAIL  parser pipeline on fib.opo did not run\n"; status=1
fi
shsem=$(./build/opo test selfhost/sema.opo 2>/dev/null | grep -c "^ok  ")
if [ "$shsem" = "6" ]; then
  printf "  ok    selfhost/sema.opo — semantic analysis: undefined names, arity, duplicates, scope\n"
else
  printf "  FAIL  selfhost/sema.opo tests: %s/6 passed\n" "$shsem"; status=1
fi
# lexer → parser → sema cleanly analyzes the self-hosted compiler's OWN source
sempipe=$(./build/opo run selfhost/sema.opo selfhost/frontend.opo 2>/dev/null | grep -c "no problems found")
if [ "$sempipe" = "1" ]; then
  printf "  ok    sema analyzes the self-hosted front-end (frontend.opo) with no false positives\n"
else
  printf "  FAIL  sema on frontend.opo reported problems\n"; status=1
fi
# NATIVE aarch64 self-hosted backend (no C emitted): opossum → aarch64 asm → binary
shcgarm=$(./build/opo test selfhost/codegen_arm.opo 2>/dev/null | grep -c "^ok  ")
if [ "$shcgarm" = "54" ]; then
  printf "  ok    selfhost/codegen_arm.opo — native aarch64: self-hosting surface (54)\n"
else
  printf "  FAIL  selfhost/codegen_arm.opo tests: %s/54 passed\n" "$shcgarm"; status=1
fi
if command -v clang >/dev/null 2>&1; then
  cat > $SCRATCH/opo_arm_prog.opo <<'PROG'
profile app
func gcd(a: i32, b: i32) -> i32 { if b == 0 { return a }  return gcd(b, a % b) }
func run() -> i64 {
  var total = 0
  var i = 1
  while i <= 10 { total += i  i += 1 }
  return total + i64(gcd(48, 60))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_prog.opo > $SCRATCH/opo_arm.s 2>/dev/null || true
  clang $SCRATCH/opo_arm.s -o $SCRATCH/opo_arm_bin 2>/dev/null
  set +e; $SCRATCH/opo_arm_bin; armrc=$?; set -e   # the exit code IS the result (55+12)
  if [ "$armrc" = "67" ]; then   # sum(1..10)=55 + gcd(48,60)=12 = 67 (exit code)
    printf "  ok    self-hosted aarch64 binary runs natively (55 + gcd 12 = 67, no C in codegen)\n"
  else
    printf "  FAIL  self-hosted aarch64 end-to-end: exit %s (expected 67)\n" "$armrc"; status=1
  fi
  # native strings + printf: a program that prints text and a computed int
  cat > $SCRATCH/opo_arm_hi.opo <<'PROG'
profile app
func run() { println("native-hello")  println(6 * 7) }
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_hi.opo > $SCRATCH/opo_arm_hi.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_hi.s -o $SCRATCH/opo_arm_hibin 2>/dev/null
  hiout=$($SCRATCH/opo_arm_hibin)
  if [ "$hiout" = "$(printf 'native-hello\n42')" ]; then
    printf "  ok    self-hosted aarch64 prints strings + ints natively (via printf)\n"
  else
    printf "  FAIL  self-hosted aarch64 string/print end-to-end\n"; status=1
  fi
  # native structs + methods
  cat > $SCRATCH/opo_arm_pt.opo <<'PROG'
profile app
struct Point { x: i32  y: i32
  func sum(self: *Point) -> i32 { return self.x + self.y }
  func scale(self: *Point, k: i32) -> i32 { return (self.x + self.y) * k }
}
func run() -> i32 { var p = Point{ x: 3, y: 4 }
  return p.sum() + p.scale(2) }
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_pt.opo > $SCRATCH/opo_arm_pt.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_pt.s -o $SCRATCH/opo_arm_ptbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_ptbin; ptrc=$?; set -e
  if [ "$ptrc" = "21" ]; then
    printf "  ok    self-hosted aarch64 structs + methods run natively (Point sum+scale = 21)\n"
  else
    printf "  FAIL  self-hosted aarch64 struct/method end-to-end: exit %s (expected 21)\n" "$ptrc"; status=1
  fi
  # native switch/match (integer patterns + else)
  cat > $SCRATCH/opo_arm_sw.opo <<'PROG'
profile app
func c(n: i32) -> i32 { return switch n { 0 => 11  1 => 22  2 => 33  else => 99 } }
func run() -> i32 { return c(2) + c(7) }
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_sw.opo > $SCRATCH/opo_arm_sw.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_sw.s -o $SCRATCH/opo_arm_swbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_swbin; swrc=$?; set -e
  if [ "$swrc" = "132" ]; then
    printf "  ok    self-hosted aarch64 switch runs natively (c(2)+c(7) = 33+99 = 132)\n"
  else
    printf "  FAIL  self-hosted aarch64 switch end-to-end: exit %s (expected 132)\n" "$swrc"; status=1
  fi
  # native for-in over integer ranges
  cat > $SCRATCH/opo_arm_for.opo <<'PROG'
profile app
func run() -> i64 {
  var s = 0
  for i in 0..<5 { s += i }
  for j in 1..=4 { s += j }
  return s
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_for.opo > $SCRATCH/opo_arm_for.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_for.s -o $SCRATCH/opo_arm_forbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_forbin; forrc=$?; set -e
  if [ "$forrc" = "20" ]; then
    printf "  ok    self-hosted aarch64 for-in ranges run natively (sum 0..<5 + 1..=4 = 20)\n"
  else
    printf "  FAIL  self-hosted aarch64 for-in end-to-end: exit %s (expected 20)\n" "$forrc"; status=1
  fi
  # native enums as values + enum switch patterns
  cat > $SCRATCH/opo_arm_en.opo <<'PROG'
profile app
enum Op { add, sub, mul, div }
func apply(o: Op, a: i32, b: i32) -> i32 {
  return switch o { Op.add => a + b  Op.sub => a - b  Op.mul => a * b  else => a / b }
}
func run() -> i32 { let plus = Op.add
  return apply(plus, 3, 4) + apply(Op.mul, 5, 6) }
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_en.opo > $SCRATCH/opo_arm_en.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_en.s -o $SCRATCH/opo_arm_enbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_enbin; enrc=$?; set -e
  if [ "$enrc" = "37" ]; then
    printf "  ok    self-hosted aarch64 enums + enum switch run natively (add(3,4)+mul(5,6) = 37)\n"
  else
    printf "  FAIL  self-hosted aarch64 enum end-to-end: exit %s (expected 37)\n" "$enrc"; status=1
  fi
  # native optionals: a presence flag of their own + orelse (F45: a present 0
  # was the null sentinel, so `z orelse 50` gave 50 and this exited 104)
  cat > $SCRATCH/opo_arm_opt.opo <<'PROG'
profile app
func pick(a: i32?, b: i32) -> i32 { return a orelse b }
func run() -> i32 { let x: i32? = null
  let z: i32? = 0
  return pick(x, 42) + pick(7, 99) + (x orelse 5) + (z orelse 50) }
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_opt.opo > $SCRATCH/opo_arm_opt.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_opt.s -o $SCRATCH/opo_arm_optbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_optbin; optrc=$?; set -e
  if [ "$optrc" = "54" ]; then
    printf "  ok    self-hosted aarch64 optionals run natively (orelse: 42+7+5+0 = 54)\n"
  else
    printf "  FAIL  self-hosted aarch64 optionals end-to-end: exit %s (expected 54)\n" "$optrc"; status=1
  fi
  # native List<i32>: malloc-based new/append/index/len/for-in
  cat > $SCRATCH/opo_arm_lst.opo <<'PROG'
profile app
func run() -> i32 {
  var xs = List<i32>{}
  xs.append(10)
  xs.append(20)
  xs.append(30)
  var s = 0
  for v in xs { s += v }
  return s + xs.len + xs[1]
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_lst.opo > $SCRATCH/opo_arm_lst.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_lst.s -o $SCRATCH/opo_arm_lstbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_lstbin; lstrc=$?; set -e
  if [ "$lstrc" = "83" ]; then
    printf "  ok    self-hosted aarch64 List runs natively (malloc: sum 60 + len 3 + xs[1] 20 = 83)\n"
  else
    printf "  FAIL  self-hosted aarch64 List end-to-end: exit %s (expected 83)\n" "$lstrc"; status=1
  fi
  # native string ops: len / == / index / substring
  cat > $SCRATCH/opo_arm_str.opo <<'PROG'
profile app
func run() -> i64 {
  let s = "abcdef"
  var acc = 0
  if s == "abcdef" { acc += 1 }
  if s[0..<3] == "abc" { acc += 1 }
  acc = acc + s.len
  acc = acc + i64(s[0])
  return acc
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_str.opo > $SCRATCH/opo_arm_str.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_str.s -o $SCRATCH/opo_arm_strbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_strbin; strrc=$?; set -e
  if [ "$strrc" = "105" ]; then
    printf "  ok    self-hosted aarch64 string ops run natively (==, len, index, substring = 105)\n"
  else
    printf "  FAIL  self-hosted aarch64 string ops end-to-end: exit %s (expected 105)\n" "$strrc"; status=1
  fi
  # native capabilities: read a file via ctx.args.get + ctx.fs.readAll
  printf 'opossum-caps-ok' > $SCRATCH/opo_arm_capdata.txt
  cat > $SCRATCH/opo_arm_cap.opo <<'PROG'
profile app
func main(ctx: Context) {
  let path = ctx.args.get(1) orelse ""
  let content = ctx.fs.readAll(path) catch "FAIL"
  ctx.io.println(content)
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_cap.opo > $SCRATCH/opo_arm_cap.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_cap.s -o $SCRATCH/opo_arm_capbin 2>/dev/null
  capout=$($SCRATCH/opo_arm_capbin $SCRATCH/opo_arm_capdata.txt)
  if [ "$capout" = "opossum-caps-ok" ]; then
    printf "  ok    self-hosted aarch64 capabilities run natively (reads a file via ctx.fs/ctx.args)\n"
  else
    printf "  FAIL  self-hosted aarch64 capabilities end-to-end: got '%s'\n" "$capout"; status=1
  fi
  # native ARC surface (Box) + arena (thin/leak-based). A box is never
  # released here, so arcLive() and rcOf() would report the wrong count:
  # they are refused (F28), and Box.new/get still run
  cat > $SCRATCH/opo_arm_arc.opo <<'PROG'
profile app
func run() -> i32 {
  let a = Box.new(10)
  let b = Box.new(20)
  var ar = Arena.init(0)
  let buf = ar.alloc(i32, 4)
  ar.deinit()
  return a.get() + b.get() + i32(buf.len)
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_arc.opo > $SCRATCH/opo_arm_arc.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_arc.s -o $SCRATCH/opo_arm_arcbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_arcbin; arcrc=$?; set -e
  printf 'profile app\nfunc run() -> i32 {\n  let a = Box.new(10)\n  return rcOf(a) + arcLive()\n}\n' > $SCRATCH/opo_arm_arcl.opo
  set +e
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_arcl.opo > $SCRATCH/opo_arm_arcl.s 2> $SCRATCH/opo_arm_arcl.err
  arclrc=$?
  set -e
  if [ "$arcrc" = "34" ] && [ "$arclrc" != "0" ] && [ ! -s $SCRATCH/opo_arm_arcl.s ] && \
     [ "$(grep -c 'error\[E9001\]' $SCRATCH/opo_arm_arcl.err || true)" = "2" ]; then
    printf "  ok    self-hosted aarch64 Box/arena run natively (10+20+4 = 34); rcOf/arcLive are E9001\n"
  else
    printf "  FAIL  self-hosted aarch64 ARC surface: exit %s (expected 34), refusal rc %s: %s\n" "$arcrc" "$arclrc" \
      "$(tr '\n' ' ' < $SCRATCH/opo_arm_arcl.err)"; status=1
  fi
  # native closures (non-capturing): hoisted lambdas + fn-pointer calls
  cat > $SCRATCH/opo_arm_lam.opo <<'PROG'
profile app
func run() -> i32 {
  let inc = (x: i32) => x + 1
  let dbl = (x: i32) => x * 2
  return inc(10) + dbl(20)
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_lam.opo > $SCRATCH/opo_arm_lam.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_lam.s -o $SCRATCH/opo_arm_lambin 2>/dev/null
  set +e; $SCRATCH/opo_arm_lambin; lamrc=$?; set -e
  if [ "$lamrc" = "51" ]; then
    printf "  ok    self-hosted aarch64 closures run natively (inc(10)+dbl(20) = 11+40 = 51)\n"
  else
    printf "  FAIL  self-hosted aarch64 closures end-to-end: exit %s (expected 51)\n" "$lamrc"; status=1
  fi
  # native multi-file compilation (two source files merged)
  printf 'profile app\nfunc helper(x: i32) -> i32 { return x * 10 }\n' > $SCRATCH/opo_arm_mod.opo
  printf 'profile app\nimport { helper } from mymod\nfunc run() -> i32 { return helper(5) + 2 }\n' > $SCRATCH/opo_arm_mn.opo
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_mn.opo $SCRATCH/opo_arm_mod.opo > $SCRATCH/opo_arm_mf.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_mf.s -o $SCRATCH/opo_arm_mfbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_mfbin; mfrc=$?; set -e
  if [ "$mfrc" = "52" ]; then
    printf "  ok    self-hosted aarch64 multi-file compiles natively (main + module = helper(5)*10+2 = 52)\n"
  else
    printf "  FAIL  self-hosted aarch64 multi-file end-to-end: exit %s (expected 52)\n" "$mfrc"; status=1
  fi
  # native format() — string interpolation with %lld/%s
  cat > $SCRATCH/opo_arm_fmt.opo <<'PROG'
profile app
func main(ctx: Context) {
  let s = "world"
  ctx.io.println(format("hi {} {} {}", s, 7, 8 * 8))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_fmt.opo > $SCRATCH/opo_arm_fmt.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_fmt.s -o $SCRATCH/opo_arm_fmtbin 2>/dev/null
  fmtout=$($SCRATCH/opo_arm_fmtbin)
  if [ "$fmtout" = "hi world 7 64" ]; then
    printf "  ok    self-hosted aarch64 format() runs natively (interpolation → 'hi world 7 64')\n"
  else
    printf "  FAIL  self-hosted aarch64 format() end-to-end: got '%s'\n" "$fmtout"; status=1
  fi
  # native List<Struct> — variable element stride, structs stored inline and read back
  cat > $SCRATCH/opo_arm_los.opo <<'PROG'
profile app
struct Pt { x: i32, y: i32 }
func run() -> i32 {
  var ps = List<Pt>{}
  ps.append(Pt{ x: 3, y: 4 })
  ps.append(Pt{ x: 10, y: 20 })
  let a = ps[0]
  let b = ps[1]
  var sum: i32 = 0
  for q in ps { sum = sum + q.x + q.y }
  return a.x + b.y + sum + i32(ps.len)
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_los.opo > $SCRATCH/opo_arm_los.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_los.s -o $SCRATCH/opo_arm_losbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_losbin; losrc=$?; set -e
  if [ "$losrc" = "62" ]; then
    printf "  ok    self-hosted aarch64 List<Struct> runs natively (3+20+37+2 = 62)\n"
  else
    printf "  FAIL  self-hosted aarch64 List<Struct> end-to-end: exit %s (expected 62)\n" "$losrc"; status=1
  fi
  # native Map — string keys, overwrite, has/len
  cat > $SCRATCH/opo_arm_map.opo <<'PROG'
profile app
func run() -> i32 {
  var m = Map<string, i32>{}
  m.set("a", 10)
  m.set("bb", 20)
  m.set("a", 5)
  var t = m.get("a") + m.get("bb") + m.len
  if m.has("bb") { t = t + 100 }
  if m.has("zz") { t = t + 1000 }
  return t
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_map.opo > $SCRATCH/opo_arm_map.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_map.s -o $SCRATCH/opo_arm_mapbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_mapbin; maprc=$?; set -e
  if [ "$maprc" = "127" ]; then
    printf "  ok    self-hosted aarch64 Map runs natively (5+20+2+100 = 127)\n"
  else
    printf "  FAIL  self-hosted aarch64 Map end-to-end: exit %s (expected 127)\n" "$maprc"; status=1
  fi
  # short-circuit && / || — the guard must stop the out-of-bounds read
  cat > $SCRATCH/opo_arm_sc.opo <<'PROG'
profile app
func run() -> i32 {
  var xs = List<i32>{}
  xs.append(7)
  var i = 0
  var hits = 0
  while i < 3 {
    if i < xs.len && xs[i] == 7 { hits = hits + 1 }
    i = i + 1
  }
  var t = 0
  if hits == 1 || xs.len == 99 { t = 40 }
  return i32(t + hits)
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_sc.opo > $SCRATCH/opo_arm_sc.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_sc.s -o $SCRATCH/opo_arm_scbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_scbin; screc=$?; set -e
  if [ "$screc" = "41" ]; then
    printf "  ok    self-hosted aarch64 && / || short-circuit (guarded index = 41)\n"
  else
    printf "  FAIL  self-hosted aarch64 short-circuit: exit %s (expected 41)\n" "$screc"; status=1
  fi
  # fs.writeBytes — byte-exact binary output, the base of a C-free toolchain
  # unquoted heredoc: the output path must expand to this run's scratch dir
  cat > $SCRATCH/opo_arm_wb.opo <<PROG
profile app
func main(ctx: Context) {
  var b = List<i32>{}
  b.append(127)
  b.append(69)
  b.append(76)
  b.append(70)
  ctx.io.println(format("{}", ctx.fs.writeBytes("$SCRATCH/opo_wb_test.bin", b)))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_wb.opo > $SCRATCH/opo_arm_wb.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_wb.s -o $SCRATCH/opo_arm_wbbin 2>/dev/null
  rm -f $SCRATCH/opo_wb_test.bin
  wbn=$($SCRATCH/opo_arm_wbbin)
  wbhex=$(od -An -tx1 $SCRATCH/opo_wb_test.bin 2>/dev/null | tr -d ' \n')
  if [ "$wbn" = "4" ] && [ "$wbhex" = "7f454c46" ]; then
    printf "  ok    self-hosted aarch64 fs.writeBytes emits exact bytes (7f454c46)\n"
  else
    printf "  FAIL  fs.writeBytes: n=%s hex=%s\n" "$wbn" "$wbhex"; status=1
  fi
  # defer: LIFO, on every exit, result preserved
  cat > $SCRATCH/opo_arm_df.opo <<'PROG'
profile app
func work(ctx: Context, n: i32) -> i32 {
  defer ctx.io.println("A")
  defer ctx.io.println("B")
  if n > 5 { return n * 2 }
  return n
}
func main(ctx: Context) {
  ctx.io.println(format("{}", work(ctx, 10)))
  defer ctx.io.println("M")
  ctx.io.println("body")
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_df.opo > $SCRATCH/opo_arm_df.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_df.s -o $SCRATCH/opo_arm_dfbin 2>/dev/null
  dfout=$($SCRATCH/opo_arm_dfbin | tr '\n' ' ')
  if [ "$dfout" = "B A 20 body M " ]; then
    printf "  ok    self-hosted aarch64 defer runs LIFO on every exit\n"
  else
    printf "  FAIL  self-hosted aarch64 defer: got '%s'\n" "$dfout"; status=1
  fi
  # the canonical error-handling and defer examples, compiled by the SELF-HOSTED
  # backend, must produce exactly what the C compiler produces (geometry.opo's
  # `3.14159 * r * r` is an f32 product, rounded as one)
  for ex in hello fib rect colors optionals errors defer geometry; do
    ./build/opo run selfhost/codegen_arm.opo "../examples/$ex.opo" > "$SCRATCH/opo_arm_ex.s" 2>/dev/null || true
    clang $SCRATCH/opo_arm_ex.s -o $SCRATCH/opo_arm_exbin 2>/dev/null
    set +e
    $SCRATCH/opo_arm_exbin > $SCRATCH/opo_arm_ex.got 2>&1
    ./build/opo run "../examples/$ex.opo" > $SCRATCH/opo_arm_ex.want 2>/dev/null
    set -e
    if diff -q $SCRATCH/opo_arm_ex.got $SCRATCH/opo_arm_ex.want >/dev/null 2>&1; then
      printf "  ok    examples/%s.opo native output matches the C compiler\n" "$ex"
    else
      printf "  FAIL  examples/%s.opo native output differs from the C compiler\n" "$ex"; status=1
    fi
  done
  # floats: literals, FP arithmetic, comparisons, promotion, %g output
  cat > $SCRATCH/opo_arm_fl.opo <<'PROG'
profile app
func area(r: f64) -> f64 { return 3.14159 * r * r }
func main(ctx: Context) {
  let x = 2.5
  ctx.io.println(format("{} {} {}", x * 2.0, area(2.0), x + 1))
  if x < 3.0 { ctx.io.println("lt") }
  ctx.io.println(10.0 / 4.0)
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_fl.opo > $SCRATCH/opo_arm_fl.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_fl.s -o $SCRATCH/opo_arm_flbin 2>/dev/null
  flout=$($SCRATCH/opo_arm_flbin | tr '\n' ' ')
  flwant=$(./build/opo run $SCRATCH/opo_arm_fl.opo 2>/dev/null | tr '\n' ' ')
  if [ "$flout" = "$flwant" ] && [ "$flout" = "5 12.5664 3.5 lt 2.5 " ]; then
    printf "  ok    self-hosted aarch64 floats match the C compiler (%s)\n" "$flout"
  else
    printf "  FAIL  self-hosted aarch64 floats: got '%s' want '%s'\n" "$flout" "$flwant"; status=1
  fi
  # F48: the self-hosted backend called printf("%g") too, and macOS keeps the
  # zeros on an exact tie (1000005.0 printed 1.00000e+06). Its floats now go
  # through _opo_gstr, which drops them: the text is what %g means.
  cat > $SCRATCH/opo_arm_g48.opo <<'PROG'
profile app
func main(ctx: Context) {
  println(1000005.0)
  print(2500005.0)
  println("")
  let x = 0.0 - 1000005.0
  ctx.io.println(format("[{}] [{}] [{}] {} [{}] [{}]", x, 1000105.0, 0.5, 7, 9999995.0, 1e-5))
  ctx.io.println(format("{} {}", 123456.5, 1000015.0))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_g48.opo > $SCRATCH/opo_arm_g48.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_g48.s -o $SCRATCH/opo_arm_g48bin 2>/dev/null || true
  g48sh=$($SCRATCH/opo_arm_g48bin 2>&1 | tr '\n' '|')
  g48c=$(./build/opo run $SCRATCH/opo_arm_g48.opo 2>&1 | tr '\n' '|')
  if [ "$g48sh" = "1e+06|2.5e+06|[-1e+06] [1.0001e+06] [0.5] 7 [1e+07] [1e-05]|123456 1.00002e+06|" ] && \
     [ "$g48sh" = "$g48c" ]; then
    printf "  ok    self-hosted aarch64 prints an exact tie as %%g means (1000005.0 is 1e+06)\n"
  else
    printf "  FAIL  self-hosted %%g on ties: got '%s', C '%s'\n" "$g48sh" "$g48c"; status=1
  fi
  # break / continue
  cat > $SCRATCH/opo_arm_bc.opo <<'PROG'
profile app
func run() -> i32 {
  var t = 0
  var i = 0
  while true {
    i = i + 1
    if i > 10 { break }
    if i % 2 == 0 { continue }
    t = t + i
  }
  for j in 0..<10 {
    if j == 3 { continue }
    if j == 6 { break }
    t = t + 10
  }
  return i32(t + i)
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_bc.opo > $SCRATCH/opo_arm_bc.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_bc.s -o $SCRATCH/opo_arm_bcbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_bcbin; bcrc=$?; set -e
  if [ "$bcrc" = "86" ]; then
    printf "  ok    self-hosted aarch64 break/continue in while + for (25+50+11 = 86)\n"
  else
    printf "  FAIL  self-hosted aarch64 break/continue: exit %s (expected 86)\n" "$bcrc"; status=1
  fi

  # bitwise operators end-to-end through the SELF-HOSTED backend, diffed
  # against the C oracle (this shape used to be a silent wrong answer)
  cat > $SCRATCH/opo_arm_bw.opo <<'PROG'
profile app
func mix(a: i32, b: i32) -> i32 { return (a & b) | (a ^ b) }
func main(ctx: Context) {
  let a: i32 = 6
  let b: i32 = 3
  ctx.io.println(format("{} {} {} {} {}", a & b, a | b, a ^ b, a << 2, a >> 1))
  ctx.io.println(format("{} {} {}", ~a, -8 >> 2, mix(a, b)))
  var m = 1
  m |= 8
  m &= 12
  m ^= 5
  m <<= 3
  m >>= 1
  ctx.io.println(format("{}", m))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arm_bw.opo > $SCRATCH/opo_arm_bw.s 2>/dev/null || true
  clang $SCRATCH/opo_arm_bw.s -o $SCRATCH/opo_arm_bwbin 2>/dev/null
  set +e; $SCRATCH/opo_arm_bwbin > $SCRATCH/opo_arm_bw.got 2>&1; set -e
  ./build/opo run $SCRATCH/opo_arm_bw.opo > $SCRATCH/opo_arm_bw.want 2>/dev/null
  bwout=$(tr '\n' ' ' < $SCRATCH/opo_arm_bw.got)
  if diff -q $SCRATCH/opo_arm_bw.got $SCRATCH/opo_arm_bw.want >/dev/null 2>&1 && \
     [ "$bwout" = "2 7 5 24 3 -7 -2 7 52 " ]; then
    printf "  ok    self-hosted aarch64 bitwise ops match the C compiler (%s)\n" "$bwout"
  else
    printf "  FAIL  self-hosted aarch64 bitwise: got '%s'\n" "$bwout"; status=1
  fi
fi

# ── our own assembler (no `as`) ────────────────────────────────────────────
# selfhost/assembler.opo turns the backend's assembly text into machine code.
# The check is byte identity with clang's assembler over the __text section.
echo
echo "== self-hosted aarch64 assembler (opossum, no external assembler) =="
asmt=$(./build/opo test selfhost/assembler.opo 2>/dev/null | grep -c "^ok  ")
if [ "$asmt" = "13" ]; then
  printf "  ok    selfhost/assembler.opo — encoder, operands, sections, IEEE-754 doubles, bitwise, w-forms, sign extensions, f32 conversions, msr/mrs/isb, refusals (13)\n"
else
  printf "  FAIL  selfhost/assembler.opo tests: %s/13 passed\n" "$asmt"; status=1
fi
# 32-bit loads and stores: the size field and the offset scale both come from the
# `w` operand. They used to be taken from the x form, so `ldr w0, [x9]` assembled
# as a 64-bit load — clang is the oracle, byte for byte, over every addressing mode.
cat > $SCRATCH/opo_as_w.s <<'ASMW'
	.text
	.p2align 2
	.globl	_t
_t:
	ldr	w0, [x1]
	ldr	w2, [x3, #8]
	str	w4, [x5, #12]
	str	w6, [sp, #-16]!
	ldr	w7, [sp], #16
	ldr	w8, [x9, x10]
	str	w11, [x12, x13, lsl #2]
	ldr	x0, [x1, #8]
	str	xzr, [x2, #24]
	ldr	d0, [x2, #16]
	ret
ASMW
if command -v clang >/dev/null 2>&1 && command -v otool >/dev/null 2>&1; then
  ./build/opo run selfhost/assembler.opo $SCRATCH/opo_as_w.s $SCRATCH/opo_as_w.bin >/dev/null 2>&1 || true
  clang -c $SCRATCH/opo_as_w.s -o $SCRATCH/opo_as_w.o 2>/dev/null
  od -An -tx4 -v $SCRATCH/opo_as_w.bin | tr -s ' ' '\n' | grep -v '^$' > $SCRATCH/opo_as_w_ours.txt
  otool -s __TEXT __text $SCRATCH/opo_as_w.o | tail -n +3 | awk '{for(i=2;i<=NF;i++) print $i}' > $SCRATCH/opo_as_w_clang.txt
  wgrep=$(grep -c . $SCRATCH/opo_as_w_ours.txt || true)
  if [ "$wgrep" = "11" ] && diff -q $SCRATCH/opo_as_w_ours.txt $SCRATCH/opo_as_w_clang.txt >/dev/null 2>&1; then
    printf "  ok    our assembler matches clang on 32-bit w-form loads/stores (11 words)\n"
  else
    printf "  FAIL  w-form encoding differs from clang (%s words): %s\n" "$wgrep" \
           "$(diff $SCRATCH/opo_as_w_ours.txt $SCRATCH/opo_as_w_clang.txt 2>/dev/null | tr '\n' ' ')"; status=1
  fi
else
  printf "  --    skipped the w-form byte comparison (no clang/otool)\n"
fi
# codegen_arm narrows to i8/i16/i32 with sxtb/sxth/sxtw and converts a u64 to
# f64 with ucvtf, and assembler.opo had none of the four: the C-free path
# refused every program that made either conversion. A whole program, hosted,
# against clang word for word; then its integer half C-free on QEMU.
cat > $SCRATCH/opo_shconv.opo <<'SHCVEOF'
profile core
func narrow(n: i64) -> i8 { return wrapTruncate(i8, n) }
func narrow16(n: i64) -> i16 { return wrapTruncate(i16, n) }
func narrow32(n: i64) -> i32 { return wrapTruncate(i32, n) }
func tof(u: u64) -> f64 { return f64(u) }
func ints() {
  if narrow(300) == 44 { println("i8 ok") }
  if narrow16(70000) == 4464 { println("i16 ok") }
  if narrow32(5000000000) == 705032704 { println("i32 ok") }
}
func main() {
  ints()
  let u: u64 = 4000000000
  if tof(u) == 4000000000.0 { println("u64 to f64 ok") }
}
SHCVEOF
if command -v clang >/dev/null 2>&1 && command -v otool >/dev/null 2>&1; then
  rm -f $SCRATCH/opo_shconv.bin
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_shconv.opo > $SCRATCH/opo_shconv.s 2>/dev/null || true
  ./build/opo run selfhost/assembler.opo $SCRATCH/opo_shconv.s $SCRATCH/opo_shconv.bin >/dev/null 2>&1 || true
  clang -c $SCRATCH/opo_shconv.s -o $SCRATCH/opo_shconv.o 2>/dev/null || true
  od -An -tx4 -v $SCRATCH/opo_shconv.bin 2>/dev/null | tr -s ' ' '\n' | grep -v '^$' > $SCRATCH/opo_shconv_ours.txt || true
  otool -s __TEXT __text $SCRATCH/opo_shconv.o 2>/dev/null | tail -n +3 | awk '{for(i=2;i<=NF;i++) print $i}' > $SCRATCH/opo_shconv_clang.txt
  shcvn=$(grep -c "sxtb\|sxth\|sxtw\|ucvtf" $SCRATCH/opo_shconv.s || true)
  if [ "$shcvn" = "4" ] && [ -s $SCRATCH/opo_shconv_ours.txt ] && \
     diff -q $SCRATCH/opo_shconv_ours.txt $SCRATCH/opo_shconv_clang.txt >/dev/null 2>&1; then
    printf "  ok    our assembler matches clang on sxtb/sxth/sxtw/ucvtf in a whole program (%s words)\n" \
           "$(wc -l < $SCRATCH/opo_shconv_ours.txt | tr -d ' ')"
  else
    printf "  FAIL  sxt*/ucvtf program: %s conversions emitted, assembler.opo %s\n" "$shcvn" \
           "$([ -s $SCRATCH/opo_shconv.bin ] && echo 'differs from clang' || echo 'refused it')"; status=1
  fi
else
  printf "  --    skipped the sxt*/ucvtf byte comparison (no clang/otool)\n"
fi
printf 'profile core\nfunc narrow(n: i64) -> i8 { return wrapTruncate(i8, n) }\nfunc narrow16(n: i64) -> i16 { return wrapTruncate(i16, n) }\nfunc narrow32(n: i64) -> i32 { return wrapTruncate(i32, n) }\nfunc main() {\n  if narrow(300) == 44 { println("i8 ok") }\n  if narrow16(70000) == 4464 { println("i16 ok") }\n  if narrow32(5000000000) == 705032704 { println("i32 ok") }\n  println("done")\n}\n' \
  > $SCRATCH/opo_shconv_f.opo
rm -f $SCRATCH/opo_shconv_f.elf
./build/opo run selfhost/codegen_arm.opo --free $SCRATCH/opo_shconv_f.opo > $SCRATCH/opo_shconv_f.s 2>/dev/null || true
./build/opo run selfhost/elf.opo $SCRATCH/opo_shconv_f.s $SCRATCH/opo_shconv_f.elf >/dev/null 2>&1 || true
if command -v qemu-system-aarch64 >/dev/null 2>&1 && [ -s $SCRATCH/opo_shconv_f.elf ]; then
  qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_shconv_f.elf >$SCRATCH/opo_shconv_q.txt 2>&1 &
  shcvpid=$!
  sleep 3
  kill "$shcvpid" >/dev/null 2>&1; wait "$shcvpid" 2>/dev/null
  if [ "$(grep -c '^i8 ok\|^i16 ok\|^i32 ok\|^done' $SCRATCH/opo_shconv_q.txt || true)" = "4" ]; then
    printf "  ok    C-free: i8/i16/i32 narrowing (sxtb/sxth/sxtw) boots on QEMU with the right values\n"
  else
    printf "  FAIL  C-free narrowing on QEMU printed: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_shconv_q.txt)"; status=1
  fi
elif [ ! -s $SCRATCH/opo_shconv_f.elf ]; then
  printf "  FAIL  the C-free toolchain refused a program that narrows to i8/i16/i32\n"; status=1
else
  printf "  --    skipped the C-free narrowing boot (no QEMU)\n"
fi
if command -v clang >/dev/null 2>&1 && command -v otool >/dev/null 2>&1; then
  for comp in lexer parser sema codegen_arm; do
    ./build/opo run selfhost/codegen_arm.opo "selfhost/$comp.opo" > $SCRATCH/opo_as.s 2>/dev/null || true
    ./build/opo run selfhost/assembler.opo $SCRATCH/opo_as.s $SCRATCH/opo_as.bin >/dev/null 2>&1 || true
    clang -c $SCRATCH/opo_as.s -o $SCRATCH/opo_as.o 2>/dev/null
    od -An -tx4 -v $SCRATCH/opo_as.bin | tr -s ' ' '\n' | grep -v '^$' > $SCRATCH/opo_as_ours.txt
    otool -s __TEXT __text $SCRATCH/opo_as.o | tail -n +3 | awk '{for(i=2;i<=NF;i++) print $i}' > $SCRATCH/opo_as_clang.txt
    if [ -s $SCRATCH/opo_as_ours.txt ] && diff -q $SCRATCH/opo_as_ours.txt $SCRATCH/opo_as_clang.txt >/dev/null 2>&1; then
      printf "  ok    our assembler matches clang byte-for-byte on %s.opo (%s words)\n" \
             "$comp" "$(wc -l < $SCRATCH/opo_as_ours.txt | tr -d ' ')"
    else
      printf "  FAIL  our assembler differs from clang on %s.opo (%s words)\n" \
             "$comp" "$(diff $SCRATCH/opo_as_ours.txt $SCRATCH/opo_as_clang.txt 2>/dev/null | grep -c '^[<>]')"; status=1
    fi
  done
else
  printf "  --    skipped assembler byte-comparison (no clang/otool)\n"
fi

# ── the fully C-free toolchain ─────────────────────────────────────────────
# opossum source → assembly → machine code → bootable ELF, with every stage
# written in opossum: no clang, no as, no ld anywhere in this chain.
echo
echo "== C-free toolchain (opossum codegen + assembler + linker) =="
elft=$(./build/opo test selfhost/elf.opo 2>/dev/null | grep -c "^ok  ")
if [ "$elft" = "5" ]; then
  printf "  ok    selfhost/elf.opo — ELF header, relocation, layout, diagnostics, refusals (5)\n"
else
  printf "  FAIL  selfhost/elf.opo tests: %s/5 passed\n" "$elft"; status=1
fi
# --free asks for the bare-metal target (no libc, _start, UART); `profile core`
# alone does not imply it — arena.opo and ring_buffer.opo are hosted programs.
./build/opo run selfhost/codegen_arm.opo --free ../examples/kernel/hello_bare.opo > $SCRATCH/opo_free.s 2>/dev/null || true
./build/opo run selfhost/elf.opo $SCRATCH/opo_free.s $SCRATCH/opo_free.elf >/dev/null 2>&1 || true
if [ -s $SCRATCH/opo_free.elf ] && file $SCRATCH/opo_free.elf | grep -q "ELF 64-bit LSB executable, ARM aarch64"; then
  printf "  ok    hello_bare.opo → ELF with no C toolchain (our codegen, assembler, linker)\n"
else
  printf "  FAIL  the C-free toolchain did not produce a valid aarch64 ELF\n"; status=1
fi
if command -v qemu-system-aarch64 >/dev/null 2>&1 && [ -s $SCRATCH/opo_free.elf ]; then
  qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_free.elf >$SCRATCH/opo_free_q.txt 2>&1 &
  fqpid=$!
  sleep 3
  kill "$fqpid" >/dev/null 2>&1; wait "$fqpid" 2>/dev/null
  if grep -q "hello from bare-metal opossum" $SCRATCH/opo_free_q.txt; then
    printf "  ok    that ELF boots on QEMU and prints over the UART\n"
  else
    printf "  FAIL  C-free ELF QEMU output was: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_free_q.txt)"; status=1
  fi
else
  printf "  --    skipped the C-free boot (no QEMU)\n"
fi
# F23/F28 refusal contract: assembler.opo and elf.opo printed their errors to
# stdout and exited 0, so a script checking `$?` saw success with no output file.
# Every failure is now a message on stderr and exit 1, and nothing is written.
printf '\t.globl\t_start\n_start:\n\tstp\tx29, x30, [sp, #-592]!\n\tret\n' > $SCRATCH/opo_rf_bad.s
printf '\t.globl\t_start\n_start:\n\tbl\t_printf\n\tret\n' > $SCRATCH/opo_rf_ext.s
rfcheck() { # rfcheck <label> <stderr pattern> <file that must not exist> <command…>
  rflabel=$1; rfpat=$2; rfout=$3; shift 3
  rm -f "$rfout"
  set +e
  "$@" > $SCRATCH/opo_rf.out 2> $SCRATCH/opo_rf.err
  rfrc=$?
  set -e
  if [ "$rfrc" != "0" ] && [ ! -e "$rfout" ] && grep -q "$rfpat" $SCRATCH/opo_rf.err; then
    printf "  ok    %s: exit %s with the reason on stderr, no file\n" "$rflabel" "$rfrc"
  else
    printf "  FAIL  %s: rc %s, stderr '%s', stdout '%s'\n" "$rflabel" "$rfrc" \
           "$(tr '\n' ' ' < $SCRATCH/opo_rf.err)" "$(tr '\n' ' ' < $SCRATCH/opo_rf.out)"; status=1
  fi
}
rfcheck "assembler.opo refuses an out-of-range stp" \
  "asm: cannot encode: stp.*\[sp, #-592\]! (offset must be a multiple of 8 in \[-512, 504\])" \
  $SCRATCH/opo_rf_bad.bin ./build/opo run selfhost/assembler.opo $SCRATCH/opo_rf_bad.s $SCRATCH/opo_rf_bad.bin
rfcheck "elf.opo refuses an out-of-range stp" \
  "elf: cannot encode: stp.*\[sp, #-592\]! (offset must be a multiple of 8 in \[-512, 504\])" \
  $SCRATCH/opo_rf_bad.elf ./build/opo run selfhost/elf.opo $SCRATCH/opo_rf_bad.s $SCRATCH/opo_rf_bad.elf
rfcheck "elf.opo refuses an undefined symbol" "elf: undefined symbol '_printf'" \
  $SCRATCH/opo_rf_ext.elf ./build/opo run selfhost/elf.opo $SCRATCH/opo_rf_ext.s $SCRATCH/opo_rf_ext.elf
rfcheck "assembler.opo refuses a missing input" "asm: cannot read $SCRATCH/opo_rf_none.s" \
  $SCRATCH/opo_rf_none.bin ./build/opo run selfhost/assembler.opo $SCRATCH/opo_rf_none.s $SCRATCH/opo_rf_none.bin
rfcheck "elf.opo refuses a load address that is not page aligned" "elf: load address 0x40080010 is not a page-aligned number" \
  $SCRATCH/opo_rf_ext2.elf ./build/opo run selfhost/elf.opo $SCRATCH/opo_rf_ext.s $SCRATCH/opo_rf_ext2.elf 0x40080010
# F36 in the self-hosted backend: a frame past 504 bytes was
# `stp x29, x30, [sp, #-592]!` too. clang refused it; assembler.opo wrapped it to
# +432, so the --free ELF put the callee's locals over its caller's — here
# main's last six. It now moves sp with sub, and a frame over 4 KB is E9001.
{
  echo 'profile core'
  echo 'func many(n: i64) -> i64 {'
  i=1; while [ $i -le 70 ]; do echo "  let v$i = n * $i"; i=$((i + 1)); done
  echo '  return v1 + v35 + v70'
  echo '}'
  echo 'func main() {'
  i=1; while [ $i -le 58 ]; do echo "  let k$i = $i"; i=$((i + 1)); done
  echo '  let r = many(1)'
  echo '  if r == 106 { println("big frame ok") } else { println("big frame wrong") }'
  echo '  if k53 + k54 + k55 + k56 + k57 + k58 == 333 { println("caller ok") } else { println("caller corrupted") }'
  echo '}'
} > $SCRATCH/opo_shframe.opo
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_shframe.opo > $SCRATCH/opo_shframe.s 2>/dev/null || true
shfgot=""
if clang $SCRATCH/opo_shframe.s -o $SCRATCH/opo_shframe 2>/dev/null; then
  shfgot=$($SCRATCH/opo_shframe 2>&1 | tr '\n' ' ')
fi
if [ "$shfgot" = "big frame ok caller ok " ]; then
  printf "  ok    self-hosted: a 592-byte frame assembles and leaves its caller's locals intact\n"
else
  printf "  FAIL  self-hosted 592-byte frame printed: '%s'\n" "$shfgot"; status=1
fi
./build/opo run selfhost/codegen_arm.opo --free $SCRATCH/opo_shframe.opo > $SCRATCH/opo_shframe_f.s 2>/dev/null || true
./build/opo run selfhost/elf.opo $SCRATCH/opo_shframe_f.s $SCRATCH/opo_shframe.elf >/dev/null 2>&1 || true
if command -v qemu-system-aarch64 >/dev/null 2>&1 && [ -s $SCRATCH/opo_shframe.elf ]; then
  qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_shframe.elf >$SCRATCH/opo_shframe_q.txt 2>&1 &
  shfpid=$!
  sleep 3
  kill "$shfpid" >/dev/null 2>&1; wait "$shfpid" 2>/dev/null
  if grep -q "big frame ok" $SCRATCH/opo_shframe_q.txt && grep -q "caller ok" $SCRATCH/opo_shframe_q.txt; then
    printf "  ok    C-free: the same frame boots on QEMU with the caller's locals intact\n"
  else
    printf "  FAIL  C-free 592-byte frame on QEMU printed: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_shframe_q.txt)"; status=1
  fi
elif [ ! -s $SCRATCH/opo_shframe.elf ]; then
  printf "  FAIL  the C-free toolchain did not link the 592-byte frame\n"; status=1
else
  printf "  --    skipped the C-free big-frame boot (no QEMU)\n"
fi
{
  echo 'profile core'
  echo 'func many(n: i64) -> i64 {'
  i=1; while [ $i -le 520 ]; do echo "  let v$i = n * $i"; i=$((i + 1)); done
  echo '  return v1 + v520'
  echo '}'
  echo 'func main() { if many(1) == 521 { println("ok") } }'
} > $SCRATCH/opo_shframe4k.opo
set +e
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_shframe4k.opo > $SCRATCH/opo_shframe4k.s 2> $SCRATCH/opo_shframe4k.err
shfrc=$?
set -e
if [ "$shfrc" != "0" ] && [ ! -s $SCRATCH/opo_shframe4k.s ] && \
   grep -q "opo_shframe4k.opo:2:[0-9]*: error\[E9001\]: .*4192 bytes of stack (frames over 4 KB)" $SCRATCH/opo_shframe4k.err; then
  printf "  ok    self-hosted: a frame over 4 KB is E9001, never a wrapped offset\n"
else
  printf "  FAIL  self-hosted 4 KB frame: rc %s (%s)\n" "$shfrc" "$(tr '\n' ' ' < $SCRATCH/opo_shframe4k.err)"; status=1
fi
# The --free stack runs down from 0x40200000 into the top of the image, with no
# guard page: deep recursion wrote its frames over the program's own code and
# the image hung after "shallow ok". Each prologue now checks the frame (plus
# 1 KB for the temporaries its body pushes) against _opo_stack_bottom, the
# first byte past the image, and an overflow says so over the UART and halts.
cat > $SCRATCH/opo_shbso.opo <<'SHBSOEOF'
profile core
func dive(n: i64) -> i64 {
  let a = n
  if n == 0 { return 0 }
  return dive(n - 1) + a - n + 1
}
func main() {
  println("start")
  if dive(100) == 100 { println("shallow ok") }
  if dive(1000000) == 1000000 { println("deep returned") }
  println("after the deep call")
}
SHBSOEOF
./build/opo run selfhost/codegen_arm.opo --free $SCRATCH/opo_shbso.opo > $SCRATCH/opo_shbso.s 2>/dev/null || true
./build/opo run selfhost/elf.opo $SCRATCH/opo_shbso.s $SCRATCH/opo_shbso.elf >/dev/null 2>&1 || true
if command -v qemu-system-aarch64 >/dev/null 2>&1 && [ -s $SCRATCH/opo_shbso.elf ]; then
  qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_shbso.elf >$SCRATCH/opo_shbso_q.txt 2>&1 &
  shbpid=$!
  sleep 3
  kill "$shbpid" >/dev/null 2>&1; wait "$shbpid" 2>/dev/null
  if grep -q "shallow ok" $SCRATCH/opo_shbso_q.txt && \
     grep -q "^opossum: stack overflow (the bare-metal stack ran into the image)" $SCRATCH/opo_shbso_q.txt && \
     ! grep -q "deep returned\|after the deep call" $SCRATCH/opo_shbso_q.txt; then
    printf "  ok    C-free: deep recursion stops at the image with a stack-overflow message\n"
  else
    printf "  FAIL  C-free deep recursion on QEMU printed: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_shbso_q.txt)"; status=1
  fi
elif [ ! -s $SCRATCH/opo_shbso.elf ]; then
  printf "  FAIL  the C-free toolchain did not link the deep-recursion program\n"; status=1
else
  printf "  --    skipped the C-free stack-overflow boot (no QEMU)\n"
fi
# --free's _start never turned the FP/SIMD unit on (CPACR_EL1.FPEN is 0 out of
# reset), so the first float operation trapped and the image hung after
# "before". QEMU is killed after 3 s: a hang fails the check.
cat > $SCRATCH/opo_shbfp.opo <<'SHBFPEOF'
profile core
func half(x: f64) -> f64 { return x / 2.0 }
func main() {
  println("before")
  if half(3.0) == 1.5 { println("half(3.0) is 1.5") } else { println("half(3.0) is wrong") }
  if half(7.0) * 4.0 - 1.25 == 12.75 { println("half(7.0) * 4.0 - 1.25 is 12.75") } else { println("arithmetic is wrong") }
  println("after")
}
SHBFPEOF
rm -f $SCRATCH/opo_shbfp.elf
./build/opo run selfhost/codegen_arm.opo --free $SCRATCH/opo_shbfp.opo > $SCRATCH/opo_shbfp.s 2>/dev/null || true
./build/opo run selfhost/elf.opo $SCRATCH/opo_shbfp.s $SCRATCH/opo_shbfp.elf >/dev/null 2>&1 || true
if command -v qemu-system-aarch64 >/dev/null 2>&1 && [ -s $SCRATCH/opo_shbfp.elf ]; then
  qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_shbfp.elf >$SCRATCH/opo_shbfp_q.txt 2>&1 &
  shbfppid=$!
  sleep 3
  kill "$shbfppid" >/dev/null 2>&1; wait "$shbfppid" 2>/dev/null
  if [ "$(grep -cxF -e 'before' -e 'half(3.0) is 1.5' -e 'half(7.0) * 4.0 - 1.25 is 12.75' -e 'after' $SCRATCH/opo_shbfp_q.txt || true)" = "4" ] && \
     ! grep -q "wrong" $SCRATCH/opo_shbfp_q.txt; then
    printf "  ok    C-free: float arithmetic runs on QEMU and gives the right values\n"
  else
    printf "  FAIL  C-free floats on QEMU printed: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_shbfp_q.txt)"; status=1
  fi
elif [ ! -s $SCRATCH/opo_shbfp.elf ]; then
  printf "  FAIL  the C-free toolchain did not link the float program\n"; status=1
else
  printf "  --    skipped the C-free float boot (no QEMU)\n"
fi
# F44 under --free: printing anything but a string was E9001 ("printing a
# `i32` without libc"). The image now carries the bootstrap's decimal and %g
# routines (emitBarePrintRuntime), so the text is what opo run prints. No
# exponent literals here: the self-hosted lexer does not read them.
cat > $SCRATCH/opo_shbpr.opo <<'SHBPREOF'
profile core
enum Color { red, green, blue }
func big(x: i64) -> bool { return x > 100 }
func main() {
  println("before")
  println(42)
  println(true)
  println(1.5)
  let n: i8 = -128
  println(n)
  let h: u64 = 9223372036854775807
  let w: u64 = h + h + 1
  println(w)
  let lo: i64 = -9223372036854775807 - 1
  println(lo)
  println(big(7))
  println(Color.blue)
  let s: f32 = 0.1
  println(s)
  println(0.00001)
  println(123456789.0)
  println(0.0 - 0.0000025)
  println(1234565.0)
  print(7)
  print(" ")
  print(false)
  print(" ")
  println(2.0 / 3.0)
  eprint(5)
  eprintln(true)
  println("after")
}
SHBPREOF
cat > $SCRATCH/opo_shbpr.want <<'SHBPRWANT'
before
42
true
1.5
-128
18446744073709551615
-9223372036854775808
false
2
0.1
1e-05
1.23457e+08
-2.5e-06
1.23456e+06
7 false 0.666667
5true
after
SHBPRWANT
rm -f $SCRATCH/opo_shbpr.elf
./build/opo run selfhost/codegen_arm.opo --free $SCRATCH/opo_shbpr.opo > $SCRATCH/opo_shbpr.s 2>/dev/null || true
./build/opo run selfhost/elf.opo $SCRATCH/opo_shbpr.s $SCRATCH/opo_shbpr.elf >/dev/null 2>&1 || true
if command -v qemu-system-aarch64 >/dev/null 2>&1 && [ -s $SCRATCH/opo_shbpr.elf ]; then
  qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_shbpr.elf >$SCRATCH/opo_shbpr_q.txt 2>&1 &
  shbprpid=$!
  sleep 3
  kill "$shbprpid" >/dev/null 2>&1; wait "$shbprpid" 2>/dev/null
  grep -v '^qemu-system-aarch64: ' $SCRATCH/opo_shbpr_q.txt > $SCRATCH/opo_shbpr_got.txt || true
  if cmp -s $SCRATCH/opo_shbpr.want $SCRATCH/opo_shbpr_got.txt; then
    printf "  ok    C-free: println of an int, u64, i8, bool, enum, f32 and f64 prints what opo run does\n"
  else
    printf "  FAIL  C-free print of non-strings on QEMU printed: %s\n" "$(tr '\n' '|' < $SCRATCH/opo_shbpr_got.txt)"; status=1
  fi
elif [ ! -s $SCRATCH/opo_shbpr.elf ]; then
  printf "  FAIL  the C-free toolchain refused or did not link the number-printing program\n"; status=1
else
  printf "  --    skipped the C-free number-printing boot (no QEMU)\n"
fi
# VBAR_EL1 is 0 out of reset and --free's _start never set it, so a CPU
# exception jumped to address 0 and the image hung without a word. The vector
# table's handler now names the class (ESR_EL1) and the pc, then halts. No
# opossum source faults under --free (arrays need the heap), so the test puts
# a load from 0x50000000, past QEMU virt's 128 MB of RAM, at the top of poke().
cat > $SCRATCH/opo_shbexc.opo <<'SHBEXCEOF'
profile core
func poke() -> i64 { return 1 }
func main() {
  println("before the fault")
  if poke() == 1 { println("poke returned") }
  println("after the fault")
}
SHBEXCEOF
rm -f $SCRATCH/opo_shbexc.elf
./build/opo run selfhost/codegen_arm.opo --free $SCRATCH/opo_shbexc.opo > $SCRATCH/opo_shbexc0.s 2>/dev/null || true
awk '{ print } $0 == "_poke:" { print "\tmovz\tx9, #0x5000, lsl #16"; print "\tldr\tx0, [x9]" }' \
  $SCRATCH/opo_shbexc0.s > $SCRATCH/opo_shbexc.s
./build/opo run selfhost/elf.opo $SCRATCH/opo_shbexc.s $SCRATCH/opo_shbexc.elf >/dev/null 2>&1 || true
if ! grep -q "ldr.x0, \[x9\]" $SCRATCH/opo_shbexc.s; then
  printf "  FAIL  C-free exception: no _poke: label to put the faulting load after\n"; status=1
elif command -v qemu-system-aarch64 >/dev/null 2>&1 && [ -s $SCRATCH/opo_shbexc.elf ]; then
  qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_shbexc.elf >$SCRATCH/opo_shbexc_q.txt 2>&1 &
  shbexcpid=$!
  sleep 3
  kill "$shbexcpid" >/dev/null 2>&1; wait "$shbexcpid" 2>/dev/null
  if grep -qxF "before the fault" $SCRATCH/opo_shbexc_q.txt && \
     grep -q '^opossum: CPU exception: data abort (EC 0x25, ESR_EL1 0x[0-9a-f]*) at pc 0x4008[0-9a-f]*$' $SCRATCH/opo_shbexc_q.txt && \
     ! grep -q "poke returned\|after the fault" $SCRATCH/opo_shbexc_q.txt; then
    printf "  ok    C-free: a data abort prints its exception class and pc over the UART, and halts\n"
  else
    printf "  FAIL  C-free data abort on QEMU printed: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_shbexc_q.txt)"; status=1
  fi
elif [ ! -s $SCRATCH/opo_shbexc.elf ]; then
  printf "  FAIL  the C-free toolchain did not link the faulting program\n"; status=1
else
  printf "  --    skipped the C-free exception boot (no QEMU)\n"
fi

# ── the self-hosting FIXPOINT ──────────────────────────────────────────────
# The whole self-hosted front end (lexer → parser → sema) and the aarch64
# backend itself are compiled to native code BY the self-hosted backend, and
# the result must reproduce its own input exactly: stage2 == stage3.
echo
echo "== self-hosting fixpoint (opossum compiling opossum, native aarch64) =="
if command -v clang >/dev/null 2>&1; then
  fxs=0
  # 1. each self-hosted component compiles natively and behaves identically
  for comp in lexer parser sema; do
    ./build/opo run selfhost/codegen_arm.opo "selfhost/$comp.opo" > "$SCRATCH/opo_fx_$comp.s" 2>/dev/null || true
    clang "$SCRATCH/opo_fx_$comp.s" -o "$SCRATCH/opo_fx_$comp" 2>/dev/null
    set +e
    "$SCRATCH/opo_fx_$comp" > "$SCRATCH/opo_fx_$comp.out" 2>&1
    ./build/opo run "selfhost/$comp.opo" > "$SCRATCH/opo_fx_$comp.want" 2>&1
    set -e
    if diff -q "$SCRATCH/opo_fx_$comp.out" "$SCRATCH/opo_fx_$comp.want" >/dev/null 2>&1; then
      printf "  ok    selfhost/%s.opo runs natively, output identical to the bootstrap\n" "$comp"
    else
      printf "  FAIL  selfhost/%s.opo native output differs from the bootstrap\n" "$comp"; status=1; fxs=1
    fi
  done
  # 2. stage2 = the backend compiled by itself; stage3 = what stage2 emits for
  #    that same source. Byte equality is the fixpoint.
  ./build/opo run selfhost/codegen_arm.opo selfhost/codegen_arm.opo > $SCRATCH/opo_stage2.s 2>/dev/null || true
  clang $SCRATCH/opo_stage2.s -o $SCRATCH/opo_stage2 2>/dev/null
  set +e; $SCRATCH/opo_stage2 selfhost/codegen_arm.opo > $SCRATCH/opo_stage3.s 2>/dev/null; fxrc=$?; set -e
  if [ "$fxrc" = "0" ] && [ -s $SCRATCH/opo_stage3.s ] && diff -q $SCRATCH/opo_stage2.s $SCRATCH/opo_stage3.s >/dev/null 2>&1; then
    printf "  ok    FIXPOINT: stage2 == stage3 (%s lines) — opossum compiles itself\n" "$(wc -l < $SCRATCH/opo_stage3.s | tr -d ' ')"
  else
    printf "  FAIL  fixpoint: stage2 != stage3 (rc %s)\n" "$fxrc"; status=1
  fi
  # 3. and stage2 reproduces stage1's output for the other components
  for comp in lexer parser sema; do
    set +e; $SCRATCH/opo_stage2 "selfhost/$comp.opo" > "$SCRATCH/opo_fx2_$comp.s" 2>/dev/null; set -e
    if diff -q "$SCRATCH/opo_fx2_$comp.s" "$SCRATCH/opo_fx_$comp.s" >/dev/null 2>&1; then
      printf "  ok    stage2 emits identical code for selfhost/%s.opo\n" "$comp"
    else
      printf "  FAIL  stage2 output differs for selfhost/%s.opo\n" "$comp"; status=1
    fi
  done
else
  printf "  --    skipped the self-hosting fixpoint (no clang)\n"
fi
shfe=$(./build/opo test selfhost/frontend.opo 2>/dev/null | grep -c "^ok  ")
if [ "$shfe" = "2" ]; then
  printf "  ok    selfhost/frontend.opo — full compiler in opossum: parse→AST→sema→eval→codegen\n"
else
  printf "  FAIL  selfhost/frontend.opo test did not pass\n"; status=1
fi
shml=$(./build/opo test selfhost/minilang.opo 2>/dev/null | grep -c "^ok  ")
if [ "$shml" = "2" ]; then
  printf "  ok    selfhost/minilang.opo — imperative mini-language: variables, symbol table, print\n"
else
  printf "  FAIL  selfhost/minilang.opo tests: %s/2 passed\n" "$shml"; status=1
fi
mlrun=$(./build/opo run selfhost/minilang.opo 2>/dev/null | tr '\n' ' ')
case "$mlrun" in
  *"5 21 30"*) printf "  ok    minilang runs a program end-to-end (a=5, b+1=21, c*2=30)\n" ;;
  *) printf "  FAIL  minilang program output unexpected: %s\n" "$mlrun"; status=1 ;;
esac
# cross-check: the self-hosted opossum lexer agrees with the C bootstrap lexer's
# token count on REAL source files (multi-char ops, floats/hex, strings/chars,
# raw asm lines, attributes) — a faithful port of the real lexer.
lexmatch=0; lextotal=0
for f in ../examples/hello.opo ../examples/lib/safe_math.opo ../examples/lib/language.opo \
         ../examples/app/worker_pool.opo ../examples/kernel/boot.opo; do
  lextotal=$((lextotal + 1))
  cN=$(./build/opo tokens "$f" 2>/dev/null | grep -vE "EOF_|tokens," | grep -c .)
  oN=$(./build/opo run selfhost/lexer.opo "$f" 2>/dev/null | grep -cE "^(kw|ident|int|float|str|char|op)	")
  if [ "$cN" = "$oN" ]; then lexmatch=$((lexmatch + 1))
  else printf "  FAIL  lexer count mismatch on %s: C=%s self=%s\n" "$f" "$cN" "$oN"; status=1; fi
done
if [ "$lexmatch" = "$lextotal" ]; then
  printf "  ok    self-hosted lexer matches the C lexer's token count on %s real files\n" "$lextotal"
fi

echo
echo "== phase C: our own Mach-O object emitter (opo obj, no external assembler) =="
# each example is assembled to a .o by us and linked only — covers branches,
# floats, string/data relocations, and register-offset loads.
objexp_hello="hello from opossum 🐀 "
objexp_fib="fib(0) = 0 fib(1) = 1 fib(2) = 1 fib(3) = 2 fib(4) = 3 fib(5) = 5 fib(6) = 8 fib(7) = 13 fib(8) = 21 fib(9) = 34 "
objexp_colors="green zero small medium big "
objexp_rect="area = 12 scaled area = 48 "
objexp_optionals="maybe = 7 none = -1 if-let bound 7 half(4) = 2 half(3) = -1 mixed: 42 true hi "
objexp_errors="compute(10) = 25 checkedHalf(-4) = -1 compute(-2) failed: Negative "
objexp_geometry="circle area = 12.5664 rectangle area = 12 triangle area = 3 "
for ex in hello fib colors rect optionals errors geometry; do
  got=$(./build/opo obj ../examples/$ex.opo 2>/dev/null | tr '\n' ' ')
  eval exp="\$objexp_$ex"
  if [ "$got" = "$exp" ]; then
    printf "  ok    %s.opo runs from our own Mach-O object\n" "$ex"
  else
    printf "  FAIL  obj %s.opo output was: %s\n" "$ex" "$got"
    status=1
  fi
done
# the bitwise program from the native section, through our own encoder:
# exercises eor / lslv / asrv / mvn, which have no other coverage here
objbw=$(./build/opo obj $SCRATCH/opo_bit_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$objbw" = "2 7 5 24 3 -7 -2 7 52 " ]; then
  printf "  ok    bitwise ops encode in our own Mach-O object (eor / lslv / asrv / mvn)\n"
else
  printf "  FAIL  obj bitwise output was: %s\n" "$objbw"; status=1
fi
# sized integers reach our own encoder too: narrowing emits sxtb/sxth/sxtw and
# AND-immediate, and an unsigned divide emits udiv — none of which it could
# encode before (it stopped with "can't encode: sxtw x0, w0" and printed nothing)
objsz=$(./build/opo obj $SCRATCH/opo_sized_agg.opo 2>/dev/null | tr '\n' ' ')
if [ "$objsz" = "$sgexp" ]; then
  printf "  ok    sized integers encode in our own Mach-O object (sxtb/sxth/sxtw, and-imm, udiv)\n"
else
  printf "  FAIL  obj sized-integer output was: %s\n" "$objsz"; status=1
fi
# `add Rd, Rn, Rm, lsl #3` scales a slice index; our encoder used to drop the
# shift and write to the wrong element with no complaint, so a slice write past
# index 0 read back a neighbouring word
objsw=$(./build/opo obj $SCRATCH/opo_slicewrite_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$objsw" = "$swexp" ]; then
  printf "  ok    slice element writes encode in our own Mach-O object (shifted-register add)\n"
else
  printf "  FAIL  obj slice-write output was: %s (want %s)\n" "$objsw" "$swexp"; status=1
fi

echo
echo "== phase C: bare-metal ELF (opo elf) — our own emitter + minimal linker =="
if ./build/opo elf ../examples/kernel/hello_bare.opo -o $SCRATCH/opo_hello_bare.elf >/dev/null 2>&1; then
  if file $SCRATCH/opo_hello_bare.elf | grep -q "ELF 64-bit LSB executable, ARM aarch64"; then
    printf "  ok    hello_bare.opo emits a valid static aarch64 ELF\n"
  else
    printf "  FAIL  hello_bare.opo did not emit a valid aarch64 ELF\n"; status=1
  fi
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_hello_bare.elf >$SCRATCH/opo_qemu.txt 2>&1 &
    qpid=$!
    sleep 3
    kill "$qpid" >/dev/null 2>&1; wait "$qpid" 2>/dev/null
    if grep -q "hello from bare-metal opossum" $SCRATCH/opo_qemu.txt; then
      printf "  ok    hello_bare.elf boots on QEMU virt and prints over the UART\n"
    else
      printf "  FAIL  hello_bare.elf QEMU output was: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_qemu.txt)"; status=1
    fi
  else
    printf "  skip  QEMU not installed — ELF boot not exercised\n"
  fi
else
  printf "  FAIL  opo elf failed to emit hello_bare.opo\n"; status=1
fi

echo
echo "== F36: stack frames of any size, and an encoder that refuses what it cannot encode =="
# src/macho.c masked every immediate into its field: `stp x29, x30, [sp, #-672]!`
# came out as `[sp, #352]!`, so `opo obj` binaries segfaulted and `opo elf`
# reported success with an image that corrupted its caller's stack. The unit
# test holds every emitted form to clang's word and every out-of-range operand
# (ldp/stp, ldr/str scaling, imm12, imm16, shifts, branch range …) to a refusal.
$CC $CFLAGS -o build/test_macho src/macho.c tests/test_macho.c
./build/test_macho 2>/dev/null || status=1
# The prologue itself: a frame past stp's 504 bytes moves sp with sub (one or
# two imm12 steps) and saves x29/x30 at [sp], and a local past 4 KB is reached
# through x16. Three frames — 736 bytes, ~8 KB (a second array based past
# `add Xd, x29, #imm12`) and ~40 KB (scalars past an 8-byte load's 32 KB) — are
# called from a function whose own array a misplaced frame would overwrite.
cat > $SCRATCH/opo_f36.opo <<'F36EOF'
profile core
func mid(n: i64) -> i64 {
  var a: [80]i64
  var i = 0
  while i < 80 { a[i] = i * n; i += 1 }
  var s = 0
  for x in a { s += x }
  return s
}
func wide(n: i64) -> i64 {
  var a: [600]i64
  var b: [400]i64
  var i = 0
  while i < 600 { a[i] = i; i += 1 }
  i = 0
  while i < 400 { b[i] = a[i + 200] * n; i += 1 }
  var s = 0
  for x in b { s += x }
  return s + a[599]
}
func huge(n: i64) -> i64 {
  var a: [5000]i64
  var i = 0
  while i < 5000 { a[i] = n; i += 1 }
  var s = 0
  for x in a { s += x }
  let tail = 7
  return s + tail
}
func outer() -> bool {
  var keep: [40]i64
  var i = 0
  while i < 40 { keep[i] = 3; i += 1 }
  var ok = true
  if mid(2) == 6320 { println("mid ok") } else { println("mid wrong") ok = false }
  if wide(1) == 160399 { println("wide ok") } else { println("wide wrong") ok = false }
  if huge(1) == 5007 { println("huge ok") } else { println("huge wrong") ok = false }
  var k = 0
  for x in keep { k += x }
  if k == 120 { println("caller ok") } else { println("caller corrupted") ok = false }
  return ok
}
func main() {
  if outer() { println("all frames ok") }
}
F36EOF
f36exp="mid ok wide ok huge ok caller ok all frames ok "
for drv in run native obj; do
  f36got=$(./build/opo $drv $SCRATCH/opo_f36.opo 2>&1 | tr '\n' ' ')
  if [ "$f36got" = "$f36exp" ]; then
    printf "  ok    opo %s runs 736-byte, 8 KB and 40 KB frames and leaves the caller's intact\n" "$drv"
  else
    printf "  FAIL  opo %s big frames printed: %s\n" "$drv" "$f36got"; status=1
  fi
done
if ./build/opo elf $SCRATCH/opo_f36.opo -o $SCRATCH/opo_f36.elf >/dev/null 2>&1; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_f36.elf >$SCRATCH/opo_f36_q.txt 2>&1 &
    f36pid=$!
    sleep 3
    kill "$f36pid" >/dev/null 2>&1; wait "$f36pid" 2>/dev/null
    if grep -q "all frames ok" $SCRATCH/opo_f36_q.txt && grep -q "caller ok" $SCRATCH/opo_f36_q.txt; then
      printf "  ok    opo elf: the big-frame image boots under QEMU and every frame checks out\n"
    else
      printf "  FAIL  big-frame ELF under QEMU printed: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_f36_q.txt)"; status=1
    fi
  else
    printf "  skip  QEMU not installed — big-frame ELF not booted\n"
  fi
else
  printf "  FAIL  opo elf rejected the big-frame program\n"; status=1
fi
# Hosted, a stack overflow is caught by the guard page below the stack only if
# something touches that page. `sub sp, sp, #9, lsl #12; sub sp, sp, #3184` then
# `stp x29, x30, [sp]` jumped 40 KB in one step, clean over a guard page, so an
# overflow wrote into whatever lay below instead of faulting. A frame past a page
# now moves sp a page at a time and stores to each page. The check walks the
# assembly: from a function's entry, no `sub sp` may leave sp more than 4096
# bytes below the last store at [sp]. Run on the F36 frames and a 1 MB one.
cat > $SCRATCH/opo_probe.opo <<'PROBEEOF'
profile core
func big(n: i64) -> i64 {
  var a: [131000]i64
  var i = 0
  while i < 131000 { a[i] = n; i += 1 }
  var s = 0
  for x in a { s += x }
  return s
}
func main() {
  if big(2) == 262000 { println("1 MB frame ok") }
}
PROBEEOF
prgot=""
for drv in native obj; do
  prgot="$prgot$(./build/opo $drv $SCRATCH/opo_probe.opo 2>&1 | tr '\n' ' ')"
done
OPO_TMP_PREFIX=$SCRATCH/opo_probe_g ./build/opo native $SCRATCH/opo_probe.opo >/dev/null 2>&1 || true
OPO_TMP_PREFIX=$SCRATCH/opo_probe_f ./build/opo native $SCRATCH/opo_f36.opo >/dev/null 2>&1 || true
prworst=$(cat $SCRATCH/opo_probe_g.s $SCRATCH/opo_probe_f.s 2>/dev/null | awk '
  /^_[A-Za-z0-9_]*:$/ { gap = 0 }
  /^\tsub\tsp, sp, #/ { split($0, f, "#"); n = f[2] + 0; if ($0 ~ /lsl #12/) n *= 4096
                        gap += n; if (gap > worst) worst = gap; next }
  /^\t(str|stp)\t.*\[sp\]$/ || /^\t(str|stp)\t.*\[sp, #-[0-9]+\]!$/ { gap = 0 }
  END { print worst + 0 }')
if [ "$prgot" = "1 MB frame ok 1 MB frame ok " ] && [ "$prworst" -gt 0 ] && [ "$prworst" -le 4096 ] && \
   grep -q "cbnz" $SCRATCH/opo_probe_g.s; then
  printf "  ok    opo native/obj probe a frame past 4 KB page by page (largest unprobed step %s bytes)\n" "$prworst"
else
  printf "  FAIL  stack probe: largest unprobed step %s bytes; native+obj printed '%s'\n" "$prworst" "$prgot"; status=1
fi
# past two imm12 steps (16 MB) the frame is refused, not wrapped
printf 'profile core\nfunc main() {\n  var a: [2100000]i64\n  a[0] = 1\n  if a[0] == 1 { println("one") }\n}\n' \
  > $SCRATCH/opo_f36_16m.opo
set +e
./build/opo native $SCRATCH/opo_f36_16m.opo > $SCRATCH/opo_f36_16m.out 2> $SCRATCH/opo_f36_16m.err
f36rc=$?
set -e
if [ "$f36rc" != "0" ] && [ ! -s $SCRATCH/opo_f36_16m.out ] && \
   grep -q "error\[E9001\]: native backend does not support a stack frame over 16 MB" $SCRATCH/opo_f36_16m.err; then
  printf "  ok    a frame over 16 MB is E9001, not a wrapped sp adjustment\n"
else
  printf "  FAIL  16 MB frame: rc %s, %s\n" "$f36rc" "$(tr '\n' ' ' < $SCRATCH/opo_f36_16m.err)"; status=1
fi
# end to end, a refusal is a non-zero exit with the encoder's reason and no file.
# The encoder now covers every instruction the backend emits, so the line it
# refuses is a symbol longer than the 4095 characters it takes (it was 255).
f36long=$(printf '%05000d' 0 | tr 0 f)
printf 'profile core\nfunc %s(u: i64) -> i64 { return u + 1 }\nfunc main() {\n  if %s(4) == 5 { println("five") }\n}\n' \
  "$f36long" "$f36long" > $SCRATCH/opo_f36_uc.opo
for drv in obj elf; do
  rm -f $SCRATCH/opo_f36_uc.elf
  set +e
  if [ "$drv" = "elf" ]; then
    ./build/opo elf $SCRATCH/opo_f36_uc.opo -o $SCRATCH/opo_f36_uc.elf > $SCRATCH/opo_f36_uc.out 2> $SCRATCH/opo_f36_uc.err
  else
    ./build/opo obj $SCRATCH/opo_f36_uc.opo > $SCRATCH/opo_f36_uc.out 2> $SCRATCH/opo_f36_uc.err
  fi
  f36rc=$?
  set -e
  if [ "$f36rc" != "0" ] && [ ! -e $SCRATCH/opo_f36_uc.elf ] && ! grep -q "five" $SCRATCH/opo_f36_uc.out && \
     grep -q "can't encode: .*_ffffffffffff.*\.\.\. (a label name longer than 4095 characters)" $SCRATCH/opo_f36_uc.err; then
    printf "  ok    opo %s exits 1 with the encoder's reason when it cannot encode a line\n" "$drv"
  else
    printf "  FAIL  opo %s on an unencodable line: rc %s, %s\n" "$drv" "$f36rc" "$(tr '\n' ' ' < $SCRATCH/opo_f36_uc.err)"; status=1
  fi
done
# Whole programs, word for word. Each is linked twice: `opo native` from clang's
# assembly of our .s, `opo obj` from our own object. clang resolves a call to a
# function of the same file where we leave a relocation, so the objects differ;
# the linked __text must not. The set is every example that runs natively, the
# F36 frames, and a u64/float conversion, which our encoder could not encode
# (ucvtf, fcvtzu), so `opo obj` refused any program that made one.
cat > $SCRATCH/opo_bi_conv.opo <<'BICEOF'
profile core
func tof(u: u64) -> f64 { return f64(u) }
func tou(f: f64) -> u64 { return u64(f) }
func main() {
  if tof(18446744073709551615) > 18000000000000000000.0 { println("ucvtf ok") }
  if tou(18446744073709549568.0) == 18446744073709549568 { println("fcvtzu ok") }
}
BICEOF
if command -v otool >/dev/null 2>&1; then
  bitotal=0; bibad=""
  for bisrc in hello fib colors rect optionals errors geometry args defer generics lib/stdlib lib/typesvalues \
               $SCRATCH/opo_f36 $SCRATCH/opo_bi_conv; do
    case $bisrc in /*) ;; *) bisrc=../examples/$bisrc ;; esac
    bitotal=$((bitotal + 1))
    rm -f $SCRATCH/opo_bi_n_native $SCRATCH/opo_bi_o_obj
    OPO_TMP_PREFIX=$SCRATCH/opo_bi_n ./build/opo native $bisrc.opo >/dev/null 2>&1 || true
    OPO_TMP_PREFIX=$SCRATCH/opo_bi_o ./build/opo obj $bisrc.opo >/dev/null 2>&1 || true
    otool -s __TEXT __text $SCRATCH/opo_bi_n_native 2>/dev/null | tail -n +3 > $SCRATCH/opo_bi_n.txt
    otool -s __TEXT __text $SCRATCH/opo_bi_o_obj 2>/dev/null | tail -n +3 > $SCRATCH/opo_bi_o.txt
    if [ ! -s $SCRATCH/opo_bi_n.txt ] || ! cmp -s $SCRATCH/opo_bi_n.txt $SCRATCH/opo_bi_o.txt; then
      bibad="$bibad $(basename $bisrc)"
    fi
  done
  if [ -z "$bibad" ]; then
    printf "  ok    opo obj links to the same __text as clang's assembly on all %s programs\n" "$bitotal"
  else
    printf "  FAIL  opo obj and clang differ (or one refused) on:%s\n" "$bibad"; status=1
  fi
else
  printf "  --    skipped the whole-program byte comparison (no otool)\n"
fi

echo
echo "== bare metal: a stack overflow traps instead of overwriting the image =="
# Under opo elf the stack runs down from 0x40200000 to the top of the image at
# 0x40080000, with no guard page, and nothing stopped it there: deep recursion
# wrote its frames over the program's own data and code, and the image hung
# after "shallow ok" with no word of why. Every prologue now checks the frame,
# plus what its body pushes, against `_opo_stack_bottom` (the first byte past
# the image) and an overflow reports itself over the UART and halts.
cat > $SCRATCH/opo_bso.opo <<'BSOEOF'
profile core
func dive(n: i64) -> i64 {
  var pad: [32]i64
  pad[0] = n
  if n == 0 { return 0 }
  return dive(n - 1) + pad[0] - n + 1
}
func main() {
  println("start")
  if dive(100) == 100 { println("shallow ok") }
  if dive(1000000) == 1000000 { println("deep returned") }
  println("after the deep call")
}
BSOEOF
if ./build/opo elf $SCRATCH/opo_bso.opo -o $SCRATCH/opo_bso.elf >/dev/null 2>&1; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_bso.elf >$SCRATCH/opo_bso_q.txt 2>&1 &
    bsopid=$!
    sleep 3
    kill "$bsopid" >/dev/null 2>&1; wait "$bsopid" 2>/dev/null
    if grep -q "shallow ok" $SCRATCH/opo_bso_q.txt && \
       grep -q "^opossum: stack overflow entering \`dive\` at .*opo_bso.opo:2:6" $SCRATCH/opo_bso_q.txt && \
       ! grep -q "deep returned\|after the deep call" $SCRATCH/opo_bso_q.txt; then
      printf "  ok    opo elf: deep recursion stops at the image with a stack-overflow message\n"
    else
      printf "  FAIL  bare-metal deep recursion under QEMU printed: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_bso_q.txt)"; status=1
    fi
  else
    printf "  skip  QEMU not installed — bare-metal stack overflow not booted\n"
  fi
else
  printf "  FAIL  opo elf rejected the deep-recursion program\n"; status=1
fi
# a frame bigger than the whole stack can never run: refuse it at build time
printf 'profile core\nfunc big() -> i64 {\n  var a: [200000]i64\n  a[0] = 1\n  return a[0]\n}\nfunc main() {\n  if big() == 1 { println("one") }\n}\n' \
  > $SCRATCH/opo_bso_big.opo
rm -f $SCRATCH/opo_bso_big.elf
set +e
./build/opo elf $SCRATCH/opo_bso_big.opo -o $SCRATCH/opo_bso_big.elf > $SCRATCH/opo_bso_big.out 2> $SCRATCH/opo_bso_big.err
bsorc=$?
set -e
if [ "$bsorc" != "0" ] && [ ! -e $SCRATCH/opo_bso_big.elf ] && \
   grep -q "opo_bso_big.opo:2:6: error\[E9001\]: \`big\` needs 1600048 bytes of stack, more than the whole bare-metal stack (1572864 bytes" \
     $SCRATCH/opo_bso_big.err; then
  printf "  ok    opo elf refuses a frame bigger than the whole bare-metal stack (E9001, no file)\n"
else
  printf "  FAIL  1.6 MB bare-metal frame: rc %s, %s\n" "$bsorc" "$(tr '\n' ' ' < $SCRATCH/opo_bso_big.err)"; status=1
fi

echo
echo "== bare metal: floats run (the FP/SIMD unit is on before main) =="
# The CPU leaves reset with CPACR_EL1.FPEN = 0, so every FP/SIMD instruction
# traps, and _start never turned the unit on: the first float operation took an
# exception into an empty vector table and the image hung after "before". QEMU
# is killed after 3 s, so a hang fails this check instead of stalling the suite.
cat > $SCRATCH/opo_bfp.opo <<'BFPEOF'
profile core
func half(x: f64) -> f64 { return x / 2.0 }
func main() {
  println("before")
  if half(3.0) == 1.5 { println("half(3.0) is 1.5") } else { println("half(3.0) is wrong") }
  if f64(7) * 0.5 - 1.25 == 2.25 { println("7 * 0.5 - 1.25 is 2.25") } else { println("arithmetic is wrong") }
  println("after")
}
BFPEOF
if ./build/opo elf $SCRATCH/opo_bfp.opo -o $SCRATCH/opo_bfp.elf >/dev/null 2>&1; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_bfp.elf >$SCRATCH/opo_bfp_q.txt 2>&1 &
    bfppid=$!
    sleep 3
    kill "$bfppid" >/dev/null 2>&1; wait "$bfppid" 2>/dev/null
    if [ "$(grep -cxF -e 'before' -e 'half(3.0) is 1.5' -e '7 * 0.5 - 1.25 is 2.25' -e 'after' $SCRATCH/opo_bfp_q.txt || true)" = "4" ] && \
       ! grep -q "wrong" $SCRATCH/opo_bfp_q.txt; then
      printf "  ok    opo elf: float arithmetic runs on QEMU and gives the right values\n"
    else
      printf "  FAIL  bare-metal floats on QEMU printed: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_bfp_q.txt)"; status=1
    fi
  else
    printf "  skip  QEMU not installed — bare-metal floats not booted\n"
  fi
else
  printf "  FAIL  opo elf rejected the float program\n"; status=1
fi

echo
echo "== bare metal: print renders integers, bools, floats and enums (F44) =="
# opo elf wrote every printed value to the UART as a string: println(42),
# (true) and (1.5) read their bits as a pointer and each printed an empty line.
# The image now carries decimal and %g routines; the text is the C backend's
# (an exact .5 at the sixth digit rounds half to even, as printf does).
cat > $SCRATCH/opo_bpr.opo <<'BPREOF'
profile core
enum Color { red, green, blue }
func big(x: i64) -> bool { return x > 100 }
func main() {
  println("before")
  println(42)
  println(true)
  println(1.5)
  let n: i8 = -128
  println(n)
  let w: u64 = 18446744073709551615
  println(w)
  let lo: i64 = -9223372036854775807 - 1
  println(lo)
  println(big(7))
  println(Color.blue)
  let s: f32 = 0.1
  println(s)
  println(0.0001)
  println(0.00001)
  println(123456789.0)
  println(-2.5e-300)
  println(1234565.0)
  println(100000.5)
  print(7)
  print(" ")
  print(false)
  print(" ")
  println(2.0 / 3.0)
  eprint(5)
  eprintln(true)
  println("after")
}
BPREOF
cat > $SCRATCH/opo_bpr.want <<'BPRWANT'
before
42
true
1.5
-128
18446744073709551615
-9223372036854775808
false
2
0.1
0.0001
1e-05
1.23457e+08
-2.5e-300
1.23456e+06
100000
7 false 0.666667
5true
after
BPRWANT
if ./build/opo elf $SCRATCH/opo_bpr.opo -o $SCRATCH/opo_bpr.elf >/dev/null 2>&1; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_bpr.elf >$SCRATCH/opo_bpr_q.txt 2>&1 &
    bprpid=$!
    sleep 3
    kill "$bprpid" >/dev/null 2>&1; wait "$bprpid" 2>/dev/null
    grep -v '^qemu-system-aarch64: ' $SCRATCH/opo_bpr_q.txt > $SCRATCH/opo_bpr_got.txt || true
    if cmp -s $SCRATCH/opo_bpr.want $SCRATCH/opo_bpr_got.txt; then
      printf "  ok    opo elf: println of an int, u64, i8, bool, enum, f32 and f64 prints what opo run does\n"
    else
      printf "  FAIL  bare-metal print of non-strings on QEMU printed: %s\n" "$(tr '\n' '|' < $SCRATCH/opo_bpr_got.txt)"; status=1
    fi
  else
    printf "  skip  QEMU not installed — bare-metal number printing not booted\n"
  fi
else
  printf "  FAIL  opo elf rejected the number-printing program\n"; status=1
fi
# Past 1e22 the bare-metal %g scales in several inexact steps, so a value
# within a few units of a rounding tie at the sixth digit printed that digit
# one off: 209 of 582 seven-digit literals ending in 5 between 1e-320 and
# 1e307 did (9.999995e299 printed 1e+300). Such a near-tie is now decided
# exactly (Lopo_gx). Each pair is a literal and what '%g' % it prints in
# Python; opo run must print the same.
cat > $SCRATCH/opo_btie.pairs <<'BTIEEOF'
9.811685e-309 9.81169e-309
2.386645e-276 2.38664e-276
1.226185e-256 1.22619e-256
6.040975e-234 6.04098e-234
9.593005e-201 9.59301e-201
1.384105e-185 1.3841e-185
8.551095e-157 8.5511e-157
9.262875e-127 9.26287e-127
4.051595e-103 4.0516e-103
4.205485e-72 4.20548e-72
8.042685e-48 8.04268e-48
2.742445e-21 2.74244e-21
3.838555e50 3.83855e+50
1.373895e78 1.37389e+78
6.717055e108 6.71705e+108
4.681715e134 4.68171e+134
4.003105e172 4.00311e+172
1.385485e195 1.38548e+195
6.801015e236 6.80102e+236
5.988285e257 5.98828e+257
6.757685e284 6.75768e+284
9.999995e299 9.99999e+299
1.000005e30 1.00001e+30
1.000005e-30 1.00001e-30
2.500005e-310 2.5e-310
1.234565e-320 1.23467e-320
7.777775e200 7.77778e+200
BTIEEOF
{ printf 'profile core\nfunc main() {\n'
  while read btv btw; do printf '  println(%s)\n' "$btv"; done < $SCRATCH/opo_btie.pairs
  printf '}\n'; } > $SCRATCH/opo_btie.opo
while read btv btw; do echo "$btw"; done < $SCRATCH/opo_btie.pairs > $SCRATCH/opo_btie.want
./build/opo run $SCRATCH/opo_btie.opo > $SCRATCH/opo_btie_run.txt 2>&1 || true
if cmp -s $SCRATCH/opo_btie.want $SCRATCH/opo_btie_run.txt; then
  printf "  ok    opo run: %s near-ties at extreme exponents print as Python's %%g does\n" "$(wc -l < $SCRATCH/opo_btie.want | tr -d ' ')"
else
  printf "  FAIL  opo run near-ties: %s\n" "$(diff $SCRATCH/opo_btie.want $SCRATCH/opo_btie_run.txt | grep '^>' | head -3 | tr '\n' ' ')"; status=1
fi
if ./build/opo elf $SCRATCH/opo_btie.opo -o $SCRATCH/opo_btie.elf >/dev/null 2>&1; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_btie.elf >$SCRATCH/opo_btie_q.txt 2>&1 &
    btiepid=$!
    sleep 3
    kill "$btiepid" >/dev/null 2>&1; wait "$btiepid" 2>/dev/null
    grep -v '^qemu-system-aarch64: ' $SCRATCH/opo_btie_q.txt > $SCRATCH/opo_btie_got.txt || true
    if cmp -s $SCRATCH/opo_btie.want $SCRATCH/opo_btie_got.txt; then
      printf "  ok    opo elf: the same near-ties round exactly on bare metal (9.999995e299 is 9.99999e+299)\n"
    else
      printf "  FAIL  bare-metal near-ties: %s\n" "$(diff $SCRATCH/opo_btie.want $SCRATCH/opo_btie_got.txt | grep '^[<>]' | head -4 | tr '\n' ' ')"; status=1
    fi
  else
    printf "  skip  QEMU not installed — bare-metal near-ties not booted\n"
  fi
else
  printf "  FAIL  opo elf rejected the near-tie program\n"; status=1
fi
# VBAR_EL1 is 0 out of reset and nothing set it, so any CPU exception jumped to
# address 0 and the image hung without a word. _start now installs a vector
# table whose handler names the exception class (ESR_EL1) and the pc over the
# UART, then halts. The fault used to be a read 256 MB past an [4]i64, beyond
# QEMU virt's 128 MB of RAM; native code is bounds-checked now (F20), so no
# opossum program can reach that read and the read below stops at the check.
# The fault is made instead: `return 23130` in boom() is one `movz x0, #0x5a5a`
# (d28b4b40), which is overwritten in the image with `udf #0` (00000000). The
# handler must name that class and the pc of exactly that instruction.
cat > $SCRATCH/opo_bexc.opo <<'BEXCEOF'
profile core
func peek(i: i64) -> i64 {
  var a: [4]i64
  a[0] = 7
  return a[i]
}
func boom() -> i64 {
  return 23130
}
func main() {
  println("before the fault")
  if peek(0) == 7 { println("in bounds ok") }
  println(boom())
  println("after the fault")
  println(peek(33554432))
}
BEXCEOF
if ./build/opo elf $SCRATCH/opo_bexc.opo -o $SCRATCH/opo_bexc.elf >/dev/null 2>&1; then
  bexcx=$(od -An -v -tx1 $SCRATCH/opo_bexc.elf | tr -d ' \n')
  bexci=$(printf '%s' "$bexcx" | awk '{ print index($0, "404b8bd2") }')
  bexcn=$(printf '%s' "$bexcx" | awk '{ print gsub("404b8bd2", "") }')
  bexco=$(( (bexci - 1) / 2 ))
  # the pc that instruction runs at: the PT_LOAD's p_vaddr + (offset - p_offset)
  bexcph=$(od -An -tu8 -j 32 -N 8 $SCRATCH/opo_bexc.elf | tr -d ' ')
  bexcfo=$(od -An -tu8 -j $((bexcph + 8)) -N 8 $SCRATCH/opo_bexc.elf | tr -d ' ')
  bexcva=$(od -An -tu8 -j $((bexcph + 16)) -N 8 $SCRATCH/opo_bexc.elf | tr -d ' ')
  bexcpc=$(printf '0x%x' $((bexcva + bexco - bexcfo)))
  if [ "$bexcn" != 1 ] || [ $((bexco % 4)) != 0 ]; then
    printf "  FAIL  opo elf: the movz to patch occurs %s times (offset %s)\n" "$bexcn" "$bexco"; status=1
  elif command -v qemu-system-aarch64 >/dev/null 2>&1; then
    printf '\000\000\000\000' | dd of=$SCRATCH/opo_bexc.elf bs=1 seek=$bexco conv=notrunc 2>/dev/null
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_bexc.elf >$SCRATCH/opo_bexc_q.txt 2>&1 &
    bexcpid=$!
    sleep 3
    kill "$bexcpid" >/dev/null 2>&1; wait "$bexcpid" 2>/dev/null
    if grep -qxF "in bounds ok" $SCRATCH/opo_bexc_q.txt && \
       grep -qx "opossum: CPU exception: undefined instruction (EC 0x0, ESR_EL1 0x2000000) at pc $bexcpc" $SCRATCH/opo_bexc_q.txt && \
       ! grep -q "23130\|after the fault\|out of bounds" $SCRATCH/opo_bexc_q.txt; then
      printf "  ok    opo elf: an undefined instruction prints its exception class and pc over the UART, and halts\n"
    else
      printf "  FAIL  bare-metal exception on QEMU (want pc %s) printed: %s\n" "$bexcpc" "$(tr '\n' ' ' < $SCRATCH/opo_bexc_q.txt)"; status=1
    fi
  else
    printf "  skip  QEMU not installed — bare-metal exception not booted\n"
  fi
else
  printf "  FAIL  opo elf rejected the CPU-exception program\n"; status=1
fi
# F20 on bare metal: an index or sub-slice outside the array traps with the
# hosted text over the UART and halts (the read 256 MB past RAM above is
# stopped here now).
cat > $SCRATCH/opo_bbnd.opo <<'BBNDEOF'
profile core
func peek(i: i64) -> i64 {
  var a: [4]i64
  a[0] = 7
  return a[i]
}
func cut(lo: i64, hi: i64) -> i64 {
  var a: [4]i64
  let s = a[lo..<hi]
  return s.len
}
func main() {
  println(peek(0))
  println(cut(1, 3))
  println(peek(33554432))
  println("after the trap")
}
BBNDEOF
bbnd_boot() {   # $1 = label, $2 = the line the trap must print
  if ./build/opo elf $SCRATCH/opo_bbnd.opo -o $SCRATCH/opo_bbnd.elf >/dev/null 2>&1; then
    if command -v qemu-system-aarch64 >/dev/null 2>&1; then
      qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_bbnd.elf >$SCRATCH/opo_bbnd_q.txt 2>&1 &
      bbndpid=$!
      sleep 3
      kill "$bbndpid" >/dev/null 2>&1; wait "$bbndpid" 2>/dev/null
      grep -v '^qemu-system-aarch64: ' $SCRATCH/opo_bbnd_q.txt > $SCRATCH/opo_bbnd_got.txt || true
      printf '7\n2\n%s\n' "$2" > $SCRATCH/opo_bbnd_want.txt
      if cmp -s $SCRATCH/opo_bbnd_want.txt $SCRATCH/opo_bbnd_got.txt; then
        printf "  ok    opo elf: %s traps over the UART with the hosted text, and halts\n" "$1"
      else
        printf "  FAIL  bare-metal %s printed: %s\n" "$1" "$(tr '\n' '|' < $SCRATCH/opo_bbnd_got.txt)"; status=1
      fi
    else
      printf "  skip  QEMU not installed — bare-metal bounds trap not booted\n"
    fi
  else
    printf "  FAIL  opo elf rejected the bounds-trap program\n"; status=1
  fi
}
bbnd_boot "an index 256 MB past a [4]i64" \
  "opossum: index 33554432 out of bounds for length 4 at $SCRATCH/opo_bbnd.opo:5:11"
sed 's/println(peek(33554432))/println(cut(3, 2))/' \
  $SCRATCH/opo_bbnd.opo > $SCRATCH/opo_bbnd2.opo && mv $SCRATCH/opo_bbnd2.opo $SCRATCH/opo_bbnd.opo
bbnd_boot "an inverted sub-slice" \
  "opossum: slice [3..2] out of bounds for length 4 at $SCRATCH/opo_bbnd.opo:9:12"

echo
echo "== native: a function name of any length =="
# aarch64.c built each function's label in a 160-byte buffer, while every call
# spelled the name whole: a name over 159 characters defined a label nothing
# called and failed to link, and two names sharing their first 159 characters
# defined the same label twice. Lines past 511 bytes were cut short as well.
lnp=$(printf '%0159d' 0 | tr 0 a)
lnq=$(printf '%0600d' 0 | tr 0 q)
printf 'profile core\nfunc %s_one(n: i64) -> i64 { return n + 1 }\nfunc %s_two(n: i64) -> i64 { return n + 2 }\nstruct Thing {\n  v: i64\n  func %s_get(self: Thing) -> i64 { return self.v }\n}\nfunc main() {\n  let t = Thing{ v: 7 }\n  println(%s_one(40))\n  println(%s_two(40))\n  println(t.%s_get())\n}\n' \
  "$lnp" "$lnp" "$lnp" "$lnp" "$lnp" "$lnp" > $SCRATCH/opo_lname.opo
printf 'profile core\nfunc %s(n: i64) -> i64 { return n * 3 }\nfunc main() {\n  println(%s(14))\n}\n' \
  "$lnq" "$lnq" > $SCRATCH/opo_lname600.opo
lnout=$(./build/opo native $SCRATCH/opo_lname.opo 2>&1 | tr '\n' ' ' | cut -c1-300)
lnout6=$(./build/opo native $SCRATCH/opo_lname600.opo 2>&1 | tr '\n' ' ' | cut -c1-300)
if [ "$lnout" = "41 42 7 " ] && [ "$lnout6" = "42 " ]; then
  printf "  ok    opo native: 163- and 600-character function names link, and a shared 159-character prefix does not collide\n"
else
  printf "  FAIL  long function names under opo native printed: %s / %s\n" "$lnout" "$lnout6"; status=1
fi
lnobj=$(./build/opo obj $SCRATCH/opo_lname.opo 2>&1 | tr '\n' ' ' | cut -c1-300)
if [ "$lnobj" = "41 42 7 " ]; then
  printf "  ok    opo obj: 163-character names sharing a 159-character prefix stay two symbols\n"
else
  printf "  FAIL  long function names under opo obj printed: %s\n" "$lnobj"; status=1
fi
# Our encoder (src/macho.c) held every name in a 256-byte slot and refused a
# longer one, so a function name past about 250 characters, which clang links,
# could not go through `opo obj` or `opo elf`. Names now live on the heap; only
# one past 4095 characters is refused, and the refusal says so (the F36
# unencodable-line check above).
lnobj6=$(./build/opo obj $SCRATCH/opo_lname600.opo 2>&1 | tr '\n' ' ' | cut -c1-300)
printf 'profile core\nfunc %s(n: i64) -> i64 { return n * 3 }\nfunc main() {\n  if %s(14) == 42 { println("the 600-character function returned 42") }\n}\n' \
  "$lnq" "$lnq" > $SCRATCH/opo_lname600b.opo
rm -f $SCRATCH/opo_lname600b.elf $SCRATCH/opo_lname600b_q.txt
if ./build/opo elf $SCRATCH/opo_lname600b.opo -o $SCRATCH/opo_lname600b.elf >/dev/null 2>&1 && \
   command -v qemu-system-aarch64 >/dev/null 2>&1; then
  qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_lname600b.elf >$SCRATCH/opo_lname600b_q.txt 2>&1 &
  lnpid=$!
  sleep 3
  kill "$lnpid" >/dev/null 2>&1; wait "$lnpid" 2>/dev/null
fi
if [ "$lnobj6" = "42 " ] && grep -qxF "the 600-character function returned 42" $SCRATCH/opo_lname600b_q.txt 2>/dev/null; then
  printf "  ok    opo obj and opo elf (on QEMU) take a 600-character function name\n"
elif [ "$lnobj6" = "42 " ] && [ -s $SCRATCH/opo_lname600b.elf ] && ! command -v qemu-system-aarch64 >/dev/null 2>&1; then
  printf "  --    opo obj takes a 600-character function name; the ELF was not booted (no QEMU)\n"
else
  printf "  FAIL  600-character name: opo obj printed %s; opo elf on QEMU printed %s\n" "$lnobj6" \
         "$(tr '\n' ' ' 2>/dev/null < $SCRATCH/opo_lname600b_q.txt | cut -c1-200)"; status=1
fi

# A generic function's specializations are named <name>_<type> (src/mono.c),
# built in a 256-byte buffer that kept adding snprintf's would-be length: a
# generic name past about 250 characters wrote past it, and both backends got
# garbage names (clang: "expected ';'", the linker: undefined symbols).
lng=$(printf '%0300d' 0 | tr 0 g)
printf 'profile core\nfunc %s_max<T>(a: T, b: T) -> T {\n  if a > b { return a }\n  return b\n}\nfunc %s_min<T>(a: T, b: T) -> T {\n  if a < b { return a }\n  return b\n}\nfunc main() {\n  println(%s_max(3, 9))\n  println(%s_max(1.5, 0.5))\n  println(%s_min(3, 9))\n}\n' \
  "$lng" "$lng" "$lng" "$lng" "$lng" > $SCRATCH/opo_lgen.opo
lngc=$(./build/opo run $SCRATCH/opo_lgen.opo 2>&1 | tr '\n' ' ' | cut -c1-200)
lngn=$(./build/opo native $SCRATCH/opo_lgen.opo 2>&1 | tr '\n' ' ' | cut -c1-200)
if [ "$lngc" = "9 1.5 3 " ] && [ "$lngn" = "9 1.5 3 " ]; then
  printf "  ok    a 300-character generic function specializes at i64 and f64 in both backends\n"
else
  printf "  FAIL  long generic names: C printed %s; native printed %s\n" "$lngc" "$lngn"; status=1
fi

echo
echo "== F24: per-process scratch paths (concurrent compiles) =="
# Two programs whose outputs cannot be confused. If one compile clobbers
# another's intermediate, a run prints the *other* program's answer (or dies),
# which is exactly the fake-failure mode the fixed /tmp/opo_gen.* paths caused.
cat > $SCRATCH/opo_conc_a.opo <<'PROG'
func main(ctx: Context) {
  var s = 0
  var i = 0
  while i < 1000 { s = s + i  i = i + 1 }
  ctx.io.println(format("alpha {}", s))
}
PROG
cat > $SCRATCH/opo_conc_b.opo <<'PROG'
func main(ctx: Context) {
  var s = 1
  var i = 1
  while i < 12 { s = s * i  i = i + 1 }
  ctx.io.println(format("beta {}", s))
}
PROG
want_ca="alpha 499500"
want_cb="beta 39916800"
cca=$(./build/opo run $SCRATCH/opo_conc_a.opo 2>/dev/null)
ccb=$(./build/opo run $SCRATCH/opo_conc_b.opo 2>/dev/null)
if [ "$cca" = "$want_ca" ] && [ "$ccb" = "$want_cb" ]; then
  printf "  ok    C backend compiles both concurrency probes serially\n"
else
  printf "  FAIL  concurrency probes (C backend): a='%s' b='%s'\n" "$cca" "$ccb"; status=1
fi
nca=$(./build/opo native $SCRATCH/opo_conc_a.opo 2>/dev/null)
ncb=$(./build/opo native $SCRATCH/opo_conc_b.opo 2>/dev/null)
if [ "$nca" = "$cca" ] && [ "$ncb" = "$ccb" ]; then
  printf "  ok    native concurrency probes match the C backend exactly\n"
else
  printf "  FAIL  concurrency probes (native): a='%s' b='%s'\n" "$nca" "$ncb"; status=1
fi
# 8 copies of each program on each backend, all in flight at once (32 compiles).
rm -f $SCRATCH/opo_conc_out_*.txt
ci=0
while [ "$ci" -lt 8 ]; do
  ./build/opo run    $SCRATCH/opo_conc_a.opo > $SCRATCH/opo_conc_out_ca_$ci.txt 2>&1 &
  ./build/opo run    $SCRATCH/opo_conc_b.opo > $SCRATCH/opo_conc_out_cb_$ci.txt 2>&1 &
  ./build/opo native $SCRATCH/opo_conc_a.opo > $SCRATCH/opo_conc_out_na_$ci.txt 2>&1 &
  ./build/opo native $SCRATCH/opo_conc_b.opo > $SCRATCH/opo_conc_out_nb_$ci.txt 2>&1 &
  ci=$((ci + 1))
done
wait 2>/dev/null || true
cbad=0; nbad=0
for f in $SCRATCH/opo_conc_out_ca_*.txt $SCRATCH/opo_conc_out_cb_*.txt; do
  case "$f" in *_ca_*) w="$want_ca";; *) w="$want_cb";; esac
  [ "$(cat "$f")" = "$w" ] || cbad=$((cbad + 1))
done
for f in $SCRATCH/opo_conc_out_na_*.txt $SCRATCH/opo_conc_out_nb_*.txt; do
  case "$f" in *_na_*) w="$want_ca";; *) w="$want_cb";; esac
  [ "$(cat "$f")" = "$w" ] || nbad=$((nbad + 1))
done
if [ "$cbad" -eq 0 ]; then
  printf "  ok    16 concurrent C-backend compiles all produce their own answer\n"
else
  printf "  FAIL  %s of 16 concurrent C-backend compiles were wrong\n" "$cbad"; status=1
fi
if [ "$nbad" -eq 0 ]; then
  printf "  ok    16 concurrent 'opo native' compiles agree with the C backend\n"
else
  printf "  FAIL  %s of 16 concurrent native compiles were wrong\n" "$nbad"; status=1
fi
# The fixed legacy paths must never be written again, on either backend.
rm -f /tmp/opo_gen.c /tmp/opo_gen.s /tmp/opo_gen.o
./build/opo run $SCRATCH/opo_conc_a.opo >/dev/null 2>&1
./build/opo native $SCRATCH/opo_conc_a.opo >/dev/null 2>&1
./build/opo obj $SCRATCH/opo_conc_a.opo >/dev/null 2>&1
legacy=$(ls /tmp/opo_gen.c /tmp/opo_gen.s /tmp/opo_gen.o 2>/dev/null | wc -l | tr -d ' ')
if [ "${legacy:-0}" = "0" ]; then
  printf "  ok    no backend writes the old fixed /tmp/opo_gen.{c,s,o} paths\n"
else
  printf "  FAIL  %s fixed /tmp/opo_gen.* path(s) were still written\n" "$legacy"; status=1
fi
# Default runs clean up after themselves; OPO_TMP_PREFIX keeps the intermediates.
# An empty TMPDIR makes the count exact instead of racing other processes' files.
rm -rf $SCRATCH/leak; mkdir -p $SCRATCH/leak
TMPDIR=$SCRATCH/leak ./build/opo run $SCRATCH/opo_conc_a.opo >/dev/null 2>&1
TMPDIR=$SCRATCH/leak ./build/opo native $SCRATCH/opo_conc_a.opo >/dev/null 2>&1
leaked=$(ls -A $SCRATCH/leak 2>/dev/null | wc -l | tr -d ' ')
if [ "${leaked:-0}" = "0" ]; then
  printf "  ok    a successful compile leaves no scratch files behind\n"
else
  printf "  FAIL  %s scratch file(s) leaked: %s\n" "$leaked" "$(ls -A $SCRATCH/leak | tr '\n' ' ')"; status=1
fi
rm -f $SCRATCH/keep.c $SCRATCH/keep.s
OPO_TMP_PREFIX=$SCRATCH/keep ./build/opo run $SCRATCH/opo_conc_a.opo >/dev/null 2>&1
OPO_TMP_PREFIX=$SCRATCH/keep ./build/opo native $SCRATCH/opo_conc_a.opo >/dev/null 2>&1
keepc=$(grep -c "int main" $SCRATCH/keep.c 2>/dev/null || true)
keeps=$(grep -c "^_main:" $SCRATCH/keep.s 2>/dev/null || true)
if [ "${keepc:-0}" -ge 1 ] && [ "${keeps:-0}" -ge 1 ]; then
  printf "  ok    OPO_TMP_PREFIX pins and keeps the emitted C and assembly\n"
else
  printf "  FAIL  OPO_TMP_PREFIX did not keep intermediates: c=%s s=%s\n" "$keepc" "$keeps"; status=1
fi

echo
echo "== F20: bounds checks on indexing and sub-slicing =="
# `arr[1..<99]` on a 3-element array used to hand back a slice claiming len 98,
# running off the backing store — no error, no trap, in BOTH backends.
cat > $SCRATCH/opo_bounds_ok.opo <<'BEOF'
profile app
func main(ctx: Context) {
  let arr: [3]i64 = [10, 20, 30]
  let sub = arr[1..<3]
  let cl = arr[0..=2]
  ctx.io.println(format("{} {} {} {} {}", arr[0], arr[2], sub.len, sub[0], cl.len))
}
BEOF
bexp="10 30 2 20 3"
cb=$(./build/opo run $SCRATCH/opo_bounds_ok.opo 2>/dev/null)
nb=$(./build/opo native $SCRATCH/opo_bounds_ok.opo 2>/dev/null)
if [ "$cb" = "$bexp" ]; then
  printf "  ok    valid indexing and sub-slicing still work (C backend)\n"
else
  printf "  FAIL  in-bounds C output was: %s\n" "$cb"; status=1
fi
if [ "$nb" = "$cb" ]; then
  printf "  ok    in-bounds native output is identical to the C backend\n"
else
  printf "  FAIL  in-bounds backends disagree: C=%s native=%s\n" "$cb" "$nb"; status=1
fi
# the checks must not refuse what is in bounds: a slice up to the end, an
# empty one at the end, a closed range to the last element, writes at both
# ends, a sub-slice of a sub-slice and a slice parameter
cat > $SCRATCH/opo_bounds_edge.opo <<'BEEOF'
profile app
func total(xs: []i64) -> i64 {
  var t = 0
  for i in 0..<xs.len { t += xs[i] }
  return t
}
func main(ctx: Context) {
  var arr: [5]i64 = [1, 2, 3, 4, 5]
  arr[4] = 50
  arr[0] += 10
  let all = arr[0..<arr.len]
  let none = arr[5..<5]
  let last = arr[4..=4]
  let mid = arr[1..<4]
  let inner = mid[1..<3]
  ctx.io.println(format("{} {} {} {} {} {} {} {}", all.len, none.len, last[0], mid[2], inner[1], total(mid), total(arr[0..=4]), inner[0..<0].len))
}
BEEOF
for bb in run native obj; do
  beg=$(./build/opo $bb $SCRATCH/opo_bounds_edge.opo 2>&1)
  if [ "$beg" = "5 0 50 4 4 9 70 0" ]; then
    printf "  ok    in-bounds edges (empty, to the end, nested, writes) pass the checks (opo %s)\n" "$bb"
  else
    printf "  FAIL  in-bounds edges under opo %s printed: %s\n" "$bb" "$beg"; status=1
  fi
done
# each of these must TRAP (non-zero exit), not return usable memory, and say
# where: the opossum file:line:col of the `[`, never the generated C file
# $5 = "native": opo native and opo obj must trap with the same text and exit
# status as C (F20: native checked nothing, so arr[5] read 0, arr[1..<99] had
# length 98 and an out-of-bounds write exited 0).
bounds_traps() {   # $1 = label, $2 = body line (line 4), $3 = the trap's text before " at ", $4 = its column
  printf 'profile app\nfunc main(ctx: Context) {\n  var arr: [3]i64 = [10, 20, 30]\n  %s\n}\n' "$2" \
    > $SCRATCH/opo_bounds_bad.opo
  bwant="opossum: $3 at $SCRATCH/opo_bounds_bad.opo:4:$4"
  bbacks=run
  [ "${5:-}" = native ] && bbacks="run native obj"
  bcrc=
  for bb in $bbacks; do
    set +e
    ./build/opo $bb $SCRATCH/opo_bounds_bad.opo >$SCRATCH/bo.txt 2>&1
    brc=$?
    set -e
    [ "$bb" = run ] && bcrc=$brc
    if [ "$brc" = 0 ]; then
      printf "  FAIL  %s did NOT trap under opo %s (printed: %s)\n" "$1" "$bb" "$(tr '\n' ' ' < $SCRATCH/bo.txt)"; status=1
    elif [ "$brc" != "$bcrc" ]; then
      printf "  FAIL  %s: opo %s exits %s, C exits %s\n" "$1" "$bb" "$brc" "$bcrc"; status=1
    elif grep -qxF "$bwant" $SCRATCH/bo.txt; then
      printf "  ok    %s traps under opo %s, naming the .opo line:col\n" "$1" "$bb"
    else
      printf "  FAIL  %s (opo %s): wanted '%s', got: %s\n" "$1" "$bb" "$bwant" "$(tr '\n' ' ' < $SCRATCH/bo.txt)"; status=1
    fi
  done
}
bounds_traps "arr[1..<99] sub-slice past the end" 'let b = arr[1..<99]  ctx.io.println(format("{}", b.len))' \
  'slice [1..99] out of bounds for length 3' 14 native
bounds_traps "arr[0..=5] closed range past the end" 'let b = arr[0..=5]  ctx.io.println(format("{}", b.len))' \
  'slice [0..6] out of bounds for length 3' 14 native
bounds_traps "arr[5] element index past the end" 'ctx.io.println(format("{}", arr[5]))' \
  'index 5 out of bounds for length 3' 34 native
bounds_traps "arr[-1] negative element index" 'let i = 0 - 1  ctx.io.println(format("{}", arr[i]))' \
  'index -1 out of bounds for length 3' 49 native
bounds_traps "arr[3] = v, a write past the end" 'arr[arr.len] = 4  println(arr[0])' \
  'index 3 out of bounds for length 3' 6 native
bounds_traps "arr[-1] += v, a compound write before the start" 'let i = 0 - 1  arr[i] += 4  println(arr[0])' \
  'index -1 out of bounds for length 3' 21 native
bounds_traps "an inverted sub-slice" 'let lo = 2  let b = arr[lo..<1]  println(b.len)' \
  'slice [2..1] out of bounds for length 3' 26 native
bounds_traps "a sub-slice from a negative start" 'let lo = 0 - 1  let b = arr[lo..<1]  println(b.len)' \
  'slice [-1..1] out of bounds for length 3' 30 native
bounds_traps "an index past a sub-slice's own length" 'let s = arr[1..<3]  println(s[0])  println(s[2])' \
  'index 2 out of bounds for length 2' 47 native
bounds_traps "a float element past the end" 'let f: [2]f64 = [1.5, 2.5]  let i = 2  println(f[i])' \
  'index 2 out of bounds for length 2' 51 native
bounds_traps "a List index past its length" 'var ns = List<i64>{}  ns.append(7)  ctx.io.println(ns[arr.len])' \
  'index 3 out of bounds for length 1' 56
bounds_traps "a negative repeat count" 'let s = "ab"  ctx.io.println(s.repeat(arr.len - 4))' \
  'repeat count -1 is out of range' 34
# Strings are checked too: "abc"[10] read past the end, and "abc"[1..<40]
# was clamped to "bc". A heap string (format) is bounded by its header's
# length, a literal by its own.
bounds_traps "a string index past the end" 'let s = "abc"  let i = arr.len + 7  ctx.io.println(s[i])' \
  'index 10 out of bounds for length 3' 55
bounds_traps "a heap string index past the end" 'let s = format("{}{}", arr[0], arr[1])  ctx.io.println(s[arr.len + 1])' \
  'index 4 out of bounds for length 4' 59
bounds_traps "a negative string index" 'let s = "abc"  ctx.io.println(s[arr.len - 4])' \
  'index -1 out of bounds for length 3' 34
bounds_traps "a string slice past the end" 'let s = "abc"  ctx.io.println(s[1..<arr.len + 37])' \
  'slice [1..40] out of bounds for length 3' 34
bounds_traps "a closed string slice past the end" 'let s = format("{}", arr[0])  ctx.io.println(s[0..=arr.len])' \
  'slice [0..4] out of bounds for length 2' 49
bounds_traps "an inverted string slice" 'let s = "abc"  ctx.io.println(s[arr.len - 1..<1])' \
  'slice [2..1] out of bounds for length 3' 34
# `lo..=hi` ends at hi + 1. At the i64 maximum the C backend computed that in
# signed C, which is undefined (it wrapped only because of -fwrapv); at the
# u64 maximum every backend wrapped it to 0, and arr[0..=hi] was an empty
# slice, exit 0. Both ends are past every length: the slice check traps on
# them, the end reading as the i64 minimum, as the wrapped add gives natively.
bounds_traps "a closed range ending at the i64 maximum" 'let hi: i64 = 9223372036854775807  let b = arr[1..=hi]  println(b.len)' \
  'slice [1..-9223372036854775808] out of bounds for length 3' 49 native
bounds_traps "a closed range ending at the u64 maximum" 'let hi: u64 = 18446744073709551615  let b = arr[0..=hi]  println(b.len)' \
  'slice [0..-9223372036854775808] out of bounds for length 3' 50 native
bounds_traps "a closed string slice ending at the i64 maximum" 'let hi: i64 = 9223372036854775807  let s = "abc"  println(s[1..=hi])' \
  'slice [1..-9223372036854775808] out of bounds for length 3' 62
bounds_traps "a closed string slice ending at the u64 maximum" 'let hi: u64 = 18446744073709551615  let s = "abc"  println(s[0..=hi].len)' \
  'slice [0..-9223372036854775808] out of bounds for length 3' 63
# …and the C that does it is defined: built without -fwrapv and with the
# signed-overflow sanitizer, it traps with that message and reports nothing
for iub in 'arr[1..=hi].len:14' 's[1..=hi]:12'; do
  printf 'profile app\nfunc main(ctx: Context) {\n  var arr: [3]i64 = [10, 20, 30]\n  let hi: i64 = 9223372036854775807\n  let s = "abc"\n  println(%s)\n}\n' \
    "${iub%:*}" > $SCRATCH/opo_incl_ub.opo
  rm -f $GEN.inclub.c $SCRATCH/opo_incl_ub
  set +e
  OPO_TMP_PREFIX=$GEN.inclub ./build/opo run $SCRATCH/opo_incl_ub.opo >/dev/null 2>&1
  clang -std=c11 -O2 -fsanitize=signed-integer-overflow -fno-sanitize-recover=all -Wno-parentheses-equality \
    -o $SCRATCH/opo_incl_ub $GEN.inclub.c >/dev/null 2>&1
  sh -c '"$0" > "$1" 2>&1' $SCRATCH/opo_incl_ub $SCRATCH/opo_incl_ub.txt 2>/dev/null
  iubrc=$?
  set -e
  if [ "$iubrc" = 134 ] && [ "$(cat $SCRATCH/opo_incl_ub.txt)" = \
       "opossum: slice [1..-9223372036854775808] out of bounds for length 3 at $SCRATCH/opo_incl_ub.opo:6:${iub#*:}" ]; then
    printf "  ok    the C for %s, ending at the i64 maximum, is defined: it traps, and UBSan reports no overflow\n" "${iub%:*}"
  else
    printf "  FAIL  %s under UBSan: rc %s, %s\n" "${iub%:*}" "$iubrc" "$(tr '\n' ' ' < $SCRATCH/opo_incl_ub.txt)"; status=1
  fi
done
cat > $SCRATCH/opo_strb_ok.opo <<'SBEOF'
profile app
func main(ctx: Context) {
  let s = "abc"
  let t = format("{}{}", s, "de")
  let n = s.len
  ctx.io.println(format("{} {} {} {} {} {}", s[0], t[4], s[0..<n], t[1..=4], s[n..<n].len, t[0..<0].len))
}
SBEOF
sbok=$(./build/opo run $SCRATCH/opo_strb_ok.opo 2>&1)
if [ "$sbok" = "97 101 abc bcde 0 0" ]; then
  printf "  ok    in-bounds string indexing and slicing, up to the end and empty, still work\n"
else
  printf "  FAIL  in-bounds string indexing/slicing printed: %s\n" "$sbok"; status=1
fi
# A string is bytes (§5), and `.len` counts them. It was strlen, so a 0 byte
# inside a string — from bytes or from a file — cut `.len` short while `s[i]`
# and `s[lo..<hi]` were bounded by the header's length: "h\0i!" had length 1
# yet s[2] was in bounds, and its slice [1..<4] had length 0. `.len`, a `for`
# over the bytes, an index and a slice now all read the header.
printf 'ab\000cd' > $SCRATCH/opo_strnul.bin
cat > $SCRATCH/opo_strnul.opo <<SNEOF
profile app
func main(ctx: Context) {
  var a: [4]u8 = [104, 0, 105, 33]
  let s = string.fromBytesLossy(a[0..<4])
  var n = 0
  var sum: i64 = 0
  for b in s {
    n = n + 1
    sum = sum + i64(b)
  }
  var w = 0
  while w < s.len { w = w + 1 }
  let t = s[1..<4]
  println(format("{} {} {} {} {} {} {}", s.len, n, sum, w, s[2], t.len, t[2]))
  let f = ctx.fs.readAll("$SCRATCH/opo_strnul.bin") catch { return }
  println(format("{} {} {}", f.len, f[3], f[1..<5].len))
  println(s[s.len])
}
SNEOF
set +e
./build/opo run $SCRATCH/opo_strnul.opo > $SCRATCH/opo_strnul.out 2> $SCRATCH/opo_strnul.err
snrc=$?
set -e
if [ "$snrc" != 0 ] && [ "$(cat $SCRATCH/opo_strnul.out)" = "4 4 242 4 105 3 33
5 99 4" ] && [ "$(cat $SCRATCH/opo_strnul.err)" = \
     "opossum: index 4 out of bounds for length 4 at $SCRATCH/opo_strnul.opo:17:12" ]; then
  printf "  ok    a string holding a 0 byte: .len, for, s[i] and s[lo..<hi] agree on its 4 bytes\n"
else
  printf "  FAIL  a string holding a 0 byte (rc %s): %s %s\n" "$snrc" "$(tr '\n' '|' < $SCRATCH/opo_strnul.out)" \
    "$(cat $SCRATCH/opo_strnul.err)"; status=1
fi
# …and it prints as all of its bytes: println, print, eprintln and a
# Console's println wrote it up to the 0 byte ("ab"), as fputs and %s stop
cat > $SCRATCH/opo_strnulp.opo <<SNPEOF
profile app
func main(ctx: Context) {
  let f = ctx.fs.readAll("$SCRATCH/opo_strnul.bin") catch { return }
  println(f)
  print(f[2..<5])
  println("|")
  eprintln(f)
  ctx.io.println(f)
}
SNPEOF
./build/opo run $SCRATCH/opo_strnulp.opo > $SCRATCH/opo_strnulp.out 2> $SCRATCH/opo_strnulp.err || true
printf 'ab\000cd\n\000cd|\nab\000cd\n' > $SCRATCH/opo_strnulp.want
printf 'ab\000cd\n' > $SCRATCH/opo_strnulp.ewant
if cmp -s $SCRATCH/opo_strnulp.want $SCRATCH/opo_strnulp.out && cmp -s $SCRATCH/opo_strnulp.ewant $SCRATCH/opo_strnulp.err; then
  printf "  ok    a string holding a 0 byte prints all of its bytes (println, print, eprintln, Console)\n"
else
  printf "  FAIL  printing a string holding a 0 byte gave: %s / %s\n" "$(od -c < $SCRATCH/opo_strnulp.out | tr '\n' ' ')" \
    "$(od -c < $SCRATCH/opo_strnulp.err | tr '\n' ' ')"; status=1
fi
# …and `.len` reads the header in O(1): a `while i < s.len` loop that cannot
# hoist the strlen (it appends to a List) took 64 s over 2 MB; over 4 MB it is
# well under a second. The C emitted for `.len` calls no strlen, nor does the
# native backend's under ARC (a `profile core` literal has no header).
cat > $SCRATCH/opo_strlenq.opo <<'SLEOF'
profile app
func main(ctx: Context) {
  let s = "abcdefgh".repeat(524288)
  var xs = List<u8>{}
  var i = 0
  while i < s.len {
    if s[i] == 97 { xs.append(s[i]) }
    i = i + 1
  }
  println(format("{} {}", s.len, xs.len))
}
SLEOF
set +e
OPO_TMP_PREFIX=$GEN.strlenq ./build/opo build $SCRATCH/opo_strlenq.opo -o $SCRATCH/opo_strlenq >/dev/null 2>&1
( $SCRATCH/opo_strlenq > $SCRATCH/opo_strlenq.out 2>&1 ) &
slqpid=$!
slqt=0
while kill -0 $slqpid 2>/dev/null && [ $slqt -lt 20 ]; do sleep 1; slqt=$((slqt + 1)); done
kill $slqpid >/dev/null 2>&1; wait $slqpid 2>/dev/null
set -e
if [ "$(cat $SCRATCH/opo_strlenq.out)" = "4194304 524288" ] && grep -q 'while ((i < opo_str_blen(s)))' $GEN.strlenq.c; then
  printf "  ok    while i < s.len over a 4 MB string reads the header, not strlen: done in %ss (limit 20)\n" "$slqt"
else
  printf "  FAIL  the 4 MB .len loop printed '%s' after %ss\n" "$(cat $SCRATCH/opo_strlenq.out)" "$slqt"; status=1
fi
cat > $SCRATCH/opo_strlenn.opo <<'SLNEOF'
profile app
func main(ctx: Context) {
  let s = "hello"
  let t = format("{}-{}", s, 42)
  var i = 0
  var n = 0
  while i < t.len {
    n = n + 1
    i = i + 1
  }
  println(format("{} {} {} {}", s.len, t.len, n, "".len))
}
SLNEOF
for slb in run native obj; do
  slo=$(OPO_TMP_PREFIX=$GEN.strlenn ./build/opo $slb $SCRATCH/opo_strlenn.opo 2>&1 | tr '\n' ' ')
  if [ "$slo" = "5 8 8 0 " ]; then
    printf "  ok    a literal's and a heap string's .len under opo %s\n" "$slb"
  else
    printf "  FAIL  .len under opo %s printed: %s\n" "$slb" "$slo"; status=1
  fi
done
# (the one strlen left is the runtime's own, for a string with no header)
if grep -q 'bl	_opo_str_blen' $GEN.strlenn.s && ! sed '/^_opo_str_blen:/,$d' $GEN.strlenn.s | grep -q 'bl	_strlen'; then
  printf "  ok    native .len under ARC reads the header (_opo_str_blen), no strlen\n"
else
  printf "  FAIL  native .len under ARC still calls strlen\n"; status=1
fi
printf 'profile core\nfunc main() {\n  let s = "hello"\n  println(s.len)\n}\n' > $SCRATCH/opo_strlenc.opo
slc=$(./build/opo native $SCRATCH/opo_strlenc.opo 2>&1)
if [ "$slc" = "5" ]; then
  printf "  ok    a profile core literal (no header) measures its .len\n"
else
  printf "  FAIL  profile core .len printed: %s\n" "$slc"; status=1
fi
# A trap inside an imported module names the module's file, not the
# importer's file with the module's line:col (both backends).
mkdir -p $SCRATCH/btl/lib
cat > $SCRATCH/btl/lib/tmod.opo <<'BTLEOF'
pub func pick(xs: []i64, i: i64) -> i64 {
  return xs[i]
}
pub func add8(a: i8, b: i8) -> i8 {
  return a + b
}
BTLEOF
printf 'profile app\nimport lib.tmod\nfunc main(ctx: Context) {\n  let arr: [3]i64 = [10, 20, 30]\n  println(pick(arr, 3))\n}\n' > $SCRATCH/btl/idx.opo
printf 'profile app\nimport lib.tmod\nfunc main(ctx: Context) {\n  println(add8(100, 28))\n}\n' > $SCRATCH/btl/ovf.opo
btl_check() {   # $1 = label, $2 = backend, $3 = program, $4 = wanted line
  set +e
  ./build/opo $2 $3 >$SCRATCH/btl.txt 2>&1
  btlrc=$?
  set -e
  if [ "$btlrc" != 0 ] && grep -qxF "$4" $SCRATCH/btl.txt; then
    printf "  ok    %s: a trap in an imported module names the module (%s)\n" "$1" "$2"
  else
    printf "  FAIL  %s (%s): exit %s, wanted '%s', got: %s\n" "$1" "$2" "$btlrc" "$4" "$(tr '\n' ' ' < $SCRATCH/btl.txt)"; status=1
  fi
}
btl_check "bounds" run $SCRATCH/btl/idx.opo "opossum: index 3 out of bounds for length 3 at $SCRATCH/btl/lib/tmod.opo:2:12"
btl_check "bounds" native $SCRATCH/btl/idx.opo "opossum: index 3 out of bounds for length 3 at $SCRATCH/btl/lib/tmod.opo:2:12"
btl_check "bounds" obj $SCRATCH/btl/idx.opo "opossum: index 3 out of bounds for length 3 at $SCRATCH/btl/lib/tmod.opo:2:12"
btl_check "overflow" run $SCRATCH/btl/ovf.opo "opossum: integer overflow in \`+\` on i8 at $SCRATCH/btl/lib/tmod.opo:5:12"
btl_check "overflow" native $SCRATCH/btl/ovf.opo "opossum: integer overflow in \`+\` on i8 at $SCRATCH/btl/lib/tmod.opo:5:12"

echo
echo "== F48: a float prints as %g means, in every backend =="
# %g is six significant digits with the fraction's trailing zeros dropped.
# macOS printf keeps them when rounding to six digits is an exact tie:
# println(1000005.0) printed 1.00000e+06 under opo run and opo native (bare
# metal, with its own routine, printed 1e+06). Hosted floats now render
# through opo_g / _opo_g, which drop the zeros after snprintf. The oracle is
# Python's '%g' %, frozen below for 172 doubles: six-digit ties and their
# neighbours, the %e/%f switch points, subnormals, the largest double, -0 and
# random values; then inf, -inf and nan.
cat > $SCRATCH/opo_g48.pairs <<'G48EOF'
1000005.0 1e+06
10000050.0 1e+07
1000005000.0 1e+09
1000005000000.0 1e+12
1000005000000000.0 1e+15
1000015.0 1.00002e+06
10000150.0 1.00002e+07
1000015000.0 1.00002e+09
1000015000000.0 1.00002e+12
1000015000000000.0 1.00002e+15
1000025.0 1.00002e+06
10000250.0 1.00002e+07
1000025000.0 1.00002e+09
1000025000000.0 1.00002e+12
1000025000000000.0 1.00002e+15
1000105.0 1.0001e+06
10001050.0 1.0001e+07
1000105000.0 1.0001e+09
1000105000000.0 1.0001e+12
1000105000000000.0 1.0001e+15
1234565.0 1.23456e+06
12345650.0 1.23456e+07
1234565000.0 1.23456e+09
1234565000000.0 1.23456e+12
1234565000000000.0 1.23456e+15
2500005.0 2.5e+06
25000050.0 2.5e+07
2500005000.0 2.5e+09
2500005000000.0 2.5e+12
2500005000000000.0 2.5e+15
7777775.0 7.77778e+06
77777750.0 7.77778e+07
7777775000.0 7.77778e+09
7777775000000.0 7.77778e+12
7777775000000000.0 7.77778e+15
9999995.0 1e+07
99999950.0 1e+08
9999995000.0 1e+10
9999995000000.0 1e+13
9999995000000000.0 1e+16
1000000.0 1e+06
10000000.0 1e+07
1000000000.0 1e+09
1000000000000.0 1e+12
1000000000000000.0 1e+15
1000001.0 1e+06
10000010.0 1e+07
1000001000.0 1e+09
1000001000000.0 1e+12
1000001000000000.0 1e+15
-1000005.0 -1e+06
-1000005000.0 -1e+09
-1234565.0 -1.23456e+06
-1234565000.0 -1.23456e+09
-9999995.0 -1e+07
-9999995000.0 -1e+10
100.0625 100.062
10000.25 10000.2
10000.75 10000.8
100000.5 100000
123456.5 123456
123457.5 123458
999999.5 1e+06
999999.0 999999
100000.0 100000
0.5 0.5
1.5 1.5
2.5 2.5
0.125 0.125
12.5 12.5
1e-05 1e-05
0.0001 0.0001
9.99999e-05 9.99999e-05
9.999995e-05 0.0001
9.9999e-05 9.9999e-05
999999.4 999999
999999.6 1e+06
123456.0 123456
1234567.0 1.23457e+06
5e-324 4.94066e-324
1e-323 9.88131e-324
1.5e-323 1.4822e-323
1e-310 1e-310
2.2250738585072014e-308 2.22507e-308
2.225073858507201e-308 2.22507e-308
1e-300 1e-300
1.234565e-300 1.23456e-300
1.7976931348623157e+308 1.79769e+308
1e+308 1e+308
1e+300 1e+300
1.23456789e+200 1.23457e+200
9.999995e+299 9.99999e+299
1e+21 1e+21
1e+22 1e+22
1e+23 1e+23
6.02214076e+23 6.02214e+23
1.602176634e-19 1.60218e-19
0.1 0.1
0.2 0.2
0.3 0.3
0.3333333333333333 0.333333
0.6666666666666666 0.666667
3.14159265358979 3.14159
2.718281828459045 2.71828
1.0 1
10.0 10
0.0 0
100.0 100
42.0 42
0.001 0.001
0.01 0.01
-0.0 -0
1.0415376738075546e+81 1.04154e+81
-1.6645142727231682e-238 -1.66451e-238
-9.267573645063161e-266 -9.26757e-266
-3.4332980847718506e+53 -3.4333e+53
-4.107099042722092e-302 -4.1071e-302
-5.614367815965875e-45 -5.61437e-45
3.087619468343956e+229 3.08762e+229
5.602748615796942e-118 5.60275e-118
-2.3383790912349113e+70 -2.33838e+70
-1.2720518548926554e-114 -1.27205e-114
1.109619581867407e+300 1.10962e+300
6.612556245655545e-37 6.61256e-37
-2765630841883258.0 -2.76563e+15
-6.468495196035952e-239 -6.4685e-239
-4.458075810812498e-298 -4.45808e-298
6.253835734538564e+273 6.25384e+273
3.42648946031413e-274 3.42649e-274
3.861174142813723e+214 3.86117e+214
2.5124866851169018e-145 2.51249e-145
-2.9852142834113146e-96 -2.98521e-96
-5.3830484784245384e+247 -5.38305e+247
7.039868761135982e-239 7.03987e-239
-2.61995272456196e-249 -2.61995e-249
-1.4725313502191023e+230 -1.47253e+230
-1.1335109931978993e-63 -1.13351e-63
1.0400401161748483e-191 1.04004e-191
1.7478258445894258e-14 1.74783e-14
6.906090904561095e+18 6.90609e+18
9.673798275055388e-291 9.6738e-291
-5.481520116785784e+162 -5.48152e+162
14227980.22440521 1.4228e+07
2626743188.229818 2.62674e+09
3055.8364745223544 3055.84
-6000878.602005395 -6.00088e+06
-94.67866068132486 -94.6787
-42196421.96208173 -4.21964e+07
17.95781328820007 17.9578
557326.5718683767 557327
-706190616.1034356 -7.06191e+08
-56577391.401282884 -5.65774e+07
56.409374520756906 56.4094
5476090313.534539 5.47609e+09
-155391999.783667 -1.55392e+08
-99849263131.85349 -9.98493e+10
-602249.2903720681 -602249
-6898491119.418563 -6.89849e+09
-614461.921651848 -614462
6576.553379455699 6576.55
-5537.237203843495 -5537.24
-445810855387.3778 -4.45811e+11
13820160221.705753 1.38202e+10
0.015274999185699075 0.015275
806753880597126.5 8.06754e+14
-41.383702991327034 -41.3837
-0.09460527445723689 -0.0946053
363544279.97490835 3.63544e+08
-2.645361587796811 -2.64536
2963644535473.9575 2.96364e+12
202805081521.7197 2.02805e+11
-8068597625582.994 -8.0686e+12
G48EOF
{ printf 'profile core\nfunc main() {\n'
  while read gv gw; do printf '  println(%s)\n' "$gv"; done < $SCRATCH/opo_g48.pairs
  printf '  let z = 0.0\n  println(1.0 / z)\n  println(-1.0 / z)\n  println(z / z)\n'
  printf '  print(1000005.0)\n  print(" ")\n  println(-0.0)\n}\n'; } > $SCRATCH/opo_g48p.opo
{ printf 'profile app\nfunc main(ctx: Context) {\n'
  while read gv gw; do printf '  ctx.io.println(format("{}", %s))\n' "$gv"; done < $SCRATCH/opo_g48.pairs
  printf '  let z = 0.0\n  ctx.io.println(format("{} {} {}", 1.0 / z, -1.0 / z, z / z))\n'
  printf '  ctx.io.println(format("{}|{}|{}|{}|{}", 1000005.0, 7, 2500005.0, "s", -0.0))\n}\n'; } > $SCRATCH/opo_g48f.opo
{ while read gv gw; do echo "$gw"; done < $SCRATCH/opo_g48.pairs
  printf 'inf\n-inf\nnan\n'; } > $SCRATCH/opo_g48.want
cp $SCRATCH/opo_g48.want $SCRATCH/opo_g48p.want
printf '1e+06 -0\n' >> $SCRATCH/opo_g48p.want
{ while read gv gw; do echo "$gw"; done < $SCRATCH/opo_g48.pairs
  printf 'inf -inf nan\n1e+06|7|2.5e+06|s|-0\n'; } > $SCRATCH/opo_g48f.want
for gb in run native obj; do
  ./build/opo $gb $SCRATCH/opo_g48p.opo > $SCRATCH/opo_g48p_got.txt 2>&1 || true
  ./build/opo $gb $SCRATCH/opo_g48f.opo > $SCRATCH/opo_g48f_got.txt 2>&1 || true
  if cmp -s $SCRATCH/opo_g48p.want $SCRATCH/opo_g48p_got.txt; then
    printf "  ok    opo %s: println of 175 floats prints what %%g means (1000005.0 is 1e+06)\n" "$gb"
  else
    printf "  FAIL  opo %s println %%g: %s\n" "$gb" "$(diff $SCRATCH/opo_g48p.want $SCRATCH/opo_g48p_got.txt | grep '^[<>]' | head -4 | tr '\n' ' ')"; status=1
  fi
  if cmp -s $SCRATCH/opo_g48f.want $SCRATCH/opo_g48f_got.txt; then
    printf "  ok    opo %s: format(\"{}\", x) renders the same 175 floats the same way\n" "$gb"
  else
    printf "  FAIL  opo %s format %%g: %s\n" "$gb" "$(diff $SCRATCH/opo_g48f.want $SCRATCH/opo_g48f_got.txt | grep '^[<>]' | head -4 | tr '\n' ' ')"; status=1
  fi
done
if ./build/opo elf $SCRATCH/opo_g48p.opo -o $SCRATCH/opo_g48p.elf >/dev/null 2>&1; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_g48p.elf >$SCRATCH/opo_g48p_q.txt 2>&1 &
    g48pid=$!
    sleep 3
    kill "$g48pid" >/dev/null 2>&1; wait "$g48pid" 2>/dev/null
    grep -v '^qemu-system-aarch64: ' $SCRATCH/opo_g48p_q.txt > $SCRATCH/opo_g48p_qgot.txt || true
    if cmp -s $SCRATCH/opo_g48p.want $SCRATCH/opo_g48p_qgot.txt; then
      printf "  ok    opo elf: bare metal prints the same 175 floats the same way\n"
    else
      printf "  FAIL  bare-metal %%g: %s\n" "$(diff $SCRATCH/opo_g48p.want $SCRATCH/opo_g48p_qgot.txt | grep '^[<>]' | head -4 | tr '\n' ' ')"; status=1
    fi
  else
    printf "  skip  QEMU not installed — bare-metal %%g sweep not booted\n"
  fi
else
  printf "  FAIL  opo elf rejected the %%g sweep program\n"; status=1
fi

echo
echo "== bool rendering (native matches the C backend) =="
cat > $SCRATCH/opo_bool_test.opo <<'BLEOF'
profile app
struct P { n: i64
  func big(self: *P) -> bool { return self.n > 10 } }
func eqi(a: i64, b: i64) -> bool { return a == b }
func main(ctx: Context) {
  var p = P{ n: 20 }   // `big` takes `self: *P`, so its receiver must be a `var` (F26)
  let loc = eqi(1, 2)
  ctx.io.println(format("{} {} {} {}", eqi(4, 4), p.big(), 4 == 4, loc))
  ctx.io.println(eqi(7, 7))
}
BLEOF
blexp="true true true false true "
cbl=$(./build/opo run $SCRATCH/opo_bool_test.opo 2>/dev/null | tr '\n' ' ')
nbl=$(./build/opo native $SCRATCH/opo_bool_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$cbl" = "$blexp" ]; then
  printf "  ok    bools render as true/false (C backend)\n"
else
  printf "  FAIL  bool C-backend output was: %s\n" "$cbl"; status=1
fi
if [ "$nbl" = "$blexp" ]; then
  printf "  ok    bool calls, methods and locals render as true/false natively\n"
else
  printf "  FAIL  bool native output was: %s\n" "$nbl"; status=1
fi
# F21: natively a bool read from an array or slice element, a `for` variable
# over a [N]bool and a value built from an element printed 1/0
cat > $SCRATCH/opo_f21.opo <<'PROG'
profile app
func flags(n: i64) -> [3]bool {
  let r: [3]bool = [n > 0, n > 1, n > 2]
  return r
}
func firstOf(xs: []bool) -> bool {
  return xs[0]
}
func main(ctx: Context) {
  let a: [2]bool = [true, false]
  ctx.io.println(a[0])
  ctx.io.println(a[1])
  ctx.io.println(format("{} {}", a[0], a[1]))
  for x in a {
    ctx.io.println(x)
  }
  let b = [false, true]
  ctx.io.println(b[1])
  let e = b[0]
  ctx.io.println(e)
  let sub = a[0..<1]
  ctx.io.println(sub[0])
  for y in sub {
    ctx.io.println(format("sub {}", y))
  }
  var i: i64 = 0
  let v = loop {
    i = i + 1
    if i > 1 { break a[1] }
  }
  ctx.io.println(v)
  let fs = flags(2)
  ctx.io.println(fs[1])
  ctx.io.println(fs[2])
  ctx.io.println(flags(1)[0])
  ctx.io.println(firstOf(a))
  let ws: []bool = a[0..<2]
  ctx.io.println(ws[0])
}
PROG
f21exp="true|false|true false|true|false|true|false|true|sub true|false|true|false|true|true|true|"
for b in run native obj; do
  f21o=$(./build/opo $b $SCRATCH/opo_f21.opo 2>&1 | tr '\n' '|' || true)
  if [ "$f21o" = "$f21exp" ]; then
    printf "  ok    %s: a bool element, a for variable over [N]bool and a value built from one print true/false\n" "$b"
  else
    printf "  FAIL  %s bool elements: %s (want %s)\n" "$b" "$f21o" "$f21exp"; status=1
  fi
done

echo
echo "== C and native accept the same surface language =="
cat > $SCRATCH/opo_surf_struct.opo <<'SFEOF'
profile app
struct P { x: i64, y: i64 }
func main(ctx: Context) {
  var m = P{ x: 1, y: 2 }
  m = P{ x: 3, y: 4 }
  ctx.io.println(format("{} {}", m.x, m.y))
}
SFEOF
csf=$(./build/opo run $SCRATCH/opo_surf_struct.opo 2>/dev/null)
nsf=$(./build/opo native $SCRATCH/opo_surf_struct.opo 2>/dev/null)
if [ "$csf" = "3 4" ] && [ "$nsf" = "3 4" ]; then
  printf "  ok    re-assigning a struct literal works in both backends\n"
else
  printf "  FAIL  struct re-assign: C=%s native=%s\n" "$csf" "$nsf"; status=1
fi
cat > $SCRATCH/opo_surf_print.opo <<'SPEOF'
profile core
func main() { println("bare print") }
SPEOF
cbp=$(./build/opo run $SCRATCH/opo_surf_print.opo 2>/dev/null)
nbp=$(./build/opo native $SCRATCH/opo_surf_print.opo 2>/dev/null)
if [ "$cbp" = "bare print" ] && [ "$nbp" = "bare print" ]; then
  printf "  ok    bare println() without a Context works in both backends\n"
else
  printf "  FAIL  bare println: C=%s native=%s\n" "$cbp" "$nbp"; status=1
fi

echo
echo "== pointers and MMIO (C backend) =="
cat > $SCRATCH/opo_ptr_test.opo <<'PTEOF'
profile app
func bump(p: *i64) { *p = *p + 1 }
func main(ctx: Context) {
  var x = 5
  let p: *i64 = &x
  ctx.io.println(format("{}", *p))
  *p = 9
  ctx.io.println(format("{}", x))
  let c: *const i64 = &x
  ctx.io.println(format("{}", *c))
  var cell = 0
  volatileStore(&cell, 42)
  ctx.io.println(format("{} {}", volatileLoad(&cell), cell))
  let reg = ptrFromInt(4096)
  ctx.io.println(format("{}", intFromPtr(reg)))
  ctx.io.println(format("{}", bitCast(1.5, i64)))
  fence()
  bump(&x)
  ctx.io.println(format("{}", x))
}
PTEOF
ptexp="5 9 9 42 42 4096 4609434218613702656 10 "
cpt=$(./build/opo run $SCRATCH/opo_ptr_test.opo 2>/dev/null | tr '\n' ' ')
if [ "$cpt" = "$ptexp" ]; then
  printf "  ok    pointers: deref read/write, *const, ptr params\n"
  printf "  ok    MMIO: volatileStore/Load, ptrFromInt/intFromPtr, bitCast, fence\n"
else
  printf "  FAIL  pointer/MMIO output was: %s\n" "$cpt"
  printf "  FAIL  expected: %s\n" "$ptexp"
  status=1
fi
# a volatile store must survive the optimizer: it has to appear in the emitted C
OPO_TMP_PREFIX=$GEN ./build/opo build $SCRATCH/opo_ptr_test.opo -o $SCRATCH/opo_ptr_bin >/dev/null 2>&1 || true
vol=$(grep -c "volatile" $GEN.c 2>/dev/null || true)
if [ "${vol:-0}" -ge 2 ]; then
  printf "  ok    volatile accesses emit volatile-qualified C\n"
else
  printf "  FAIL  emitted C has %s volatile qualifiers\n" "$vol"; status=1
fi
# F2: a `*volatile T` local or parameter lost `volatile` in the C, so at -O2
# two stores through it folded into one; and volatileStore/volatileLoad were
# always 64-bit, so a store to a u32 overwrote the next field and a load read
# it too (`99 0 30 40` and `99 2621470` below)
cat > $SCRATCH/opo_f2vol.opo <<'PTEOF'
profile app
struct Regs {
  ctrl: u32
  data: u32
  tail: u16
  flag: u8
}
func poke(p: *volatile u32) {
  *p = 1
  *p = 2
}
func main(ctx: Context) {
  var r = Regs{ ctrl: 10, data: 20, tail: 30, flag: 40 }
  volatileStore(&r.ctrl, 99)
  volatileStore(&r.tail, 7)
  ctx.io.println(format("{} {} {} {}", r.ctrl, r.data, r.tail, r.flag))
  ctx.io.println(format("{} {}", volatileLoad(&r.ctrl), volatileLoad(&r.tail)))
  var regs: [4]u32 = [10, 20, 30, 40]
  volatileStore(&regs[1], 99)
  ctx.io.println(format("{} {} {} {} {}", regs[0], regs[1], regs[2], regs[3], volatileLoad(&regs[2])))
  var cell: u32 = 0
  poke(&cell)
  let q: *volatile u32 = &cell
  *q = 7
  *q = 8
  ctx.io.println(cell)
  var big: i64 = 5
  volatileStore(&big, 4294967296 * 3)
  ctx.io.println(volatileLoad(&big))
}
PTEOF
f2o=$(OPO_TMP_PREFIX=$SCRATCH/f2vol ./build/opo run $SCRATCH/opo_f2vol.opo 2>&1 | tr '\n' '|' || true)
if [ "$f2o" = "99 20 7 40|99 7|10 99 30 40 30|8|12884901888|" ]; then
  printf "  ok    C: volatileStore/volatileLoad access the pointee's own width (a u32 neighbour survives)\n"
else
  printf "  FAIL  C volatile widths: %s (want 99 20 7 40|99 7|10 99 30 40 30|8|12884901888|)\n" "$f2o"; status=1
fi
# both stores through the *volatile u32 parameter are still there at -O2
if [ -s $SCRATCH/f2vol.c ] && clang -std=c11 -O2 -fwrapv -Wno-parentheses-equality -S \
     -o $SCRATCH/f2vol_O2.s $SCRATCH/f2vol.c >/dev/null 2>&1; then
  f2st=$(awk '/^_poke:/{on=1;next} on&&/^[[:space:]]*ret/{exit} on&&/^[[:space:]]*str/' $SCRATCH/f2vol_O2.s | grep -c str || true)
  if grep -q 'poke(uint32_t volatile\* p)' $SCRATCH/f2vol.c && [ "${f2st:-0}" -eq 2 ]; then
    printf "  ok    C: a *volatile u32 parameter keeps volatile, so both stores survive -O2\n"
  else
    printf "  FAIL  C: *volatile parameter: %s store(s) in poke at -O2\n" "$f2st"; status=1
  fi
else
  printf "  FAIL  C: the volatile program's C did not compile at -O2\n"; status=1
fi
# F2 (C): `*p` was typed as the pointer, an integer, so `println(*p)` of an
# f64 printed `2` for 2.5, of a bool `1`, and of an f32 `1`; volatileLoad and
# bitCast(n, f64) did the same. An unannotated `let p = &x` declared a
# `long long` (invalid C, and a `&s` of a string was retained); `q.x` through a
# `*Point` local emitted `.` and `(*q).y` emitted `*q.y`; and two `*Point`
# parameters compared the structs they pointed at, so `same(&a, &b)` was true
cat > $SCRATCH/opo_f2c.opo <<'PTEOF'
profile app
struct P { x: i64, y: i32 }
func same(p: *P, q: *P) -> bool { return p == q }
func setY(p: *P, v: i32) { p.y = v }
func main(ctx: Context) {
  var d = 2.5
  let pd = &d
  var b = true
  let pb = &b
  var f: f32 = 1.25
  let pf: *f32 = &f
  println(*pd)
  println(*pb)
  println(*pf)
  ctx.io.println(format("{} {} {} {}", *pd + 1.0, *pb, volatileLoad(pd), bitCast(4609434218613702656, f64)))
  var u: u8 = 250
  let pu = &u
  println(*pu + 5)
  var s = format("{}{}", "a", "b")
  let ps = &s
  *ps = format("{}", "cd")
  println(s)
  let t = *ps
  println(t)
  var a = P{ x: 1, y: -2 }
  var c = P{ x: 1, y: -2 }
  let q = &a
  q.x = 40
  setY(q, -7)
  println((*q).y + 1)
  println(a.x)
  println(same(&a, &c))
  println(same(q, &a))
  println(q == &a)
  println(*q == *(&c))
  println(strLive())
}
PTEOF
f2cexp="2.5|true|1.25|3.5 true 2.5 1.5|255|cd|cd|-6|40|false|true|true|false|1|"
f2co=$(./build/opo run $SCRATCH/opo_f2c.opo 2>&1 | tr '\n' '|' || true)
if [ "$f2co" = "$f2cexp" ]; then
  printf "  ok    C: \`*p\` reads as its pointee (f64, bool, f32, u8, string, struct), \`let p = &x\` is a *T, pointers compare by address\n"
else
  printf "  FAIL  C pointee types: %s (want %s)\n" "$f2co" "$f2cexp"; status=1
fi
# two pointer fields or results compare their addresses too (C declared a
# struct copy of each: invalid C)
cat > $SCRATCH/opo_f2pe.opo <<'PTEOF'
profile app
struct Leaf { k: i64 }
struct Node { v: i64, next: *Leaf }
func pick(n: *Node) -> *Leaf { return n.next }
func main(ctx: Context) {
  var l1 = Leaf{ k: 5 }
  var l2 = Leaf{ k: 5 }
  var a = Node{ v: 1, next: &l1 }
  var b = Node{ v: 1, next: &l2 }
  println(format("{} {} {}", a.next == b.next, pick(&a) == pick(&b), a.next == pick(&a)))
}
PTEOF
f2pe=$(./build/opo run $SCRATCH/opo_f2pe.opo 2>&1 || true)
if [ "$f2pe" = "false false true" ]; then
  printf "  ok    C: two pointer fields or results are equal when they hold one address\n"
else
  printf "  FAIL  C pointer field equality: %s\n" "$f2pe"; status=1
fi
# natively the pointer builtins were not recognised and went out as calls to
# _ptrFromInt etc., failing at link time with no location; then E9001 (22b7e2f).
# Now they lower: ptrFromInt and intFromPtr are the address itself, a
# volatile access is one load or store at the pointee's width (64 bits for an
# untyped address, as C's `void *`), and fence() is `dmb ish`
cat > $SCRATCH/opo_f2nat.opo <<'PTEOF'
profile app
func main(ctx: Context) {
  let reg = ptrFromInt(4096)
  ctx.io.println(intFromPtr(reg))
  fence()
  var w: i64 = 3
  volatileStore(&w, 4)
  ctx.io.println(volatileLoad(&w))
}
PTEOF
for b in native obj; do
  f2n=$(./build/opo $b $SCRATCH/opo_f2nat.opo 2>&1 | tr '\n' '|' || true)
  f2p=$(./build/opo $b $SCRATCH/opo_ptr_test.opo 2>&1 | tr '\n' ' ' || true)
  f2w=$(./build/opo $b $SCRATCH/opo_f2vol.opo 2>&1 | tr '\n' '|' || true)
  if [ "$f2n" = "4096|4|" ] && [ "$f2p" = "$ptexp" ] &&
     [ "$f2w" = "99 20 7 40|99 7|10 99 30 40 30|8|12884901888|" ]; then
    printf "  ok    %s: ptrFromInt, intFromPtr, fence, bitCast and the volatile builtins at the pointee's width\n" "$b"
  else
    printf "  FAIL  %s pointer builtins: %s / %s / %s\n" "$b" "$f2n" "$f2p" "$f2w"; status=1
  fi
done
# `*volatile u32` stores are each one 32-bit store, never merged or dropped
OPO_TMP_PREFIX=$SCRATCH/f2vasm ./build/opo native $SCRATCH/opo_f2vol.opo >/dev/null 2>&1 || true
f2vs=$(awk '/^_poke:/{on=1;next} on&&/^Lret_poke:/{exit} on&&/\tstr\t/' $SCRATCH/f2vasm.s 2>/dev/null | grep -c 'str	w0, \[x1\]' || true)
f2vx=$(awk '/^_poke:/{on=1;next} on&&/^Lret_poke:/{exit} on&&/\tstr\tx[0-9]*, \[x1\]/' $SCRATCH/f2vasm.s 2>/dev/null | grep -c str || true)
if [ "${f2vs:-0}" -eq 2 ] && [ "${f2vx:-0}" -eq 0 ]; then
  printf "  ok    native: two stores through a *volatile u32 are two 32-bit stores\n"
else
  printf "  FAIL  native: poke has %s 32-bit and %s 64-bit stores through the pointer\n" "$f2vs" "$f2vx"; status=1
fi
# bitCast reinterprets bits (the low bytes when the target is narrower, as C's
# memcpy); sizeOf/alignOf are C's layout, not this backend's 8-byte slots
cat > $SCRATCH/opo_f2lay.opo <<'PTEOF'
profile app
enum Color { red, green, blue }
enum Big { a = 1, b = 5000000000 }
struct A { x: u8, y: i64, z: u16 }
struct B { a: A, f: f32, c: bool, k: Color }
struct C { p: *i64, n: [3]u16, s: string }
func main(ctx: Context) {
  let x: i8 = -1
  let f: f32 = 1.5
  let u: u32 = 1069547520
  let w: u64 = 18446744073709551615
  let d: f64 = -2.0
  println(format("{} {} {} {}", bitCast(1.5, i64), bitCast(1.5, i32), bitCast(4609434218613702656, f64), bitCast(x, u8)))
  println(format("{} {} {} {} {}", bitCast(f, u32), bitCast(u, f32), bitCast(w, i64), bitCast(w, i16), bitCast(d, u64)))
  println(format("{} {} {} {} {}", sizeOf(u8), sizeOf(i16), sizeOf(f32), sizeOf(string), sizeOf(char)))
  println(format("{} {} {} {} {}", sizeOf(A), alignOf(A), sizeOf(B), alignOf(B), sizeOf(C)))
  println(format("{} {} {} {} {}", sizeOf(Color), sizeOf(Big), sizeOf(bool), alignOf(f64), sizeOf(usize)))
}
PTEOF
f2lexp="4609434218613702656 0 1.5 255|1069547520 1.5 -1 -1 13835058055282163712|1 2 4 8 4|24 8 40 8 24|4 8 1 8 8|"
for b in run native obj; do
  f2lo=$(./build/opo $b $SCRATCH/opo_f2lay.opo 2>&1 | tr '\n' '|' || true)
  if [ "$f2lo" = "$f2lexp" ]; then
    printf "  ok    %s: bitCast keeps the bits, sizeOf/alignOf give C's layout\n" "$b"
  else
    printf "  FAIL  %s bitCast/sizeOf: %s (want %s)\n" "$b" "$f2lo" "$f2lexp"; status=1
  fi
done
# ...and so they are in the object our own encoder writes (`opo obj`)
if command -v otool >/dev/null 2>&1; then
  OPO_TMP_PREFIX=$SCRATCH/f2vobj ./build/opo obj $SCRATCH/opo_f2vol.opo >/dev/null 2>&1 || true
  otool -tV $SCRATCH/f2vobj.o 2>/dev/null | awk '/^_poke:/{on=1;next} on&&/^_/{exit} on' > $SCRATCH/f2vobj.txt || true
  f2os=$(grep -c 'str	w0, \[x1\]' $SCRATCH/f2vobj.txt || true)
  f2ox=$(grep -c 'str	x[0-9]*, \[x1\]' $SCRATCH/f2vobj.txt || true)
  if [ "${f2os:-0}" -eq 2 ] && [ "${f2ox:-0}" -eq 0 ]; then
    printf "  ok    obj: the object's poke disassembles to two 32-bit stores through the pointer\n"
  else
    printf "  FAIL  obj: poke disassembles to %s 32-bit and %s 64-bit stores\n" "$f2os" "$f2ox"; status=1
  fi
else
  printf "  --    skipped the obj disassembly check (no otool)\n"
fi
# F2 natively: `&`, `*p`, pointer parameters, results, locals and fields, a
# `*Struct` reading its fields through it, and a store through a pointer at the
# pointee's own width. Every local has a frame slot of its own, so `&x` stays
# valid for the whole call. They were E9001 ("this unary operator").
cat > $SCRATCH/opo_f2p.opo <<'PTEOF'
profile app
struct P { x: i64, y: i64 }
struct Node { v: i64, next: *Node }
struct Box2 { p: *i64 }
func bump(p: *i64) { *p = *p + 1 }
func pick(a: *i64, b: *i64, first: bool) -> *i64 {
  if first { return a }
  return b
}
func moveP(p: *P) { p.x = p.x + 1 }
func same(p: *P, q: *P) -> bool { return p == q }
func setS(p: *string, v: string) { *p = v }
func strs() {
  var s = format("{}{}", "a", "b")
  let ps = &s
  setS(ps, format("{}", "cd"))
  let u = *ps
  *ps = "lit"
  println(format("{} {}", s, u))
}
func main(ctx: Context) {
  strs()
  println(strLive())
  var x = 1
  var y = 2
  var p = &x
  var pp = &p
  **pp = 10
  *pp = &y
  *p += 20
  println(format("{} {}", x, y))
  *pick(&x, &y, true) = 5
  bump(pick(&x, &y, false))
  println(format("{} {} {}", x, y, *p))
  var tail = Node{ v: 3, next: ptrFromInt(0) }
  var head = Node{ v: 1, next: &tail }
  head.next.v = 33
  let hp = &head
  println(format("{} {} {}", tail.v, hp.next.v, tail.next == hp.next.next))
  var bx = Box2{ p: &x }
  *bx.p = 77
  println(*bx.p + 1)
  var a = P{ x: 1, y: 2 }
  var c = P{ x: 1, y: 2 }
  let q = &a
  println(format("{} {} {} {}", q == &a, same(q, &c), *q == *(&c), (*q).y))
  moveP(q)
  *(&c) = P{ x: 9, y: 8 }
  println(format("{} {} {}", a.x, c.x, c.y))
  var m: [3]u16 = [1, 2, 3]
  let e = &m[2]
  *e = 500
  println(format("{} {}", m[2], *e))
  var d = 2.5
  let pd = &d
  *pd *= 2.0
  var t = true
  let pt = &t
  *pt = !*pt
  println(format("{} {} {}", d, *pd, *pt))
}
PTEOF
f2pexp="lit cd|0|10 22|5 23 23|33 33 true|78|true false true 2|2 9 8|500 500|5 5 false|"
for b in run native obj; do
  f2po=$(./build/opo $b $SCRATCH/opo_f2p.opo 2>&1 | tr '\n' '|' || true)
  if [ "$f2po" = "$f2pexp" ]; then
    printf "  ok    %s: &, *p, pointer parameters, results, locals and fields, through *Struct too\n" "$b"
  else
    printf "  FAIL  %s pointers: %s (want %s)\n" "$b" "$f2po" "$f2pexp"; status=1
  fi
done
for b in native obj; do
  f2pe=$(./build/opo $b $SCRATCH/opo_f2pe.opo 2>&1 || true)
  if [ "$f2pe" = "false false true" ]; then
    printf "  ok    %s: two pointer fields or results are equal when they hold one address\n" "$b"
  else
    printf "  FAIL  %s pointer field equality: %s\n" "$b" "$f2pe"; status=1
  fi
done
# a signed local narrower than 64 bits takes a store of its own width through
# `&x`; its slot's upper bytes kept the old sign, so it is extended again
# wherever it is read (300 read back as -65236 without that)
cat > $SCRATCH/opo_f2sn.opo <<'PTEOF'
profile app
func setNeg(p: *i32) { *p = -5 }
func setI8(p: *i8, v: i8) { *p = v }
func addTo(p: *i16, v: i16) { *p += v }
func main(ctx: Context) {
  var n: i32 = 7
  var k: i32 = 0
  while k < 3 {
    setNeg(&n)
    n += 1
    k += 1
  }
  var b: i8 = 100
  setI8(&b, -128)
  var h: i16 = -300
  addTo(&h, 600)
  let a1 = h
  addTo(&h, -1000)
  var w: u8 = 255
  let pw = &w
  *pw = 7
  println(format("{} {} {} {} {} {} {}", n, b, b < 0, a1, h, *(&h) * 2, w + 1))
}
PTEOF
for b in run native obj; do
  snout=$(./build/opo $b $SCRATCH/opo_f2sn.opo 2>&1 || true)
  if [ "$snout" = "-4 -128 true 300 -700 -1400 8" ]; then
    printf "  ok    %s: a store through a *i32, *i16 or *i8 is read back with its sign\n" "$b"
  else
    printf "  FAIL  %s signed narrow through a pointer: %s\n" "$b" "$snout"; status=1
  fi
done
# what natively would be half-written or misread is refused, located: a store
# through a pointer writes its pointee's width into an 8-byte slot, an `f32`
# is held as an f64, and a struct's fields sit in 8-byte slots, not at C's
# offsets (so ptrFromInt to one, or outside code handed one, would misread it);
# and arithmetic on a pointer, which §11d does not define, is no unscaled sum
cat > $SCRATCH/opo_f2ref.opo <<'PTEOF'
profile app
struct R { a: u32, b: u32 }
struct Q { k: i32, w: i64 }
@extern func memset(p: *u8, c: i32, n: usize) -> *u8
func main(ctx: Context) {
  var f: f32 = 1.5
  let pf = &f
  var q = Q{ k: 1, w: 2 }
  let pk = &q.k
  let r: *R = ptrFromInt(4096)
  var bs: [4]u8 = [0, 0, 0, 0]
  let z = memset(&bs[0], 1, 4)
  var xx: i64 = 1
  let px = &xx
  let py: *i64 = px + 1
}
PTEOF
set +e; ./build/opo native $SCRATCH/opo_f2ref.opo >$SCRATCH/f2ref.txt 2>&1; f2rx=$?; set -e
if [ "$f2rx" -ne 0 ] && grep -q 'opo_f2ref.opo:7:12: error\[E9001\].*address of an `f32`' $SCRATCH/f2ref.txt &&
   grep -q 'opo_f2ref.opo:9:12: error\[E9001\].*signed field or element narrower' $SCRATCH/f2ref.txt &&
   grep -q 'opo_f2ref.opo:10:25: error\[E9001\].*pointer to a struct made from an address' $SCRATCH/f2ref.txt &&
   grep -q 'opo_f2ref.opo:15:21: error\[E9001\].*arithmetic on a pointer' $SCRATCH/f2ref.txt &&
   grep -q 'opo_f2ref.opo:12:18: error\[E9001\].*pointer into an array of a type narrower' $SCRATCH/f2ref.txt; then
  printf "  ok    native: a pointer it would half-write or misread is a located E9001\n"
else
  printf "  FAIL  native pointer refusals: exit %s, %s\n" "$f2rx" "$(tr '\n' ' ' < $SCRATCH/f2ref.txt)"; status=1
fi
# an address inside a struct or an array, read as an integer, would show this
# backend's 8-byte slots: the fields below are 4 bytes apart in C and 8 here,
# and stepping one byte from an element reads a neighbour in C, padding here
cat > $SCRATCH/opo_f2ai.opo <<'PTEOF'
profile app
struct R { x: u32, y: u32 }
func main(ctx: Context) {
  var r = R{ x: 1, y: 2 }
  println(intFromPtr(&r.y) - intFromPtr(&r.x))
  var a: [4]u8 = [1, 2, 3, 4]
  let p: *u8 = ptrFromInt(intFromPtr(&a[0]) + 1)
  println(*p)
}
PTEOF
f2aic=$(./build/opo run $SCRATCH/opo_f2ai.opo 2>&1 | tr '\n' '|' || true)
set +e; ./build/opo native $SCRATCH/opo_f2ai.opo >$SCRATCH/f2ai.txt 2>&1; f2aix=$?; set -e
if [ "$f2aic" = "4|2|" ] && [ "$f2aix" -ne 0 ] &&
   grep -q 'opo_f2ai.opo:5:11: error\[E9001\].*address read as an integer' $SCRATCH/f2ai.txt &&
   grep -q 'opo_f2ai.opo:7:27: error\[E9001\].*address read as an integer' $SCRATCH/f2ai.txt; then
  printf "  ok    native: an address inside a struct or an array read as an integer is a located E9001 (C: 4, 2)\n"
else
  printf "  FAIL  addresses as integers: C %s, native exit %s, %s\n" "$f2aic" "$f2aix" "$(tr '\n' ' ' < $SCRATCH/f2ai.txt)"; status=1
fi
# §15's own `const UART0: *volatile u32 = ptrFromInt(0x0900_0000)` was E9001
# in C ("not a compile-time constant") and natively. It is a constant address:
# a C address constant (no code runs to set it) and natively the literal
cat > $SCRATCH/opo_f2top.opo <<'PTEOF'
profile app
const BASE: *u64 = ptrFromInt(0x0900_0000)
const NEXT: *volatile u32 = ptrFromInt(0x0900_0000 + 0x18)
func main(ctx: Context) {
  println(intFromPtr(BASE))
  println(intFromPtr(NEXT) - intFromPtr(BASE))
  let p = BASE
  println(intFromPtr(p) + 4096)
}
PTEOF
for b in run native obj; do
  f2to=$(OPO_TMP_PREFIX=$SCRATCH/f2top_$b ./build/opo $b $SCRATCH/opo_f2top.opo 2>&1 | tr '\n' '|' || true)
  if [ "$f2to" = "150994944|24|150999040|" ]; then
    printf "  ok    %s: a top-level pointer constant is its address\n" "$b"
  else
    printf "  FAIL  %s top-level pointer constant: %s\n" "$b" "$f2to"; status=1
  fi
done
if grep -q 'static uint32_t volatile\* const NEXT = (uint32_t volatile\*)(uintptr_t)150994968ULL;' $SCRATCH/f2top_run.c 2>/dev/null; then
  printf "  ok    C: the pointer constant is a static address constant, set by no code\n"
else
  printf "  FAIL  C: the pointer constant was emitted as %s\n" "$(grep 'NEXT =' $SCRATCH/f2top_run.c 2>/dev/null)"; status=1
fi
# `[*]T` (§11d), a many-item pointer: `m[i]` reads and writes raw memory with
# C's stride and no length to check. It was E9001 in C ("indexing this value")
# and a `[*]T` local or parameter was declared `long long`. Natively an
# element of this program's own arrays is an 8-byte slot, so a `[*]T` of an
# 8-byte T works over them; a narrower T only over memory from ptrFromInt
cat > $SCRATCH/opo_f2mp.opo <<'PTEOF'
profile app
func sum(m: [*]i64, n: i64) -> i64 {
  var t: i64 = 0
  var i: i64 = 0
  while i < n {
    t += m[i]
    i += 1
  }
  return t
}
func main(ctx: Context) {
  var arr: [4]i64 = [1, 2, 3, 4]
  let m: [*]i64 = &arr[0]
  m[1] = 20
  m[3] += 5
  var fs: [2]f64 = [1.5, 2.5]
  let fp: [*]f64 = &fs[0]
  fp[0] *= 4.0
  let q = &m[3]
  *q += 90
  println(format("{} {} {} {} {} {}", m[2], arr[1], sum(m, 4), fp[1], fs[0], arr[3]))
}
PTEOF
for b in run native obj; do
  f2mo=$(./build/opo $b $SCRATCH/opo_f2mp.opo 2>&1 || true)
  if [ "$f2mo" = "3 20 123 2.5 6 99" ]; then
    printf "  ok    %s: m[i] through a [*]T reads and writes, as a parameter too\n" "$b"
  else
    printf "  FAIL  %s [*]T: %s\n" "$b" "$f2mo"; status=1
  fi
done
cat > $SCRATCH/opo_f2mp8.opo <<'PTEOF'
profile app
func main(ctx: Context) {
  var bytes: [4]u8 = [1, 2, 3, 4]
  let b: [*]u8 = &bytes[0]
  b[2] = 200
  println(b[2] + 55)
  println(bytes[2] + bytes[3])
}
PTEOF
f2m8=$(./build/opo run $SCRATCH/opo_f2mp8.opo 2>&1 | tr '\n' ' ' || true)
if [ "$f2m8" = "255 204 " ]; then
  printf "  ok    C: a [*]u8 steps one byte at a time\n"
else
  printf "  FAIL  C [*]u8: %s\n" "$f2m8"; status=1
fi
# natively a `[*]T` of a type narrower than 8 bytes may not walk this
# program's own storage: an element of it is an 8-byte slot, where m[i] steps
# by C's sizeOf(T)
cat > $SCRATCH/opo_f2mpr.opo <<'PTEOF'
profile app
func first(m: [*]u8) -> u8 { return m[0] }
func main(ctx: Context) {
  var bs: [4]u8 = [0, 0, 0, 0]
  let m: [*]u8 = &bs[0]
  let p = &bs[1]
  println(first(p))
}
PTEOF
set +e; ./build/opo native $SCRATCH/opo_f2mpr.opo >$SCRATCH/f2mpr.txt 2>&1; f2mx=$?; set -e
if [ "$f2mx" -ne 0 ] && grep -q 'opo_f2mpr.opo:5:18: error\[E9001\].*`\[\*\]T` of a type narrower' $SCRATCH/f2mpr.txt &&
   grep -q 'opo_f2mpr.opo:7:17: error\[E9001\].*`\[\*\]T` of a type narrower' $SCRATCH/f2mpr.txt; then
  printf "  ok    native: a [*]u8 over the program's own array is a located E9001\n"
else
  printf "  FAIL  native [*]u8 refusal: exit %s, %s\n" "$f2mx" "$(tr '\n' ' ' < $SCRATCH/f2mpr.txt)"; status=1
fi
# On bare metal (opo elf, QEMU virt): the UART written through §15's
# `const UART0: *volatile u32 = ptrFromInt(0x0900_0000)` (each character one
# 32-bit store) and through a `*volatile u8`; a `[*]u8` over RAM the image does
# not use, a byte at a time; a `*Ring` and its fields; fence()
cat > $SCRATCH/opo_f2elf.opo <<'PTEOF'
profile core
const UART0: *volatile u32 = ptrFromInt(0x0900_0000)
struct Ring {
  head: u64
  tail: u64
}
func putc(c: byte) {
  *UART0 = u32(c)
}
func puts(s: string) {
  for c in s { putc(c) }
}
func bump(p: *u64, by: u64) { *p += by }
func main() {
  puts("mmio up\n")
  let b: *volatile u8 = ptrFromInt(0x0900_0000)
  volatileStore(b, u8(79))
  *b = u8(75)
  volatileStore(UART0, u32(10))
  let ram: [*]u8 = ptrFromInt(0x4100_0000)
  var i: i64 = 0
  while i < 4 {
    ram[i] = u8(250 + i)
    i += 1
  }
  ram[1] += 1
  println(i64(ram[0]) + i64(ram[1]) * 1000 + i64(ram[3]) * 1000000)
  var r = Ring{ head: 1, tail: 2 }
  let rp = &r
  bump(&r.head, 40)
  rp.tail = rp.tail * 21
  fence()
  println(r.head + r.tail)
  println(sizeOf(Ring) + alignOf(u32))
  println(intFromPtr(UART0))
}
PTEOF
if ./build/opo elf $SCRATCH/opo_f2elf.opo -o $SCRATCH/opo_f2elf.elf >$SCRATCH/f2elf_build.txt 2>&1; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_f2elf.elf >$SCRATCH/opo_f2elf_q.txt 2>&1 &
    f2qp=$!
    sleep 3
    kill "$f2qp" >/dev/null 2>&1; wait "$f2qp" 2>/dev/null
    grep -v '^qemu-system-aarch64: ' $SCRATCH/opo_f2elf_q.txt | tr -d '\r' > $SCRATCH/opo_f2elf_got.txt || true
    printf 'mmio up\nOK\n253252250\n83\n20\n150994944\n' > $SCRATCH/opo_f2elf_want.txt
    if cmp -s $SCRATCH/opo_f2elf_got.txt $SCRATCH/opo_f2elf_want.txt; then
      printf "  ok    opo elf: the UART through a const *volatile u32 and a *volatile u8, a [*]u8 over RAM, under QEMU\n"
    else
      printf "  FAIL  opo elf MMIO under QEMU printed: %s\n" "$(tr '\n' '|' < $SCRATCH/opo_f2elf_got.txt)"; status=1
    fi
  else
    printf "  skip  QEMU not installed — the MMIO image not booted\n"
  fi
else
  printf "  FAIL  opo elf refused the MMIO program: %s\n" "$(tr '\n' ' ' < $SCRATCH/f2elf_build.txt)"; status=1
fi

echo
echo "== native: a whole struct through a pointer =="
# With a struct laid out in words (nested ones inline) and copied whole,
# what the pointer lane refused natively is a copy now: `let c = *p` (it was
# "a struct read whole through a pointer"), `*p = other` and `*p = S{...}`
# (only a flat literal was stored, field by field), `return *p`, and `&` of a
# nested struct field or of an element of an array of structs. A pointer to
# a struct made by ptrFromInt, or handed to outside code, stays E9001 (above):
# a field still sits in an 8-byte slot, not at C's offset.
cat > $SCRATCH/opo_nd_pstruct.opo <<'PROG'
profile app
struct In {
  v: i64
  tag: string = "in"
}
struct Bx {
  inner: In
  n: i64
}
func bump(p: *In, k: i64) {
  p.v += k
}
func peek(p: *Bx) -> Bx {
  return *p
}
func main(ctx: Context) {
  var b = Bx{ inner: In{ v: 1 }, n: 2 }
  let p = &b
  let c = *p
  p.inner.v = 10
  ctx.io.println(format("{} {}", c.inner.v, b.inner.v))
  let pi = &b.inner
  bump(pi, 5)
  pi.tag = format("t{}", 1)
  ctx.io.println(format("{} {}", b.inner.v, b.inner.tag))
  *p = Bx{ inner: In{ v: 7, tag: "seven" }, n: 3 }
  ctx.io.println(format("{} {} {}", b.inner.v, b.inner.tag, b.n))
  var other = Bx{ inner: In{ v: 8 }, n: 4 }
  *p = other
  other.n = 40
  ctx.io.println(format("{} {} {}", b.inner.v, b.n, peek(p).n))
  var arr = [In{ v: 1 }, In{ v: 2 }, In{ v: 3 }]
  let pe = &arr[1]
  bump(pe, 100)
  ctx.io.println(format("{} {} {}", arr[1].v, arr[2].v, (*pe).v))
  let d = *pi
  ctx.io.println(d.v)
}
PROG
nd_runs "copies through a pointer, &nested and &element, a struct literal stored through one" "1 10|15 t1|7 seven 3|8 4 4|102 3 102|8|" $SCRATCH/opo_nd_pstruct.opo run native obj
sed -e 's/^func main(ctx: Context) {/func body(ctx: Context) {/' $SCRATCH/opo_nd_pstruct.opo > $SCRATCH/opo_nd_pstruct2.opo
printf 'func main(ctx: Context) {\n  let s0 = strLive()\n  body(ctx)\n  ctx.io.println(strLive() - s0)\n}\n' >> $SCRATCH/opo_nd_pstruct2.opo
nd_runs "no string a struct stored through a pointer outlives it" "1 10|15 t1|7 seven 3|8 4 4|102 3 102|8|0|" $SCRATCH/opo_nd_pstruct2.opo run native obj
cat > $SCRATCH/opo_nd_pbare.opo <<'PROG'
profile core
struct V {
  x: i64
  y: i64
}
struct R {
  lo: V
  hi: V
}
func grow(r: *R, k: i64) {
  r.hi.x += k
  r.hi.y += k
}
func main() {
  var r = R{ lo: V{ x: 0, y: 0 }, hi: V{ x: 1, y: 1 } }
  grow(&r, 4)
  let p = &r.hi
  let c = *p
  p.x = 100
  println(c.x)
  println(r.hi.x)
  var vs = [V{ x: 1, y: 2 }, V{ x: 3, y: 4 }]
  let q = &vs[1]
  *q = V{ x: 9, y: 9 }
  println(vs[1].x + vs[0].y)
}
PROG
nd_runs "a *R parameter, *p of a nested field, *q = V{...} into an array" "5|100|11|" $SCRATCH/opo_nd_pbare.opo run native obj
nd_elf "whole structs through pointers" "5|100|11|" $SCRATCH/opo_nd_pbare.opo

echo
echo "== self-hosted backend: arrays and slices =="
cat > $SCRATCH/opo_sharr.opo <<'SAEOF'
profile app
func run() -> i32 {
  var a: [4]i64 = [10, 20, 30, 40]
  var t = 0
  for x in a { t += x }
  var s: []string = ["p", "q"]
  println(a[2])
  println(a.len)
  println(t)
  println(s[1])
  return 0
}
SAEOF
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_sharr.opo > $SCRATCH/opo_sharr.s 2>/dev/null || true
if clang $SCRATCH/opo_sharr.s -o $SCRATCH/opo_sharr_bin 2>/dev/null; then
  shar=$($SCRATCH/opo_sharr_bin | tr '\n' ' ')
  if [ "$shar" = "30 4 100 q " ]; then
    printf "  ok    self-hosted aarch64: array literal, index, .len, for-in, []string\n"
  else
    printf "  FAIL  self-hosted array output was: %s\n" "$shar"; status=1
  fi
else
  printf "  FAIL  self-hosted array program did not assemble\n"; status=1
fi
# sub-slicing must agree with the C backend
cat > $SCRATCH/opo_shsl.opo <<'SSEOF'
profile app
func run() -> i32 {
  var a: [5]i64 = [10, 20, 30, 40, 50]
  let s = a[1..<4]
  println(s.len)
  println(s[0])
  println(s[2])
  println(a[0..=1].len)
  return 0
}
SSEOF
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_shsl.opo > $SCRATCH/opo_shsl.s 2>/dev/null || true
if clang $SCRATCH/opo_shsl.s -o $SCRATCH/opo_shsl_bin 2>/dev/null; then
  shsl=$($SCRATCH/opo_shsl_bin | tr '\n' ' ')
  if [ "$shsl" = "3 20 40 2 " ]; then
    printf "  ok    self-hosted aarch64: sub-slicing a[lo..<hi] and a[lo..=hi]\n"
  else
    printf "  FAIL  self-hosted sub-slice output was: %s\n" "$shsl"; status=1
  fi
else
  printf "  FAIL  self-hosted sub-slice program did not assemble\n"; status=1
fi
# struct equality and bool printing must agree with the C backend
cat > $SCRATCH/opo_shse.opo <<'SEEOF'
profile app
struct P {
  x: i64
  y: i64
}
func run() -> i32 {
  let a = P{ x: 1, y: 2 }
  let b = P{ x: 1, y: 2 }
  let c = P{ x: 9, y: 2 }
  println(a == b)
  println(a == c)
  println(a != c)
  return 0
}
SEEOF
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_shse.opo > $SCRATCH/opo_shse.s 2>/dev/null || true
if clang $SCRATCH/opo_shse.s -o $SCRATCH/opo_shse_bin 2>/dev/null; then
  shse=$($SCRATCH/opo_shse_bin | tr '\n' ' ')
  if [ "$shse" = "true false true " ]; then
    printf "  ok    self-hosted aarch64: field-wise struct equality, bools print by name\n"
  else
    printf "  FAIL  self-hosted struct equality output was: %s\n" "$shse"; status=1
  fi
else
  printf "  FAIL  self-hosted struct equality program did not assemble\n"; status=1
fi
# an out-of-range index must trap in the self-hosted backend too
cat > $SCRATCH/opo_shbad.opo <<'SBEOF'
profile app
func run() -> i32 {
  var a: [3]i64 = [10, 20, 30]
  println(a[1])
  println(a[7])
  println(999)
  return 0
}
SBEOF
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_shbad.opo > $SCRATCH/opo_shbad.s 2>/dev/null || true
if clang $SCRATCH/opo_shbad.s -o $SCRATCH/opo_shbad_bin 2>/dev/null; then
  if $SCRATCH/opo_shbad_bin > $SCRATCH/shbad.txt 2>&1; then
    printf "  FAIL  self-hosted out-of-range index did NOT trap\n"; status=1
  elif grep -q "out of bounds" $SCRATCH/shbad.txt && ! grep -qx 999 $SCRATCH/shbad.txt; then
    printf "  ok    self-hosted aarch64: out-of-range index traps and halts\n"
  else
    printf "  FAIL  self-hosted bounds trap output: %s\n" "$(tr '\n' ' ' < $SCRATCH/shbad.txt)"; status=1
  fi
else
  printf "  FAIL  self-hosted bounds program did not assemble\n"; status=1
fi

echo
echo "== F26: switch exhaustiveness (enum switches cover every variant) =="
# A switch over an enum with no `else` that missed a variant used to compile, and
# a switch expression fell into its LAST arm for the missing variant: this probe
# printed "green" for Color.blue under both backends. It is now error[E0015],
# naming the missing variants; a switch expression over a non-enum needs `else`.
cat > $SCRATCH/opo_exh_probe.opo <<'EXEOF'
enum Color { red, green, blue }
func name(c: Color) -> string {
  return switch c {
    Color.red => "red"
    Color.green => "green"
  }
}
func main(ctx: Context) { ctx.io.println(name(Color.blue)) }
EXEOF
set +e
./build/opo check $SCRATCH/opo_exh_probe.opo >$SCRATCH/exh_check.txt 2>&1; exck=$?
./build/opo run $SCRATCH/opo_exh_probe.opo >$SCRATCH/exh_run.txt 2>&1; exrun=$?
./build/opo native $SCRATCH/opo_exh_probe.opo >$SCRATCH/exh_native.txt 2>&1; exnat=$?
set -e
if [ "$exck" -ne 0 ] && grep -q "opo_exh_probe.opo:3:10: error\[E0015\]: \`switch\` on \`Color\` is not exhaustive: missing \`blue\`" $SCRATCH/exh_check.txt; then
  printf "  ok    non-exhaustive enum switch expression is error[E0015] naming \`blue\`\n"
else
  printf "  FAIL  enum switch missing \`blue\` was not rejected: %s\n" "$(tr '\n' ' ' < $SCRATCH/exh_check.txt)"; status=1
fi
if [ "$exrun" -ne 0 ] && [ "$exnat" -ne 0 ] && ! grep -q "^green" $SCRATCH/exh_run.txt $SCRATCH/exh_native.txt \
   && grep -q "E0015" $SCRATCH/exh_run.txt && grep -q "E0015" $SCRATCH/exh_native.txt; then
  printf "  ok    opo run and opo native refuse it too (no silent \"green\")\n"
else
  printf "  FAIL  run/native still built it: run=%s native=%s\n" "$(tr '\n' ' ' < $SCRATCH/exh_run.txt)" "$(tr '\n' ' ' < $SCRATCH/exh_native.txt)"; status=1
fi
# each of these must be rejected with E0015 and the given message fragment
exh_rejects() {   # $1 = label, $2 = expected message fragment, $3 = program
  printf '%s\n' "$3" > $SCRATCH/opo_exh_bad.opo
  if ./build/opo check $SCRATCH/opo_exh_bad.opo >$SCRATCH/exh_bad.txt 2>&1; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif grep "error\[E0015\]" $SCRATCH/exh_bad.txt | grep -qF "$2"; then
    printf "  ok    %s: E0015 (%s)\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected E0015 with '%s', got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/exh_bad.txt)"; status=1
  fi
}
exh_rejects "bare patterns" 'missing `blue`' 'enum Color { red, green, blue }
func f(c: Color) -> i64 {
  return switch c {
    red => 1
    green => 2
  }
}
func main() { println(f(Color.red)) }'
exh_rejects "multi-pattern arm" 'missing `blue`, `cyan`, `magenta` (add arms for them' 'enum Color { red, green, blue, cyan, magenta }
func f(c: Color) -> i64 {
  return switch c {
    Color.red, Color.green => 1
  }
}
func main() { println(f(Color.red)) }'
exh_rejects "payload-binding arms (tagged union)" '`switch` on `Shape` is not exhaustive: missing `point`' 'enum Shape {
  circle(f64)
  rect(f64, f64)
  point
}
func area(s: Shape) -> f64 {
  return switch s {
    circle(r) => 3.0 * r * r
    rect(w, h) => w * h
  }
}
func main() { println(area(Shape.point)) }'
exh_rejects "switch statement" 'missing `green`, `blue`' 'enum Color { red, green, blue }
func main() {
  let c = Color.blue
  switch c {
    Color.red => println("red")
  }
}'
exh_rejects "subject is a struct field" '`switch` on `Kind` is not exhaustive: missing `sub`' 'enum Kind { num, add, sub }
struct Node { kind: Kind, v: i64 }
func f(n: Node) -> i64 {
  return switch n.kind {
    Kind.num => 1
    Kind.add => 2
  }
}
func main() { println(f(Node{ kind: Kind.sub, v: 1 })) }'
exh_rejects "subject is self" 'missing `square`' 'enum Shape { circle(f64), square(f64) }
extend Shape {
  func name(self) -> string {
    return switch self {
      circle => "circle"
    }
  }
}
func main() { println(Shape.square(2.0).name()) }'
exh_rejects "integer switch expression without else" 'needs an `else` arm' 'func f(n: i64) -> string {
  return switch n {
    1 => "one"
    2 => "two"
  }
}
func main() { println(f(3)) }'
exh_rejects "string switch expression without else" 'needs an `else` arm' 'func f(s: string) -> i64 {
  return switch s {
    "a" => 1
  }
}
func main() { println(f("b")) }'
# exhaustive switches, `else` arms, a bool with both arms and a non-enum switch
# STATEMENT without `else` are all still fine, with exact output
cat > $SCRATCH/opo_exh_ok.opo <<'EXEOF'
profile app
enum Color { red, green, blue }
enum Shape {
  circle(f64)
  rect(f64, f64)
  point
}
func q(c: Color) -> string {
  return switch c {
    Color.red => "red"
    Color.green, Color.blue => "cool"
  }
}
func bare(c: Color) -> string {
  return switch c {
    red => "r"
    green => "g"
    blue => "b"
  }
}
func area(s: Shape) -> f64 {
  return switch s {
    circle(r) => 3.0 * r * r
    rect(w, h) => w * h
    point => 0.0
  }
}
func d(c: Color) -> string { return switch c { Color.red => "red"  else => "not red" } }
func e(n: i64) -> string { return switch n { 1 => "one"  else => "many" } }
func yn(b: bool) -> string { return switch b { true => "yes"  false => "no" } }
func main(ctx: Context) {
  ctx.io.println(q(Color.blue))
  ctx.io.println(bare(Color.blue))
  let s = Shape.rect(2.0, 3.0)
  let p = Shape.point
  ctx.io.println(format("{} {}", area(s), area(p)))
  ctx.io.println(d(Color.green))
  ctx.io.println(e(5))
  ctx.io.println(yn(false))
  let n = 3
  switch n {
    1 => ctx.io.println("stmt one")
    2 => ctx.io.println("stmt two")
  }
  let c = Color.green
  switch c {
    Color.red => ctx.io.println("stmt red")
    Color.green => ctx.io.println("stmt green")
    Color.blue => ctx.io.println("stmt blue")
  }
  ctx.io.println("end")
}
EXEOF
exok=$(./build/opo run $SCRATCH/opo_exh_ok.opo 2>&1 | tr '\n' ' ')
if [ "$exok" = "cool b 6 0 not red many no stmt green end " ]; then
  printf "  ok    exhaustive / else / bool / statement switches compile and run (C backend)\n"
else
  printf "  FAIL  valid switches output was: %s\n" "$exok"; status=1
fi
cat > $SCRATCH/opo_exh_okn.opo <<'EXEOF'
profile app
enum Color { red, green, blue }
enum Shape {
  circle(f64)
  rect(f64, f64)
  point
}
func q(c: Color) -> i64 {
  return switch c {
    Color.red => 1
    Color.green, Color.blue => 2
  }
}
func area(s: Shape) -> f64 {
  return switch s {
    circle(r) => 3.0 * r * r
    rect(w, h) => w * h
    point => 0.5
  }
}
func d(c: Color) -> i64 { return switch c { Color.red => 10  else => 20 } }
func e(n: i64) -> i64 { return switch n { 1 => 100  else => 200 } }
func main() {
  let s = Shape.rect(2.0, 3.0)
  let p = Shape.circle(1.0)
  let blue = Color.blue
  let red = Color.red
  let green = Color.green
  println(format("{} {} {} {} {} {}", q(blue), q(red), area(s), area(p), d(green), e(5)))
}
EXEOF
exokc=$(./build/opo run $SCRATCH/opo_exh_okn.opo 2>&1 | tr '\n' ' ')
exokn=$(./build/opo native $SCRATCH/opo_exh_okn.opo 2>&1 | tr '\n' ' ')
if [ "$exokc" = "2 1 6 3 20 200 " ] && [ "$exokn" = "$exokc" ]; then
  printf "  ok    exhaustive enum and tagged switches: native output identical to C\n"
else
  printf "  FAIL  exhaustive switches: C=%s native=%s\n" "$exokc" "$exokn"; status=1
fi
# every opossum source in the repo still passes opo check
exsrc=0
for f in $(find ../std selfhost -name '*.opo' | sort); do
  if ! ./build/opo check "$f" >/dev/null 2>&1; then
    printf "  FAIL  opo check %s\n" "$f"; status=1; exsrc=1
  fi
done
if [ "$exsrc" -eq 0 ]; then
  printf "  ok    every std/ and compiler/selfhost/ source passes opo check\n"
fi
# defence in depth: a switch expression with no `else` traps when no arm
# matched instead of falling into its last arm. Sema cannot pin the subject's
# enum here (bare patterns both enums declare), so the backend trap must fire.
# It names the .opo file:line:col of the switch (in C it named the generated
# file, natively no file at all); a valid program cannot reach it, so the
# check reads the emitted C and assembly.
OPO_TMP_PREFIX=$GEN ./build/opo run ../examples/colors.opo >/dev/null 2>&1
OPO_TMP_PREFIX=$GEN ./build/opo native ../examples/colors.opo >/dev/null 2>&1
if grep -qF '"no switch arm matched", "../examples/colors.opo:8:10"' $GEN.c &&
   grep -qF "no switch arm matched at ../examples/colors.opo:8:10" $GEN.s; then
  printf "  ok    an exhaustive switch expression without else still carries a no-match trap (C + native)\n"
else
  printf "  FAIL  no no-match trap emitted for colors.opo nameOf\n"; status=1
fi
exh_traps() {   # $1 = label, $2 = backend (run|native), $3 = wrong value it used to print, $4 = program
  printf '%s\n' "$4" > $SCRATCH/opo_exh_trap.opo
  set +e
  ./build/opo "$2" $SCRATCH/opo_exh_trap.opo >$SCRATCH/exh_trap.txt 2>&1; rc=$?
  set -e
  if [ "$rc" -eq 0 ] || grep -q "^$3\$" $SCRATCH/exh_trap.txt; then
    printf "  FAIL  %s (%s) did not trap: rc=%s out=%s\n" "$1" "$2" "$rc" "$(tr '\n' ' ' < $SCRATCH/exh_trap.txt)"; status=1
  elif grep -q "no switch arm matched\|error\[E0015\]" $SCRATCH/exh_trap.txt; then
    printf "  ok    %s (%s): no arm matched -> trap, not the last arm\n" "$1" "$2"
  else
    printf "  FAIL  %s (%s) failed without a switch trap: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/exh_trap.txt)"; status=1
  fi
}
EXH_TAGGED='enum Small { x(i64), y(i64) }
enum Big { x(i64), y(i64), z(i64) }
func pick() -> i64 {
  let v = Big.z(3)
  return switch v {
    x(a) => a
    y(b) => b
  }
}
func main() { println(pick()) }'
exh_traps "tagged switch expression" run 3 "$EXH_TAGGED"
exh_traps "tagged switch expression" native 3 "$EXH_TAGGED"
exh_traps "plain enum switch expression" run y 'enum Small { x, y }
enum Big { x, y, z }
func pick() -> string {
  let v = Big.z
  return switch v {
    x => "x"
    y => "y"
  }
}
func main() { println(pick()) }'
exh_traps "plain enum switch expression" native 20 'enum Small { x, y }
enum Big { x, y, z }
func pick() -> i64 {
  let v = Big.z
  return switch v {
    Small.x => 10
    Big.y => 20
  }
}
func main() { println(pick()) }'

echo
echo "== F26: struct field defaults and zero-init (both backends) =="
# `height: f64 = 2.0` then `Rect{ width: 3.0 }` left height 0 (C) or stack
# garbage such as 9.0359e-314 (native). Omitted fields with no default were
# never zeroed natively (a string field was NULL in C, so `.len` crashed), and a
# misspelled or repeated field name was accepted — natively it wrote to slot -1.
cat > $SCRATCH/opo_fdef_c.opo <<'FDEOF'
profile app
struct Rect {
  width: f64
  height: f64 = 2.0
  tag: i64 = 7
}
struct Frame {
  inner: Rect
  depth: i64 = 3
  name: string = "frame"
}
struct Pair<T> {
  first: T
  second: i64 = 99
}
func area(r: Rect) -> f64 { return r.width * r.height }
func make(w: f64) -> Rect { return Rect{ width: w } }
func main(ctx: Context) {
  let a = Rect{ width: 3.0 }
  ctx.io.println(format("let {} {} {}", a.width, a.height, a.tag))
  ctx.io.println(format("arg {}", area(Rect{ width: 4.0 })))
  let b = make(5.0)
  ctx.io.println(format("ret {} {}", b.height, b.tag))
  let f = Frame{ inner: Rect{ width: 1.5 } }
  ctx.io.println(format("nested {} {} {} {}", f.inner.height, f.inner.tag, f.depth, f.name))
  let arr = [Rect{ width: 1.0 }, Rect{ width: 2.0, tag: 9 }]
  ctx.io.println(format("array {} {} {}", arr[0].height, arr[1].tag, arr[1].height))
  var list = List<Rect>{}
  list.append(Rect{ width: 6.0 })
  ctx.io.println(format("list {} {}", list[0].height, list[0].tag))
  let g = Pair<string>{ first: "x" }
  ctx.io.println(format("generic {} {}", g.first, g.second))
  let h = Frame{ depth: 1 }
  ctx.io.println(format("omitted struct field {} {} {}", h.inner.width, h.inner.height, h.name))
}
FDEOF
fdexp="let 3 2 7|arg 8|ret 2 7|nested 2 7 3 frame|array 2 9 2|list 2 7|generic x 99|omitted struct field 0 2 frame|"
fdc=$(./build/opo run $SCRATCH/opo_fdef_c.opo 2>&1 | tr '\n' '|' || true)
if [ "$fdc" = "$fdexp" ]; then
  printf "  ok    C: omitted fields take their default in let/arg/return/nested/array/List/generic literals\n"
else
  printf "  FAIL  C field defaults printed: %s\n" "$fdc"; status=1
fi
cat > $SCRATCH/opo_fdef_zero.opo <<'FDEOF'
profile app
struct Inner {
  k: i64 = 11
  label: string
}
struct Z {
  name: string
  n: i64
  items: List<i64>
  m: Map<string, i64>
  inner: Inner
  maybe: i64?
}
func main(ctx: Context) {
  var t = Z{ n: 1 }
  ctx.io.println(format("[{}] {} {}", t.name, t.name.len, t.name == ""))
  t.items.append(5)
  ctx.io.println(format("{} {} {}", t.items.len, t.items[0], t.m.len))
  let v = t.maybe orelse 77
  ctx.io.println(format("{} [{}] {}", t.inner.k, t.inner.label, v))
}
FDEOF
fdz=$(./build/opo run $SCRATCH/opo_fdef_zero.opo 2>&1 | tr '\n' '|' || true)
if [ "$fdz" = "[] 0 true|1 5 0|11 [] 77|" ]; then
  printf "  ok    C: omitted fields without a default are zero values (\"\", empty List/Map, T{}, null)\n"
else
  printf "  FAIL  C zero-init printed: %s\n" "$fdz"; status=1
fi
cat > $SCRATCH/opo_fdef_n.opo <<'FDEOF'
profile app
enum Color { red, green, blue }
const SCALE: f64 = 2
const LIMIT = 10
struct P {
  x: i64
  y: i64
}
struct Cfg {
  ratio: f64 = SCALE / 4
  limit: i64 = LIMIT * 3 + 1
  color: Color = Color.blue
  neg: i64 = -5
  on: bool = !false
  title: string = "cfg"
  count: i64
  weight: f64
}
struct Pair<T> {
  first: T
  second: i64 = 99
}
func main(ctx: Context) {
  var junk = Cfg{ ratio: 9.5, limit: 9, count: 55, weight: 5.5 }
  junk = Cfg{ limit: 1 }
  ctx.io.println(format("reassign {} {} {} {}", junk.ratio, junk.limit, junk.count, junk.weight))
  let LIMIT = 500
  let c = Cfg{}
  ctx.io.println(format("cfg {} {} {} {} {} {} {} {}", c.ratio, c.limit, c.color == Color.blue, c.neg, c.on, c.title, c.count, c.weight))
  let d = Cfg{ 0.25 }
  ctx.io.println(format("positional {} {} {}", d.ratio, d.limit, LIMIT))
  let q = Pair<i64>{ first: 4 }
  ctx.io.println(format("generic {} {}", q.first, q.second))
  var p = P{ x: 1, y: 2 }
  p = P{ x: p.y, y: p.x }
  ctx.io.println(format("swap {} {}", p.x, p.y))
}
FDEOF
fdnexp="reassign 0.5 1 0 0|cfg 0.5 31 true -5 true cfg 0 0|positional 0.25 31 500|generic 4 99|swap 2 1|"
fdnc=$(./build/opo run $SCRATCH/opo_fdef_n.opo 2>&1 | tr '\n' '|' || true)
fdnn=$(./build/opo native $SCRATCH/opo_fdef_n.opo 2>&1 | tr '\n' '|' || true)
if [ "$fdnc" = "$fdnexp" ]; then
  printf "  ok    C: const/enum/typed-const defaults, positional + defaults, a shadowing local does not capture a const\n"
else
  printf "  FAIL  C defaults probe printed: %s\n" "$fdnc"; status=1
fi
if [ "$fdnn" = "$fdnexp" ]; then
  printf "  ok    native: defaults applied, fields without one zeroed (also on re-assign), swap reads old fields\n"
else
  printf "  FAIL  native defaults probe printed: %s\n" "$fdnn"; status=1
fi
# where native cannot lower a literal it must say so, never emit garbage
fdef_native_loud() {  # $1 = label, $2 = expected output, $3 = program file
  if ./build/opo native "$3" >$SCRATCH/fdl.txt 2>&1; then
    if [ "$(tr '\n' '|' < $SCRATCH/fdl.txt)" = "$2" ]; then
      printf "  ok    native: %s is correct\n" "$1"
    else
      printf "  FAIL  native: %s printed %s\n" "$1" "$(tr '\n' ' ' < $SCRATCH/fdl.txt)"; status=1
    fi
  elif grep -q "error\[E9001\]" $SCRATCH/fdl.txt; then
    printf "  ok    native: %s is rejected with E9001, not miscompiled\n" "$1"
  else
    printf "  FAIL  native: %s failed without E9001: %s\n" "$1" "$(tr '\n' ' ' < $SCRATCH/fdl.txt)"; status=1
  fi
}
printf 'profile app\nstruct Rect {\n  width: f64\n  height: f64 = 2.0\n}\nfunc area(r: Rect) -> f64 { return r.width * r.height }\nfunc main(ctx: Context) {\n  ctx.io.println(area(Rect{ width: 4.0 }))\n}\n' \
  > $SCRATCH/opo_fdef_l1.opo
nd_runs "a defaulted literal as an argument" "8|" $SCRATCH/opo_fdef_l1.opo native obj
printf 'profile app\nstruct Rect {\n  width: f64\n  height: f64 = 2.0\n}\nstruct Frame {\n  inner: Rect\n  depth: i64\n}\nfunc main(ctx: Context) {\n  let f = Frame{ depth: 4 }\n  ctx.io.println(format("{} {}", f.depth, f.inner.height))\n}\n' \
  > $SCRATCH/opo_fdef_l2.opo
nd_runs "an omitted struct-typed field" "4 2|" $SCRATCH/opo_fdef_l2.opo native obj
# naming a missing field, naming one twice, or a non-constant / mistyped default
fdef_rejects() {  # $1 = label, $2 = error code, $3 = line:col, $4 = struct body, $5 = main body
  printf 'profile app\nfunc seed() -> f64 { return 1.0 }\nstruct Rect {\n  width: f64\n%s\n}\nfunc main(ctx: Context) {\n  %s\n  ctx.io.println(r.width)\n}\n' "$4" "$5" \
    > $SCRATCH/opo_fdef_bad.opo
  if ./build/opo run $SCRATCH/opo_fdef_bad.opo >$SCRATCH/fdb.txt 2>&1; then
    printf "  FAIL  %s was accepted (printed: %s)\n" "$1" "$(tr '\n' ' ' < $SCRATCH/fdb.txt)"; status=1
  elif ! grep -q "opo_fdef_bad.opo:$3: error\[$2\]" $SCRATCH/fdb.txt; then
    printf "  FAIL  %s: expected error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/fdb.txt)"; status=1
  elif ./build/opo native $SCRATCH/opo_fdef_bad.opo >/dev/null 2>&1; then
    printf "  FAIL  %s was accepted by the native backend\n" "$1"; status=1
  else
    printf "  ok    %s is error[%s] at %s (both backends refuse)\n" "$1" "$2" "$3"
  fi
}
fdef_rejects "a misspelled field name" E0040 8:29 '  height: f64 = 2.0' 'let r = Rect{ width: 3.0, heigth: 4.0 }'
fdef_rejects "a field named twice" E0041 8:29 '  height: f64 = 2.0' 'let r = Rect{ width: 3.0, width: 4.0 }'
fdef_rejects "too many positional values" E0040 8:27 '  height: f64 = 2.0' 'let r = Rect{ 1.0, 2.0, 3.0 }'
fdef_rejects "a positional value after a named one" E0042 8:30 '  height: f64 = 2.0' 'let r = Rect{ height: 1.0, 3.0 }'
fdef_rejects "a call as a field default" E0043 5:17 '  height: f64 = seed()' 'let r = Rect{ width: 3.0 }'
fdef_rejects "a default of the wrong type" E0012 5:14 '  tag: i64 = 2.5' 'let r = Rect{ width: 3.0 }'
# a `T?` field is an Opt_T in C: `Holder{ n: 4 }` (or the default `n: i64? = 4`)
# used to put 4 in `.has` and leave `.val` 0, so `h.n orelse 0` printed 0; and a
# `null` value was rejected. Native has no optional fields and must say so.
cat > $SCRATCH/opo_fdef_opt.opo <<'FDEOF'
profile app
struct Holder {
  n: i64? = 4
  m: i64?
  f: f64? = 2.5
  s: string? = "hi"
  t: string? = null
}
func pick(n: i64) -> i64? {
  if n > 0 { return n }
  return null
}
func main(ctx: Context) {
  let h = Holder{}
  let n = h.n orelse 0
  let m = h.m orelse 0
  let f = h.f orelse 0.5
  let s = h.s orelse "none"
  let t = h.t orelse "none"
  ctx.io.println(format("{} {} {} {} {}", n, m, f, s, t))
  let g = Holder{ n: null, m: 6, f: null, s: null, t: "set" }
  let n2 = g.n orelse 0
  let m2 = g.m orelse 0
  let f2 = g.f orelse 0.5
  let s2 = g.s orelse "none"
  let t2 = g.t orelse "none"
  ctx.io.println(format("{} {} {} {} {}", n2, m2, f2, s2, t2))
  let k = Holder{ n: pick(0), m: pick(8) }
  let n3 = k.n orelse 1
  let m3 = k.m orelse 1
  ctx.io.println(format("{} {}", n3, m3))
}
FDEOF
fdo=$(./build/opo run $SCRATCH/opo_fdef_opt.opo 2>&1 | tr '\n' '|' || true)
if [ "$fdo" = "4 0 2.5 hi none|0 6 0.5 none set|1 8|" ]; then
  printf "  ok    C: optional fields hold their default, an explicit value, null, or a T? call result\n"
else
  printf "  FAIL  C optional fields printed: %s\n" "$fdo"; status=1
fi
fdef_native_loud "optional fields with defaults" "4 0 2.5 hi none|0 6 0.5 none set|1 8|" $SCRATCH/opo_fdef_opt.opo
# §3: a local declared without a value is zero-initialized. C emitted
# `Rect r;` / `double f;` / `const char* s;` uninitialized (garbage, or a crash
# on the NULL string), ignored field defaults, and `var xs: List<Rect>` got an
# 8-byte element size, so appended structs read back as garbage.
cat > $SCRATCH/opo_fdef_local.opo <<'FDEOF'
profile app
enum Color { red, green, blue }
struct Rect {
  width: f64
  height: f64 = 2.0
  name: string
}
func dirty() -> i64 {
  let a = 111111
  let b = 222222
  let c = 333333
  return a + b + c
}
func probe(ctx: Context) {
  var r: Rect
  var n: i64
  var f: f64
  var b: bool
  var c: Color
  var s: string
  ctx.io.println(format("{} {} [{}] {} {} {} {} [{}] {}", r.width, r.height, r.name, n, f, b, c == Color.red, s, s.len))
  r.width = 3.0
  ctx.io.println(r.width * r.height)
}
func main(ctx: Context) {
  let t = dirty()
  probe(ctx)
}
FDEOF
flexp="0 2 [] 0 0 false true [] 0|6|"
flc=$(./build/opo run $SCRATCH/opo_fdef_local.opo 2>&1 | tr '\n' '|' || true)
fln=$(./build/opo native $SCRATCH/opo_fdef_local.opo 2>&1 | tr '\n' '|' || true)
if [ "$flc" = "$flexp" ] && [ "$fln" = "$flexp" ]; then
  printf "  ok    locals declared without a value are zero / take field defaults (C and native agree)\n"
else
  printf "  FAIL  uninitialized locals: C=%s native=%s\n" "$flc" "$fln"; status=1
fi
cat > $SCRATCH/opo_fdef_list.opo <<'FDEOF'
profile app
struct Rect {
  width: f64
  height: f64
  tag: i64
}
func main(ctx: Context) {
  var xs: List<Rect>
  xs.append(Rect{ width: 1.0, height: 2.0, tag: 3 })
  xs.append(Rect{ width: 4.0, height: 5.0, tag: 6 })
  ctx.io.println(format("{} {} {} {}", xs.len, xs[0].tag, xs[1].width, xs[1].tag))
}
FDEOF
fll=$(./build/opo run $SCRATCH/opo_fdef_list.opo 2>&1 | tr '\n' '|' || true)
if [ "$fll" = "2 3 4 6|" ]; then
  printf "  ok    C: \`var xs: List<Rect>\` without a value stores whole structs\n"
else
  printf "  FAIL  C uninitialized List<Rect> printed: %s\n" "$fll"; status=1
fi
fdef_native_loud "an uninitialized List<Rect>" "2 3 4 6|" $SCRATCH/opo_fdef_list.opo

echo
echo "== self-hosted backend: comma-separated struct fields (F25) =="
# `struct P { x: i64, y: i64 }` on one line used to record a phantom third
# field named ",": the literal mallocked 24 bytes and stored y at offset 16.
cat > $SCRATCH/opo_shf25.opo <<'F25EOF'
profile app
struct P { x: i64, y: i64 }
func main(ctx: Context) {
  let p = P{ x: 3, y: 4 }
  ctx.io.println(format("{} {}", p.x, p.y))
}
F25EOF
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_shf25.opo > $SCRATCH/opo_shf25.s 2>/dev/null || true
# only main's own code: the runtime helpers also malloc 16 bytes and store at #8
sed -n '/^_opo_usermain:/,/^Lret_opo_usermain:/p' $SCRATCH/opo_shf25.s > $SCRATCH/opo_shf25_main.s
f25sz=$(grep -A1 "mov	x0, #16" $SCRATCH/opo_shf25_main.s | grep -c "bl	_malloc" || true)
f25y=$(grep -c "str	x0, \[x1, #8\]" $SCRATCH/opo_shf25_main.s || true)
f25bad=$(grep -c "str	x0, \[x1, #16\]" $SCRATCH/opo_shf25_main.s || true)
if [ "$f25sz" = "1" ] && [ "$f25y" = "1" ] && [ "$f25bad" = "0" ]; then
  printf "  ok    self-hosted aarch64: one-line struct P { x, y } is 16 bytes with y at offset 8\n"
else
  printf "  FAIL  self-hosted F25 layout: 16-byte mallocs %s, y@8 %s, y@16 %s\n" "$f25sz" "$f25y" "$f25bad"; status=1
fi
if clang $SCRATCH/opo_shf25.s -o $SCRATCH/opo_shf25_bin 2>/dev/null && \
   [ "$($SCRATCH/opo_shf25_bin)" = "3 4" ] && [ "$(./build/opo run $SCRATCH/opo_shf25.opo 2>/dev/null)" = "3 4" ]; then
  printf "  ok    self-hosted aarch64: one-line struct fields read back like the C backend (3 4)\n"
else
  printf "  FAIL  self-hosted F25 program output differs from the C backend\n"; status=1
fi

echo '== F26: mutation rules (a `let` is immutable; `self: *T` needs a `var`) =='
# SYNTAX.md §3 (a `let` binding is immutable), §7 (parameters are immutable) and
# §9 ("a mutating method can only be called on a `var` binding; calling it on a
# `let` is a compile error"). This probe used to compile and print 2: `c` was a
# `let`, and `c.inc()` mutated it anyway. It is now error[E0016].
cat > $SCRATCH/opo_mut_probe.opo <<'MUEOF'
struct C {
  n: i64
  func inc(self: *C) { self.n = self.n + 1 }
  func get(self) -> i64 { return self.n }
}
func main() {
  let c = C{ n: 1 }
  c.inc()
  println(c.get())
}
MUEOF
set +e
./build/opo check $SCRATCH/opo_mut_probe.opo >$SCRATCH/mut_check.txt 2>&1; mck=$?
./build/opo run $SCRATCH/opo_mut_probe.opo >$SCRATCH/mut_run.txt 2>&1; mrun=$?
./build/opo native $SCRATCH/opo_mut_probe.opo >$SCRATCH/mut_native.txt 2>&1; mnat=$?
set -e
if [ "$mck" -ne 0 ] && grep -qF 'opo_mut_probe.opo:8:3: error[E0016]: cannot call mutating method `inc` on immutable binding `c` (declare it with `var`)' $SCRATCH/mut_check.txt; then
  printf "  ok    mutating method on a \`let\` is error[E0016] at the receiver\n"
else
  printf "  FAIL  \`let\` receiver was not rejected: %s\n" "$(tr '\n' ' ' < $SCRATCH/mut_check.txt)"; status=1
fi
if [ "$mrun" -ne 0 ] && [ "$mnat" -ne 0 ] \
   && ! grep -q '^2$' $SCRATCH/mut_run.txt $SCRATCH/mut_native.txt \
   && grep -q 'E0016' $SCRATCH/mut_run.txt && grep -q 'E0016' $SCRATCH/mut_native.txt; then
  printf "  ok    opo run and opo native refuse it too (no silent mutation, no \"2\")\n"
else
  printf "  FAIL  run/native still built it: run=%s native=%s\n" "$(tr '\n' ' ' < $SCRATCH/mut_run.txt)" "$(tr '\n' ' ' < $SCRATCH/mut_native.txt)"; status=1
fi
# the same program with `var` is the legal one, and still prints 2 on both backends
sed 's/let c = C/var c = C/' $SCRATCH/opo_mut_probe.opo > $SCRATCH/opo_mut_var.opo
set +e
mvr=$(./build/opo run $SCRATCH/opo_mut_var.opo 2>&1)
mvn=$(./build/opo native $SCRATCH/opo_mut_var.opo 2>&1)
set -e
if [ "$mvr" = "2" ] && [ "$mvn" = "2" ]; then
  printf "  ok    the same method on a \`var\` receiver still mutates: 2 (C + native)\n"
else
  printf "  FAIL  var receiver: run=%s native=%s (want 2/2)\n" "$mvr" "$mvn"; status=1
fi

mut_rejects() {   # $1 = label, $2 = code, $3 = expected message fragment, $4 = program
  printf '%s\n' "$4" > $SCRATCH/opo_mut_bad.opo
  set +e
  ./build/opo check $SCRATCH/opo_mut_bad.opo >$SCRATCH/mut_bad.txt 2>&1; rc=$?
  set -e
  if [ "$rc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif grep "error\[$2\]" $SCRATCH/mut_bad.txt | grep -qF "$3"; then
    printf "  ok    %s: %s (%s)\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: expected %s with '%s', got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/mut_bad.txt)"; status=1
  fi
}
mut_accepts() {   # $1 = label, $2 = program
  printf '%s\n' "$2" > $SCRATCH/opo_mut_good.opo
  set +e
  ./build/opo check $SCRATCH/opo_mut_good.opo >$SCRATCH/mut_good.txt 2>&1; rc=$?
  set -e
  if [ "$rc" -eq 0 ]; then
    printf "  ok    %s stays legal\n" "$1"
  else
    printf "  FAIL  %s was rejected: %s\n" "$1" "$(tr '\n' ' ' < $SCRATCH/mut_good.txt)"; status=1
  fi
}

MUT_C='struct C {
  n: i64
  func inc(self: *C) { self.n = self.n + 1 }
  func get(self) -> i64 { return self.n }
}
struct G { c: C }
'
# writes to a `let`, to its fields, and to its elements
mut_rejects "assign to a field of a let" E0002 'cannot assign through immutable binding `c`' \
  "$MUT_C"'func main() { let c = C{ n: 1 }  c.n = 5 }'
mut_rejects "compound-assign to a field of a let" E0002 'cannot assign through immutable binding `c`' \
  "$MUT_C"'func main() { let c = C{ n: 1 }  c.n += 5 }'
mut_rejects "assign two fields deep from a let" E0002 'cannot assign through immutable binding `g`' \
  "$MUT_C"'func main() { let g = G{ c: C{ n: 1 } }  g.c.n = 5 }'
mut_rejects "assign to an element of a let array" E0002 'cannot assign through immutable binding `arr`' \
  'func main() { let arr: [3]i64 = [1, 2, 3]  arr[0] = 9 }'
mut_rejects "assign to a field of a value parameter" E0002 'cannot assign through parameter `c`' \
  "$MUT_C"'func f(c: C) { c.n = 5 }
func main() { println(0) }'
# mutating methods
mut_rejects "mutating method on a field path rooted at a let" E0016 'cannot call mutating method `inc` on immutable binding `g`' \
  "$MUT_C"'func main() { let g = G{ c: C{ n: 1 } }  g.c.inc() }'
mut_rejects "mutating method on a value parameter" E0016 'cannot call mutating method `inc` on parameter `c`' \
  "$MUT_C"'func f(c: C) { c.inc() }
func main() { println(0) }'
mut_rejects "mutating method on a value receiver" E0016 'cannot call mutating method `inc` on the value receiver `self`' \
  'struct C {
  n: i64
  func inc(self: *C) { self.n = self.n + 1 }
  func twice(self) { self.inc() }
}
func main() { println(0) }'
mut_rejects "write through a value receiver" E0002 'cannot assign through the value receiver `self`' \
  'struct C {
  n: i64
  func zero(self) { self.n = 0 }
}
func main() { println(0) }'
# `*const T` / `[]const T` are views of immutable data
mut_rejects "write through a *const parameter" E0002 'a `*const` pointer' \
  "$MUT_C"'func f(p: *const C) { p.n = 5 }
func main() { println(0) }'
mut_rejects "mutating method through a *const parameter" E0016 'a `*const` pointer' \
  "$MUT_C"'func f(p: *const C) { p.inc() }
func main() { println(0) }'
mut_rejects "write through a []const parameter" E0002 'a `[]const` slice' \
  'func f(s: []const i64) { s[0] = 5 }
func main() { println(0) }'
mut_rejects "write through a *const field two hops in" E0002 'cannot assign through `p`, a `*const` pointer' \
  "$MUT_C"'struct H { p: *const C }
func f(h: *H) { h.p.n = 5 }
func main() { println(0) }'
# &x where a mutable *T is required
mut_rejects "&let passed to a *T parameter" E0017 'cannot take a mutable pointer to immutable binding `c`' \
  "$MUT_C"'func bump(p: *C) { p.n = p.n + 1 }
func main() { let c = C{ n: 1 }  bump(&c) }'
mut_rejects "&value-parameter passed to a *T parameter" E0017 'cannot take a mutable pointer to parameter `c`' \
  "$MUT_C"'func bump(p: *C) { p.n = p.n + 1 }
func f(c: C) { bump(&c) }
func main() { println(0) }'
mut_rejects "&let bound to a *T binding" E0017 'cannot take a mutable pointer to immutable binding `c`' \
  "$MUT_C"'func main() { let c = C{ n: 1 }  let p: *C = &c  println(p.n) }'
mut_rejects "&let passed by name to a *T parameter" E0017 'cannot take a mutable pointer to immutable binding `c`' \
  "$MUT_C"'func bump(p: *C, by: i64 = 1) { p.n = p.n + by }
func main() { let c = C{ n: 1 }  bump(p: &c) }'

# the rules must not fire on the code the spec calls out as legal
mut_accepts "a var receiver" \
  "$MUT_C"'func main() { var c = C{ n: 1 }  c.inc()  println(c.get()) }'
mut_accepts "a *T parameter mutating its pointee and calling a mutating method" \
  "$MUT_C"'func bump(p: *C) { p.n = p.n + 1  p.inc() }
func main() { var c = C{ n: 1 }  bump(&c)  println(c.get()) }'
mut_accepts "a self: *T method calling another mutating method on self" \
  'struct C {
  n: i64
  func inc(self: *C) { self.n = self.n + 1 }
  func twice(self: *C) { self.inc()  self.inc() }
}
func main() { var c = C{ n: 1 }  c.twice() }'
mut_accepts "a read-only method on a let" \
  "$MUT_C"'func main() { let c = C{ n: 1 }  println(c.get()) }'
mut_accepts "&let handed to a *const T parameter" \
  "$MUT_C"'func peek(p: *const C) -> i64 { return p.n }
func main() { let c = C{ n: 1 }  println(peek(&c)) }'
mut_accepts "a []T parameter writing its elements" \
  'func fill(s: []i64) { s[0] = 1 }
func main() { var arr: [3]i64 = [0, 0, 0]  fill(arr[0..<3])  println(arr[0]) }'
mut_accepts "a var array element and a var field path" \
  "$MUT_C"'func main() { var arr: [3]i64 = [1, 2, 3]  arr[0] = 9
  var g = G{ c: C{ n: 1 } }  g.c.n = 4  println(arr[0] + g.c.n) }'
mut_accepts "examples/rect.opo — scale(self: *Rect) on a var, straight from the spec" \
  "$(cat ../examples/rect.opo)"

# end to end: every legal shape above compiles and computes the right values
cat > $SCRATCH/opo_mut_ok.opo <<'MOEOF'
struct C {
  n: i64
  func inc(self: *C) { self.n = self.n + 1 }
  func twice(self: *C) { self.inc()  self.inc() }
  func get(self) -> i64 { return self.n }
}
struct G { c: C }
func bump(p: *C) { p.n = p.n + 1  p.inc() }
func peek(p: *const C) -> i64 { return p.n }
func fill(s: []i64) { s[0] = 1 }
func main() {
  var c = C{ n: 1 }
  c.inc()
  c.twice()
  c.n = c.n + 1
  bump(&c)
  println(c.get())
  println(peek(&c))
  var g = G{ c: C{ n: 0 } }
  g.c.n = 4
  println(g.c.n)
  var arr: [3]i64 = [0, 0, 0]
  fill(arr[0..<3])
  println(arr[0])
  let ro = C{ n: 7 }
  println(ro.get())
  println(peek(&ro))
}
MOEOF
set +e
mokrun=$(./build/opo run $SCRATCH/opo_mut_ok.opo 2>&1 | tr '\n' ' ')
set -e
if [ "$mokrun" = "7 7 4 1 7 7 " ]; then
  printf "  ok    the legal mutation shapes still compute 7 7 4 1 7 7\n"
else
  printf "  FAIL  legal mutation program: got '%s' (want '7 7 4 1 7 7 ')\n" "$mokrun"; status=1
fi

echo '== F26: integer literal ranges (a constant must fit the type it is used at) =='
# SYNTAX.md §5 lists the sized integer types and §6 forbids silent narrowing,
# but an out-of-range literal was accepted anyway: `let u: u8 = 256` compiled
# and printed 0, and `let v: u8 = -1` printed 255. Both are error[E0044] now,
# naming the type's range. (`let c: i16 = 300` is legal — 300 fits an i16.)
cat > $SCRATCH/opo_range_probe.opo <<'RGEOF'
func main() {
  let c: i16 = 300
  let u: u8 = 256
  let v: u8 = -1
  println(c)
  println(u)
  println(v)
}
RGEOF
set +e
./build/opo check $SCRATCH/opo_range_probe.opo >$SCRATCH/range_check.txt 2>&1; rgck=$?
./build/opo run $SCRATCH/opo_range_probe.opo >$SCRATCH/range_run.txt 2>&1; rgrun=$?
./build/opo native $SCRATCH/opo_range_probe.opo >$SCRATCH/range_native.txt 2>&1; rgnat=$?
set -e
if [ "$rgck" -ne 0 ] \
   && grep -qF 'opo_range_probe.opo:3:15: error[E0044]: 256 does not fit in `u8` (range 0 to 255)' $SCRATCH/range_check.txt \
   && grep -qF 'opo_range_probe.opo:4:15: error[E0044]: -1 does not fit in `u8` (range 0 to 255)' $SCRATCH/range_check.txt; then
  printf "  ok    an out-of-range literal is error[E0044] naming the type's range\n"
else
  printf "  FAIL  256/-1 at a u8 were not both rejected: %s\n" "$(tr '\n' ' ' < $SCRATCH/range_check.txt)"; status=1
fi
if [ "$rgrun" -ne 0 ] && [ "$rgnat" -ne 0 ] \
   && ! grep -qx '0' $SCRATCH/range_run.txt $SCRATCH/range_native.txt \
   && ! grep -qx '255' $SCRATCH/range_run.txt $SCRATCH/range_native.txt \
   && grep -q 'E0044' $SCRATCH/range_run.txt && grep -q 'E0044' $SCRATCH/range_native.txt; then
  printf "  ok    opo run and opo native refuse it too (no silent 0, no silent 255)\n"
else
  printf "  FAIL  run/native still built it: run=%s native=%s\n" "$(tr '\n' ' ' < $SCRATCH/range_run.txt)" "$(tr '\n' ' ' < $SCRATCH/range_native.txt)"; status=1
fi

range_rejects() {  # $1 = label, $2 = code, $3 = expected message fragment, $4 = program
  printf '%s\n' "$4" > $SCRATCH/opo_range_bad.opo
  set +e
  ./build/opo check $SCRATCH/opo_range_bad.opo >$SCRATCH/range_bad.txt 2>&1; rc=$?
  set -e
  if [ "$rc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif grep "error\[$2\]" $SCRATCH/range_bad.txt | grep -qF -- "$3"; then
    printf "  ok    %s: %s (%s)\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: expected %s with '%s', got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/range_bad.txt)"; status=1
  fi
}
range_accepts() {  # $1 = label, $2 = program
  printf '%s\n' "$2" > $SCRATCH/opo_range_good.opo
  set +e
  ./build/opo check $SCRATCH/opo_range_good.opo >$SCRATCH/range_good.txt 2>&1; rc=$?
  set -e
  if [ "$rc" -eq 0 ]; then
    printf "  ok    %s stays legal\n" "$1"
  else
    printf "  FAIL  %s was rejected: %s\n" "$1" "$(tr '\n' ' ' < $SCRATCH/range_good.txt)"; status=1
  fi
}

# every context where an untyped constant takes on a sized integer type
range_rejects "a u8 parameter" E0044 '300 does not fit in `u8` (range 0 to 255)' \
  'func take(x: u8) { println(x) }
func main() { take(300) }'
range_rejects "a u8 parameter reached by name" E0044 '300 does not fit in `u8`' \
  'func take(x: i64 = 0, y: u8 = 0) { println(x) }
func main() { take(y: 300) }'
range_rejects "a mutating method argument" E0044 '300 does not fit in `u8`' \
  'struct S {
  n: u8
  func set(self: *S, v: u8) { self.n = v }
}
func main() { var s = S{ n: 0 }  s.set(300) }'
range_rejects "a -> u8 return value" E0044 '300 does not fit in `u8`' \
  'func give() -> u8 { return 300 }
func main() { println(give()) }'
range_rejects "a named i8 struct field" E0044 '200 does not fit in `i8` (range -128 to 127)' \
  'struct S { a: i8 }
func main() { let s = S{ a: 200 }  println(s.a) }'
range_rejects "a positional u8 struct field" E0044 '256 does not fit in `u8`' \
  'struct S { a: u8, b: i8 }
func main() { let s = S{ 256, 0 }  println(s.a) }'
range_rejects "an i8 field default" E0044 '200 does not fit in `i8`' \
  'struct S { a: i8 = 200 }
func main() { let s = S{}  println(s.a) }'
range_rejects "a u8 parameter default" E0044 '300 does not fit in `u8`' \
  'func take(x: u8 = 300) { println(x) }
func main() { take() }'
range_rejects "an element of a typed array" E0044 '300 does not fit in `u8`' \
  'func main() { let a: [3]u8 = [1, 2, 300]  println(a[2]) }'
range_rejects "an element of a typed slice" E0044 '40000 does not fit in `i16` (range -32768 to 32767)' \
  'func main() { let s: []i16 = [40000]  println(s[0]) }'
range_rejects "an optional u8" E0044 '300 does not fit in `u8`' \
  'func main() { let x: u8? = 300  println(1) }'
range_rejects "a comparison against a u8" E0044 '300 does not fit in `u8`' \
  'func main() { let y: u8 = 5  if y == 300 { println(1) } }'
range_rejects "arithmetic against a u8" E0044 '300 does not fit in `u8`' \
  'func main() { let y: u8 = 5  println(y + 300) }'
range_rejects "an assignment to a u8" E0044 '300 does not fit in `u8`' \
  'func main() { var y: u8 = 5  y = 300  println(y) }'
range_rejects "a compound assignment to a u8" E0044 '300 does not fit in `u8`' \
  'func main() { var y: u8 = 5  y += 300  println(y) }'
range_rejects "an assignment to a u8 array element" E0044 '300 does not fit in `u8`' \
  'func main() { var a: [2]u8 = [0, 0]  a[0] = 300  println(a[0]) }'
range_rejects "a switch arm that can never match" E0044 '300 does not fit in `u8`' \
  'func main() { let x: u8 = 5
  switch x { 300 => println(1) else => println(2) } }'
range_rejects "a switch range arm out of the type" E0044 '300 does not fit in `u8`' \
  'func main() { let x: u8 = 5
  switch x { 0..<300 => println(1) else => println(2) } }'
# every literal spelling, and every constant sema can fold
range_rejects "hex 0x100 at a u8" E0044 '256 does not fit in `u8`' \
  'func main() { let x: u8 = 0x100  println(x) }'
range_rejects "octal 0o400 at a u8" E0044 '256 does not fit in `u8`' \
  'func main() { let x: u8 = 0o400  println(x) }'
range_rejects "binary 0b1_0000_0000 at a u8" E0044 '256 does not fit in `u8`' \
  'func main() { let x: u8 = 0b1_0000_0000  println(x) }'
range_rejects "an underscored 1_000 at a u8" E0044 '1000 does not fit in `u8`' \
  'func main() { let x: u8 = 1_000  println(x) }'
range_rejects "a folded 200 + 100 at a u8" E0044 '300 does not fit in `u8`' \
  'func main() { let x: u8 = 200 + 100  println(x) }'
range_rejects "a folded argument" E0044 '300 does not fit in `u8`' \
  'func take(x: u8) { println(x) }
func main() { take(200 + 100) }'
range_rejects "a top-level const" E0044 '300 does not fit in `u8`' \
  'const BIG = 300
func main() { let x: u8 = BIG  println(x) }'
range_rejects "a comp-folded const" E0044 '1024 does not fit in `u8`' \
  'const KB = comp 1 << 10
func main() { let x: u8 = KB  println(x) }'
# the boundary of every sized type the bootstrap knows
range_rejects "i8 = 128" E0044 '128 does not fit in `i8` (range -128 to 127)' \
  'func main() { let x: i8 = 128  println(x) }'
range_rejects "i8 = -129" E0044 '-129 does not fit in `i8` (range -128 to 127)' \
  'func main() { let x: i8 = -129  println(x) }'
range_rejects "i16 = 40000" E0044 '40000 does not fit in `i16` (range -32768 to 32767)' \
  'func main() { let x: i16 = 40000  println(x) }'
range_rejects "i32 = 2147483648" E0044 '2147483648 does not fit in `i32` (range -2147483648 to 2147483647)' \
  'func main() { let x: i32 = 2147483648  println(x) }'
range_rejects "u32 = 0x1_0000_0000" E0044 '4294967296 does not fit in `u32` (range 0 to 4294967295)' \
  'func main() { let x: u32 = 0x1_0000_0000  println(x) }'
range_rejects "i64 below its minimum" E0044 '-9223372036854775809 does not fit in `i64` (range -9223372036854775808 to 9223372036854775807)' \
  'func main() { let x: i64 = -9223372036854775809  println(x) }'
range_rejects "byte = 256" E0044 '256 does not fit in `byte` (range 0 to 255)' \
  'func main() { let x: byte = 256  println(x) }'
range_rejects "char = -1" E0044 '-1 does not fit in `char` (range 0 to 4294967295)' \
  'func main() { let x: char = -1  println(x) }'
range_rejects "a literal wider than 64 bits" E0044 'the integer literal `18446744073709551616` does not fit in `u64`' \
  'func main() { let x: u64 = 18446744073709551616  println(x) }'
# a float literal is never an integer (§6: no silent narrowing)
range_rejects "a float at an i32 binding" E0045 'a float literal cannot be used where `i32` is required' \
  'func main() { let x: i32 = 1.5  println(x) }'
range_rejects "a float compared with an i64" E0045 'a float literal cannot be used where `i64` is required' \
  'func main() { let y: i64 = 1  if y > 1.5 { println(1) } }'
range_rejects "a float added to an i64" E0045 'a float literal cannot be used where `i64` is required' \
  'func main() { let y: i64 = 1  println(y + 1.5) }'
range_rejects "a float as a u8 argument" E0045 'a float literal cannot be used where `u8` is required' \
  'func take(x: u8) { println(x) }
func main() { take(1.5) }'
range_rejects "a float returned from -> i32" E0045 'a float literal cannot be used where `i32` is required' \
  'func give() -> i32 { return 1.5 }
func main() { println(give()) }'
range_rejects "a float in an i64 struct field" E0045 'a float literal cannot be used where `i64` is required' \
  'struct S { n: i64 }
func main() { let s = S{ n: 2.5 }  println(s.n) }'
range_rejects "a float const at an i32 binding" E0045 'a float literal cannot be used where `i32` is required' \
  'const PI = 3.14
func main() { let x: i32 = PI  println(x) }'

# what must stay legal: every value that does fit, in every spelling
range_accepts "i16 = 300" 'func main() { let x: i16 = 300  println(x) }'
range_accepts "0xFF, 0o377 and 0b1111_1111 at a u8" \
  'func main() { let a: u8 = 0xFF  let b: u8 = 0o377  let c: u8 = 0b1111_1111
  println(a) println(b) println(c) }'
range_accepts "u32 = 0xFFFF_FFFF" 'func main() { let x: u32 = 0xFFFF_FFFF  println(x) }'
range_accepts "u64 = its maximum" 'func main() { let x: u64 = 18446744073709551615  println(x) }'
range_accepts "i64 = its minimum and maximum" \
  'func main() { let lo: i64 = -9223372036854775808  let hi: i64 = 9223372036854775807
  println(lo) println(hi) }'
range_accepts "char = 65 and byte = 255" \
  'func main() { let c: char = 65  let b: byte = 255  println(c) println(b) }'
range_accepts "usize = 1024 and isize = -1" \
  'func main() { let u: usize = 1024  let i: isize = -1  println(u) println(i) }'
range_accepts "an int literal at an f64" 'func main() { let x: f64 = 2  println(x) }'
range_accepts "1 << 20 at an i32" 'func main() { let x: i32 = 1 << 20  println(x) }'
range_accepts "a shift count wider than the type" \
  'func main() { var v: u8 = 1  v <<= 9  println(v) }'
range_accepts "a full-range 0..<256 arm on a u8" \
  'func main() { let x: u8 = 5
  switch x { 0..<256 => println(1) else => println(2) } }'
range_accepts "a 0..=255 arm on a u8" \
  'func main() { let x: u8 = 5
  switch x { 0..=255 => println(1) else => println(2) } }'
range_accepts "a big literal at a generic parameter" \
  'func id<T>(x: T) -> T { return x }
func main() { println(id(300)) }'
range_accepts ".len compared with a literal" \
  'func main() { let a: [3]u8 = [1, 2, 3]  if a.len == 3 { println(1) } }'

# and the values at the edge still compute the same thing on both backends
cat > $SCRATCH/opo_range_ok.opo <<'RGOKEOF'
struct Box { lo: i8 = -128, hi: u8 = 0xFF }
func take(x: u8) -> i64 { return i64(x) }
func main() {
  let b = Box{}
  let m: u32 = 0xFFFF_FFFF
  let mx: i64 = 9223372036854775807
  let mn: i64 = -9223372036854775808
  let arr: [3]u8 = [0, 128, 255]
  println(take(255))
  println(b.lo)
  println(b.hi)
  println(m)
  println(mx)
  println(mn)
  println(arr[1])
}
RGOKEOF
RGWANT='255 -128 255 4294967295 9223372036854775807 -9223372036854775808 128 '
set +e
rgokc=$(./build/opo run $SCRATCH/opo_range_ok.opo 2>&1 | tr '\n' ' ')
rgokn=$(./build/opo native $SCRATCH/opo_range_ok.opo 2>&1 | tr '\n' ' ')
set -e
if [ "$rgokc" = "$RGWANT" ] && [ "$rgokn" = "$RGWANT" ]; then
  printf "  ok    the in-range boundary values still compute %s(C + native)\n" "$RGWANT"
else
  printf "  FAIL  boundary values: run='%s' native='%s' (want '%s')\n" "$rgokc" "$rgokn" "$RGWANT"; status=1
fi

echo
echo "== F33: untyped constants are exact until they get a type (SYNTAX.md 6) =="
# An untyped constant was an i64 from the start: `let big =
# 18446744073709551615` printed -1, `format("{}", 9223372036854775808)` the
# i64 minimum, and `u64(1 << 63)` and `let y: u64 = 4611686018427387904 * 2`
# trapped as i64 overflows although the value fits. A constant expression is
# now evaluated exactly (512 bits for an integer), checked against a type only
# when it gets one, and written back to the backends as that one value.
range_rejects "a let of a constant past i64" E0044 \
  '18446744073709551615 does not fit in `i64` (range -9223372036854775808 to 9223372036854775807), an untyped constant'"'"'s default type (§6); to hold it, give `big` a type: `let big: u64 = …`' \
  'func main() { let big = 18446744073709551615  println(big) }'
range_rejects "format() of a constant past i64" E0044 \
  '9223372036854775808 does not fit in `i64`' \
  'func main() { println(format("{}", 9223372036854775808)) }'
range_rejects "println() of a constant past i64" E0044 '18446744073709551615 does not fit in `i64`' \
  'func main() { println(18446744073709551615) }'
range_rejects "a var of 1 << 63" E0044 '9223372036854775808 does not fit in `i64`' \
  'func main() { var v = 1 << 63  println(v) }'
range_rejects "a const past i64, printed" E0044 '9223372036854775808 does not fit in `i64`' \
  'const BIG = 1 << 63
func main() { println(BIG) }'
range_rejects "a generic call decided by a constant past i64" E0044 '18446744073709551615 does not fit in `i64`' \
  'func id<T>(x: T) -> T { return x }
func main() { println(id(18446744073709551615)) }'
range_rejects "a constant past i64 assigned to an inferred i64" E0044 '9223372036854775808 does not fit in `i64`' \
  'func main() { var x = 0  x = 1 << 63  println(x) }'
range_rejects "a constant shift past the precision" E0044 \
  'this constant expression needs more than the 512 bits an integer constant holds' \
  'func main() { let x: u64 = (1 << 600) >> 590  println(x) }'
range_rejects "a negative constant shift count" E0044 'a constant shift count must be 0 or more' \
  'func main() { let x: u64 = 1 << -1  println(x) }'
range_rejects "an f32 constant past its range" E0044 \
  'this constant does not fit in `f32` (its largest finite value is 3.40282347e+38)' \
  'func main() { let f: f32 = 1e39  println(f) }'
range_rejects "a float constant past f64" E0044 'this constant does not fit in `f64`' \
  'func main() { let g = 1e400  println(g) }'
range_rejects "a constant product past f64" E0044 'this constant does not fit in `f64`' \
  'func main() { let x: f64 = 1e300 * 1e10  println(x) }'
# where it is reported: the literal, the operator, the start of the value
printf 'func main() {\n  let a = 7\n  let big = 18446744073709551615\n  println(a)\n  let d = 10 / (5 - 5)\n}\n' \
  > $SCRATCH/opo_const_at.opo
set +e
./build/opo check $SCRATCH/opo_const_at.opo > $SCRATCH/const_at.txt 2>&1
set -e
if grep -qF 'opo_const_at.opo:3:13: error[E0044]: 18446744073709551615 does not fit in `i64`' $SCRATCH/const_at.txt &&
   grep -qF 'opo_const_at.opo:5:14: error[E0066]: division by zero in a constant expression' $SCRATCH/const_at.txt &&
   [ "$(grep -c 'error\[' $SCRATCH/const_at.txt)" = "2" ]; then
  printf "  ok    a constant's error is located: the literal (E0044) and the dividing operator (E0066)\n"
else
  printf "  FAIL  constant error locations: %s\n" "$(tr '\n' ' ' < $SCRATCH/const_at.txt)"; status=1
fi
# a literal too wide for the constant precision, where it is written
printf 'func main() {\n  let x: u64 = 0x1%0130d\n  println(x)\n}\n' 0 > $SCRATCH/opo_const_wide.opo
set +e
./build/opo check $SCRATCH/opo_const_wide.opo > $SCRATCH/const_wide.txt 2>&1
set -e
if grep -qF 'opo_const_wide.opo:2:16: error[E0044]: this integer literal is wider than the 512 bits an integer constant holds' $SCRATCH/const_wide.txt; then
  printf "  ok    a literal wider than the 512-bit precision is E0044 where it is written\n"
else
  printf "  FAIL  a 521-bit literal: %s\n" "$(tr '\n' ' ' < $SCRATCH/const_wide.txt)"; status=1
fi

# what now computes, exactly, in both backends: $1 = label, $2 = expected
# output (one line per value), $3 = the program
const_runs() {
  printf '%s\n' "$3" > $SCRATCH/opo_const_run.opo
  for nb in run native; do
    set +e
    cro=$(./build/opo $nb $SCRATCH/opo_const_run.opo 2>&1 | tr '\n' ' ')
    set -e
    if [ "$cro" = "$2" ]; then
      printf "  ok    %s (opo %s)\n" "$1" "$nb"
    else
      printf "  FAIL  %s in opo %s printed: %s (want %s)\n" "$1" "$nb" "$cro" "$2"; status=1
    fi
  done
}
const_runs "u64(1 << 63) and a u64 = 4611686018427387904 * 2 are exact" \
  "9223372036854775808 9223372036854775808 18446744073709551615 " \
  'func main() {
  let a = u64(1 << 63)
  let y: u64 = 4611686018427387904 * 2
  let m: u64 = (1 << 64) - 1
  println(a)
  println(y)
  println(m)
}'
const_runs "a constant wider than 64 bits folds away: (1 << 100) >> 98" "4 4 1024 " \
  'const HUGE = 1 << 100
const SMALL = HUGE >> 98
func main() {
  const LH = 1 << 80
  println(SMALL)
  println(HUGE >> 98)
  println(LH >> 70)
}'
const_runs "a const past i64 used as a u64, and -(1 << 63) as an i64" \
  "18446744073709551615 -9223372036854775808 9223372036854775807 " \
  'const MASK = 0xFFFF_FFFF_FFFF_FFFF
func main() {
  let u: u64 = MASK
  let m: i64 = -(1 << 63)
  var x = 0
  x = (1 << 62) + ((1 << 62) - 1)
  println(u)
  println(m)
  println(x)
}'
const_runs "two constants compare exactly, before either has a type" "true true false " \
  'func main() {
  println(18446744073709551615 > 0)
  println(0.1 + 0.2 == 0.3)
  println(1 << 64 == 0)
}'
const_runs "integer constant division truncates; bitwise ops on negative constants" \
  "-3 -1 255 -6 -4 3.5 4 -4 " \
  'func main() {
  println(-7 / 2)
  println(-7 % 3)
  println(-1 & 255)
  println(~5)
  println(-7 >> 1)
  println(7 / 2.0)
  println((1 << 64) / (1 << 62))
  println(-(1 << 64) >> 62)
}'
const_runs "an integer constant at an f64 is rounded once, exactly" \
  "1.18059e+21 1.67772e+07 true " \
  'func main() {
  let i: f64 = 1 << 70
  let f: f32 = 16777217
  println(i)
  println(f)
  println(i == 1180591620717411303424.0)
}'

echo
echo "== F42: a comp block's value is a constant, checked where it lands (§6, §13) =="
# `let x: u8 = comp { return 300 }` passed sema and C printed 44 (a clang
# warning was the only sign); natively every comp block was E9001. The block's
# value is now an untyped constant: range-checked against the type it gets,
# an i64 in a plain `let`, and written back as a literal both backends emit.
const_compile_err "a comp block's 300 at a u8" 'opo_cerr.opo:3:20: error[E0044]: 300 does not fit in `u8` (range 0 to 255)' \
  'let x: u8 = comp { return 300 }  ctx.io.println(x)'
const_compile_err "a comp loop's 435 at a u8" 'opo_cerr.opo:3:20: error[E0044]: 435 does not fit in `u8`' \
  'let x: u8 = comp { var t = 0  var i = 0  while i < 30 { t += i  i += 1 }  return t }  ctx.io.println(x)'
range_rejects "a comp block in a let is an i64" E0012 'parameter `x` of `takes` is `i32`, but this value is `i64`' \
  'func takes(x: i32) -> i32 { return x }
func main() { let z = comp { return 5 }  println(takes(z)) }'
const_runs "comp blocks that fit, a loop, and a bool" "200 435 true 7 " \
  'func main() {
  let y: u8 = comp { return 200 }
  let z = comp { var t = 0  var i = 0  while i < 30 { t += i  i += 1 }  return t }
  let b = comp { return 1 < 2 }
  println(y)
  println(z)
  println(b)
  println(comp { return 3 + 4 })
}'
# its compound assignments wrapped: C folded `x += 1` past the i64 maximum to
# the minimum and printed it. Now the block has no value, and C says so where
# it is (native refuses every comp block it cannot fold).
printf 'func main() {\n  let w = comp { var x = 9223372036854775807  x += 1  return x }\n  println(w)\n}\n' \
  > $SCRATCH/opo_compovf.opo
set +e; ./build/opo run $SCRATCH/opo_compovf.opo > $SCRATCH/compovf.txt 2>&1; rc=$?; set -e
if [ "$rc" -ne 0 ] && grep -qF 'opo_compovf.opo:2:16: error[E9001]: code generation does not support a `comp` block with no value at compile time' $SCRATCH/compovf.txt; then
  printf "  ok    C: a comp block whose x += 1 overflows has no value (E9001), not a wrapped one\n"
else
  printf "  FAIL  C comp overflow: %s\n" "$(tr '\n' ' ' < $SCRATCH/compovf.txt)"; status=1
fi

echo
echo "== F26: unicode escapes in char and string literals (both backends) =="
# '\u{1F600}' used to evaluate to 117 (the letter u); 'é' to 195 (its first
# byte); native rejected every char literal; and a """ block natively kept its
# quotes and cooked its escapes.
cat > $SCRATCH/opo_uni.opo <<'UNEOF'
profile app
func main(ctx: Context) {
  let a = '\u{1F600}'
  let b = 'é'
  let big: char = '\u{10FFFF}'
  ctx.io.println(format("{} {} {} {} {} {} {} {}", a, b, '😀', 'a', '\n', '\'', '\\', big))
  let s = "caf\u{E9} \u{1F600}! \"q\" \\ 100%"
  ctx.io.println(s)
  ctx.io.println(format("{} {} {}", s.len, "\u{41}\u{7FF}\u{FFFF}".len, "\u{41}" == "A"))
  ctx.io.println(format("x\u{E9}{}%", 5))
  let m = """
raw \u{41} "q"
"""
  ctx.io.print(m)
}
UNEOF
uexp='128512 233 128512 97 10 39 92 1114111
café 😀! "q" \ 100%
22 6 true
xé5%
raw \u{41} "q"'
cun=$(./build/opo run $SCRATCH/opo_uni.opo 2>&1) || true
nun=$(./build/opo native $SCRATCH/opo_uni.opo 2>&1) || true
if [ "$cun" = "$uexp" ]; then
  printf "  ok    \\\\u{X} and non-ASCII char literals are scalar values; strings get UTF-8 (C backend)\n"
else
  printf "  FAIL  unicode literal C output was: %s\n" "$(printf '%s' "$cun" | tr '\n' '|')"; status=1
fi
if [ "$nun" = "$uexp" ]; then
  printf "  ok    native backend decodes the same char/string literals, and keeps \"\"\" blocks raw\n"
else
  printf "  FAIL  unicode literal native output was: %s\n" "$(printf '%s' "$nun" | tr '\n' '|')"; status=1
fi
# invalid escapes / malformed char literals are lexer errors in every command
uni_rejects() {   # $1 = label, $2 = literal, $3 = code
  printf 'profile app\nfunc main(ctx: Context) {\n  let x = %s\n  ctx.io.println("ran")\n}\n' "$2" \
    > $SCRATCH/opo_unibad.opo
  cr=0; ./build/opo run $SCRATCH/opo_unibad.opo >$SCRATCH/unib_c.txt 2>&1 || cr=$?
  nr=0; ./build/opo native $SCRATCH/opo_unibad.opo >$SCRATCH/unib_n.txt 2>&1 || nr=$?
  if [ "$cr" -ne 0 ] && [ "$nr" -ne 0 ] && grep -q "opo_unibad.opo:3:[0-9]*: error\[$3\]" $SCRATCH/unib_c.txt \
     && grep -q "error\[$3\]" $SCRATCH/unib_n.txt && ! grep -q ran $SCRATCH/unib_c.txt $SCRATCH/unib_n.txt; then
    printf "  ok    %s is rejected with %s\n" "$1" "$3"
  else
    printf "  FAIL  %s: C rc=%s (%s) native rc=%s\n" "$1" "$cr" "$(tr '\n' ' ' < $SCRATCH/unib_c.txt)" "$nr"; status=1
  fi
}
uni_rejects "a surrogate '\\u{D800}'" "'\\u{D800}'" E0101
uni_rejects "an out-of-range '\\u{110000}'" "'\\u{110000}'" E0101
uni_rejects "an empty '\\u{}'" "'\\u{}'" E0101
uni_rejects "a 7-digit '\\u{1234567}'" "'\\u{1234567}'" E0101
uni_rejects "an unknown escape \"a\\xb\"" '"a\xb"' E0101
uni_rejects "an unclosed \"\\u{41\"" '"\u{41"' E0101
uni_rejects "a two-scalar char 'ab'" "'ab'" E0102
uni_rejects "an empty char ''" "''" E0102

echo
echo "== F27: for c in string iterates UTF-8 bytes as u8 (both backends) =="
# `for c in s` used to be E9001 in both backends, so the §19 kernel example
# (for c in s { *UART0 = c }) could not be compiled.
cat > $SCRATCH/opo_strfor.opo <<'SFOEOF'
profile app
func countA(s: string) -> i64 {
  var n = 0
  for c in s {
    if c == 'a' { n += 1 }
  }
  return n
}
func sumBytes(s: string) -> i64 {
  var t = 0
  for c in s { t += i64(c) }
  return t
}
func main(ctx: Context) {
  let s = "héllo"
  var n = 0
  for c in s {
    ctx.io.print(format("{} ", c))
    n += 1
  }
  ctx.io.println(format("| {} bytes", n))
  for c in "" { ctx.io.println("never") }
  ctx.io.println(format("{} {} {}", countA("banana"), countA(""), sumBytes("\u{1F600}")))
}
SFOEOF
sfoexp='104 195 169 108 108 111 | 6 bytes
3 0 679'
csfo=$(./build/opo run $SCRATCH/opo_strfor.opo 2>&1) || true
nsfo=$(./build/opo native $SCRATCH/opo_strfor.opo 2>&1) || true
if [ "$csfo" = "$sfoexp" ]; then
  printf "  ok    for c in string yields each byte (non-ASCII, empty, params) (C backend)\n"
else
  printf "  FAIL  string for-loop C output was: %s\n" "$(printf '%s' "$csfo" | tr '\n' '|')"; status=1
fi
if [ "$nsfo" = "$sfoexp" ]; then
  printf "  ok    for c in string yields the same bytes natively\n"
else
  printf "  FAIL  string for-loop native output was: %s\n" "$(printf '%s' "$nsfo" | tr '\n' '|')"; status=1
fi
# the loop variable is a u8: mixing it with an i64 needs a conversion
printf 'profile app\nfunc main(ctx: Context) {\n  let big: i64 = 5\n  for c in "ab" { ctx.io.println(format("{}", big + c)) }\n}\n' \
  > $SCRATCH/opo_strfor_mix.opo
if ./build/opo check $SCRATCH/opo_strfor_mix.opo 2>&1 | grep -q "E0011.*u8"; then
  printf "  ok    the byte is typed u8 (i64 + byte is E0011)\n"
else
  printf "  FAIL  i64 + string byte was not reported as a u8 mix\n"; status=1
fi
# bare metal: the loop needs no libc (no strlen), so opo elf can use it
cat > $SCRATCH/opo_strfor_bare.opo <<'SFBEOF'
profile core
func main() {
  var n = 0
  for c in "h\u{E9}llo" { n += 1 }
  if n == 6 { println("six bytes") } else { println("wrong") }
}
SFBEOF
if ./build/opo elf $SCRATCH/opo_strfor_bare.opo -o $SCRATCH/opo_strfor_bare.elf >/dev/null 2>&1; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_strfor_bare.elf >$SCRATCH/opo_sfq.txt 2>&1 &
    qpid=$!
    sleep 3
    kill "$qpid" >/dev/null 2>&1; wait "$qpid" 2>/dev/null
    if grep -q "six bytes" $SCRATCH/opo_sfq.txt; then
      printf "  ok    for c in string runs bare-metal under QEMU\n"
    else
      printf "  FAIL  bare-metal string loop QEMU output was: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_sfq.txt)"; status=1
    fi
  else
    printf "  ok    for c in string links into a freestanding ELF (QEMU not installed)\n"
  fi
else
  printf "  FAIL  opo elf rejected a string for-loop\n"; status=1
fi

echo
echo "== F26: string < <= > >= compare contents, not pointers (both backends) =="
# "banana" < "apple" answered true: both backends compared the two addresses.
cat > $SCRATCH/opo_strord.opo <<'SOEOF'
profile app
func less(a: string, b: string) -> bool { return a < b }
func main(ctx: Context) {
  let a = "banana"
  let b = "apple"
  let e = ""
  ctx.io.println(format("{} {} {} {}", a < b, a > b, a <= a, a >= b))
  ctx.io.println(format("{} {} {} {}", e < a, a < e, e <= e, e >= e))
  ctx.io.println(format("{} {} {}", "abc" < "abd", "ab" < "abc", "Z" < "a"))
  ctx.io.println(format("{} {} {}", "z" < "é", "é" < "😀", less("b", "a")))
}
SOEOF
soexp='false true true true
true false true true
true true true
true true false'
cso=$(./build/opo run $SCRATCH/opo_strord.opo 2>&1) || true
nso=$(./build/opo native $SCRATCH/opo_strord.opo 2>&1) || true
if [ "$cso" = "$soexp" ]; then
  printf "  ok    string ordering is bytewise by content, empty and UTF-8 included (C backend)\n"
else
  printf "  FAIL  string ordering C output was: %s\n" "$(printf '%s' "$cso" | tr '\n' '|')"; status=1
fi
if [ "$nso" = "$soexp" ]; then
  printf "  ok    string ordering matches natively (strcmp, sign taken from the 32-bit result)\n"
else
  printf "  FAIL  string ordering native output was: %s\n" "$(printf '%s' "$nso" | tr '\n' '|')"; status=1
fi
# `e < a, a < e` inside call args is tried as a generic type list first; that
# speculative parse used to print a bogus "expected '>'" error
if ./build/opo run $SCRATCH/opo_strord.opo 2>&1 | grep -q "error"; then
  printf "  FAIL  a comparison list printed a spurious parse error\n"; status=1
else
  printf "  ok    a < b, c <= d in an argument list prints no spurious type-argument error\n"
fi

echo
echo "== F27: string library (C backend; natively too) =="
# endsWith lastIndexOf replace toUpper toLower repeat join trimStart trimEnd
# splitLines toFloat were all E9001 "this method call". Every case includes an
# empty string and non-ASCII input; show() brackets results so "" is visible.
cat > $SCRATCH/opo_strlib.opo <<'SLEOF'
profile app
func show(label: string, s: string) -> string { return format("{}=[{}]", label, s) }
func twice(s: string) throws -> f64 {
  let v = try s.toFloat()
  return v * 2.0
}
struct Names {
  items: [2]string
  func csv(self) -> string { return self.items.join(",") }
}
func main(ctx: Context) {
  let s = "Hello, Wörld"
  let e = ""
  ctx.io.println(format("ends {} {} {} {} {}", s.endsWith("ld"), s.endsWith("Wörld"), s.endsWith(""), e.endsWith(""), e.endsWith("x")))
  let li = "abcabc".lastIndexOf("bc") orelse 99
  let ln = "abc".lastIndexOf("z") orelse 99
  let le = "abc".lastIndexOf("") orelse 99
  let lu = "é-é".lastIndexOf("é") orelse 99
  let lz = e.lastIndexOf("a") orelse 99
  ctx.io.println(format("last {} {} {} {} {}", li, ln, le, lu, lz))
  ctx.io.println(show("r1", "a-b-c".replace("-", "+")))
  ctx.io.println(show("r2", "aaa".replace("aa", "b")))
  ctx.io.println(show("r3", "abc".replace("", "x")))
  ctx.io.println(show("r4", e.replace("a", "b")))
  ctx.io.println(show("r5", "héllo héllo".replace("é", "e")))
  ctx.io.println(show("r6", "xyx".replace("x", "")))
  ctx.io.println(show("up", s.toUpper()))
  ctx.io.println(show("lo", "ÀBC déf".toLower()))
  ctx.io.println(show("upe", e.toUpper()))
  ctx.io.println(show("rep", "ab".repeat(3)))
  ctx.io.println(show("rep0", "ab".repeat(0)))
  ctx.io.println(show("repe", e.repeat(5)))
  ctx.io.println(show("repu", "é".repeat(2)))
  ctx.io.println(show("ts", "  \t hi  ".trimStart()))
  ctx.io.println(show("te", "  hi \n\r".trimEnd()))
  ctx.io.println(show("tse", "   ".trimStart()))
  ctx.io.println(show("teu", " ü ".trimEnd()))
  let parts: []string = ["a", "b", "c"]
  ctx.io.println(show("j1", parts.join(", ")))
  var lst = List<string>{}
  lst.append("x")
  lst.append("ü")
  ctx.io.println(show("j2", lst.join("")))
  ctx.io.println(show("j3", "1,2,3".split(",").join("+")))
  var none = List<string>{}
  ctx.io.println(show("j4", none.join("-")))
  let arr: [2]string = ["p", "q"]
  ctx.io.println(show("j5", arr.join("/")))
  let names = Names{ items: ["x", "y"] }
  ctx.io.println(show("j6", names.csv()))
  let lines = "one\r\ntwo\n\nfür\n".splitLines()
  ctx.io.println(format("lines {} [{}] [{}] [{}] [{}]", lines.len, lines[0], lines[1], lines[2], lines[3]))
  ctx.io.println(format("lines {} {} {}", e.splitLines().len, "\n".splitLines().len, "no newline".splitLines().len))
  let f1 = "3.25".toFloat() catch -1.0
  let f2 = "-1e3".toFloat() catch -1.0
  let f3 = "abc".toFloat() catch -1.0
  let f4 = e.toFloat() catch -1.0
  let f5 = " 1.5".toFloat() catch -1.0
  let f6 = "1e999".toFloat() catch -1.0
  let f7 = ".5".toFloat() catch -1.0
  let f8 = "inf".toFloat() catch -1.0
  let f9 = "½".toFloat() catch -1.0
  ctx.io.println(format("float {} {} {} {} {} {} {} {} {}", f1, f2, f3, f4, f5, f6, f7, f8, f9))
  let t1 = twice("1.25") catch -1.0
  let t2 = twice("x") catch -1.0
  ctx.io.println(format("try {} {}", t1, t2))
  ctx.io.println("b a c".split(" ").join("|").toUpper())
}
SLEOF
slexp='ends true true true true false
last 4 99 3 3 99
r1=[a+b+c]
r2=[ba]
r3=[abc]
r4=[]
r5=[hello hello]
r6=[y]
up=[HELLO, WöRLD]
lo=[Àbc déf]
upe=[]
rep=[ababab]
rep0=[]
repe=[]
repu=[éé]
ts=[hi  ]
te=[  hi]
tse=[]
teu=[ ü]
j1=[a, b, c]
j2=[xü]
j3=[1+2+3]
j4=[]
j5=[p/q]
j6=[x,y]
lines 4 [one] [two] [] [für]
lines 0 1 1
float 3.25 -1000 -1 -1 -1 -1 0.5 -1 -1
try 2.5 -1
B|A|C'
csl=$(./build/opo run $SCRATCH/opo_strlib.opo 2>&1) || true
if [ "$csl" = "$slexp" ]; then
  printf "  ok    endsWith lastIndexOf replace toUpper/toLower repeat trimStart/trimEnd (empty + non-ASCII)\n"
  printf "  ok    join on []string, [N]string, List<string> and a field; splitLines (CRLF, blank, trailing)\n"
  printf "  ok    toFloat throws on empty, spaces, inf, overflow and non-numeric input; try propagates\n"
else
  printf '%s\n' "$slexp" > $SCRATCH/opo_strlib.exp
  printf "  FAIL  string library output differs:\n%s\n" "$(printf '%s\n' "$csl" | diff $SCRATCH/opo_strlib.exp - || true)"; status=1
fi
# repeat with a negative count traps instead of allocating garbage
printf 'profile app\nfunc main(ctx: Context) {\n  let n = 0 - 2\n  ctx.io.println("x".repeat(n))\n  ctx.io.println("after")\n}\n' \
  > $SCRATCH/opo_strrep.opo
if ./build/opo run $SCRATCH/opo_strrep.opo >$SCRATCH/strrep.txt 2>&1; then
  printf "  FAIL  a negative repeat count did not trap\n"; status=1
elif grep -q "repeat count -2 is out of range" $SCRATCH/strrep.txt && ! grep -q after $SCRATCH/strrep.txt; then
  printf "  ok    repeat(-2) traps with a diagnostic\n"
else
  printf "  FAIL  negative repeat output: %s\n" "$(tr '\n' ' ' < $SCRATCH/strrep.txt)"; status=1
fi
# a wrong argument count is reported, not lowered to a C call that clang rejects
printf 'profile app\nfunc main(ctx: Context) {\n  ctx.io.println("abc".replace("a"))\n}\n' > $SCRATCH/opo_strar.opo
if ./build/opo run $SCRATCH/opo_strar.opo 2>&1 | grep -q "opo_strar.opo:3:.*E9001.*string.replace with 1 argument"; then
  printf "  ok    string.replace with one argument is E9001 with its location\n"
else
  printf "  FAIL  string.replace arity was not reported\n"; status=1
fi
# natively each one now runs (it was E9001 "this call"), and prints what C does
slnat=0
for m in 'endsWith("a")|false' 'lastIndexOf("a") orelse 0|0' 'replace("a", "b")|bbc' 'toUpper()|ABC' \
         'toLower()|abc' 'repeat(2)|abcabc' 'trimStart()|abc' 'trimEnd()|abc' 'splitLines().len|1'; do
  printf 'profile app\nfunc main(ctx: Context) {\n  let s = "abc"\n  let r = s.%s\n  ctx.io.println(format("{}", r))\n}\n' "${m%|*}" \
    > $SCRATCH/opo_strnat.opo
  if [ "$(./build/opo native $SCRATCH/opo_strnat.opo 2>&1)" = "${m#*|}" ]; then
    slnat=$((slnat + 1))
  else
    printf "  FAIL  native s.%s printed %s\n" "${m%|*}" "$(./build/opo native $SCRATCH/opo_strnat.opo 2>&1 | tr '\n' ' ')"; status=1
  fi
done
printf 'profile app\nfunc main(ctx: Context) {\n  let xs: []string = ["a", "b"]\n  ctx.io.println(xs.join("-"))\n}\n' > $SCRATCH/opo_strnat.opo
if [ "$(./build/opo native $SCRATCH/opo_strnat.opo 2>&1)" = "a-b" ]; then slnat=$((slnat + 1)); else
  printf "  FAIL  native xs.join printed %s\n" "$(./build/opo native $SCRATCH/opo_strnat.opo 2>&1 | tr '\n' ' ')"; status=1; fi
if [ "$slnat" = "10" ]; then
  printf "  ok    native runs all 10 of these string library calls, as C does\n"
fi

echo
echo "== native try/catch on a method call is rejected, not mis-dispatched =="
# Natively `p.get() catch 0` branched to `_get`: with a free function of that
# name it silently called the wrong function (printed 42, C prints 7); with
# none, `s.toFloat() catch 0.0` died in the linker with no source location.
# ("printed 42" is matched as a whole line: an unanchored `grep 42` also matched
# the $SCRATCH path whenever the run's pid happened to contain 42.)
cat > $SCRATCH/opo_mtry.opo <<'MTEOF'
profile app
struct P {
  n: i64
  func get(self) throws -> i64 {
    if self.n < 0 { throw error.Neg }
    return self.n
  }
}
func get() throws -> i64 { return 42 }
func main(ctx: Context) {
  let p = P{ n: 7 }
  let v = p.get() catch 0
  ctx.io.println(format("{}", v))
}
MTEOF
cmt=$(./build/opo run $SCRATCH/opo_mtry.opo 2>/dev/null || true)
nmt=0; ./build/opo native $SCRATCH/opo_mtry.opo >$SCRATCH/mtry.txt 2>&1 || nmt=$?
if [ "$cmt" = "7" ]; then
  printf "  ok    catch on a throwing method calls the method (C backend)\n"
else
  printf "  FAIL  C method catch printed: %s\n" "$cmt"; status=1
fi
if [ "$nmt" -ne 0 ] && grep -q "opo_mtry.opo:12:[0-9]*: error\[E9001\].*try/catch on a method call" $SCRATCH/mtry.txt \
   && ! grep -qx 42 $SCRATCH/mtry.txt; then
  printf "  ok    native catch on a method call is E9001, never a call to a same-named function\n"
else
  printf "  FAIL  native method catch: rc=%s %s\n" "$nmt" "$(tr '\n' ' ' < $SCRATCH/mtry.txt)"; status=1
fi
# a string's own throwing method is caught natively (F16): it was E9001 here
printf 'profile app\nfunc main(ctx: Context) {\n  let r = "2.5".toFloat() catch 0.0\n  ctx.io.println(format("{}", r))\n}\n' > $SCRATCH/opo_mtry2.opo
if [ "$(./build/opo native $SCRATCH/opo_mtry2.opo 2>&1)" = "2.5" ]; then
  printf "  ok    native s.toFloat() catch runs the string's method, not a free function\n"
else
  printf "  FAIL  native toFloat catch printed: %s\n" "$(./build/opo native $SCRATCH/opo_mtry2.opo 2>&1 | tr '\n' ' ')"; status=1
fi

echo
echo "== the string library natively (F16, F1): index, slice, every method (C, native, obj) =="
# Natively a string could not be indexed or sliced, and every method of the C
# runtime's string library was E9001 ("this call"). Each is now an assembly
# routine with the C one's meaning (byte-oriented, ASCII case mapping, the same
# whitespace), and what it makes is a heap string with its header, released
# like any other. The first program is the C library check above without the
# [2]string field and the List, which other work owns.
cat > $SCRATCH/opo_strlib_n.opo <<'SLEOF'
profile app
func show(label: string, s: string) -> string { return format("{}=[{}]", label, s) }
func twice(s: string) throws -> f64 {
  let v = try s.toFloat()
  return v * 2.0
}
func main(ctx: Context) {
  let s = "Hello, Wörld"
  let e = ""
  ctx.io.println(format("ends {} {} {} {} {}", s.endsWith("ld"), s.endsWith("Wörld"), s.endsWith(""), e.endsWith(""), e.endsWith("x")))
  let li = "abcabc".lastIndexOf("bc") orelse 99
  let ln = "abc".lastIndexOf("z") orelse 99
  let le = "abc".lastIndexOf("") orelse 99
  let lu = "é-é".lastIndexOf("é") orelse 99
  let lz = e.lastIndexOf("a") orelse 99
  ctx.io.println(format("last {} {} {} {} {}", li, ln, le, lu, lz))
  ctx.io.println(show("r1", "a-b-c".replace("-", "+")))
  ctx.io.println(show("r2", "aaa".replace("aa", "b")))
  ctx.io.println(show("r3", "abc".replace("", "x")))
  ctx.io.println(show("r4", e.replace("a", "b")))
  ctx.io.println(show("r5", "héllo héllo".replace("é", "e")))
  ctx.io.println(show("r6", "xyx".replace("x", "")))
  ctx.io.println(show("up", s.toUpper()))
  ctx.io.println(show("lo", "ÀBC déf".toLower()))
  ctx.io.println(show("upe", e.toUpper()))
  ctx.io.println(show("rep", "ab".repeat(3)))
  ctx.io.println(show("rep0", "ab".repeat(0)))
  ctx.io.println(show("repe", e.repeat(5)))
  ctx.io.println(show("repu", "é".repeat(2)))
  ctx.io.println(show("ts", "  \t hi  ".trimStart()))
  ctx.io.println(show("te", "  hi \n\r".trimEnd()))
  ctx.io.println(show("tse", "   ".trimStart()))
  ctx.io.println(show("teu", " ü ".trimEnd()))
  let parts: []string = ["a", "b", "c"]
  ctx.io.println(show("j1", parts.join(", ")))
  ctx.io.println(show("j3", "1,2,3".split(",").join("+")))
  let arr: [2]string = ["p", "q"]
  ctx.io.println(show("j5", arr.join("/")))
  let lines = "one\r\ntwo\n\nfür\n".splitLines()
  ctx.io.println(format("lines {} [{}] [{}] [{}] [{}]", lines.len, lines[0], lines[1], lines[2], lines[3]))
  ctx.io.println(format("lines {} {} {}", e.splitLines().len, "\n".splitLines().len, "no newline".splitLines().len))
  let f1 = "3.25".toFloat() catch -1.0
  let f2 = "-1e3".toFloat() catch -1.0
  let f3 = "abc".toFloat() catch -1.0
  let f4 = e.toFloat() catch -1.0
  let f5 = " 1.5".toFloat() catch -1.0
  let f6 = "1e999".toFloat() catch -1.0
  let f7 = ".5".toFloat() catch -1.0
  let f8 = "inf".toFloat() catch -1.0
  let f9 = "½".toFloat() catch -1.0
  ctx.io.println(format("float {} {} {} {} {} {} {} {} {}", f1, f2, f3, f4, f5, f6, f7, f8, f9))
  let t1 = twice("1.25") catch -1.0
  let t2 = twice("x") catch -1.0
  ctx.io.println(format("try {} {}", t1, t2))
  ctx.io.println("b a c".split(" ").join("|").toUpper())
}
SLEOF
slnexp='ends true true true true false
last 4 99 3 3 99
r1=[a+b+c]
r2=[ba]
r3=[abc]
r4=[]
r5=[hello hello]
r6=[y]
up=[HELLO, WöRLD]
lo=[Àbc déf]
upe=[]
rep=[ababab]
rep0=[]
repe=[]
repu=[éé]
ts=[hi  ]
te=[  hi]
tse=[]
teu=[ ü]
j1=[a, b, c]
j3=[1+2+3]
j5=[p/q]
lines 4 [one] [two] [] [für]
lines 0 1 1
float 3.25 -1000 -1 -1 -1 -1 0.5 -1 -1
try 2.5 -1
B|A|C'
for be in run native obj; do
  sln=$(./build/opo $be $SCRATCH/opo_strlib_n.opo 2>&1) || true
  if [ "$sln" = "$slnexp" ]; then
    printf "  ok    %s: endsWith lastIndexOf replace case repeat trims join split splitLines toFloat\n" "$be"
  else
    printf '%s\n' "$slnexp" > $SCRATCH/opo_strlib_n.exp
    printf "  FAIL  %s string library differs:\n%s\n" "$be" "$(printf '%s\n' "$sln" | diff $SCRATCH/opo_strlib_n.exp - || true)"; status=1
  fi
done
# index (a u8), slice (inclusive and not), trim/case/replace/indexOf/dropPrefix,
# a for over split, toInt through try and catch (its error is the first
# declared one, as in C), `if let` over indexOf, and bytes of a UTF-8 string
cat > $SCRATCH/opo_strmix.opo <<'SLEOF'
profile app
error Bad { Oops, Worse }
func work(s: string) -> i64 {
  var n: i64 = 0
  let t = s.trim()
  if t.startsWith("he") { n += 1 }
  if t.contains("ll") { n += 10 }
  if !t.endsWith("zz") { n += 100 }
  let u = t.toUpper().toLower().replace("l", "L")
  n += u.len
  let i = t.indexOf("l") orelse -1
  let j = t.lastIndexOf("l") orelse -1
  n += i * 1000 + j * 10000
  let d = t.dropPrefix("he")
  n += d.len * 100000
  let sub = t[1..=3]
  if sub == "ell" { n += 1000000 }
  n += i64(t[0])
  for p in "x,y,z".split(",") { if p == "y" { n += 3 } }
  let r = "ab".repeat(2).trimEnd().trimStart()
  n += r.len
  return n
}
func parse(s: string) throws -> i64 {
  let v = try s.toInt()
  return v + 1
}
func main(ctx: Context) {
  let before = strLive()
  ctx.io.println(work("  hello  "))
  ctx.io.println(work("hello"))
  ctx.io.println(strLive() - before)
  ctx.io.println(parse("41") catch -1)
  ctx.io.println(parse("-7") catch -1)
  ctx.io.println(parse("4x") catch -1)
  ctx.io.println(parse("") catch -1)
  ctx.io.println(parse(" 12") catch -1)
  ctx.io.println(parse("+5") catch -1)
  let v = "x".toInt() catch (e) {
    ctx.io.println(format("bad {}", e))
    -2
  }
  ctx.io.println(v)
  if let k = "abc".indexOf("c") { ctx.io.println(k) }
  if let k = "abc".indexOf("q") { ctx.io.println(k) } else { ctx.io.println("none") }
  let s = "héllo"
  ctx.io.println(format("{} {} {}", s[1], s[2], s[0..<3]))
}
SLEOF
for be in run native obj; do
  smx=$(./build/opo $be $SCRATCH/opo_strmix.opo 2>&1 | tr '\n' '|' || true)
  if [ "$smx" = "1332227|1332227|6|42|-6|-1|-1|13|6|bad Oops|-2|2|none|195 169 hé|" ]; then
    printf "  ok    %s: s[i], s[a..=b], startsWith contains indexOf dropPrefix toInt (try, catch, error name)\n" "$be"
  else
    printf "  FAIL  %s string mix printed: %s\n" "$be" "$smx"; status=1
  fi
done
# what the methods make is freed: 1000 calls leave no string behind. A split's
# pieces are not freed, here as in C (a slice's string elements leak, see
# ROADMAP Tier 3), so they are counted apart: 2 + 2 pieces.
cat > $SCRATCH/opo_strleak.opo <<'SLEOF'
profile app
func churn(s: string) -> i64 {
  let t = s.trim()
  let u = t.toUpper()
  var n = u.replace("A", "aa").len + t.trimStart().len + t.trimEnd().len
  n += s.toLower().repeat(3).len + t.dropPrefix("a").len + t[1..<3].len
  let parts: []string = ["x", "y"]
  n += parts.join(t).len
  if t.startsWith("ab") && t.endsWith("c") && t.contains("b") { n += 1 }
  return n + (t.indexOf("b") orelse 0) + (t.lastIndexOf("b") orelse 0) + i64(t[0])
}
func pieces(s: string) -> i64 { return s.split(",").len + s.splitLines().len }
func main(ctx: Context) {
  let before = strLive()
  var total: i64 = 0
  for i in 0..<1000 { total += churn(" abc ") }
  let kept = strLive() - before
  let n = pieces("a,b\nc")
  let split = strLive() - before
  ctx.io.println(format("{} {} {} {}", total, kept, n, split))
}
SLEOF
for be in run native obj; do
  slk=$(./build/opo $be $SCRATCH/opo_strleak.opo 2>&1 || true)
  if [ "$slk" = "134000 0 4 4" ]; then
    printf "  ok    %s: 1000 calls of the string methods leave 0 strings alive (split's 4 pieces as in C)\n" "$be"
  else
    printf "  FAIL  %s string method leak check printed: %s (want 134000 0 4 4)\n" "$be" "$slk"; status=1
  fi
done
# out of range: F20's text and place, under every backend that runs it
strtrap() {  # $1 = label, $2 = main body, $3 = the trap line (after the path)
  printf 'profile app\nfunc main(ctx: Context) {\n  let s = "abcdef"\n  var k = 0 - 1\n  %s\n  ctx.io.println("after")\n}\n' "$2" \
    > $SCRATCH/opo_strtrap.opo
  for be in run native obj; do
    set +e
    ./build/opo $be $SCRATCH/opo_strtrap.opo >$SCRATCH/strtrap.out 2>$SCRATCH/strtrap.err
    strc=$?
    set -e
    if [ "$strc" != "0" ] && grep -qxF "opossum: $3" $SCRATCH/strtrap.err && ! grep -q after $SCRATCH/strtrap.out; then
      printf "  ok    %s: %s traps: %s\n" "$be" "$1" "${3% at *} at ${3##*/}"
    else
      printf "  FAIL  %s %s: rc %s, stderr %s\n" "$be" "$1" "$strc" "$(tr '\n' ' ' < $SCRATCH/strtrap.err)"; status=1
    fi
  done
}
strtrap "a negative string index" 'ctx.io.println(s[k])' "index -1 out of bounds for length 6 at $SCRATCH/opo_strtrap.opo:5:19"
strtrap "an index at the length" 'ctx.io.println(s[6])' "index 6 out of bounds for length 6 at $SCRATCH/opo_strtrap.opo:5:19"
strtrap "a slice past the end" 'ctx.io.println(s[4..<9])' "slice [4..9] out of bounds for length 6 at $SCRATCH/opo_strtrap.opo:5:19"
strtrap "an inclusive slice past the end" 'ctx.io.println(s[2..=6])' "slice [2..7] out of bounds for length 6 at $SCRATCH/opo_strtrap.opo:5:19"
strtrap "a reversed slice" 'ctx.io.println(s[3..<1])' "slice [3..1] out of bounds for length 6 at $SCRATCH/opo_strtrap.opo:5:19"
strtrap "an inclusive slice to the u64 maximum" 'ctx.io.println(s[0..=u64(18446744073709551615)])' "slice [0..-9223372036854775808] out of bounds for length 6 at $SCRATCH/opo_strtrap.opo:5:19"
strtrap "a negative repeat count" 'ctx.io.println(s.repeat(k))' "repeat count -1 is out of range at $SCRATCH/opo_strtrap.opo:5:20"
# on bare metal a string is a literal with no header and there is no libc:
# `s[i]` counts the bytes up to the NUL, and a bad index traps over the UART
# with the same text (it was E9001 under opo elf). A slice still needs a heap.
cat > $SCRATCH/opo_strbare.opo <<'SBEOF'
profile core
func main() {
  let s = "hello"
  var sum: i64 = 0
  var i: i64 = 0
  while i < 5 {
    sum += i64(s[i])
    i += 1
  }
  println(sum)
  println(s[1])
  println("after")
  var k = 7
  println(s[k])
  println("not here")
}
SBEOF
sbexp="532|101|after|opossum: index 7 out of bounds for length 5 at $SCRATCH/opo_strbare.opo:14:12|"
for be in native obj; do
  sbg=$(./build/opo $be $SCRATCH/opo_strbare.opo 2>&1 | tr '\n' '|' || true)
  sbg2=$(./build/opo $be $SCRATCH/opo_strbare.opo 2>/dev/null | tr '\n' '|' || true)
  if [ "$sbg2" = "532|101|after|" ] && echo "$sbg" | grep -qF "opossum: index 7 out of bounds for length 5 at $SCRATCH/opo_strbare.opo:14:12"; then
    printf "  ok    %s (profile core): s[i] on a literal, and the trap past its end\n" "$be"
  else
    printf "  FAIL  %s core string index: %s\n" "$be" "$sbg"; status=1
  fi
done
if ./build/opo elf $SCRATCH/opo_strbare.opo -o $SCRATCH/opo_strbare.elf >/dev/null 2>&1; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_strbare.elf >$SCRATCH/opo_strbare_q.txt 2>&1 &
    sbpid=$!
    sleep 3
    kill "$sbpid" >/dev/null 2>&1; wait "$sbpid" 2>/dev/null
    if [ "$(grep -v '^qemu-system' $SCRATCH/opo_strbare_q.txt | tr -d '\r' | tr '\n' '|')" = "$sbexp" ]; then
      printf "  ok    opo elf: s[i] on bare metal under QEMU, and the bounds trap over the UART\n"
    else
      printf "  FAIL  bare-metal string index under QEMU printed: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_strbare_q.txt)"; status=1
    fi
  else
    printf "  skip  QEMU not installed — the bare-metal string index not booted\n"
  fi
else
  printf "  FAIL  opo elf refused a string index: %s\n" "$(./build/opo elf $SCRATCH/opo_strbare.opo -o $SCRATCH/opo_strbare.elf 2>&1 | head -1)"; status=1
fi
printf 'profile core\nfunc main() {\n  let s = "hello"\n  println(s[1..<3])\n}\n' > $SCRATCH/opo_strbare2.opo
if ./build/opo elf $SCRATCH/opo_strbare2.opo -o $SCRATCH/opo_strbare2.elf 2>&1 | grep -q "opo_strbare2.opo:4:12: error\[E9001\].*slicing a string in a freestanding program"; then
  printf "  ok    opo elf: a string slice (a fresh string, no heap) is a located E9001\n"
else
  printf "  FAIL  opo elf string slice: %s\n" "$(./build/opo elf $SCRATCH/opo_strbare2.opo -o $SCRATCH/opo_strbare2.elf 2>&1 | head -1)"; status=1
fi

echo
echo "== List<T> and Map<string, string> natively (F27, F8) (C, native, obj) =="
# Natively every List and Map was E9001. A List is now the C backend's
# OpoList by value, three words {p, len, cap} (a copy shares the elements, as
# a copy of an OpoList does, so an append through one copy shows in the
# other's storage); a Map<string, string> is the same header over {key,
# value} pairs, put/get/len as in C. Elements: words (integers in their
# width, floats, bools, strings), structs of word fields, and List<U>; a List
# field in a struct is still E9001 (it needs a field wider than a word).
# The C backend frees a fresh List or Map that never escapes at each return
# and at the end of the body it is in scope at, its strings with it; native
# frees the same ones, so strLive() and collLive() agree.
cat > $SCRATCH/opo_nlist.opo <<'NLEOF'
profile app
struct P {
  x: i64
  name: string
  w: f64
}
func names(n: i64) -> i64 {
  var ss = List<string>{}
  for i in 0..<n { ss.append(format("s{}", i)) }
  ss[0] = format("first{}", n)
  var t: i64 = 0
  for s in ss { t += s.len }
  return t + ss.join(",").len
}
func people() -> i64 {
  var ps = List<P>{}
  ps.append(P{ x: 1, name: format("p{}", 1), w: 0.5 })
  ps.append(P{ name: "two", x: 2, w: 1.5 })
  let q = P{ x: 3, name: format("p{}", 3), w: 2.5 }
  ps.append(q)
  ps[1].x = ps[1].x + 40
  ps[2].name = format("renamed{}", 9)
  var t: i64 = 0
  for p in ps { t += p.x + p.name.len }
  return t + ps.len * 1000 + i64(ps[0].w + ps[1].w + ps[2].w)
}
func nums() -> string {
  var fs = List<f64>{}
  fs.append(1.25)
  fs.append(2)
  fs[1] *= 3.0
  var bs = List<bool>{}
  bs.append(true)
  bs.append(fs[0] > 2.0)
  var us = List<u8>{}
  us.append(250)
  us[0] = us[0] + 5
  var ns = List<i64>{}
  for i in 0..<20 { ns.append(i * i) }
  let mid = ns[3..<6]
  var acc: i64 = 0
  for v in mid { acc += v }
  return format("{} {} {} {} {} {} {} {}", fs[0], fs[1], bs[0], bs[1], us[0], ns.len, acc, mid.len)
}
func sumAll(xs: List<i64>) -> i64 {
  var t: i64 = 0
  for x in xs { t += x }
  return t
}
func evens(n: i64) -> List<i64> {
  var r = List<i64>{}
  for i in 0..<n { if i % 2 == 0 { r.append(i) } }
  return r
}
func main(ctx: Context) {
  let s0 = strLive()
  let c0 = collLive()
  let a = names(5)
  let b = people()
  let c = nums()
  let s1 = strLive() - s0
  let c1 = collLive() - c0
  ctx.io.println(format("{} {} {}", a, b, c))
  ctx.io.println(format("live {} {}", s1, c1))
  let e = evens(10)
  ctx.io.println(format("{} {} {}", e.len, sumAll(e), sumAll(evens(7))))
  var xs: List<P>
  xs.append(P{ x: 5, name: "lit", w: 0.0 })
  ctx.io.println(format("{} {}", xs.len, xs[0].name))
}
NLEOF
cat > $SCRATCH/opo_nlist2.opo <<'NLEOF'
profile app
func build(n: i64) -> List<List<i64>> {
  var rows = List<List<i64>>{}
  for r in 0..<n {
    var row = List<i64>{}
    for c in 0..<n {
      row.append(r * n + c)
    }
    rows.append(row)
  }
  return rows
}
func trace(m: List<List<i64>>) -> i64 {
  var t: i64 = 0
  var i: i64 = 0
  for row in m {
    t += row[i]
    i += 1
  }
  return t
}
func total(m: List<List<i64>>) -> i64 {
  var t: i64 = 0
  for row in m {
    for x in row {
      t += x
    }
  }
  return t
}
func main(ctx: Context) {
  let m = build(3)
  ctx.io.println(format("rows {}, cols {}, m[2][1] = {}", m.len, m[0].len, m[2][1]))
  ctx.io.println(format("trace {}, total {}, halved {}", trace(m), total(m), total(m) >> 1))
  ctx.io.println(collLive())
}
NLEOF
cat > $SCRATCH/opo_nlist3.opo <<'NLEOF'
profile app
struct P {
  x: i64
  name: string
}
func main(ctx: Context) {
  var m = List<List<i64>>{}
  var r = List<i64>{}
  r.append(1)
  m.append(r)
  r.append(2)
  ctx.io.println(format("{} {}", m[0].len, r.len))
  m[0].append(9)
  ctx.io.println(format("{} {} {}", m[0].len, m[0][1], r[1]))
  var ss = List<string>{}
  ss.append(format("a{}", 1))
  let b = strLive()
  ss[0] = format("b{}", 2)
  ctx.io.println(format("{} {}", ss[0], strLive() - b))
  var ps = List<P>{}
  ps.append(P{ x: 1, name: "n" })
  ps[0].x = 7
  ps[0].name = format("m{}", 3)
  ctx.io.println(format("{} {}", ps[0].x, ps[0].name))
  var ns = List<i64>{}
  ns.append(5)
  ns[0] += 3
  ctx.io.println(ns[0])
}
NLEOF
cat > $SCRATCH/opo_nmap.opo <<'NLEOF'
profile app
func count(words: string) -> string {
  var m = Map<string, string>{}
  for w in words.split(" ") {
    let old = m.get(w) orelse ""
    m.put(w, format("{}+", old))
  }
  m.put(format("k{}", 1), "v")
  let a = m.get("a") orelse "none"
  let z = m.get("zz") orelse "none"
  var hits = 0
  if let b = m.get("b") { hits = b.len }
  return format("{} {} {} {}", m.len, a, z, hits)
}
func main(ctx: Context) {
  let s0 = strLive()
  let c0 = collLive()
  let r = count("a b a c b a")
  let s1 = strLive() - s0
  let c1 = collLive() - c0
  ctx.io.println(r)
  ctx.io.println(format("{} {}", s1, c1))
}
NLEOF
nlcheck() {  # $1 = file, $2 = expected (lines joined by |), $3 = what it shows
  for be in run native obj; do
    nlg=$(./build/opo $be $SCRATCH/$1 2>&1 | tr '\n' '|' || true)
    if [ "$nlg" = "$2" ]; then
      printf "  ok    %s: %s\n" "$be" "$3"
    else
      printf "  FAIL  %s %s printed: %s (want %s)\n" "$be" "$1" "$nlg" "$2"; status=1
    fi
  done
}
nlcheck opo_nlist.opo "32 3063 1.25 6 true false 255 20 50 3|live 1 1|5 20 12|1 lit|" \
  "List<string|struct|f64|bool|u8|i64>: append, index, store, op=, for, join, sub-slice, param, result; freed"
nlcheck opo_nlist2.opo "rows 3, cols 3, m[2][1] = 7|trace 12, total 36, halved 18|4|" \
  "List<List<i64>> built, returned, passed, indexed twice and iterated"
nlcheck opo_nlist3.opo "1 2|2 9 9|b2 0|7 m3|8|" \
  "a List is a header by value over shared storage; a stored string replaces the old one"
nlcheck opo_nmap.opo "4 +++ none 2|7 0|" \
  "Map<string, string>: put (replacing), get orelse, if let get, len; keys and values freed"
# an index, a store and a sub-slice past the end trap with F20's text and place
for body in 'ctx.io.println(xs[k])|index -1 out of bounds for length 2 at $SCRATCH/opo_nltrap.opo:7:20' \
            'xs[2] = 1|index 2 out of bounds for length 2 at $SCRATCH/opo_nltrap.opo:7:5' \
            'xs[k] += 1|index -1 out of bounds for length 2 at $SCRATCH/opo_nltrap.opo:7:5' \
            'ctx.io.println(xs[1..<5].len)|slice [1..5] out of bounds for length 2 at $SCRATCH/opo_nltrap.opo:7:20'; do
  printf 'profile app\nfunc main(ctx: Context) {\n  var xs = List<i64>{}\n  xs.append(1)\n  xs.append(2)\n  var k = 0 - 1\n  %s\n  ctx.io.println("after")\n}\n' "${body%%|*}" \
    > $SCRATCH/opo_nltrap.opo
  want=$(eval "printf '%s' \"${body#*|}\"")
  for be in run native obj; do
    set +e
    ./build/opo $be $SCRATCH/opo_nltrap.opo >$SCRATCH/nltrap.out 2>$SCRATCH/nltrap.err
    nlrc=$?
    set -e
    if [ "$nlrc" != "0" ] && grep -qxF "opossum: $want" $SCRATCH/nltrap.err && ! grep -q after $SCRATCH/nltrap.out; then
      printf "  ok    %s: \`%s\` traps: %s\n" "$be" "${body%%|*}" "${want% at *}"
    else
      printf "  FAIL  %s \`%s\`: rc %s, stderr %s\n" "$be" "${body%%|*}" "$nlrc" "$(tr '\n' ' ' < $SCRATCH/nltrap.err)"; status=1
    fi
  done
done
# a List field runs natively now (see "List and Map fields in a struct");
# what stays E9001 says where: a Map that is not of strings, as the C one is
printf 'profile app\nstruct G {\n  rows: List<i64>\n}\nfunc main(ctx: Context) {\n  var g = G{ rows: List<i64>{} }\n  g.rows.append(1)\n  ctx.io.println(g.rows.len)\n}\n' > $SCRATCH/opo_nlfield.opo
nd_runs "a List field appended to" "1|" $SCRATCH/opo_nlfield.opo run native obj
printf 'profile app\nfunc main(ctx: Context) {\n  var m = Map<string, i64>{}\n  m.put("a", 1)\n  ctx.io.println(m.len)\n}\n' > $SCRATCH/opo_nlmapi.opo
if ./build/opo native $SCRATCH/opo_nlmapi.opo 2>&1 | grep -q "opo_nlmapi.opo:4:5: error\[E9001\].*a Map whose keys or values are not strings"; then
  printf "  ok    native: a Map<string, i64> is a located E9001, as the C one is\n"
else
  printf "  FAIL  native Map<string, i64>: %s\n" "$(./build/opo native $SCRATCH/opo_nlmapi.opo 2>&1 | head -1)"; status=1
fi
# a List or Map passed to a method goes in three registers, as to a function
cat > $SCRATCH/opo_nlmeth.opo <<'NLEOF'
profile app
struct Acc {
  base: i64
  func sum(self, xs: List<i64>, scale: i64) -> i64 {
    var t = self.base
    for x in xs { t += x * scale }
    return t
  }
  func names(self, m: Map<string, string>, k: string) -> string {
    return m.get(k) orelse "none"
  }
  func evens(self, n: i64) -> List<i64> {
    var r = List<i64>{}
    for i in 0..<n { if i % 2 == 0 { r.append(i + self.base) } }
    return r
  }
}
func main(ctx: Context) {
  let a = Acc{ base: 100 }
  var xs = List<i64>{}
  xs.append(1)
  xs.append(2)
  var m = Map<string, string>{}
  m.put("k", "v")
  let e = a.evens(5)
  ctx.io.println(format("{} {} {} {} {}", a.sum(xs, 10), a.names(m, "k"), a.names(m, "q"), e.len, a.sum(a.evens(4), 1)))
}
NLEOF
nlcheck opo_nlmeth.opo "130 v none 3 302|" "a List and a Map passed to methods, a List a method returns"
# `&xs[i]`: a pointer into a List's storage, the index checked (a field of a
# List<S> element, `&ps[i].y`, already was); a signed narrow element and a
# string element are refused as for a slice's
cat > $SCRATCH/opo_nladdr.opo <<'NLEOF'
profile app
func bump(p: *i64) { *p = *p + 1 }
func scale(p: *f64) { *p = *p * 2.0 }
func main(ctx: Context) {
  var xs = List<i64>{}
  xs.append(5)
  xs.append(7)
  bump(&xs[1])
  let q = &xs[0]
  bump(q)
  *q = *q + 100
  var fs = List<f64>{}
  fs.append(1.25)
  scale(&fs[0])
  var bs = List<u8>{}
  bs.append(250)
  let pb = &bs[0]
  *pb = 251
  ctx.io.println(format("{} {} {} {}", xs[0], xs[1], fs[0], bs[0]))
}
NLEOF
nlcheck opo_nladdr.opo "106 8 2.5 251|" "&xs[i] on a List of i64, f64 and u8: written through, passed on"
cat > $SCRATCH/opo_nladdr2.opo <<'NLEOF'
profile app
func main(ctx: Context) {
  var n = List<i64>{}
  n.append(1)
  let r = &n[3]
  ctx.io.println(*r)
}
NLEOF
for be in run native obj; do
  set +e; ./build/opo $be $SCRATCH/opo_nladdr2.opo >/dev/null 2>$SCRATCH/nladdr.err; nlarc=$?; set -e
  if [ "$nlarc" != "0" ] && grep -qxF "opossum: index 3 out of bounds for length 1 at $SCRATCH/opo_nladdr2.opo:5:13" $SCRATCH/nladdr.err; then
    printf "  ok    %s: &xs[3] on a List of one traps with F20's text\n" "$be"
  else
    printf "  FAIL  %s &xs[3]: rc %s, %s\n" "$be" "$nlarc" "$(tr '\n' ' ' < $SCRATCH/nladdr.err)"; status=1
  fi
done

echo
echo "== ctx.fs.readAll, ctx.args.get and enumerate() natively (C, native, obj) =="
# Natively a capability could not be passed on (`run(ctx.fs, ctx.io, p)` was
# "this field/member access"), readAll was "try/catch on a method call", and
# ctx.args and `for (i, x) in xs.enumerate()` were E9001. There is one console
# and one file system, so a capability value is a word nothing reads; readAll
# reads every byte into a fresh string (error 1 when the file cannot be
# opened, as in C); args.get gives argv's own bytes; `opo native` and `opo obj`
# pass their extra arguments on, as `opo run` does. A `catch` block on a call
# handing back a string no longer retains it a second time (it leaked one).
cat > $SCRATCH/opo_ncap.opo <<'NCEOF'
profile app
func load(fs: FileSystem, io: Console, path: string) -> i64 {
  let text = fs.readAll(path) catch (e) {
    io.eprintln(format("cannot read {}: {}", path, e))
    return -1
  }
  var n: i64 = 0
  for (i, line) in text.splitLines().enumerate() {
    io.println(format("{}: {} ({})", i, line, line.len))
    n += 1
  }
  return n
}
func size(path: string, ctx: Context) throws -> i64 {
  let s = try ctx.fs.readAll(path)
  return s.len
}
func main(ctx: Context) {
  let path = ctx.args.get(1) orelse "missing.txt"
  let extra = ctx.args.get(2) orelse "-"
  let none = ctx.args.get(9) orelse "absent"
  ctx.io.println(format("{} {} {}", path, extra, none))
  let before = strLive()
  let n = load(ctx.fs, ctx.io, path)
  ctx.io.println(format("{} lines, {} left", n, strLive() - before))
  ctx.io.println(size(path, ctx) catch -7)
  let ws: [2]string = ["x", "yy"]
  for (k, w) in ws.enumerate() { ctx.io.println(format("{}={}", k, w)) }
}
NCEOF
printf 'alpha\nbeta gamma\r\n\nlast' > $SCRATCH/opo_ncap.txt
ncexp="$SCRATCH/opo_ncap.txt two absent|0: alpha (5)|1: beta gamma (10)|2:  (0)|3: last (4)|4 lines, 4 left|23|0=x|1=yy|"
ncmiss="$SCRATCH/nope.txt - absent|-1 lines, 0 left|-7|0=x|1=yy|"
for be in run native obj; do
  ncg=$(./build/opo $be $SCRATCH/opo_ncap.opo $SCRATCH/opo_ncap.txt two 2>&1 | tr '\n' '|' || true)
  ncm=$(./build/opo $be $SCRATCH/opo_ncap.opo $SCRATCH/nope.txt 2>$SCRATCH/ncap.err | tr '\n' '|' || true)
  if [ "$ncg" = "$ncexp" ] && [ "$ncm" = "$ncmiss" ] &&
     [ "$(cat $SCRATCH/ncap.err)" = "cannot read $SCRATCH/nope.txt: error" ]; then
    printf "  ok    %s: readAll through ctx.fs and a FileSystem parameter, args.get, enumerate, a missing file\n" "$be"
  else
    printf "  FAIL  %s capabilities: '%s' / '%s' / '%s'\n" "$be" "$ncg" "$ncm" "$(cat $SCRATCH/ncap.err)"; status=1
  fi
done
# examples/app/todo.opo now runs natively: a file of TODO/DONE lines, an empty
# one and a missing one, compared with opo run
printf 'TODO: ship it\r\nnoise\n  DONE: write spec  \nTODO:\n' > $SCRATCH/opo_todo_notes.txt
printf 'nothing here\n' > $SCRATCH/opo_todo_empty.txt
tdexp="[ ] L1: ship it|[x] L3: write spec|[ ] L4: ||2 open / 3 total|"
for be in run native obj; do
  tdg=$(./build/opo $be ../examples/app/todo.opo $SCRATCH/opo_todo_notes.txt 2>&1 | tr '\n' '|' || true)
  tde=$(./build/opo $be ../examples/app/todo.opo $SCRATCH/opo_todo_empty.txt 2>&1 || true)
  tdm=$(./build/opo $be ../examples/app/todo.opo $SCRATCH/opo_todo_none.txt 2>&1 || true)
  if [ "$tdg" = "$tdexp" ] && [ "$tde" = "no todos found 🎉" ] &&
     [ "$tdm" = "could not read $SCRATCH/opo_todo_none.txt: error" ]; then
    printf "  ok    %s: examples/app/todo.opo lists, finds none, and reports a missing file\n" "$be"
  else
    printf "  FAIL  %s todo.opo: '%s' / '%s' / '%s'\n" "$be" "$tdg" "$tde" "$tdm"; status=1
  fi
done

echo
echo "== a statement releases the strings it parked, as C's statements do (C, native, obj) =="
# Natively a fresh string read only by its statement (a format() printed, a
# trim() compared, a call's result passed on) waited in its slot until the
# function returned, so strLive() in the middle of a function counted every
# statement's temporaries where C counted none: `println(format(..))` then
# `strLive()` printed 1 natively and 0 in C. Each statement now releases what
# it parked when it ends, as C's opo_str_tmp_end does.
cat > $SCRATCH/opo_stmttmp.opo <<'STEOF'
profile app
error E { Bad }
func f(n: i64) throws -> string {
  if n < 0 { throw error.Bad }
  return format("v{}", n)
}
func id(s: string) -> string { return s }
func main(ctx: Context) {
  let base = strLive()
  ctx.io.println(format("x{}", 1))
  ctx.io.println(strLive() - base)
  let s = "  hello  "
  ctx.io.println(s.trim().toUpper())
  ctx.io.println(id(s.trim()).len + s[1..<4].len)
  ctx.io.println(strLive() - base)
  var k = 0
  while s.trim().len > k { k += 2 }
  for c in s.trim() { k += 1 }
  if s.trim() == "hello" { k += 100 }
  let v = f(2) catch (e) { "bad" }
  let w = f(-1) catch (e) { "bad" }
  ctx.io.println(format("{} {} {}", k, v, w))
  ctx.io.println(strLive() - base)
  var names = List<string>{}
  for i in 0..<3 { names.append(format("n{}", i)) }
  ctx.io.println(names.join("+"))
  ctx.io.println(strLive() - base)
}
STEOF
for be in run native obj; do
  stg=$(./build/opo $be $SCRATCH/opo_stmttmp.opo 2>&1 | tr '\n' '|' || true)
  if [ "$stg" = "x1|0|HELLO|8|0|111 v2 bad|1|n0+n1+n2|4|" ]; then
    printf "  ok    %s: strLive() between statements counts no statement's temporaries\n" "$be"
  else
    printf "  FAIL  %s statement temporaries: %s\n" "$be" "$stg"; status=1
  fi
done
# no use-after-free: the native string, List, Map and capability programs
# above, and this one, under Guard Malloc (it unmaps freed memory)
if [ -f /usr/lib/libgmalloc.dylib ]; then
  gmok=0
  for f in opo_stmttmp opo_strmix opo_strleak opo_nlist opo_nlist2 opo_nlist3 opo_nmap opo_ncap; do
    want=$(./build/opo native $SCRATCH/$f.opo $SCRATCH/opo_ncap.txt two 2>&1 || true)
    if OPO_TMP_PREFIX=$SCRATCH/gm_$f ./build/opo native $SCRATCH/$f.opo >/dev/null 2>&1 &&
       clang -o $SCRATCH/gm_$f.bin $SCRATCH/gm_$f.s >/dev/null 2>&1; then
      got=$(DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib $SCRATCH/gm_$f.bin $SCRATCH/opo_ncap.txt two 2>&1 \
            | grep -v '^GuardMalloc\[' || true)
      if [ "$got" = "$want" ]; then gmok=$((gmok + 1)); else
        printf "  FAIL  native %s under Guard Malloc printed: %s\n" "$f" "$(echo "$got" | tr '\n' ' ')"; status=1; fi
    else
      printf "  FAIL  native %s did not build for Guard Malloc\n" "$f"; status=1
    fi
  done
  if [ "$gmok" = "8" ]; then
    printf "  ok    native: the string, List, Map and capability programs run clean under Guard Malloc\n"
  fi
else
  printf "  --    skipped Guard Malloc (no /usr/lib/libgmalloc.dylib)\n"
fi

echo
echo "== try/catch in a printed position renders its value (C backend) =="
# format("{}", f() catch 0) gave the catch expression no type, so format chose
# %s and handed printf an integer as a pointer: the program died before its
# buffered output was flushed and printed *nothing at all*, exit 1, no
# diagnostic. Same for `try f()`, for f64 results, and for ctx.io.println of
# one. `f() catch null` is an optional and printed the Opt struct's bytes.
cat > $SCRATCH/opo_catchfmt.opo <<'CFEOF'
profile app
func half(x: i64) throws -> i64 {
  if x < 0 { throw error.Neg }
  return x / 2
}
func ratio(x: i64) throws -> f64 {
  if x < 0 { throw error.Neg }
  return 1.5
}
func label(x: i64) throws -> string {
  if x < 0 { throw error.Neg }
  return "ok"
}
func chain(ctx: Context) throws {
  ctx.io.println(format("{} {}", try half(8), try ratio(1)))
}
func main(ctx: Context) {
  ctx.io.println(format("{} {}", half(8) catch 0, half(-1) catch 0))
  ctx.io.println(format("{} {}", ratio(1) catch 0.0, ratio(-1) catch 0.0))
  ctx.io.println(format("{} {}", label(1) catch "no", label(-1) catch "no"))
  ctx.io.println(format("{} {}", "2.5".toFloat() catch 0.0, "x".toFloat() catch 9.5))
  ctx.io.println(format("{} {}", "7".toInt() catch 0, "x".toInt() catch 5))
  ctx.io.println(half(8) catch 0)
  ctx.io.print(format("{}|", ratio(1) catch 0.0))
  ctx.io.println("")
  chain(ctx) catch ctx.io.println("threw")
}
CFEOF
cfexp='4 0
1.5 0
ok no
2.5 9.5
7 5
4
1.5|
4 1.5'
ccf=$(./build/opo run $SCRATCH/opo_catchfmt.opo 2>&1) || true
if [ "$ccf" = "$cfexp" ]; then
  printf "  ok    a catch or try value formats as an int, f64 or string, on both paths\n"
  printf "  ok    ctx.io.println/print of a catch value prints the number, not a pointer\n"
else
  printf '%s\n' "$cfexp" > $SCRATCH/opo_catchfmt.exp
  printf "  FAIL  try/catch formatting differs:\n%s\n" \
    "$(printf '%s\n' "$ccf" | diff $SCRATCH/opo_catchfmt.exp - || true)"; status=1
fi
# printing `catch null` (an optional) is reported, never rendered as bytes
for form in 'ctx.io.println(format("{}", half(8) catch null))' 'ctx.io.println(half(8) catch null)'; do
  printf 'profile app\nfunc half(x: i64) throws -> i64 { return x / 2 }\nfunc main(ctx: Context) {\n  %s\n}\n' "$form" \
    > $SCRATCH/opo_catchnull.opo
  ocn=0; ./build/opo run $SCRATCH/opo_catchnull.opo >$SCRATCH/catchnull.txt 2>&1 || ocn=$?
  if [ "$ocn" -ne 0 ] && grep -q "opo_catchnull.opo:4:[0-9]*: error\[E9001\].*printing an optional" $SCRATCH/catchnull.txt; then
    printf "  ok    printing an optional (catch null) is E9001 at the catch\n"
  else
    printf "  FAIL  catch null in a printed position: rc=%s %s\n" "$ocn" "$(tr '\n' ' ' < $SCRATCH/catchnull.txt)"; status=1
  fi
done

echo
echo "== native throw/catch: error codes, f64 and string results =="
# Four native silent wrong answers, all invisible without comparing to the C
# backend: (a) `throw error.X` for a variant that was never listed in an
# `error { }` set got code 0, and 0 means success, so the throw returned
# normally and the caller's catch handler never ran; (b) a throwing function
# returning f64 passed its value in x1 as if it were an integer — catch yielded
# 0 or garbage; (c) a string result printed as the pointer's integer value;
# (d) a throwing function with no return value that fell off the end left x0
# alone, so a caller's `catch` fired after a call that never threw.
cat > $SCRATCH/opo_nthrow.opo <<'NTEOF'
profile app
error Fail { Bad, Worse }
func half(x: i64) throws -> i64 {
  if x < 0 { throw error.Bad }
  return x / 2
}
func ratio(x: i64) throws -> f64 {
  if x < 0 { throw error.Odd }
  return f64(x) / 4.0
}
func ok(x: i64) throws -> bool {
  if x < 0 { throw error.Worse }
  return x > 2
}
func name(x: i64) throws -> string {
  if x < 0 { throw error.Odd }
  return "yes"
}
func chain(x: i64) throws -> f64 {
  let r = try ratio(x)
  return r + 1.0
}
func tell(ctx: Context, x: i64) {
  let v = ratio(x) catch (e) {
    ctx.io.println(format("caught {}", e))
    return
  }
  ctx.io.println(format("v {}", v))
}
func step(ctx: Context) throws { ctx.io.print("s") }
func main(ctx: Context) {
  ctx.io.println(format("{} {} {}", half(9) catch 0, half(-1) catch 0, ok(9) catch false))
  ctx.io.println(format("{} {} {}", ok(1) catch true, ratio(9) catch 0.5, ratio(-1) catch 0.5))
  ctx.io.println(format("{} {}", chain(8) catch 0.5, chain(-2) catch 0.5))
  ctx.io.println(format("{} {}", name(1) catch "no", name(-1) catch "no"))
  tell(ctx, 6)
  tell(ctx, -3)
  step(ctx) catch ctx.io.println("ERR")
  ctx.io.println("|end")
}
NTEOF
ntexp='4 0 true
false 2.25 0.5
3 0.5
yes no
v 1.5
caught Odd
s|end'
cnt=$(./build/opo run $SCRATCH/opo_nthrow.opo 2>&1) || true
nnt=$(./build/opo native $SCRATCH/opo_nthrow.opo 2>&1) || true
if [ "$cnt" = "$ntexp" ]; then
  printf "  ok    throw/catch over i64, f64, bool and string results (C backend)\n"
else
  printf '%s\n' "$ntexp" > $SCRATCH/opo_nthrow.exp
  printf "  FAIL  C throw/catch differs:\n%s\n" "$(printf '%s\n' "$cnt" | diff $SCRATCH/opo_nthrow.exp - || true)"; status=1
fi
if [ "$nnt" = "$ntexp" ]; then
  printf "  ok    native matches it: undeclared variants get a code, f64 in d0, no phantom error\n"
else
  printf '%s\n' "$ntexp" > $SCRATCH/opo_nthrow.exp
  printf "  FAIL  native throw/catch differs:\n%s\n" "$(printf '%s\n' "$nnt" | diff $SCRATCH/opo_nthrow.exp - || true)"; status=1
fi
# the two wrong behaviours, isolated: an undeclared variant must reach its
# handler, and a void throws that returns normally must not
printf 'profile app\nfunc f() throws -> i64 { throw error.Nope }\nfunc g(ctx: Context) throws { ctx.io.print("ran ") }\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", f() catch 7))\n  g(ctx) catch ctx.io.print("PHANTOM ")\n  ctx.io.println("done")\n}\n' \
  > $SCRATCH/opo_nthrow2.opo
cn2=$(./build/opo run $SCRATCH/opo_nthrow2.opo 2>&1) || true
nn2=$(./build/opo native $SCRATCH/opo_nthrow2.opo 2>&1) || true
n2exp='7
ran done'
if [ "$cn2" = "$n2exp" ] && [ "$nn2" = "$n2exp" ]; then
  printf "  ok    an undeclared error variant reaches its catch; a successful void throws does not\n"
else
  printf "  FAIL  undeclared throw / void throws: C=[%s] native=[%s]\n" \
    "$(printf '%s' "$cn2" | tr '\n' '|')" "$(printf '%s' "$nn2" | tr '\n' '|')"; status=1
fi

echo
echo "== a NUL escape in a string literal is rejected, not silently truncating =="
# "a\u{0}b".len was 1 and "a\0b".len was 1 in both backends: a string is a
# NUL-terminated byte buffer, so everything from the NUL on disappeared without
# a word — split, indexOf and the rest then worked on "a". The escape is now a
# lexer error; '\0' and '\u{0}' are still fine in a char literal, where the
# value is the byte 0, and a raw """ block keeps its backslash-zero as two
# characters.
cat > $SCRATCH/opo_nul.opo <<'NULEOF'
profile app
func main(ctx: Context) {
  ctx.io.println(format("{} {} {}", i64('\0'), i64('\u{0}'), '\0' == '\u{0}'))
  let raw = """
a\0b
"""
  ctx.io.println(format("{}", raw.len))
}
NULEOF
nulexp='0 0 true
5'
cnul=$(./build/opo run $SCRATCH/opo_nul.opo 2>&1) || true
nnul=$(./build/opo native $SCRATCH/opo_nul.opo 2>&1) || true
if [ "$cnul" = "$nulexp" ] && [ "$nnul" = "$nulexp" ]; then
  printf "  ok    '\\\\0' and '\\\\u{0}' are the byte 0 in a char literal; a raw block keeps them literal\n"
else
  printf "  FAIL  NUL in char/raw literals: C=[%s] native=[%s]\n" \
    "$(printf '%s' "$cnul" | tr '\n' '|')" "$(printf '%s' "$nnul" | tr '\n' '|')"; status=1
fi
for lit in '"a\u{0}b"' '"a\0b"' '"\0"'; do
  printf 'profile app\nfunc main(ctx: Context) {\n  let x = %s\n  ctx.io.println("ran")\n}\n' "$lit" \
    > $SCRATCH/opo_nulbad.opo
  ncr=0; ./build/opo run $SCRATCH/opo_nulbad.opo >$SCRATCH/nulb_c.txt 2>&1 || ncr=$?
  nnr=0; ./build/opo native $SCRATCH/opo_nulbad.opo >$SCRATCH/nulb_n.txt 2>&1 || nnr=$?
  if [ "$ncr" -ne 0 ] && [ "$nnr" -ne 0 ] \
     && grep -q "opo_nulbad.opo:3:1[0-9]: error\[E0101\].*NUL escape" $SCRATCH/nulb_c.txt \
     && grep -q "error\[E0101\].*NUL escape" $SCRATCH/nulb_n.txt \
     && ! grep -q ran $SCRATCH/nulb_c.txt $SCRATCH/nulb_n.txt; then
    printf "  ok    %s is rejected with E0101 at the escape\n" "$lit"
  else
    printf "  FAIL  %s: C rc=%s (%s) native rc=%s\n" "$lit" "$ncr" "$(tr '\n' ' ' < $SCRATCH/nulb_c.txt)" "$nnr"; status=1
  fi
done

echo
echo "== printing a value: enums render, aggregates are refused (both backends) =="
# format("{}", someEnum) printed "(null)" in the C backend (the variant's integer
# handed to %s) while the native backend printed the number; format("{}", aStruct)
# crashed the C program before its output was flushed — no output, exit 1, no
# diagnostic — while native printed the struct's first field; a slice printed
# nothing (C) or its address (native). An enum value now renders as its backing
# integer in both, and an aggregate is error[E9001] at the argument.
cat > $SCRATCH/opo_prval.opo <<'PVEOF'
profile app
enum Color { red, green, blue }
enum Reg: u32 {
  ctrl = 0x10
  data = 0x20
}
struct P { x: i64 }
func main(ctx: Context) {
  let c = Color.green
  let p = P{ x: 5 }
  let xs: []i64 = [1, 2]
  ctx.io.println(format("{} {} {} {}", c, Color.blue, Reg.data, Color.red))
  ctx.io.println(format("{} {} {}", p.x, xs[1], xs.len))
  ctx.io.println(c)
}
PVEOF
pvexp='1 2 32 0
5 2 2
1'
cpv=$(./build/opo run $SCRATCH/opo_prval.opo 2>&1) || true
npv=$(./build/opo native $SCRATCH/opo_prval.opo 2>&1) || true
if [ "$cpv" = "$pvexp" ] && [ "$npv" = "$pvexp" ]; then
  printf "  ok    an enum value prints as its backing integer, in both backends\n"
else
  printf "  FAIL  enum printing: C=[%s] native=[%s]\n" \
    "$(printf '%s' "$cpv" | tr '\n' '|')" "$(printf '%s' "$npv" | tr '\n' '|')"; status=1
fi
pvbad=0
for form in 'ctx.io.println(format("{}", p))' 'ctx.io.println(format("{}", xs))' \
            'ctx.io.println(p)' 'ctx.io.println(xs)' 'ctx.io.print(format("{} {}", 1, p))'; do
  printf 'profile app\nstruct P { x: i64 }\nfunc main(ctx: Context) {\n  let p = P{ x: 5 }\n  let xs: []i64 = [1, 2]\n  %s\n}\n' "$form" \
    > $SCRATCH/opo_prbad.opo
  pcr=0; ./build/opo run $SCRATCH/opo_prbad.opo >$SCRATCH/prbad_c.txt 2>&1 || pcr=$?
  pnr=0; ./build/opo native $SCRATCH/opo_prbad.opo >$SCRATCH/prbad_n.txt 2>&1 || pnr=$?
  if [ "$pcr" -ne 0 ] && [ "$pnr" -ne 0 ] \
     && grep -q "opo_prbad.opo:6:[0-9]*: error\[E9001\]: .*printing a \(struct value\|slice or collection\)" $SCRATCH/prbad_c.txt \
     && grep -q "error\[E9001\]: .*printing a \(struct value\|slice or collection\)" $SCRATCH/prbad_n.txt; then
    pvbad=$((pvbad + 1))
  else
    printf "  FAIL  %s: C rc=%s (%s) native rc=%s (%s)\n" "$form" "$pcr" \
      "$(tr '\n' ' ' < $SCRATCH/prbad_c.txt)" "$pnr" "$(tr '\n' ' ' < $SCRATCH/prbad_n.txt)"; status=1
  fi
done
if [ "$pvbad" = "5" ]; then
  printf "  ok    printing a struct or a slice is E9001 with a location in both backends\n"
fi

echo
echo "== F28: the self-hosted backend reports what it cannot lower (E9001) =="
# Every probe below used to COMPILE AND RUN under selfhost/codegen_arm.opo, quietly
# giving the wrong answer: a pointer deref dropped the store (x 41 0 where the C
# backend prints x 42 42), a `union` and a generic function vanished leaving a
# program that printed nothing and exited 0, a module-level `var` mutated by a
# function read back 0, a non-exhaustive enum switch fell out of the bottom having
# emitted nothing, and a call to a function defined nowhere became an unresolved
# `bl _name` at link time. Each must now produce file:line:col + error[E9001] on
# stderr, exit non-zero, and write NOT ONE BYTE of assembly to stdout.
f28_rejects() {   # $1 = probe name, $2 = fragment the diagnostic must contain
  set +e
  ./build/opo run selfhost/codegen_arm.opo "$SCRATCH/f28_$1.opo" \
      > "$SCRATCH/f28_$1.s" 2> "$SCRATCH/f28_$1.err"
  f28rc=$?
  set -e
  if [ "$f28rc" = "0" ]; then
    printf "  FAIL  self-hosted backend accepted the %s probe (exit 0)\n" "$1"; status=1
  elif [ -s "$SCRATCH/f28_$1.s" ]; then
    printf "  FAIL  self-hosted backend wrote assembly for the %s probe\n" "$1"; status=1
  elif ! grep -qE "f28_$1\.opo:[0-9]+:[0-9]+: error\[E9001\]: self-hosted backend does not support " \
          "$SCRATCH/f28_$1.err"; then
    printf "  FAIL  %s probe: no file:line:col E9001 (%s)\n" "$1" \
           "$(tr '\n' ' ' < "$SCRATCH/f28_$1.err")"; status=1
  elif ! grep -qF "$2" "$SCRATCH/f28_$1.err"; then
    printf "  FAIL  %s probe: diagnostic never mentions '%s' (%s)\n" "$1" "$2" \
           "$(tr '\n' ' ' < "$SCRATCH/f28_$1.err")"; status=1
  else
    printf "  ok    self-hosted aarch64 rejects %s loudly and emits nothing\n" "$1"
  fi
}

# 1. a pointer parameter written through — the C backend is the oracle
cat > $SCRATCH/f28_deref.opo <<'PROG'
profile app
func bump(p: *i64) { *p = *p + 1 }
func main(ctx: Context) {
  var x: i64 = 41
  bump(&x)
  ctx.io.println(format("x {} {}", x, x))
}
PROG
f28_rejects deref 'in expression position'
cbump=$(./build/opo run $SCRATCH/f28_deref.opo 2>/dev/null | tr '\n' ' ')
if [ "$cbump" = "x 42 42 " ]; then
  printf "  ok    C backend (the reference) still writes through the pointer: x 42 42\n"
else
  printf "  FAIL  C backend pointer write gave '%s', want 'x 42 42 '\n" "$cbump"; status=1
fi

# 2. an untagged union declaration
cat > $SCRATCH/f28_union.opo <<'PROG'
profile app
union Word {
  u: u32
  bytes: [4]byte
}
func run() -> i32 { return 7 }
PROG
f28_rejects union 'top-level `union` declaration'

# 3. a generic function
cat > $SCRATCH/f28_generic.opo <<'PROG'
profile app
func unwrap<T>(b: Box<T>) -> T { return b.get() }
func main(ctx: Context) {
  ctx.io.println(format("v {}", unwrap(Box.new(7))))
}
PROG
f28_rejects generic 'generic function `unwrap`'

# 4. a module-level var mutated by a function (it used to read back 0)
cat > $SCRATCH/f28_global.opo <<'PROG'
profile app
var counter: i64 = 0
func bump() { counter = counter + 1 }
func main(ctx: Context) {
  bump()
  bump()
  ctx.io.println(format("counter {}", counter))
}
PROG
f28_rejects global 'top-level `var` declaration'
# the declaration, the assignment and every read are all named, not just the first
gsites=$(grep -c 'error\[E9001\]' $SCRATCH/f28_global.err || true)
if [ "$gsites" -ge 3 ]; then
  printf "  ok    every use of the module-level var is named (%s diagnostics)\n" "$gsites"
else
  printf "  FAIL  module-level var produced only %s diagnostics\n" "$gsites"; status=1
fi

# 5. an enum switch missing an arm, with no else
cat > $SCRATCH/f28_exh.opo <<'PROG'
profile app
enum Color { red, green, blue }
func nameOf(c: Color) -> string {
  return switch c {
    Color.red => "red"
    Color.green => "green"
  }
}
func main(ctx: Context) {
  ctx.io.println(nameOf(Color.blue))
}
PROG
f28_rejects exh 'matches 2 of its 3 variants'

# 6. a call to a function defined nowhere (it used to be a link error)
cat > $SCRATCH/f28_nofn.opo <<'PROG'
profile app
func main(ctx: Context) {
  ctx.io.println(format("v {}", mystery(1)))
}
PROG
f28_rejects nofn 'defined nowhere'

# 7. …and a method that no struct declares
cat > $SCRATCH/f28_nometh.opo <<'PROG'
profile app
struct Pt { x: i64, y: i64 }
func main(ctx: Context) {
  var q = Pt{ x: 1, y: 2 }
  ctx.io.println(format("d {}", q.distance()))
}
PROG
f28_rejects nometh 'defined nowhere'

# 8. a field the struct does not declare (it used to store at offset -8)
cat > $SCRATCH/f28_nofield.opo <<'PROG'
profile app
struct Pt { x: i64, y: i64 }
func main(ctx: Context) {
  var q = Pt{ x: 1, y: 2 }
  q.z = 9
  ctx.io.println(format("z {}", q.z))
}
PROG
f28_rejects nofield 'struct `Pt` does not declare'

# The diagnostics themselves need eprintln, which the backend now lowers: a
# program that writes to stderr must keep stdout clean under BOTH backends.
cat > $SCRATCH/f28_eprint.opo <<'PROG'
profile app
func main(ctx: Context) {
  println("to stdout")
  eprint("diag ")
  eprintln("on stderr")
}
PROG
./build/opo run selfhost/codegen_arm.opo $SCRATCH/f28_eprint.opo > $SCRATCH/f28_eprint.s 2>/dev/null || true
if clang $SCRATCH/f28_eprint.s -o $SCRATCH/f28_eprint_bin 2>/dev/null; then
  set +e
  $SCRATCH/f28_eprint_bin > $SCRATCH/f28_eprint.out 2> $SCRATCH/f28_eprint.errout
  set -e
  eo=$(tr '\n' ' ' < $SCRATCH/f28_eprint.out)
  ee=$(tr '\n' ' ' < $SCRATCH/f28_eprint.errout)
  co=$(./build/opo run $SCRATCH/f28_eprint.opo 2>/dev/null | tr '\n' ' ')
  ce=$(./build/opo run $SCRATCH/f28_eprint.opo 2>&1 >/dev/null | tr '\n' ' ')
  if [ "$eo" = "to stdout " ] && [ "$ee" = "diag on stderr " ] && [ "$eo" = "$co" ] && [ "$ee" = "$ce" ]; then
    printf "  ok    self-hosted aarch64 eprint/eprintln go to stderr, stdout matches the C backend\n"
  else
    printf "  FAIL  self-hosted eprintln: out '%s' err '%s' (C: out '%s' err '%s')\n" "$eo" "$ee" "$co" "$ce"; status=1
  fi
else
  printf "  FAIL  self-hosted eprintln program did not assemble\n"; status=1
fi

# A `throws` main that throws must exit non-zero natively too — that is how the
# backend's own driver reports E9001 when it compiles itself.
cat > $SCRATCH/f28_throwmain.opo <<'PROG'
profile app
error Boom { bad }
func main(ctx: Context) throws {
  eprintln("about to throw")
  throw error.bad
}
PROG
./build/opo run selfhost/codegen_arm.opo $SCRATCH/f28_throwmain.opo > $SCRATCH/f28_tm.s 2>/dev/null || true
if clang $SCRATCH/f28_tm.s -o $SCRATCH/f28_tm_bin 2>/dev/null; then
  set +e
  $SCRATCH/f28_tm_bin > $SCRATCH/f28_tm.out 2> $SCRATCH/f28_tm.err
  tmrc=$?
  ./build/opo run $SCRATCH/f28_throwmain.opo >/dev/null 2>&1
  ctmrc=$?
  set -e
  if [ "$tmrc" != "0" ] && [ "$ctmrc" != "0" ] && ! [ -s $SCRATCH/f28_tm.out ] && \
     grep -q "about to throw" $SCRATCH/f28_tm.err; then
    printf "  ok    a throwing main exits non-zero under both backends (native %s, C %s)\n" "$tmrc" "$ctmrc"
  else
    printf "  FAIL  throwing main: native rc %s, C rc %s, stdout '%s'\n" "$tmrc" "$ctmrc" "$(cat $SCRATCH/f28_tm.out)"; status=1
  fi
else
  printf "  FAIL  self-hosted throwing-main program did not assemble\n"; status=1
fi

# A supported program must still sail through unchanged — the verifier is a gate,
# not a wall: this exercises every construct the checks above reject a cousin of.
cat > $SCRATCH/f28_good.opo <<'PROG'
profile app
enum Shape { dot, line, box }
struct Pt { x: i64, y: i64 }
func nameOf(s: Shape) -> string {
  return switch s {
    Shape.dot => "dot"
    Shape.line => "line"
    Shape.box => "box"
  }
}
func sum(xs: List<i64>) -> i64 {
  var t: i64 = 0
  for v in xs { t += v }
  return t
}
func main(ctx: Context) {
  var q = Pt{ x: 3, y: 4 }
  q.y = q.y + 1
  var xs = List<i64>{}
  xs.append(10)
  xs.append(32)
  ctx.io.println(format("{} {} {} {}", nameOf(Shape.box), q.x, q.y, sum(xs)))
}
PROG
./build/opo run selfhost/codegen_arm.opo $SCRATCH/f28_good.opo > $SCRATCH/f28_good.s 2>$SCRATCH/f28_good.err || true
if clang $SCRATCH/f28_good.s -o $SCRATCH/f28_good_bin 2>/dev/null; then
  gotg=$($SCRATCH/f28_good_bin 2>&1 | tr '\n' ' ')
  wantg=$(./build/opo run $SCRATCH/f28_good.opo 2>/dev/null | tr '\n' ' ')
  if [ "$gotg" = "box 3 5 42 " ] && [ "$gotg" = "$wantg" ]; then
    printf "  ok    a fully supported program still compiles and runs: %s\n" "$gotg"
  else
    printf "  FAIL  supported program gave '%s' (C backend: '%s'), want 'box 3 5 42 '\n" "$gotg" "$wantg"; status=1
  fi
else
  printf "  FAIL  supported program did not assemble (%s)\n" "$(tr '\n' ' ' < $SCRATCH/f28_good.err)"; status=1
fi

echo
echo "== F26: field defaults in every literal position (examples/defaults.opo) =="
# the example documents §9 and keeps the syntax inside the fmt round-trip check
dfex="bold 12 1.5 true|main 3 plain 8 true|[] 0 1.5|"
dfe=$(./build/opo run ../examples/defaults.opo 2>&1 | tr '\n' '|' || true)
if [ "$dfe" = "$dfex" ]; then
  printf "  ok    defaults.opo runs (defaults, a nested struct's defaults, zero-init)\n"
else
  printf "  FAIL  defaults.opo printed: %s\n" "$dfe"; status=1
fi
nd_runs "examples/defaults.opo" "$dfex" ../examples/defaults.opo native obj
# a default may itself be a struct literal, and it is completed in turn; named
# fields may come in any order; and a literal keeps working in a loop body, a
# generic instantiation and a returned value
cat > $SCRATCH/opo_fdef_pos.opo <<'FPEOF'
profile app
struct Rect {
  width: f64 = 1.0
  height: f64 = 2.0
  tag: i64 = 7
}
struct Frame {
  inner: Rect = Rect{ width: 5.0 }
  depth: i64 = 3
}
struct Deep {
  f: Frame
  n: i64 = 9
}
struct Pair<T> {
  v: T
  n: i64 = 42
}
func mk() -> Frame { return Frame{ depth: 8 } }
func main(ctx: Context) {
  let a = Rect{ height: 10.0, width: 20.0 }
  ctx.io.println(format("reversed {} {} {}", a.width, a.height, a.tag))
  let d = Deep{}
  ctx.io.println(format("deep {} {} {} {}", d.f.inner.width, d.f.inner.height, d.f.depth, d.n))
  let b = Pair<Rect>{ v: Rect{ tag: 3 } }
  ctx.io.println(format("gen {} {} {}", b.v.width, b.v.tag, b.n))
  var xs = List<Rect>{}
  for i in 0..<3 {
    xs.append(Rect{ tag: i })
  }
  ctx.io.println(format("loop {} {} {}", xs.len, xs[2].tag, xs[2].height))
  let r = mk()
  ctx.io.println(format("ret {} {} {}", r.inner.width, r.inner.height, r.depth))
}
FPEOF
fpexp="reversed 20 10 7|deep 5 2 3 9|gen 1 3 42|loop 3 2 2|ret 5 2 8|"
fpc=$(./build/opo run $SCRATCH/opo_fdef_pos.opo 2>&1 | tr '\n' '|' || true)
if [ "$fpc" = "$fpexp" ]; then
  printf "  ok    C: a struct-literal default is filled in turn; named fields in any order\n"
else
  printf "  FAIL  C field-default positions printed: %s\n" "$fpc"; status=1
fi
fdef_native_loud "a struct-literal default" "$fpexp" $SCRATCH/opo_fdef_pos.opo

echo
echo "== native: a struct field may be a struct, and a struct is copied whole =="
# Every field was one word natively, so a nested struct had no storage of its
# own: reading \`b.lo.x\` was E9001, and so were \`let c = b\`, a struct literal
# as an argument and \`p.n += 1\`. Worse, \`s = r\` between two struct locals
# copied one word: \`s.y\` kept its old value with no diagnostic. A struct is
# now laid out in words (a nested struct inline), a copy copies every word and
# retains the strings it now holds, and a struct parameter is the caller's
# value, copied in on entry.
cat > $SCRATCH/opo_nd_nest.opo <<'PROG'
profile app
struct V {
  x: f64
  y: f64
}
struct Cnt {
  n: i64
  label: string = "c"
  func bump(self: *Cnt, k: i64) {
    self.n = self.n + k
  }
  func show(self) -> string {
    return format("{}={}", self.label, self.n)
  }
}
struct Bx {
  lo: V
  hi: V
  name: string
  tag: u8
  c: Cnt
}
struct Wide {
  a: i64
  b: i64
  c: i64
  d: i64
  e: i64
  f: i64
  g: i64
  h: i64
  i: i64
  s: string
}
func width(b: Bx) -> f64 {
  return b.hi.x - b.lo.x
}
func sum(w: Wide) -> i64 {
  return w.a + w.b + w.c + w.d + w.e + w.f + w.g + w.h + w.i
}
func main(ctx: Context) {
  var b = Bx{ lo: V{ x: 1.0, y: 2.0 }, hi: V{ x: 4.5, y: 6.0 }, name: format("b{}", 1), tag: 200, c: Cnt{ n: 1 } }
  ctx.io.println(format("{} {} {} {} {}", b.lo.x, b.hi.y, b.name, b.tag, b.c.label))
  let c = b
  b.lo.x = 3.0
  b.hi = V{ x: -1.0, y: -2.0 }
  b.c.bump(5)
  b.tag += 50
  b.lo.y *= 2.5
  ctx.io.println(format("{} {} {} {} {}", c.lo.x, b.lo.x, width(c), width(b), b.lo.y))
  ctx.io.println(format("{} {} {}", b.c.show(), c.c.show(), b.tag))
  var z: Bx
  ctx.io.println(format("[{}] {} [{}] {}", z.name, z.hi.y, z.c.label, z.c.n))
  z = c
  z.name = "zed"
  ctx.io.println(format("{} {} {}", z.name, c.name, width(z)))
  b = Bx{ lo: b.hi, hi: b.lo, name: b.name, tag: 1, c: b.c }
  ctx.io.println(format("{} {} {} {}", b.lo.x, b.hi.x, b.name, b.c.show()))
  ctx.io.println(width(Bx{ lo: V{ x: 0.5, y: 0.0 }, hi: V{ x: 10.0, y: 0.0 }, name: "lit", tag: 3, c: Cnt{ n: 0 } }))
  ctx.io.println(Cnt{ n: 3, label: "lit" }.show())
  var w = Wide{ a: 1, b: 2, c: 3, d: 4, e: 5, f: 6, g: 7, h: 8, i: 9, s: "wide" }
  let w2 = w
  w.i = 90
  ctx.io.println(format("{} {} {}", sum(w), sum(w2), w2.s))
}
PROG
ndnest="1 6 b1 200 c|1 3 3.5 -4 5|c=6 c=1 250|[] 0 [c] 0|zed b1 3.5|-1 3 b1 c=6|9.5|lit=3|126 45 wide|"
nd_runs "nested struct fields, copies, a literal as an argument and a receiver" "$ndnest" $SCRATCH/opo_nd_nest.opo run native obj
# the old silent copy: only the first word moved
printf 'struct P {\n  x: i64\n  y: i64\n}\nfunc main(ctx: Context) {\n  let r = P{ x: 7, y: 2 }\n  var s = P{ x: 0, y: 0 }\n  s = r\n  ctx.io.println(s.x * 10 + s.y)\n}\n' > $SCRATCH/opo_nd_copy.opo
nd_runs "assigning a struct copies every field" "72|" $SCRATCH/opo_nd_copy.opo run native obj
# ARC: the strings nested structs hold, copy, replace and drop all go away
sed -e 's/^func main(ctx: Context) {/func body(ctx: Context) {/' $SCRATCH/opo_nd_nest.opo > $SCRATCH/opo_nd_narc.opo
printf 'func main(ctx: Context) {\n  let s0 = strLive()\n  body(ctx)\n  ctx.io.println(strLive() - s0)\n}\n' >> $SCRATCH/opo_nd_narc.opo
nd_runs "no string a nested struct held outlives it" "${ndnest}0|" $SCRATCH/opo_nd_narc.opo run native
# a 25th method's result kept its class: an f64 one printed as an integer
{ echo "struct S {"; echo "  v: f64"; i=1; while [ $i -le 24 ]; do echo "  func m$i(self) -> i64 { return $i }"; i=$((i + 1)); done
  echo "  func last(self) -> f64 { return self.v * 2.0 }"; echo "}"
  echo "func main(ctx: Context) {"; echo "  ctx.io.println(S{ v: 1.25 }.last())"; echo "}"; } > $SCRATCH/opo_nd_meth.opo
nd_runs "a struct's 25th method returns its f64" "2.5|" $SCRATCH/opo_nd_meth.opo run native
# bare metal: nested structs and a copy, no heap
printf 'profile core\nstruct V {\n  x: i64\n  y: i64\n}\nstruct R {\n  lo: V\n  hi: V\n}\nfunc area(r: R) -> i64 {\n  return (r.hi.x - r.lo.x) * (r.hi.y - r.lo.y)\n}\nfunc main() {\n  var r = R{ lo: V{ x: 1, y: 2 }, hi: V{ x: 4, y: 6 } }\n  let c = r\n  r.hi = V{ x: 10, y: 10 }\n  r.lo.x += 2\n  println(area(r))\n  println(area(c))\n}\n' > $SCRATCH/opo_nd_bare.opo
nd_runs "nested structs on a core profile" "56|12|" $SCRATCH/opo_nd_bare.opo run native obj
nd_elf "nested structs and a copy" "56|12|" $SCRATCH/opo_nd_bare.opo

echo
echo "== F26: what a field default may be, and fmt keeps it =="
# a default is a constant expression: a literal (including a negative or hex
# one), an operator over constants, a conversion, an enum case, a top-level
# const, an array or struct literal, an empty List/Map, or `null`. Anything
# else is error[E0043] (checked above). codegen reads the AST, so every shape
# also has to survive `opo fmt` — the example files alone do not cover them.
cat > $SCRATCH/opo_fdef_shapes.opo <<'FSEOF'
profile app

enum Color { red, green, blue }

const SCALE: f64 = 2
const NAME = "cfg"

struct Cfg {
  neg: i64 = -5
  on: bool = !false
  color: Color = Color.blue
  ratio: f64 = SCALE / 4
  title: string = NAME
  quoted: string = "a\tb\"c"
  cells: [3]i64 = [1, 2, 3]
  inner: Inner = Inner{ k: 4 }
  items: List<i64> = List<i64>{}
  wide: u64 = 0xFF_FF
  conv: f32 = f32(2)
  maybe: i64? = null
  set: i64? = 8
}

struct Inner {
  k: i64 = 1
}

func main(ctx: Context) {
  let c = Cfg{}
  ctx.io.println(format("{} {} {} {} {} {}", c.neg, c.on, c.ratio, c.title, c.wide, c.conv))
  ctx.io.println(format("{} {} {} {}", c.inner.k, c.items.len, c.maybe orelse 0, c.set orelse 0))
}
FSEOF
fsexp="-5 true 0.5 cfg 65535 2|4 0 0 8|"
fs=$(./build/opo run $SCRATCH/opo_fdef_shapes.opo 2>&1 | tr '\n' '|' || true)
if [ "$fs" = "$fsexp" ]; then
  printf "  ok    C: negative, hex, enum-case, const, conversion, array, struct, empty-List and null defaults\n"
else
  printf "  FAIL  C default shapes printed: %s\n" "$fs"; status=1
fi
./build/opo fmt $SCRATCH/opo_fdef_shapes.opo > $SCRATCH/fs1.opo 2>/dev/null
./build/opo fmt $SCRATCH/fs1.opo > $SCRATCH/fs2.opo 2>/dev/null
./build/opo ast $SCRATCH/opo_fdef_shapes.opo > $SCRATCH/fsa0 2>/dev/null
./build/opo ast $SCRATCH/fs1.opo > $SCRATCH/fsa1 2>/dev/null
fsad=$(diff $SCRATCH/fsa0 $SCRATCH/fsa1 | grep -c '^[<>]' || true)
if diff -q $SCRATCH/fs1.opo $SCRATCH/fs2.opo >/dev/null 2>&1 && [ "$fsad" = "0" ]; then
  printf "  ok    fmt: every default shape round-trips with an unchanged AST\n"
else
  printf "  FAIL  fmt changed the defaults (ast diff %s lines)\n" "$fsad"; status=1
fi
# and the same rules hold under `profile core` and inside a `test` block
cat > $SCRATCH/opo_fdef_core.opo <<'FSEOF'
profile core

struct Reg {
  base: usize = 0x0900_0000
  shift: u32 = 3
  label: string = "uart"
}

func value(r: Reg) -> usize { return r.base + usize(r.shift) }

test "field defaults under profile core" {
  let r = Reg{}
  assert(r.base == 0x0900_0000)
  assert(value(r) == 0x0900_0003)
  assert(r.label == "uart")
  let s = Reg{ shift: 1 }
  assert(value(s) == 0x0900_0001)
}
FSEOF
if ./build/opo test $SCRATCH/opo_fdef_core.opo 2>&1 | grep -q "all 1 tests passed"; then
  printf "  ok    defaults apply under \`profile core\` and inside a \`test\` block\n"
else
  printf "  FAIL  core-profile defaults: %s\n" "$(./build/opo test $SCRATCH/opo_fdef_core.opo 2>&1 | tr '\n' ' ' | head -c 160)"; status=1
fi

echo
echo "== C type definitions come out in dependency order =="
# structs were emitted after tagged unions and before the Opt_<T> typedefs, so
# `one(r: Rect)` emitted `struct { Rect f0; }` before Rect existed and a field
# `inner: Rect?` emitted `Opt_Rect inner;` before Opt_Rect existed: both failed
# in clang with no opossum diagnostic. (fdef_native_loud: correct, or E9001.)
cat > $SCRATCH/opo_tord_pay.opo <<'TOEOF'
profile app
struct Rect {
  width: f64 = 1.0
  height: f64 = 2.0
}
enum Shape { nothing, one(r: Rect) }
func widthOf(g: Shape) -> f64 {
  return switch g {
    nothing => 0.0
    one(r)  => r.width + r.height
  }
}
func main(ctx: Context) {
  ctx.io.println(format("{} {}", widthOf(Shape.one(r: Rect{ width: 4.0 })), widthOf(Shape.nothing)))
}
TOEOF
topay=$(./build/opo run $SCRATCH/opo_tord_pay.opo 2>&1 | tr '\n' '|' || true)
if [ "$topay" = "6 0|" ]; then
  printf "  ok    C: a tagged-union variant can carry a struct payload (defaults filled)\n"
else
  printf "  FAIL  C struct payload printed: %s\n" "$topay"; status=1
fi
fdef_native_loud "a struct payload in a tagged union" "6 0|" $SCRATCH/opo_tord_pay.opo
cat > $SCRATCH/opo_tord_opt.opo <<'TOEOF'
profile app
struct Rect {
  width: f64 = 1.0
  height: f64 = 2.0
}
struct Holder {
  inner: Rect?
  n: i64 = 5
}
func main(ctx: Context) {
  let h = Holder{}
  let r = h.inner orelse Rect{ width: 9.0 }
  ctx.io.println(format("{} {} {}", r.width, r.height, h.n))
}
TOEOF
toopt=$(./build/opo run $SCRATCH/opo_tord_opt.opo 2>&1 | tr '\n' '|' || true)
if [ "$toopt" = "9 2 5|" ]; then
  printf "  ok    C: a struct may hold an optional struct field (null by default)\n"
else
  printf "  FAIL  C optional struct field printed: %s\n" "$toopt"; status=1
fi
fdef_native_loud "an optional struct field" "9 2 5|" $SCRATCH/opo_tord_opt.opo
# a type that contains itself by value has no size — say so, don't emit bad C
cat > $SCRATCH/opo_tord_cyc.opo <<'TOEOF'
profile app
struct A {
  b: B
}
struct B {
  a: A
}
func take(x: A) -> i64 { return 1 }
func main(ctx: Context) {
  var x: A
  ctx.io.println(take(x))
}
TOEOF
if ./build/opo run $SCRATCH/opo_tord_cyc.opo >$SCRATCH/toc.txt 2>&1; then
  printf "  FAIL  a struct that contains itself by value was accepted\n"; status=1
elif grep -q "error\[E9001\]: code generation does not support a type that contains itself" $SCRATCH/toc.txt; then
  printf "  ok    C: a type that contains itself by value is error[E9001]\n"
elif grep -q "error\[E0" $SCRATCH/toc.txt; then
  printf "  ok    C: a type that contains itself by value is rejected by sema\n"
else
  printf "  FAIL  recursive struct: expected a diagnostic, got: %s\n" "$(head -2 $SCRATCH/toc.txt | tr '\n' ' ')"; status=1
fi

echo
echo "== a fixed-size array field is stored inline (C backend) =="
# `cells: [3]i64 = [1, 2, 3]` made the field a {ptr,len} view of the literal's
# block-scoped storage, so `sumOf(makeGrid().cells)` read a dead stack frame and
# printed 1152921517395005830 instead of 66. Indexing such a field was E9001, so
# only `.len` was usable at all. §7: an array is a value type, stored inline.
cat > $SCRATCH/opo_afield.opo <<'AFEOF'
profile app
struct Rect {
  width: f64 = 1.0
}
struct Grid {
  cells: [3]i64 = [11, 22, 33]
  ratios: [2]f64 = [0.5, 1.5]
  rects: [2]Rect
  part: [3]i64 = [7]
  tag: i64 = 4
}
func makeGrid() -> Grid { return Grid{ tag: 9 } }
func sumOf(xs: []i64) -> i64 { return xs[0] + xs[1] + xs[2] }
func totalOf(g: Grid) -> i64 {
  var t = 0
  for c in g.cells {
    t = t + c
  }
  return t
}
func main(ctx: Context) {
  var a = makeGrid()
  var b = a
  b.cells[0] = 99
  ctx.io.println(format("copy {} {} {}", a.cells[0], b.cells[0], a.tag))
  ctx.io.println(format("read {} {} {} {}", a.cells[2], a.ratios[1], a.ratios.len, a.part[1]))
  ctx.io.println(format("pass {} {} {}", sumOf(a.cells), totalOf(a), sizeOf(Grid)))
  var xs = List<Grid>{}
  xs.append(a)
  xs.append(Grid{ cells: [4, 5, 6] })
  ctx.io.println(format("inlist {} {} {}", xs[0].cells[2], xs[1].cells[1], xs.len))
}
AFEOF
afexp="copy 11 99 9|read 33 1.5 2 0|pass 66 66 88|inlist 33 5 2|"
af=$(./build/opo run $SCRATCH/opo_afield.opo 2>&1 | tr '\n' '|' || true)
if [ "$af" = "$afexp" ]; then
  printf "  ok    C: an array field reads, writes, iterates, copies by value and survives a return\n"
else
  printf "  FAIL  C array field printed: %s\n" "$af"; status=1
fi
# the old bug, precisely: the sum through a returned struct's array field
if ./build/opo run $SCRATCH/opo_afield.opo 2>&1 | grep -q '^pass 66 66'; then
  printf "  ok    C: an array field no longer views a dead stack frame\n"
else
  printf "  FAIL  an array field still reads freed storage\n"; status=1
fi
# what the backend cannot lower must be said, not guessed
afield_rejects() {  # $1 = label, $2 = fields, $3 = literal body, $4 = expr
  printf 'profile app\nstruct Grid {\n%s\n  tag: i64 = 1\n}\nfunc main(ctx: Context) {\n  let g = Grid{%s}\n  ctx.io.println(format("{} {}", g.tag, %s))\n}\n' \
    "$2" "$3" "$4" > $SCRATCH/opo_afield_bad.opo
  if ./build/opo run $SCRATCH/opo_afield_bad.opo >$SCRATCH/afb.txt 2>&1; then
    printf "  FAIL  %s was accepted (printed: %s)\n" "$1" "$(tr '\n' ' ' < $SCRATCH/afb.txt)"; status=1
  elif grep -q "error\[E9001\]" $SCRATCH/afb.txt; then
    printf "  ok    %s is error[E9001]\n" "$1"
  else
    printf "  FAIL  %s failed without E9001: %s\n" "$1" "$(head -2 $SCRATCH/afb.txt | tr '\n' ' ')"; status=1
  fi
}
afield_rejects "more values than an array field holds" '  cells: [3]i64 = [1, 2, 3, 4]' '' 'g.cells[0]'
afield_rejects "a non-array value for an array field" '  cells: [3]i64' ' cells: 5' 'g.cells[0]'
afield_rejects "an array-of-arrays field" '  cells: [2][2]i64' '' 'g.tag'
fdef_native_loud "a fixed-size array field" "$afexp" $SCRATCH/opo_afield.opo
# a `[]T` field is a view: an array literal there pointed at storage that died
# with the enclosing block, so a returned struct read 0 6124514800 8541241680
cat > $SCRATCH/opo_sfield.opo <<'AFEOF'
profile app
struct Buf {
  xs: []i64 = [1, 2, 3]
  tag: i64 = 4
}
func makeBuf() -> Buf { return Buf{ tag: 9 } }
func main(ctx: Context) {
  let b = makeBuf()
  ctx.io.println(format("{} {} {}", b.xs[0], b.xs[2], b.tag))
}
AFEOF
if ./build/opo run $SCRATCH/opo_sfield.opo >$SCRATCH/sf.txt 2>&1; then
  printf "  FAIL  an array literal in a []T field was accepted (printed: %s)\n" "$(tr '\n' ' ' < $SCRATCH/sf.txt)"; status=1
elif grep -q "error\[E9001\]: code generation does not support an array literal in a \`\[\]T\` field" $SCRATCH/sf.txt; then
  printf "  ok    C: an array literal in a \`[]T\` field is error[E9001], not a dangling view\n"
else
  printf "  FAIL  []T field default: %s\n" "$(head -2 $SCRATCH/sf.txt | tr '\n' ' ')"; status=1
fi
# a `[]T` field fed a slice the caller owns is still fine
cat > $SCRATCH/opo_sfield_ok.opo <<'AFEOF'
profile app
struct Buf {
  xs: []i64
  tag: i64 = 4
}
func main(ctx: Context) {
  let src = [1, 2, 3]
  let b = Buf{ xs: src }
  ctx.io.println(format("{} {} {} {}", b.xs.len, b.xs[0], b.xs[2], b.tag))
}
AFEOF
sfo=$(./build/opo run $SCRATCH/opo_sfield_ok.opo 2>&1 | tr '\n' '|' || true)
if [ "$sfo" = "3 1 3 4|" ]; then
  printf "  ok    C: a \`[]T\` field still views a slice the caller owns\n"
else
  printf "  FAIL  C slice field printed: %s\n" "$sfo"; status=1
fi

echo
echo "== fixed-size array locals, parameters and element defaults =="
# `var buf: [8]u8` emitted `OpoSlice buf = {0}` — a NULL pointer with length 0,
# so the first `buf[0] = …` wrote through NULL; `var part: [4]i64 = [1, 2]` had
# length 2, not 4; a `[3]i64` parameter bound no element type, so indexing it was
# E9001; and `[2]Holder` left every element's bits zero, so a string field in it
# was NULL and reading `.len` crashed with no output at all.
cat > $SCRATCH/opo_aloc.opo <<'ALEOF'
profile app
struct Rect { width: f64 = 1.5 }
func sumArr(xs: [3]i64) -> i64 { return xs[0] + xs[1] + xs[2] }
func main(ctx: Context) {
  var buf: [4]u8
  buf[0] = 7
  buf[3] = 9
  ctx.io.println(format("zeroed {} {} {} {} {}", buf.len, buf[0], buf[1], buf[3], buf[2]))
  var part: [4]i64 = [1, 2]
  ctx.io.println(format("short {} {} {} {}", part.len, part[0], part[1], part[3]))
  let full: [3]i64 = [4, 5, 6]
  ctx.io.println(format("param {} {}", sumArr(full), full.len))
  var rs: [2]Rect
  ctx.io.println(format("structs {} {}", rs.len, rs[0].width))
  var fs: [2]f64 = [0.5]
  ctx.io.println(format("floats {} {}", fs[0], fs[1]))
}
ALEOF
alexp="zeroed 4 7 0 9 0|short 4 1 2 0|param 15 3|structs 2 1.5|floats 0.5 0|"
al=$(./build/opo run $SCRATCH/opo_aloc.opo 2>&1 | tr '\n' '|' || true)
if [ "$al" = "$alexp" ]; then
  printf "  ok    C: an array local has storage and length N; an array parameter indexes\n"
else
  printf "  FAIL  C array locals printed: %s\n" "$al"; status=1
fi
cat > $SCRATCH/opo_astr.opo <<'ALEOF'
profile app
struct Holder {
  name: string = "h"
  n: i64 = 3
}
struct Bag {
  items: [2]Holder
}
func main(ctx: Context) {
  var rs: [2]Holder
  ctx.io.println(format("local [{}] {} {}", rs[0].name, rs[0].name.len, rs[1].n))
  let b = Bag{}
  ctx.io.println(format("field [{}] {} {}", b.items[0].name, b.items[0].name.len, b.items[1].n))
}
ALEOF
set +e
./build/opo run $SCRATCH/opo_astr.opo >$SCRATCH/astr.txt 2>&1
asrc=$?
set -e
if [ "$asrc" = "0" ] && [ "$(tr '\n' '|' < $SCRATCH/astr.txt)" = "local [h] 1 3|field [h] 1 3|" ]; then
  printf "  ok    C: every element of an array of structs takes that struct's defaults\n"
else
  printf "  FAIL  array of structs: exit %s, output: %s\n" "$asrc" "$(tr '\n' ' ' < $SCRATCH/astr.txt)"; status=1
fi
printf 'profile app\nfunc main(ctx: Context) {\n  var xs: [2]i64 = [1, 2, 3]\n  ctx.io.println(xs[0])\n}\n' \
  > $SCRATCH/opo_aloc_bad.opo
if ./build/opo run $SCRATCH/opo_aloc_bad.opo >$SCRATCH/alb.txt 2>&1; then
  printf "  FAIL  more values than the array holds was accepted\n"; status=1
elif grep -q "error\[E9001\]\|error\[E0" $SCRATCH/alb.txt; then
  printf "  ok    C: more values than an array local holds is reported\n"
else
  printf "  FAIL  oversized array local: %s\n" "$(head -2 $SCRATCH/alb.txt | tr '\n' ' ')"; status=1
fi
nd_runs "array locals and parameters" "$alexp" $SCRATCH/opo_aloc.opo native obj
# an inline array of structs is a by-value dependency like a struct field: the
# element's body has to come out first, and an array of itself has no size
cat > $SCRATCH/opo_afwd.opo <<'ALEOF'
profile app
struct Table {
  rows: [2]Row
  tag: i64 = 5
}
struct Row {
  n: i64 = 3
}
func main(ctx: Context) {
  let t = Table{}
  ctx.io.println(format("{} {} {}", t.rows[0].n, t.rows[1].n, t.tag))
}
ALEOF
afw=$(./build/opo run $SCRATCH/opo_afwd.opo 2>&1 | tr '\n' '|' || true)
if [ "$afw" = "3 3 5|" ]; then
  printf "  ok    C: an array field may name a struct declared further down\n"
else
  printf "  FAIL  C forward array element printed: %s\n" "$afw"; status=1
fi
printf 'profile app\nstruct A {\n  as: [2]A\n  n: i64 = 1\n}\nfunc main(ctx: Context) {\n  var a: A\n  ctx.io.println(a.n)\n}\n' \
  > $SCRATCH/opo_acyc.opo
if ./build/opo run $SCRATCH/opo_acyc.opo >$SCRATCH/acyc.txt 2>&1; then
  printf "  FAIL  a struct holding an array of itself was accepted\n"; status=1
elif grep -q "error\[E9001\]: code generation does not support a type that contains itself" $SCRATCH/acyc.txt; then
  printf "  ok    C: a struct holding an array of itself is error[E9001]\n"
else
  printf "  FAIL  recursive array field: %s\n" "$(head -2 $SCRATCH/acyc.txt | tr '\n' ' ')"; status=1
fi

echo
echo "== sub-slicing a List (C backend) =="
# a List is {p,len,cap,esz} and a slice is {ptr,len}: `xs[1..<3]` emitted
# `OpoSlice __sb = xs;`, which clang rejected as an incompatible type, with no
# opossum diagnostic. §11's List holds `items: []T`, so a sub-slice is a view of
# that buffer, as in Go.
cat > $SCRATCH/opo_lslice.opo <<'LSEOF'
profile app
struct Rect {
  width: f64 = 1.0
  tag: i64 = 2
}
func main(ctx: Context) {
  var ns = List<i64>{}
  ns.append(10)
  ns.append(20)
  ns.append(30)
  let a = ns[1..<3]
  ctx.io.println(format("ints {} {} {}", a.len, a[0], a[1]))
  var rs = List<Rect>{}
  rs.append(Rect{ width: 5.0, tag: 9 })
  rs.append(Rect{ width: 6.0 })
  let b = rs[0..<2]
  ctx.io.println(format("structs {} {} {} {}", b.len, b[0].tag, b[1].width, b[1].tag))
  let c = ns[0..<1]
  ctx.io.println(format("one {} {}", c.len, c[0]))
}
LSEOF
lsexp="ints 2 20 30|structs 2 9 6 2|one 1 10|"
ls1=$(./build/opo run $SCRATCH/opo_lslice.opo 2>&1 | tr '\n' '|' || true)
if [ "$ls1" = "$lsexp" ]; then
  printf "  ok    C: a List sub-slice views its buffer (i64 and struct elements)\n"
else
  printf "  FAIL  C List sub-slice printed: %s\n" "$ls1"; status=1
fi
# and the F20 bounds check still uses the List's length
cat > $SCRATCH/opo_lslice_bad.opo <<'LSEOF'
profile app
func main(ctx: Context) {
  var ns = List<i64>{}
  ns.append(10)
  ns.append(20)
  let bad = ns[1..<99]
  ctx.io.println(bad.len)
}
LSEOF
set +e
./build/opo run $SCRATCH/opo_lslice_bad.opo >$SCRATCH/lsb.txt 2>&1
lsrc=$?
set -e
if [ "$lsrc" != "0" ] && grep -q "slice \[1..99\] out of bounds for length 2" $SCRATCH/lsb.txt; then
  printf "  ok    C: slicing a List past its length traps (exit %s)\n" "$lsrc"
else
  printf "  FAIL  List slice out of bounds: exit %s, output: %s\n" "$lsrc" "$(tr '\n' ' ' < $SCRATCH/lsb.txt)"; status=1
fi
fdef_native_loud "a List sub-slice" "$lsexp" $SCRATCH/opo_lslice.opo

echo
echo "== identifiers that are C keywords (both backends) =="
# `default`, `int`, `static`, `register`, `short` and the fixed-width typedefs
# are ordinary identifiers in opossum. A field named `default` emitted
# `long long default;` — a clang syntax error with no opossum diagnostic.
cat > $SCRATCH/opo_ckw.opo <<'CKEOF'
profile app
struct static {
  int: i64 = 7
  default: i64 = 1
  len: i64 = 3
  size_t: f64 = 1.5
}
func double(register: i64) -> i64 { return register * 2 }
func main(ctx: Context) {
  let default = 3
  var short = "default"
  let s = static{}
  ctx.io.println(format("{} {} {} {} {} {}", default, short, double(default), s.int, s.default, s.size_t))
  ctx.io.println("static and int stay put")
}
CKEOF
ckexp="3 default 6 7 1 1.5|static and int stay put|"
ckc=$(./build/opo run $SCRATCH/opo_ckw.opo 2>&1 | tr '\n' '|' || true)
ckn=$(./build/opo native $SCRATCH/opo_ckw.opo 2>&1 | tr '\n' '|' || true)
if [ "$ckc" = "$ckexp" ]; then
  printf "  ok    C: a field, local, param or type named after a C keyword works\n"
else
  printf "  FAIL  C keyword identifiers printed: %s\n" "$ckc"; status=1
fi
if [ "$ckn" = "$ckexp" ]; then
  printf "  ok    native: same program, same output\n"
else
  printf "  FAIL  native keyword identifiers printed: %s\n" "$ckn"; status=1
fi
# a string whose text is a C keyword must not be renamed along with identifiers
if ./build/opo run $SCRATCH/opo_ckw.opo 2>&1 | grep -q '^3 default_'; then
  printf "  FAIL  the escape leaked into a string literal\n"; status=1
else
  printf "  ok    C: the escape touches identifiers only, not string literals\n"
fi
# structural `==` builds its field paths as text, so it needs the same escape
cat > $SCRATCH/opo_ckw_eq.opo <<'CKEOF'
profile app
struct S {
  default: i64 = 1
  int: string = "a"
}
func main(ctx: Context) {
  let a = S{}
  let b = S{ default: 1 }
  ctx.io.println(format("{} {}", a == b, a == S{ default: 2 }))
}
CKEOF
cke=$(./build/opo run $SCRATCH/opo_ckw_eq.opo 2>&1 | tr '\n' '|' || true)
if [ "$cke" = "true false|" ]; then
  printf "  ok    C: structural == works on fields named after C keywords\n"
else
  printf "  FAIL  C keyword-field equality printed: %s\n" "$cke"; status=1
fi

echo
echo "== Map operations the C backend lacks are rejected, not miscompiled =="
# `m["k"]` fell through to the slice case and emitted OPO_AT (the List index
# macro) on an OpoMap: clang failed on the missing `.ptr` with no opossum
# diagnostic. The C runtime's map is string->string (`get`/`put`/`len`); every
# other shape must be an E9001 so no wrong program is produced.
map_loud() {  # $1 = label, $2 = body of main
  printf 'profile app\nfunc main(ctx: Context) {\n%s\n}\n' "$2" > $SCRATCH/opo_map_bad.opo
  if ./build/opo run $SCRATCH/opo_map_bad.opo >$SCRATCH/mb.txt 2>&1; then
    printf "  FAIL  %s was accepted (printed: %s)\n" "$1" "$(tr '\n' ' ' < $SCRATCH/mb.txt)"; status=1
  elif grep -q "error\[E9001\]" $SCRATCH/mb.txt; then
    printf "  ok    %s is error[E9001], not invalid C\n" "$1"
  else
    printf "  FAIL  %s failed without E9001: %s\n" "$1" "$(head -2 $SCRATCH/mb.txt | tr '\n' ' ')"; status=1
  fi
}
map_loud "writing a Map by subscript" '  var m = Map<string, i64>{}
  m["k"] = 5
  ctx.io.println(m.len)'
map_loud "reading a Map by subscript" '  var m = Map<string, i64>{}
  ctx.io.println(m["k"])'
map_loud "a Map with a struct value" '  var m = Map<string, i64>{}
  m.set("k", 1)
  ctx.io.println(m.len)'
# the string->string map the runtime does have still works
printf 'profile app\nfunc main(ctx: Context) {\n  var m = Map<string, string>{}\n  m.put("a", "one")\n  let v = m.get("a") orelse "none"\n  ctx.io.println(format("{} {}", v, m.len))\n}\n' \
  > $SCRATCH/opo_map_ok.opo
mo=$(./build/opo run $SCRATCH/opo_map_ok.opo 2>&1 | tr '\n' '|' || true)
if [ "$mo" = "one 1|" ]; then
  printf "  ok    C: a string->string Map still puts, gets and counts\n"
else
  printf "  FAIL  C string Map printed: %s\n" "$mo"; status=1
fi

echo
echo "== a wide struct keeps every field (C backend) =="
# the field table held 64 entries and silently dropped the rest, so the type of
# field 65 was unknown: `format("{}", b.f65)` printed an empty string instead of
# 65 (and `println(b.f65)` failed inside clang). The self-hosted compiler's
# largest struct is already at 41 fields.
{
  echo "profile app"
  echo "struct Big {"
  i=1
  while [ $i -le 100 ]; do echo "  f$i: i64 = $i"; i=$((i + 1)); done
  echo '  tail: string = "end"'
  echo "}"
  echo "func main(ctx: Context) {"
  echo "  let b = Big{ f1: 100 }"
  echo '  ctx.io.println(format("{} {} {} {}", b.f1, b.f65, b.f100, b.tail))'
  echo "}"
} > $SCRATCH/opo_wide.opo
wd=$(./build/opo run $SCRATCH/opo_wide.opo 2>&1 | tr '\n' '|' || true)
if [ "$wd" = "100 65 100 end|" ]; then
  printf "  ok    C: a struct with 101 fields prints fields past the 64th correctly\n"
else
  printf "  FAIL  C wide struct printed: %s\n" "$wd"; status=1
fi
# past the raised limit it must say so, not drop the field silently
{
  echo "profile app"
  echo "struct Huge {"
  i=1
  while [ $i -le 300 ]; do echo "  f$i: i64 = $i"; i=$((i + 1)); done
  echo "}"
  echo "func main(ctx: Context) {"
  echo "  let b = Huge{ f1: 1 }"
  echo "  ctx.io.println(b.f300)"
  echo "}"
} > $SCRATCH/opo_huge.opo
if ./build/opo run $SCRATCH/opo_huge.opo >$SCRATCH/hg.txt 2>&1; then
  printf "  FAIL  a struct past the field limit was accepted\n"; status=1
elif grep -q "error\[E9001\]: code generation does not support this many fields" $SCRATCH/hg.txt; then
  printf "  ok    C: a struct past the field limit is error[E9001], not a dropped field\n"
else
  printf "  FAIL  huge struct: expected E9001, got: %s\n" "$(head -2 $SCRATCH/hg.txt | tr '\n' ' ')"; status=1
fi
nd_runs "a struct with 101 fields" "100 65 100 end|" $SCRATCH/opo_wide.opo native obj

echo
echo "== member access auto-derefs through a pointer field =="
# §8: `a.b` auto-derefs, Go-style. A pointer-typed *field* was missed: `h.next`
# emitted `h.next.value` (clang: "is a pointer; did you mean to use '->'"), and
# the field's type was unknown, so a linked structure could not be used at all.
cat > $SCRATCH/opo_pfield.opo <<'PFEOF'
profile app
struct Cell {
  value: i64 = 1
  ratio: f64 = 0.5
  label: string = "n"
  next: *Cell
}
struct Wrap {
  inner: *Cell
  depth: i64 = 2
}
func main(ctx: Context) {
  var c = Cell{ value: 3, ratio: 1.5, label: "tail" }
  var h = Cell{ value: 7, next: &c }
  ctx.io.println(format("{} {} {} {}", h.value, h.next.value, h.next.ratio, h.next.label))
  h.next.value = 9
  ctx.io.println(format("{} {}", c.value, h.next.value))
  let w = Wrap{ inner: &h }
  ctx.io.println(format("{} {} {}", w.inner.value, w.inner.next.value, w.depth))
}
PFEOF
pfexp="7 3 1.5 tail|9 9|7 9 2|"
pfc=$(./build/opo run $SCRATCH/opo_pfield.opo 2>&1 | tr '\n' '|' || true)
if [ "$pfc" = "$pfexp" ]; then
  printf "  ok    C: a pointer field reads, writes and chains (i64, f64 and string through it)\n"
else
  printf "  FAIL  C pointer field printed: %s\n" "$pfc"; status=1
fi
# the old failure was inside clang, with no opossum diagnostic — check that a
# run either succeeds or reports an opossum error, never just a clang one
if ! ./build/opo run $SCRATCH/opo_pfield.opo >$SCRATCH/pf.txt 2>&1 &&
   ! grep -q "error\[E" $SCRATCH/pf.txt; then
  printf "  FAIL  pointer field failed without an opossum diagnostic: %s\n" "$(head -2 $SCRATCH/pf.txt | tr '\n' ' ')"; status=1
else
  printf "  ok    C: no bare clang failure on a struct that points to a struct\n"
fi
fdef_native_loud "a pointer field" "$pfexp" $SCRATCH/opo_pfield.opo

echo
echo "== top-level consts keep their inferred type (C backend) =="
# every `const` without an annotation was emitted as `static const long long`,
# so `const F = 1.5` printed 1 (clang only warned) and `const S = "pre"` was a
# pointer-to-integer error. A struct-typed const emitted `long long R = (Rect){…}`.
cat > $SCRATCH/opo_gconst.opo <<'GCEOF'
profile app
const F1 = 1.5
const S1 = "pre"
const B1 = true
const N1 = 7
const D1 = 2.5 * 2.0
const PI: f32 = 3.5
const T1: string = "typed"
struct Cfg {
  ratio: f64 = F1
  name: string = S1
  on: bool = B1
}
func main(ctx: Context) {
  let c = Cfg{}
  ctx.io.println(format("{} {} {} {} {} {} {}", F1, S1, B1, N1, D1, PI, T1))
  ctx.io.println(format("{} {} {} {}", c.ratio, c.name, c.name.len, c.on))
}
GCEOF
gcexp="1.5 pre true 7 5 3.5 typed|1.5 pre 3 true|"
gcc_out=$(./build/opo run $SCRATCH/opo_gconst.opo 2>&1 | tr '\n' '|' || true)
if [ "$gcc_out" = "$gcexp" ]; then
  printf "  ok    C: an unannotated const is a double / string / bool, not a long long\n"
else
  printf "  FAIL  C top-level consts printed: %s\n" "$gcc_out"; status=1
fi
# the old bug, precisely: 1.5 stored in a long long reads back as 1
if ./build/opo run $SCRATCH/opo_gconst.opo 2>&1 | grep -q '^1 pre'; then
  printf "  FAIL  a float const is still truncated to an integer\n"; status=1
else
  printf "  ok    C: a float const is no longer truncated to 1\n"
fi
# natively a top-level const in an expression was E9001; it reads its data now
nd_runs "top-level consts in expressions" "$gcexp" $SCRATCH/opo_gconst.opo native obj
# a top-level `var` is mutable: it was emitted `static const`, so a function
# that assigned to it failed in clang ("cannot assign to variable with
# const-qualified type") with no opossum diagnostic
cat > $SCRATCH/opo_gvar.opo <<'GCEOF'
profile app
var counter = 0
var label = "a"
var ratio = 0.5
var on = false
const LIMIT = 3
func bump() {
  counter = counter + 1
  ratio = ratio * 2.0
  label = "b"
  on = true
}
func main(ctx: Context) {
  bump()
  bump()
  ctx.io.println(format("{} {} {} {} {}", counter, ratio, label, on, LIMIT))
}
GCEOF
gvexp="2 2 b true 3|"
gv=$(./build/opo run $SCRATCH/opo_gvar.opo 2>&1 | tr '\n' '|' || true)
if [ "$gv" = "$gvexp" ]; then
  printf "  ok    C: a top-level \`var\` can be mutated from a function (int, float, string, bool)\n"
else
  printf "  FAIL  C top-level var printed: %s\n" "$gv"; status=1
fi
nd_runs "a mutated top-level var" "$gvexp" $SCRATCH/opo_gvar.opo native obj
# but a `const` is still immutable, and that is an opossum error, not clang's
printf 'profile app\nconst LIMIT = 3\nfunc main(ctx: Context) {\n  LIMIT = 4\n  ctx.io.println(LIMIT)\n}\n' \
  > $SCRATCH/opo_gvar_bad.opo
if ./build/opo run $SCRATCH/opo_gvar_bad.opo >$SCRATCH/gvb.txt 2>&1; then
  printf "  FAIL  assigning to a top-level const was accepted\n"; status=1
elif grep -q "opo_gvar_bad.opo:4:3: error\[E0002\]" $SCRATCH/gvb.txt; then
  printf "  ok    assigning to a top-level const is error[E0002] at 4:3\n"
else
  printf "  FAIL  const assignment: expected E0002 at 4:3, got: %s\n" "$(tr '\n' ' ' < $SCRATCH/gvb.txt)"; status=1
fi

echo
echo "== top-level arrays and structs (C backend) =="
# An aggregate global was "code generation does not support a top-level const of
# this type": a struct-typed one would have emitted `long long R = (Rect){...}`,
# and an array one left no storage behind, so indexing it, its .len and for-in
# were each a separate E9001. Both now get real storage, and an array gets the
# {ptr,len} view over it, so every use resolves the way a local's does.
gex="sizes: 4 of 8, total 15|limits: 3 default|served 2, last 8, seen 2 8 0|"
gout=$(./build/opo run ../examples/globals.opo 2>&1 | tr '\n' '|' || true)
if [ "$gout" = "$gex" ]; then
  printf "  ok    examples/globals.opo: const array, const struct, mutable vars\n"
else
  printf "  FAIL  globals.opo printed: %s (want %s)\n" "$gout" "$gex"; status=1
fi
nd_runs "examples/globals.opo" "$gex" ../examples/globals.opo native obj
cat > $SCRATCH/opo_gagg.opo <<'GAEOF'
profile app
struct Rect {
  width: f64
  height: f64 = 2.0
}
struct P {
  x: i64
  y: i64 = 7
}
const TABLE = [1, 2, 3]
const NAMES: [2]string = ["ab", "cd"]
const R: Rect = Rect{ width: 3.0 }
const PS = [P{ x: 1 }, P{ x: 2 }]
var counter: i64 = 0
var buf: [4]u8
var here = Rect{ width: 1.0, height: 1.0 }
func bump() {
  counter += 1
  buf[counter - 1] = u8(counter * 2)
  here.width = here.width + 0.5
}
func sum() -> i64 {
  var s: i64 = 0
  for x in TABLE {
    s += x
  }
  return s
}
func main(ctx: Context) {
  bump()
  bump()
  ctx.io.println(format("{} {} {}", TABLE[0], TABLE.len, sum()))
  ctx.io.println(format("{} {} {}", NAMES[1], NAMES.len, NAMES[0].len))
  ctx.io.println(format("{} {} {}", R.width, R.height, R.width * R.height))
  ctx.io.println(format("{} {} {} {}", PS.len, PS[0].x, PS[1].x, PS[1].y))
  ctx.io.println(format("{} {} {} {}", counter, buf.len, buf[0], buf[3]))
  ctx.io.println(format("{} {}", here.width, here.height))
}
GAEOF
gaexp="1 3 6|cd 2 2|3 2 6|2 1 2 7|2 4 2 0|2 1|"
ga=$(./build/opo run $SCRATCH/opo_gagg.opo 2>&1 | tr '\n' '|' || true)
if [ "$ga" = "$gaexp" ]; then
  printf "  ok    C: a top-level array and struct index, count, iterate and mutate\n"
else
  printf "  FAIL  aggregate globals printed: %s (want %s)\n" "$ga" "$gaexp"; status=1
fi
# the old bugs, precisely: each of these was its own E9001
if ./build/opo run $SCRATCH/opo_gagg.opo 2>&1 | grep -q "E9001"; then
  printf "  FAIL  an aggregate global is still reported as unsupported\n"; status=1
else
  printf "  ok    C: indexing, .len and for-in over a top-level array are no longer E9001\n"
fi
nd_runs "aggregate globals" "$gaexp" $SCRATCH/opo_gagg.opo native obj
# a top-level initializer must be a compile-time constant: a C static
# initializer runs no code. An integer one that names other consts is folded;
# anything else is reported instead of handed to clang.
cat > $SCRATCH/opo_gfold.opo <<'GAEOF'
profile app
const A = 3
const B = A * 2 + 1
func main(ctx: Context) {
  ctx.io.println(format("{} {}", A, B))
}
GAEOF
gf=$(./build/opo run $SCRATCH/opo_gfold.opo 2>&1 | tr '\n' '|' || true)
if [ "$gf" = "3 7|" ]; then
  printf "  ok    C: a const built from another const is folded to its value\n"
else
  printf "  FAIL  folded const printed: %s (want 3 7|)\n" "$gf"; status=1
fi
printf 'profile app\nfunc f() -> f64 { return 1.5 }\nvar X: f64 = f()\nfunc main(ctx: Context) {\n  ctx.io.println(X)\n}\n' \
  > $SCRATCH/opo_gnc.opo
if ./build/opo run $SCRATCH/opo_gnc.opo >$SCRATCH/gnc.txt 2>&1; then
  printf "  FAIL  a top-level var initialized by a call was accepted\n"; status=1
elif grep -q "opo_gnc.opo:3:5: error\[E9001\]" $SCRATCH/gnc.txt; then
  printf "  ok    C: a non-constant top-level initializer is error[E9001] at 3:5\n"
else
  printf "  FAIL  non-constant global: expected E9001 at 3:5, got: %s\n" "$(tr '\n' ' ' < $SCRATCH/gnc.txt)"; status=1
fi
# a collection global has no constant form at all — it must say so
printf 'profile app\nvar L = List<i64>{}\nfunc main(ctx: Context) {\n  ctx.io.println(L.len)\n}\n' \
  > $SCRATCH/opo_glist.opo
if ./build/opo run $SCRATCH/opo_glist.opo >$SCRATCH/gl.txt 2>&1; then
  printf "  FAIL  a top-level List was accepted\n"; status=1
elif grep -q "opo_glist.opo:2:5: error\[E9001\]" $SCRATCH/gl.txt; then
  printf "  ok    C: a top-level List is error[E9001] at 2:5, not invalid C\n"
else
  printf "  FAIL  top-level List: expected E9001 at 2:5, got: %s\n" "$(tr '\n' ' ' < $SCRATCH/gl.txt)"; status=1
fi
# a local shadows a global of the same name
cat > $SCRATCH/opo_gshadow.opo <<'GAEOF'
profile app
const TABLE = [1, 2, 3]
func main(ctx: Context) {
  ctx.io.println(format("{}", TABLE.len))
  let TABLE = [9, 8]
  ctx.io.println(format("{} {}", TABLE.len, TABLE[0]))
}
GAEOF
gs=$(./build/opo run $SCRATCH/opo_gshadow.opo 2>&1 | tr '\n' '|' || true)
if [ "$gs" = "3|2 9|" ]; then
  printf "  ok    C: a local shadows a top-level array of the same name\n"
else
  printf "  FAIL  shadowed global printed: %s (want 3|2 9|)\n" "$gs"; status=1
fi
# a hoisted lambda and a test block are bodies too: the globals were seeded into
# functions and methods only, so indexing a top-level array inside either was
# E9001 ("indexing this value"), and so was for-in over one in a test block
cat > $SCRATCH/opo_glam.opo <<'GAEOF'
profile app
struct Rect {
  width: f64
  height: f64 = 2.0
}
const TABLE = [10, 20, 30]
const R: Rect = Rect{ width: 3.0 }
var counts: [3]i64
func main(ctx: Context) {
  counts[1] = 4
  let pick = (i: i64) => TABLE[i] + TABLE.len
  let area = (k: f64) => R.width * R.height * k
  let seen = (i: i64) => counts[i] * 10 + counts.len
  ctx.io.println(format("{} {} {}", pick(0), pick(2), area(2.0)))
  ctx.io.println(format("{} {}", seen(0), seen(1)))
}
GAEOF
gl=$(./build/opo run $SCRATCH/opo_glam.opo 2>&1 | tr '\n' '|' || true)
if [ "$gl" = "13 33 12|3 43|" ]; then
  printf "  ok    C: a lambda indexes, counts and reads a top-level array and struct\n"
else
  printf "  FAIL  globals in a lambda printed: %s (want 13 33 12|3 43|)\n" "$gl"; status=1
fi
fdef_native_loud "a top-level array in a lambda" "13 33 12|3 43|" $SCRATCH/opo_glam.opo
cat > $SCRATCH/opo_gtest.opo <<'GAEOF'
profile app
struct Rect {
  width: f64
  height: f64 = 2.0
}
const TABLE = [10, 20, 30]
const R: Rect = Rect{ width: 3.0 }
var counts: [3]i64
test "a top-level array indexes and iterates in a test" {
  var s: i64 = 0
  for x in TABLE {
    s += x
  }
  assert(s == 60)
  assert(TABLE[1] == 20 && TABLE.len == 3)
}
test "a top-level struct and var array in a test" {
  assert(R.width * R.height == 6.0)
  counts[2] = 5
  assert(counts[2] == 5 && counts[0] == 0)
}
func main(ctx: Context) {
  ctx.io.println(TABLE[0])
}
GAEOF
gt=$(./build/opo test $SCRATCH/opo_gtest.opo 2>&1 | tr '\n' '|' || true)
if [ "$gt" = "ok   a top-level array indexes and iterates in a test|ok   a top-level struct and var array in a test|all 2 tests passed|" ]; then
  printf "  ok    C: a test block indexes, iterates and mutates top-level aggregates\n"
else
  printf "  FAIL  globals in a test block printed: %s\n" "$gt"; status=1
fi
# a lambda decides at hoisting time which names it captures, and a name that
# matched a top-level const was never captured — so a param, local, loop
# variable or if-let binding that shadows one read the global instead (4, not
# 21; 103 103, not 100 101), silently. A local declared after the lambda, or in
# a block that already closed, still leaves the global in scope.
cat > $SCRATCH/opo_gshlam.opo <<'GAEOF'
profile app
const K = 3
var counter: i64 = 0
func g(K: i64) -> i64 {
  let f = (x: i64) => x + K
  return f(1)
}
func h(o: i64?) -> i64 {
  if let K = o {
    let f = (x: i64) => x + K
    return f(1)
  }
  let f2 = (x: i64) => x + K
  return f2(1)
}
func main(ctx: Context) {
  let a = (x: i64) => x + K
  let K = 10
  ctx.io.println(format("{} {}", a(1), K))
  if true {
    let counter = 50
    ctx.io.println(counter)
  }
  let c = (x: i64) => x + counter
  counter = 5
  ctx.io.println(format("{} {}", c(1), g(20)))
  for K in 0..<2 {
    let f = (x: i64) => x + K
    ctx.io.println(f(100))
  }
  let none: i64? = null
  ctx.io.println(format("{} {}", h(40), h(none)))
}
test "a local that shadows a top-level const is what a test's lambda captures" {
  let K = 10
  let f = (x: i64) => x + K
  assert(f(1) == 11)
}
GAEOF
gsl=$(./build/opo run $SCRATCH/opo_gshlam.opo 2>&1 | tr '\n' '|' || true)
if [ "$gsl" = "4 10|50|6 21|100|101|41 4|" ]; then
  printf "  ok    C: a lambda captures the local, param or loop variable that shadows a global\n"
else
  printf "  FAIL  shadowed global in a lambda printed: %s (want 4 10|50|6 21|100|101|41 4|)\n" "$gsl"; status=1
fi
gst=$(./build/opo test $SCRATCH/opo_gshlam.opo 2>&1 | tr '\n' '|' || true)
if [ "$gst" = "ok   a local that shadows a top-level const is what a test's lambda captures|all 1 tests passed|" ]; then
  printf "  ok    C: a test block's lambda captures the local that shadows a global\n"
else
  printf "  FAIL  shadowed global in a test's lambda printed: %s\n" "$gst"; status=1
fi
# a local array or struct that shadows a global one cannot be captured (a
# closure holds integers) — so the lambda must be refused, not handed the global
gshagg() {  # $1 = label, $2 = line:col, $3 = program
  printf '%s\n' "$3" > $SCRATCH/opo_gshagg.opo
  if ./build/opo run $SCRATCH/opo_gshagg.opo >$SCRATCH/gsa.txt 2>&1; then
    printf "  FAIL  %s: a lambda read the global instead (printed: %s)\n" "$1" "$(tr '\n' ' ' < $SCRATCH/gsa.txt)"; status=1
  elif grep -q "opo_gshagg.opo:$2: error\[E9001\]" $SCRATCH/gsa.txt; then
    printf "  ok    C: %s is E9001 at %s, not the global\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected E9001 at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/gsa.txt)"; status=1
  fi
}
gshagg "a lambda over a local array that shadows a global one" "5:28" 'profile app
const TABLE = [1, 2, 3]
func main(ctx: Context) {
  let TABLE = [9, 8]
  let f = (i: i64) => TABLE[i] + TABLE.len
  ctx.io.println(f(0))
}'
gshagg "a lambda over a local struct that shadows a global one" "9:7" 'profile app
struct Rect {
  width: f64
  height: f64 = 2.0
}
const R: Rect = Rect{ width: 3.0 }
func main(ctx: Context) {
  let R = Rect{ width: 5.0 }
  let f = (k: f64) => R.width * k
  ctx.io.println(f(1.0))
}'

echo
echo "== native: top-level let/var/const live in __data =="
# Reading or writing a top-level declaration was E9001 natively. Each now has
# storage in __data at Lglob_<name>, laid out as a local of its type is (an
# array as {ptr, len} and then its elements), its value written there at
# compile time as C's static initializer is: a constant, a `comp` value, a
# call comptime can fold, a literal of those. Every function sees them as
# locals declared before its parameters. A struct parameter is copied in on
# entry, so a callee that writes the global it was passed still reads the
# value it was given.
cat > $SCRATCH/opo_nd_glob.opo <<'PROG'
profile app
enum Color { red, green, blue }
struct In {
  a: i64
  s: string = "dflt"
}
struct Out {
  i: In
  f: f32
  c: Color
}
const A = 5
const B = A * 3
const F = 1.5
const H: f32 = 1.1
const NEG = -7
const MIX = 1 / 2 * 3.0
const S = "hello"
var counter: i64 = 0
var name: string
var flag = true
const O = Out{ i: In{ a: 4 }, f: 2.5, c: Color.green }
var arr: [3]f64 = [1.5, 2.5]
const NAMES = ["x", "yy", "zzz"]
const OUTS = [Out{ i: In{ a: 1 }, f: 1.0, c: Color.red }, Out{ i: In{ a: 2, s: "two" }, f: 2.0, c: Color.blue }]
var empty: []i64
func bump() -> i64 {
  counter += 1
  return counter
}
func main(ctx: Context) {
  ctx.io.println(format("{} {} {} {} {} {}", A, B, F, H, NEG, MIX))
  ctx.io.println(format("{} [{}] {}", S, name, flag))
  bump()
  bump()
  ctx.io.println(counter)
  name = format("n{}", counter)
  ctx.io.println(name)
  ctx.io.println(format("{} {} {} {}", O.i.a, O.i.s, O.f, O.c == Color.green))
  ctx.io.println(format("{} {} {} {}", arr[0], arr[1], arr[2], arr.len))
  arr[2] = 9.0
  var t = 0.0
  for x in arr { t += x }
  ctx.io.println(t)
  ctx.io.println(format("{} {} {}", NAMES[2], NAMES.len, OUTS.len))
  ctx.io.println(empty.len)
}
PROG
ndglob="5 15 1.5 1.1 -7 0|hello [] true|2|n2|4 dflt 2.5 true|1.5 2.5 0 3|13|zzz 3 2|0|"
nd_runs "scalar, string, float, struct and array globals, read and written" "$ndglob" $SCRATCH/opo_nd_glob.opo run native obj
cat > $SCRATCH/opo_nd_glob2.opo <<'PROG'
profile app
struct P {
  x: i64
  tag: string = "p"
}
var G = P{ x: 1 }
var log: string
const ROWS = 3
var grid: [ROWS]i64
func peek(p: P) -> i64 {
  G = P{ x: 99, tag: format("t{}", p.x) }
  return p.x
}
func note(s: string) {
  log = format("{}{};", log, s)
}
struct Acc {
  n: i64
  func add(self: *Acc, k: i64) {
    self.n += k
    note(format("add{}", k))
  }
}
var acc = Acc{ n: 0 }
func work() {
  let seen = peek(G)
  note(format("seen{}", seen))
  acc.add(5)
  acc.add(7)
  grid[ROWS - 1] = acc.n
  note(G.tag)
}
func run(ctx: Context) {
  work()
  ctx.io.println(format("{} {} {} {}", G.x, acc.n, grid[2], grid.len))
  ctx.io.println(log)
}
func reset() {
  log = ""
  G = P{ x: 0 }
}
func main(ctx: Context) {
  let s0 = strLive()
  run(ctx)
  reset()
  ctx.io.println(strLive() - s0)
}
PROG
nd_runs "a struct global passed by value, a *T method on a global, a const-length array" "99 12 12 3|seen1;add5;add7;t1;|0|" $SCRATCH/opo_nd_glob2.opo native obj
# C prints the same two lines, but leaks every string a global held (5 live)
ndg2c=$(./build/opo run $SCRATCH/opo_nd_glob2.opo 2>&1 | head -2 | tr '\n' '|') || true
if [ "$ndg2c" = "99 12 12 3|seen1;add5;add7;t1;|" ]; then
  printf "  ok    run: a struct global passed by value, a *T method on a global\n"
else
  printf "  FAIL  run: globals printed %s\n" "$ndg2c"; status=1
fi
cat > $SCRATCH/opo_nd_gbare.opo <<'PROG'
profile core
struct Lim {
  max: i64
  name: string = "lim"
}
const TABLE = [3, 5, 7]
const LIM = Lim{ max: 4 }
const SCALE = 2.5
var hits: i64 = 0
var seen: [4]u8
func hit(v: u8) {
  seen[hits] = v
  hits += 1
}
func main() {
  for t in TABLE {
    hit(u8(t * 2))
  }
  println(hits)
  println(seen[2])
  println(seen[3])
  println(LIM.name)
  println(LIM.max)
  println(SCALE * 2.0)
}
PROG
nd_runs "globals on a core profile" "3|14|0|lim|4|5|" $SCRATCH/opo_nd_gbare.opo run native obj
nd_elf "globals in the image's data" "3|14|0|lim|4|5|" $SCRATCH/opo_nd_gbare.opo
# what C refuses at the top level, native refuses at the same place
ndrefuse "a top-level var initialized by a call" 3:5 "a top-level initializer that is not a compile-time constant" 'profile app
func f() -> f64 { return 1.5 }
var X: f64 = f()
func main(ctx: Context) {
  ctx.io.println(X)
}'
ndrefuse "a top-level List" 2:5 "a top-level declaration of this type" 'profile app
var L = List<i64>{}
func main(ctx: Context) {
  ctx.io.println(L.len)
}'
ndrefuse "a top-level struct with no value" 4:5 "a top-level struct declared without a value" 'struct R {
  w: f64
}
var r: R
func main(ctx: Context) {
  ctx.io.println(r.w)
}'

echo
echo "== labeled break/continue and loop as an expression (§8) =="
# Before: `outer: for ...` and `let x = loop { break v }` did not parse at all;
# `break :nosuch` parsed and then silently acted as a plain `break`; and `opo
# fmt` printed a bare `break` as `break break`.

lbexp='  search done
firstMultiple 6
firstPowerOver 128
firstDigitOf found
firstDigitOf none
00 01 10 11 20 21 30 31 
1 3 | k 5'
lbout=$(./build/opo run ../examples/loops.opo 2>&1) || true
if [ "$lbout" = "$lbexp" ]; then
  printf "  ok    loops.opo runs (labels on for/while/loop, switch arms, loop values)\n"
else
  printf "  FAIL  loops.opo output was: [%s]\n" "$(printf '%s' "$lbout" | tr '\n' '|')"; status=1
fi

# labeled `continue` out of a nested loop must resume the OUTER loop's next
# iteration — the increment of a range for, the index step of a slice or string
# for, and the condition re-test of a while.
cat > $SCRATCH/opo_lbl.opo <<'LBEOF'
profile app
func main(ctx: Context) throws {
  rows: for i in 0..<4 {
    for j in 0..<4 {
      if j == 2 { continue :rows }
      if i == 3 { break :rows }
      ctx.io.print(format("{}{} ", i, j))
    }
  }
  ctx.io.println("")
  let xs = [10, 20, 30, 40]
  scan: for x in xs {
    if x == 30 { break :scan }
    for y in xs {
      if y == 20 { continue :scan }
      ctx.io.print(format("{}/{} ", x, y))
    }
  }
  ctx.io.println("")
  letters: for c in "abcd" {
    if c == 99 { break :letters }
    ctx.io.print(format("{} ", c))
  }
  ctx.io.println("")
  var q = 0
  spin: loop {
    q += 1
    if q < 3 { continue :spin }
    break
  }
  var k = 0
  tally: while k < 6 {
    k += 1
    if k % 2 == 0 { continue :tally }
    ctx.io.print(format("{} ", k))
  }
  ctx.io.println(format("| q {} k {}", q, k))
}
LBEOF
lblexp='00 01 10 11 20 21 
10/10 20/10 
97 98 
1 3 5 | q 3 k 6'
lblout=$(./build/opo run $SCRATCH/opo_lbl.opo 2>&1) || true
if [ "$lblout" = "$lblexp" ]; then
  printf "  ok    labeled continue resumes the outer loop (range, slice, string, while)\n"
else
  printf "  FAIL  labeled continue: [%s]\n" "$(printf '%s' "$lblout" | tr '\n' '|')"; status=1
fi

# breaking out of three levels, from inside a switch arm, with a defer in the
# function: the defer runs once, and no iteration after the break happens.
cat > $SCRATCH/opo_lbl3.opo <<'L3EOF'
profile app
func hunt(ctx: Context, limit: i64) -> i64 {
  defer ctx.io.println("defer")
  var hits = 0
  a: for i in 0..<limit {
    b: while true {
      c: loop {
        hits += 1
        switch hits {
          2 => continue :b
          4 => break :a
          else => break :c
        }
      }
      if hits > 8 { break :b }
    }
  }
  return hits
}
func main(ctx: Context) throws {
  ctx.io.println(format("hits {}", hunt(ctx, 5)))
}
L3EOF
l3exp='defer
hits 4'
l3out=$(./build/opo run $SCRATCH/opo_lbl3.opo 2>&1) || true
if [ "$l3out" = "$l3exp" ]; then
  printf "  ok    break out of three loop levels from a switch arm; defer runs once\n"
else
  printf "  FAIL  three-level break: [%s]\n" "$(printf '%s' "$l3out" | tr '\n' '|')"; status=1
fi

# a `loop` in value position, with int and string break values, a labeled value
# loop broken from a nested for, and one used directly as a call argument
cat > $SCRATCH/opo_lval.opo <<'LVEOF'
profile app
func main(ctx: Context) throws {
  var n = 0
  let doubled = loop {
    n += 1
    if n == 4 { break n * 10 }
    if n == 9 { break 0 }
  }
  var m = 0
  let word = loop {
    m += 1
    if m == 2 { break "two" }
  }
  let sq = outer: loop {
    for k in 0..<10 {
      if k == 5 { break :outer k * k }
    }
    break 0
  }
  var t = 0
  ctx.io.println(format("{} {} {} {}", doubled, word, sq, loop {
    t += 1
    if t == 3 { break t }
  }))
}
LVEOF
lvexp='40 two 25 3'
lvout=$(./build/opo run $SCRATCH/opo_lval.opo 2>&1) || true
if [ "$lvout" = "$lvexp" ]; then
  printf "  ok    a \`loop\` used as a value yields its break value (int, string, labeled)\n"
else
  printf "  FAIL  loop as a value: [%s]\n" "$(printf '%s' "$lvout" | tr '\n' '|')"; status=1
fi

# the five sema rules §8 asks for, each reported with a location
lbdiag=0
lbcase() { # <name> <code> <program>
  printf '%s' "$3" > $SCRATCH/opo_lbd.opo
  lrc=0; ./build/opo check $SCRATCH/opo_lbd.opo >$SCRATCH/lbd.txt 2>&1 || lrc=$?
  if [ "$lrc" -ne 0 ] && grep -q "opo_lbd.opo:[0-9]*:[0-9]*: error\[$2\]" $SCRATCH/lbd.txt; then
    lbdiag=$((lbdiag + 1))
  else
    printf "  FAIL  %s: rc=%s (%s)\n" "$1" "$lrc" "$(tr '\n' ' ' < $SCRATCH/lbd.txt)"; status=1
  fi
}
lbcase "break names no enclosing loop" E0060 'profile app
func main(ctx: Context) throws {
  for i in 0..<3 { break :nosuch }
}
'
lbcase "continue names no enclosing loop" E0060 'profile app
func main(ctx: Context) throws {
  for i in 0..<3 { continue :nosuch }
}
'
lbcase "a label may not shadow an enclosing one" E0061 'profile app
func main(ctx: Context) throws {
  dup: for i in 0..<3 {
    dup: for j in 0..<3 { break :dup }
  }
}
'
lbcase "break with a value in a statement loop" E0062 'profile app
func main(ctx: Context) throws {
  var i = 0
  while i < 3 { i += 1 break i }
}
'
lbcase "break values of one loop must agree" E0063 'profile app
func main(ctx: Context) throws {
  var i = 0
  let x = loop { i += 1 if i == 1 { break 1 } else { break "two" } }
  ctx.io.println(format("{}", x))
}
'
lbcase "a value loop must break with a value" E0064 'profile app
func main(ctx: Context) throws {
  var i = 0
  let x = loop { i += 1 if i == 3 { break } }
  ctx.io.println(format("{}", x))
}
'
if [ "$lbdiag" = "6" ]; then
  printf "  ok    the six §8 loop diagnostics fire with a file:line:col\n"
fi

# a bare `break` used to format as `break break`; a labeled one must keep its
# label, and `break v` its value, through a format round-trip
cat > $SCRATCH/opo_lfmt.opo <<'LFEOF'
profile app
func main(ctx: Context) throws {
  var i = 0
  top: while i < 9 {
    i += 1
    if i == 2 { continue :top }
    if i == 3 { break :top }
    if i == 4 { break }
    continue
  }
  let v = loop { if i > 0 { break i * 2 } }
  ctx.io.println(format("{}", v))
}
LFEOF
./build/opo fmt $SCRATCH/opo_lfmt.opo > $SCRATCH/lfmt1.opo 2>&1 || true
nbb=$(grep -c 'break break' $SCRATCH/lfmt1.opo) || true
nlb=$(grep -c 'break :top' $SCRATCH/lfmt1.opo) || true
nlc=$(grep -c 'continue :top' $SCRATCH/lfmt1.opo) || true
nbv=$(grep -c 'break i \* 2' $SCRATCH/lfmt1.opo) || true
ntl=$(grep -c 'top: while i < 9' $SCRATCH/lfmt1.opo) || true
./build/opo ast $SCRATCH/opo_lfmt.opo > $SCRATCH/lfa0 2>&1 || true
./build/opo ast $SCRATCH/lfmt1.opo > $SCRATCH/lfa1 2>&1 || true
if [ "$nbb" = "0" ] && [ "$nlb" = "1" ] && [ "$nlc" = "1" ] && [ "$nbv" = "1" ] \
   && [ "$ntl" = "1" ] && diff -q $SCRATCH/lfa0 $SCRATCH/lfa1 >/dev/null 2>&1; then
  printf "  ok    opo fmt round-trips loop labels, \`break :l\` and \`break v\`\n"
else
  printf "  FAIL  fmt: breakbreak=%s :top=%s cont=%s val=%s label=%s\n" \
    "$nbb" "$nlb" "$nlc" "$nbv" "$ntl"; status=1
fi

# the native aarch64 backend: every break/continue used to be E9001, so this
# control flow could not be compiled at all. It must now match the C backend
# byte for byte — it branches to a per-loop label instead of a C `goto`.
nlblout=$(./build/opo native $SCRATCH/opo_lbl.opo 2>&1) || true
if [ "$nlblout" = "$lblexp" ]; then
  printf "  ok    native: labeled break/continue match the C backend\n"
else
  printf "  FAIL  native labeled: [%s]\n" "$(printf '%s' "$nlblout" | tr '\n' '|')"; status=1
fi

# three loop levels, a labeled value loop broken from a nested for, and a defer
cat > $SCRATCH/opo_nlbl3.opo <<'N3EOF'
profile app
func hunt(ctx: Context, limit: i64) -> i64 {
  defer ctx.io.println("defer")
  var hits = 0
  a: for i in 0..<limit {
    b: while true {
      c: loop {
        hits += 1
        if hits == 2 { continue :b }
        if hits == 4 { break :a }
        break :c
      }
      if hits > 8 { break :b }
    }
  }
  return hits
}
func main(ctx: Context) throws {
  ctx.io.println(format("hits {}", hunt(ctx, 5)))
  let sq = outer: loop {
    for k in 0..<10 {
      if k == 5 { break :outer k * k }
    }
    break 0
  }
  ctx.io.println(format("sq {}", sq))
}
N3EOF
n3exp='defer
hits 4
sq 25'
cn3=$(./build/opo run $SCRATCH/opo_nlbl3.opo 2>&1) || true
nn3=$(./build/opo native $SCRATCH/opo_nlbl3.opo 2>&1) || true
if [ "$cn3" = "$n3exp" ] && [ "$nn3" = "$n3exp" ]; then
  printf "  ok    native: break out of three levels, defer once, labeled loop value\n"
else
  printf "  FAIL  native three-level: C=[%s] native=[%s]\n" \
    "$(printf '%s' "$cn3" | tr '\n' '|')" "$(printf '%s' "$nn3" | tr '\n' '|')"; status=1
fi

# a loop value of each scalar class — a bool must still render true/false and an
# f64 must travel in d0, not be truncated through x0
cat > $SCRATCH/opo_nlv.opo <<'NLVEOF'
profile app
func main(ctx: Context) throws {
  var n = 0
  let doubled = loop {
    n += 1
    if n == 4 { break n * 10 }
  }
  var m = 0
  let word = loop {
    m += 1
    if m == 2 { break "two" }
  }
  var t = 0
  let flag = loop {
    t += 1
    if t == 3 { break true }
  }
  var u = 0
  let half = loop {
    u += 1
    if u == 2 { break 1.5 }
  }
  var q = 0
  spin: loop {
    q += 1
    if q < 3 { continue :spin }
    break
  }
  ctx.io.println(format("{} {} {} {} {}", doubled, word, flag, half, q))
}
NLVEOF
nlvexp='40 two true 1.5 3'
cnlv=$(./build/opo run $SCRATCH/opo_nlv.opo 2>&1) || true
nnlv=$(./build/opo native $SCRATCH/opo_nlv.opo 2>&1) || true
if [ "$cnlv" = "$nlvexp" ] && [ "$nnlv" = "$nlvexp" ]; then
  printf "  ok    native: loop values of every scalar class (int, string, bool, f64)\n"
else
  printf "  FAIL  native loop value: C=[%s] native=[%s]\n" "$cnlv" "$nnlv"; status=1
fi

# a value that does not fit one register must be refused, not truncated
lbagg=0
for lbv in 'P{ x: 7 }' 'xs'; do
  printf 'profile app\nstruct P { x: i64 }\nfunc main(ctx: Context) throws {\n  var n = 0\n  let xs = [1, 2, 3]\n  let v = loop {\n    n += 1\n    if n == 2 { break %s }\n  }\n  ctx.io.println(format("{}", n))\n}\n' "$lbv" \
    > $SCRATCH/opo_lbagg.opo
  lcr=0; ./build/opo run $SCRATCH/opo_lbagg.opo >$SCRATCH/lbagg_c.txt 2>&1 || lcr=$?
  lnr=0; ./build/opo native $SCRATCH/opo_lbagg.opo >$SCRATCH/lbagg_n.txt 2>&1 || lnr=$?
  if [ "$lcr" -ne 0 ] && [ "$lnr" -ne 0 ] \
     && grep -q "opo_lbagg.opo:[0-9]*:[0-9]*: error\[E9001\]" $SCRATCH/lbagg_c.txt \
     && grep -q "opo_lbagg.opo:6:11: error\[E9001\]: .*not a scalar" $SCRATCH/lbagg_n.txt; then
    lbagg=$((lbagg + 1))
  else
    printf "  FAIL  break %s: C rc=%s (%s) native rc=%s (%s)\n" "$lbv" "$lcr" \
      "$(tr '\n' ' ' < $SCRATCH/lbagg_c.txt)" "$lnr" "$(tr '\n' ' ' < $SCRATCH/lbagg_n.txt)"; status=1
  fi
done
if [ "$lbagg" = "2" ]; then
  printf "  ok    a struct or slice loop value is E9001 with a location in both backends\n"
fi

# Three places a `break` can appear to sit in a loop without actually being in
# one, each of which used to lower to a bare C `break` that bound to the wrong
# thing. `select` lowers to a poll loop of its own, so a break leaving the
# enclosing opossum loop must jump past both.
cat > $SCRATCH/opo_lsel.opo <<'LSEOF'
profile app
func feed(ch: Channel<i64>) {
  for i in 0..<5 { ch <- i }
}
func main(ctx: Context) throws {
  let jobs = Channel<i64>(4)
  go feed(jobs)
  var seen = 0
  drain: loop {
    select {
      v = <- jobs => {
        seen += v
        if v == 3 { break :drain }
      }
    }
  }
  ctx.io.println(format("seen {}", seen))
}
LSEOF
lselout=$(./build/opo run $SCRATCH/opo_lsel.opo 2>&1) || true
lselgoto=0
OPO_TMP_PREFIX=$SCRATCH/lselgen ./build/opo run $SCRATCH/opo_lsel.opo >/dev/null 2>&1 || true
if [ -f $SCRATCH/lselgen.c ]; then
  lselgoto=$(grep -c 'goto __opo_b' $SCRATCH/lselgen.c) || true
fi
if [ "$lselout" = "seen 6" ] && [ "$lselgoto" -ge 1 ]; then
  printf "  ok    a break leaving a loop from a select arm jumps past the poll loop\n"
else
  printf "  FAIL  select-arm break: [%s] gotos=%s\n" "$lselout" "$lselgoto"; status=1
fi

# a `defer` body runs at function exit, where no loop is open: a `break` there
# used to emit a bare C `break` into whatever loop happened to surround the exit.
# Then it was E9001; now the defer itself is refused, as any defer in a loop is
# (E0074, §10), and a `break` in a defer outside a loop names no loop (E0003).
cat > $SCRATCH/opo_ldef.opo <<'LDEOF'
profile app
func main(ctx: Context) throws {
  for i in 0..<3 {
    defer { break }
    ctx.io.println("x")
  }
}
LDEOF
printf 'profile app\nfunc main(ctx: Context) throws {\n  defer { break }\n  ctx.io.println("x")\n}\n' > $SCRATCH/opo_ldef0.opo
ldr=0; ./build/opo run $SCRATCH/opo_ldef.opo >$SCRATCH/ldef.txt 2>&1 || ldr=$?
ldr0=0; ./build/opo run $SCRATCH/opo_ldef0.opo >$SCRATCH/ldef0.txt 2>&1 || ldr0=$?
if [ "$ldr" -ne 0 ] && grep -q "opo_ldef.opo:4:5: error\[E0074\]" $SCRATCH/ldef.txt &&
   [ "$ldr0" -ne 0 ] && grep -q "opo_ldef0.opo:3:11: error\[E0003\]: \`break\` outside of a loop" $SCRATCH/ldef0.txt; then
  printf "  ok    a break inside a defer body never reaches C: E0074 in a loop, E0003 outside one\n"
else
  printf "  FAIL  defer break: rc=%s (%s) / rc=%s (%s)\n" "$ldr" "$(tr '\n' ' ' < $SCRATCH/ldef.txt)" \
    "$ldr0" "$(tr '\n' ' ' < $SCRATCH/ldef0.txt)"; status=1
fi

# a lambda body is its own function, so it encloses no loop of its surroundings
lblam=0
for lbody in 'break' 'break :outer' 'continue' 'continue :outer'; do
  printf 'profile app\nfunc main(ctx: Context) throws {\n  outer: for i in 0..<3 {\n    let f = (x: i64) => {\n      %s\n    }\n    f(i)\n  }\n}\n' "$lbody" \
    > $SCRATCH/opo_llam.opo
  llr=0; ./build/opo check $SCRATCH/opo_llam.opo >$SCRATCH/llam.txt 2>&1 || llr=$?
  if [ "$llr" -ne 0 ] && grep -q "opo_llam.opo:5:[0-9]*: error\[E0003\]: .*outside of a loop" $SCRATCH/llam.txt; then
    lblam=$((lblam + 1))
  else
    printf "  FAIL  lambda %s: rc=%s (%s)\n" "$lbody" "$llr" "$(tr '\n' ' ' < $SCRATCH/llam.txt)"; status=1
  fi
done
if [ "$lblam" = "4" ]; then
  printf "  ok    break/continue in a lambda body names no enclosing loop\n"
fi

# The self-hosted backend has no labels and no `loop` at all. It used to accept
# them and emit a program that quietly did nothing — `outer: for` fell out of its
# error recovery and the labels on break/continue were dropped. Each one is now
# marked NK.unsup, which F28 turns into a file:line:col error[E9001] on stderr, a
# non-zero exit, and not one byte of assembly — the same contract as every other
# construct the self-hosted backend cannot lower.
lbsh=0
lbshcase() { # <name> <fragment of the expected message> <body of run()>
  printf 'profile app\nfunc run() -> i32 {\n%s}\n' "$3" > $SCRATCH/opo_shlbl.opo
  set +e
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_shlbl.opo \
    > $SCRATCH/opo_shlbl.s 2> $SCRATCH/shlbl.txt
  shrc=$?
  set -e
  if [ "$shrc" = "0" ]; then
    printf "  FAIL  selfhost %s: accepted the probe (exit 0)\n" "$1"; status=1
  elif [ -s $SCRATCH/opo_shlbl.s ]; then
    printf "  FAIL  selfhost %s: wrote assembly instead of refusing\n" "$1"; status=1
  elif ! grep -qE "opo_shlbl\.opo:[0-9]+:[0-9]+: error\[E9001\]: self-hosted backend does not support " \
          $SCRATCH/shlbl.txt; then
    printf "  FAIL  selfhost %s: no file:line:col E9001 (%s)\n" "$1" \
      "$(head -2 $SCRATCH/shlbl.txt | tr '\n' ' ')"; status=1
  elif ! grep -qF "$2" $SCRATCH/shlbl.txt; then
    printf "  FAIL  selfhost %s: diagnostic never mentions '%s' (%s)\n" "$1" "$2" \
      "$(head -2 $SCRATCH/shlbl.txt | tr '\n' ' ')"; status=1
  else
    lbsh=$((lbsh + 1))
  fi
}
lbshcase "labeled for" '`a labeled loop`' '  var t = 0
  outer: for i in 0..<3 {
    for j in 0..<3 { if j == 1 { continue :outer } }
    t = t + 1
  }
  return t
'
lbshcase "labeled while" '`a labeled loop`' '  var i = 0
  spin: while i < 3 { i = i + 1  break :spin }
  return i
'
lbshcase "labeled break in a plain loop" 'a labeled `break`/`continue`' '  var i = 0
  while i < 3 { i = i + 1  if i == 2 { break :gone } }
  return i
'
lbshcase "loop as a statement" '``loop`` here yet' '  var t = 0
  loop { t = t + 1  if t == 3 { break } }
  return t
'
lbshcase "loop as a value" '`loop` as a value' '  var n = 0
  let v = loop { n = n + 1  if n == 4 { break n } }
  return v
'
if [ "$lbsh" = "5" ]; then
  printf "  ok    the self-hosted backend refuses labels and \`loop\`, and says so\n"
fi

# ...and plain break/continue in the self-hosted backend still work
cat > $SCRATCH/opo_shbc.opo <<'SBEOF'
profile app
func run() -> i32 {
  var t = 0
  var i = 0
  while i < 5 {
    i = i + 1
    if i == 2 { continue }
    if i == 5 { break }
    t = t + i
  }
  for j in 0..<6 {
    if j == 3 { continue }
    if j == 5 { break }
    t = t + 10
  }
  return i32(t)
}
SBEOF
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_shbc.opo > $SCRATCH/opo_shbc.s 2>/dev/null
clang $SCRATCH/opo_shbc.s -o $SCRATCH/opo_shbcbin 2>/dev/null
set +e; $SCRATCH/opo_shbcbin; shbcrc=$?; set -e
if [ "$shbcrc" = "48" ]; then
  printf "  ok    self-hosted plain break/continue still run (8 + 40 = 48)\n"
else
  printf "  FAIL  selfhost plain break/continue returned %s (expected 48)\n" "$shbcrc"; status=1
fi

# A value loop is typed before its body is emitted, so a `break` value naming a
# local declared inside that body had no type yet and the C backend refused a
# program the native one compiled. Both must now agree.
cat > $SCRATCH/opo_lnest.opo <<'LNEOF'
profile app
func nested() -> i64 {
  let x = loop {
    let y = loop { break 2 }
    break y * 20
  }
  return x
}
func main(ctx: Context) throws {
  ctx.io.println(format("{}", nested()))
}
test "labels and loop values inside a test block" {
  var t = 0
  a: for i in 0..<4 {
    for j in 0..<4 {
      if j == 1 { continue :a }
      if i == 3 { break :a }
      t += 1
    }
  }
  assert(t == 3)
  var n = 0
  let v = loop {
    n += 1
    if n == 3 { break n * 7 }
  }
  assert(v == 21)
}
LNEOF
cln=$(./build/opo run $SCRATCH/opo_lnest.opo 2>&1) || true
nln=$(./build/opo native $SCRATCH/opo_lnest.opo 2>&1) || true
lntest=$(./build/opo test $SCRATCH/opo_lnest.opo 2>&1 | tail -1) || true
if [ "$cln" = "40" ] && [ "$nln" = "40" ] && [ "$lntest" = "all 1 tests passed" ]; then
  printf "  ok    a value loop nested in a value loop, and labels inside a test block\n"
else
  printf "  FAIL  nested loop values: C=[%s] native=[%s] test=[%s]\n" "$cln" "$nln" "$lntest"; status=1
fi

# the frame stack is 32 deep: exactly 32 levels work, deeper is refused with a
# location rather than emitted with the wrong branch target
lbdeep() { # <levels> -> writes $SCRATCH/opo_ldeep.opo
  { printf 'profile app\nfunc main(ctx: Context) throws {\n  var hits = 0\n'
    i=0
    while [ "$i" -lt "$1" ]; do printf '  l%s: for i%s in 0..<2 {\n' "$i" "$i"; i=$((i + 1)); done
    printf '  hits += 1\n  break :l0\n'
    i=0
    while [ "$i" -lt "$1" ]; do printf '  }\n'; i=$((i + 1)); done
    printf '  ctx.io.println(format("hits {}", hits))\n}\n'
  } > $SCRATCH/opo_ldeep.opo
}
lbdeep 32
c32=$(./build/opo run $SCRATCH/opo_ldeep.opo 2>&1) || true
n32=$(./build/opo native $SCRATCH/opo_ldeep.opo 2>&1) || true
lbdeep 40
d40c=0; ./build/opo run $SCRATCH/opo_ldeep.opo >$SCRATCH/ldeep_c.txt 2>&1 || d40c=$?
d40n=0; ./build/opo native $SCRATCH/opo_ldeep.opo >$SCRATCH/ldeep_n.txt 2>&1 || d40n=$?
if [ "$c32" = "hits 1" ] && [ "$n32" = "hits 1" ] && [ "$d40c" -ne 0 ] && [ "$d40n" -ne 0 ] \
   && grep -q "opo_ldeep.opo:[0-9]*:[0-9]*: error\[E9001\]: .*nested this deeply" $SCRATCH/ldeep_c.txt \
   && grep -q "opo_ldeep.opo:[0-9]*:[0-9]*: error\[E9001\]: .*nested this deeply" $SCRATCH/ldeep_n.txt; then
  printf "  ok    32 nesting levels work in both backends; deeper is E9001 with a location\n"
else
  printf "  FAIL  deep nesting: 32 C=[%s] native=[%s]; 40 rc C=%s native=%s\n" \
    "$c32" "$n32" "$d40c" "$d40n"; status=1
fi

echo
echo "== §14 imports: every backend resolves them, not just opo run =="
# `opo native`, `opo obj` and `opo elf` parsed and analyzed the main file alone,
# so a program that imported a module was compiled with the module's functions
# simply missing: `opo native examples/lib/stdlib.opo` failed to link `_clampI`
# (F27). They now splice imported modules in exactly as `opo run` does.
stdexp="2^10 = 1024 gcd(48,36) = 12 clamp(15,0,10) = 10 "
for drv in run native obj; do
  dout=$(./build/opo $drv ../examples/lib/stdlib.opo 2>/dev/null | tr '\n' ' ')
  if [ "$dout" = "$stdexp" ]; then
    printf "  ok    opo %s resolves std.math for stdlib.opo (was: undefined _clampI)\n" "$drv"
  else
    printf "  FAIL  opo %s stdlib.opo output was: %s\n" "$drv" "$dout"; status=1
  fi
done
# and a bare-metal ELF carries the imported module's code too
printf 'profile core\npub func greet() -> string { return "hello from an imported module" }\n' \
  > $SCRATCH/opo_elfmod.opo
printf 'profile core\nimport { greet } from opo_elfmod\n\nfunc main() {\n  println(greet())\n}\n' \
  > $SCRATCH/opo_elfmain.opo
if ./build/opo elf $SCRATCH/opo_elfmain.opo -o $SCRATCH/opo_elfmain.elf >/dev/null 2>&1 \
   && file $SCRATCH/opo_elfmain.elf | grep -q "ELF 64-bit LSB executable, ARM aarch64"; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_elfmain.elf \
      >$SCRATCH/opo_elfq.txt 2>&1 &
    eqpid=$!
    sleep 3
    kill "$eqpid" >/dev/null 2>&1; wait "$eqpid" 2>/dev/null
    if grep -q "hello from an imported module" $SCRATCH/opo_elfq.txt; then
      printf "  ok    opo elf resolves imports: the ELF boots and prints the module's string\n"
    else
      printf "  FAIL  imported-module ELF printed: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_elfq.txt)"; status=1
    fi
  else
    printf "  skip  QEMU not installed — imported-module ELF boot not exercised\n"
  fi
else
  printf "  FAIL  opo elf did not emit an aarch64 ELF for a program with an import\n"; status=1
fi

echo
echo "== §14 visibility: pub crosses a module boundary, nothing else does =="
# `pub` makes a declaration visible outside its module and the default is
# module-private, but a selective import of a NON-pub function used to succeed
# (F26) and another module's private fields and methods were freely reachable —
# which is what makes the §17 refinement pattern work: outside its module
# `NonZero{ value: 0 }` must be rejected so `NonZero.from` is the only way in.
cat > $SCRATCH/opo_vis_mod.opo <<'PROG'
profile app
pub func helper(x: i32) -> i32 { return x * 10 }
func secret(x: i32) -> i32 { return x + 1 }
pub func viaSecret(x: i32) -> i32 { return secret(x) }
PROG
# a second module for the struct rules (`Counter.make` is more than opo native
# lowers today, and a module is spliced in whole even when only part is used)
cat > $SCRATCH/opo_vis_str.opo <<'PROG'
profile app
pub struct Counter {
  n: i32
  pub func make(v: i32) -> Counter { return Counter{ n: v } }
  pub func get(self) -> i32 { return self.n }
  func bump(self) -> i32 { return self.n + 1 }
}
PROG

# every driver agrees: the rule lives in sema, so `check`, `run`, `build` and
# `native` all report it and all exit non-zero
vis_rejects() {   # $1 = label, $2 = program, $3 = code, $4 = line, $5 = name
  vn=0
  for spec in "check" "run" "native" "build -o $SCRATCH/opo_vis_bin"; do
    set +e; ./build/opo $spec "$2" > $SCRATCH/opo_vis_out.txt 2>&1; vrc=$?; set -e
    if [ "$vrc" -ne 0 ] && \
       grep -q "$2:$4:[0-9]*: error\[$3\]: .$5. is private to module" $SCRATCH/opo_vis_out.txt; then
      vn=$((vn + 1))
    else
      printf "  FAIL  %s: opo %s rc=%s out=%s\n" "$1" "$spec" "$vrc" \
        "$(tr '\n' ' ' < $SCRATCH/opo_vis_out.txt)"; status=1
    fi
  done
  if [ "$vn" = "4" ]; then
    printf "  ok    %s (%s at line %s, all four drivers)\n" "$1" "$3" "$4"
  fi
}

printf 'profile app\nimport { secret } from opo_vis_mod\n\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", secret(4)))\n}\n' \
  > $SCRATCH/opo_vis_imp.opo
vis_rejects "importing a non-pub function is rejected" $SCRATCH/opo_vis_imp.opo E0046 2 secret

printf 'profile app\nimport { helper } from opo_vis_mod\n\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", secret(4) + helper(1)))\n}\n' \
  > $SCRATCH/opo_vis_use.opo
vis_rejects "calling another module's non-pub function is rejected" $SCRATCH/opo_vis_use.opo E0046 5 secret

printf 'profile app\nimport { Counter } from opo_vis_str\n\nfunc main(ctx: Context) {\n  let c = Counter{ n: 3 }\n  ctx.io.println(format("{}", c.get()))\n}\n' \
  > $SCRATCH/opo_vis_lit.opo
vis_rejects "naming a non-pub field in a struct literal is rejected (§17)" \
  $SCRATCH/opo_vis_lit.opo E0047 5 'Counter.n'

printf 'profile app\nimport { Counter } from opo_vis_str\n\nfunc main(ctx: Context) {\n  let c = Counter{ 3 }\n  ctx.io.println(format("{}", c.get()))\n}\n' \
  > $SCRATCH/opo_vis_pos.opo
vis_rejects "filling a non-pub field positionally is rejected too (§17)" \
  $SCRATCH/opo_vis_pos.opo E0047 5 'Counter.n'

printf 'profile app\nimport { Counter } from opo_vis_str\n\nfunc peek(c: Counter) -> i32 { return c.n }\n\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", peek(Counter.make(3))))\n}\n' \
  > $SCRATCH/opo_vis_fld.opo
vis_rejects "reading another module's non-pub field is rejected" \
  $SCRATCH/opo_vis_fld.opo E0047 4 'Counter.n'

printf 'profile app\nimport { Counter } from opo_vis_str\n\nfunc peek(c: Counter) -> i32 { return c.bump() }\n\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", peek(Counter.make(3))))\n}\n' \
  > $SCRATCH/opo_vis_meth.opo
vis_rejects "calling another module's non-pub method is rejected" \
  $SCRATCH/opo_vis_meth.opo E0047 4 'Counter.bump'

# the other side of the rule: what is pub still crosses, and a pub function may
# use its own module's private helper
printf 'profile app\nimport { Counter } from opo_vis_str\n\nfunc peek(c: Counter) -> i32 { return c.get() }\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", peek(Counter.make(1))))\n}\n' \
  > $SCRATCH/opo_vis_ok.opo
set +e; ./build/opo check $SCRATCH/opo_vis_ok.opo >/dev/null 2>&1; okrc=$?; set -e
printf 'profile app\nimport { viaSecret } from opo_vis_mod\n\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", viaSecret(1)))\n}\n' \
  > $SCRATCH/opo_vis_ok2.opo
ok2=$(./build/opo run $SCRATCH/opo_vis_ok2.opo 2>&1 | tr -d '\n')
if [ "$okrc" = "0" ] && [ "$ok2" = "2" ]; then
  printf "  ok    pub declarations cross the boundary, and a pub function may call its module's private helper\n"
else
  printf "  FAIL  pub across modules: check rc=%s viaSecret printed '%s'\n" "$okrc" "$ok2"; status=1
fi

# within one module everything stays visible: the same shapes, one file
cat > $SCRATCH/opo_vis_one.opo <<'PROG'
profile app
struct Counter {
  n: i32
  func bump(self) -> i32 { return self.n + 1 }
}
func secret(x: i32) -> i32 { return x + 1 }
func main(ctx: Context) {
  let c = Counter{ n: 3 }
  ctx.io.println(format("{} {} {}", c.n, c.bump(), secret(9)))
}
PROG
oneout=$(./build/opo run $SCRATCH/opo_vis_one.opo 2>&1 | tr -d '\n')
if [ "$oneout" = "3 4 10" ]; then
  printf "  ok    inside one module a non-pub field, method and function stay visible\n"
else
  printf "  FAIL  single-module visibility printed: %s\n" "$oneout"; status=1
fi

# a diagnostic raised inside an imported module names that module's file, not
# the program being compiled (every token knows the buffer it was lexed from)
cat > $SCRATCH/opo_vis_badmod.opo <<'PROG'
profile app
pub func bad() -> i32 {
  let x: i8 = 300
  return x
}
PROG
printf 'profile app\nimport { bad } from opo_vis_badmod\n\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", bad()))\n}\n' \
  > $SCRATCH/opo_vis_badmain.opo
set +e; ./build/opo check $SCRATCH/opo_vis_badmain.opo > $SCRATCH/opo_vis_badout.txt 2>&1; brc=$?; set -e
if [ "$brc" -ne 0 ] && grep -q "opo_vis_badmod.opo:3:15: error\[E0044\]" $SCRATCH/opo_vis_badout.txt; then
  printf "  ok    an error inside an imported module is reported against that module's file\n"
else
  printf "  FAIL  imported-module diagnostic was: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_vis_badout.txt)"; status=1
fi

echo
echo "== §14 imports: whole module, 'as' alias, and 'pub import' re-export =="
# Only selective `import { … } from a.b` was wired into the resolver: `import
# std.math` then `std.math.absI(-3)`, `import std.math as m` then `m.maxI(1, 2)`
# and `pub import { X } from a.b` parsed but did not resolve (F27).
modout=$(./build/opo run ../examples/lib/modules.opo 2>/dev/null | tr '\n' ' ')
if [ "$modout" = "abs = 3 max = 2 min = 4 20/4 = 5 double = 8 " ]; then
  printf "  ok    modules.opo runs (import a.b, import a.b as m, selective, pub import re-export)\n"
else
  printf "  FAIL  modules.opo output was: %s\n" "$modout"; status=1
fi
modt=$(./build/opo test ../examples/lib/modules.opo 2>/dev/null | grep -c "^ok  " || true)
if [ "$modt" = "2" ]; then
  printf "  ok    modules.opo tests pass (qualified calls in test bodies; §17 refinement)\n"
else
  printf "  FAIL  modules.opo passed %s/2 tests\n" "$modt"; status=1
fi

# the same two forms, compiled by both backends
cat > $SCRATCH/opo_whole_mod.opo <<'PROG'
profile app
pub func helper(x: i32) -> i32 { return x * 10 }
func secret(x: i32) -> i32 { return x + 1 }
pub func viaSecret(x: i32) -> i32 { return secret(x) }
PROG
cat > $SCRATCH/opo_whole_main.opo <<'PROG'
profile app
import opo_whole_mod
import opo_whole_mod as h

func main(ctx: Context) {
  ctx.io.println(format("{} {} {}", opo_whole_mod.helper(5), h.helper(7),
                        h.viaSecret(1)))
}
PROG
wexp="50 70 2"
wc_out=$(./build/opo run $SCRATCH/opo_whole_main.opo 2>&1 | tr -d '\n')
wn_out=$(./build/opo native $SCRATCH/opo_whole_main.opo 2>&1 | tr -d '\n')
if [ "$wc_out" = "$wexp" ] && [ "$wn_out" = "$wexp" ]; then
  printf "  ok    import a.b and import a.b as m resolve in both backends (50 70 2)\n"
else
  printf "  FAIL  whole-module import: C=[%s] native=[%s]\n" "$wc_out" "$wn_out"; status=1
fi
# a qualifier is only in scope in the module that wrote the import
printf 'profile app\nimport { helper } from opo_whole_mod\n\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", helper(1)))\n}\n' \
  > $SCRATCH/opo_whole_noqual.opo
set +e; ./build/opo check $SCRATCH/opo_whole_noqual.opo >/dev/null 2>&1; nqrc=$?; set -e
if [ "$nqrc" = "0" ]; then
  printf "  ok    a selective import still brings the bare name in\n"
else
  printf "  FAIL  selective import broke: rc=%s\n" "$nqrc"; status=1
fi

# a `pub import` re-exports; the re-exported name is usable one module further out
cat > $SCRATCH/opo_reexp_mid.opo <<'PROG'
profile app
pub import { helper } from opo_whole_mod
pub func twice(x: i32) -> i32 { return helper(x) * 2 }
PROG
cat > $SCRATCH/opo_reexp_main.opo <<'PROG'
profile app
import { twice, helper } from opo_reexp_mid

func main(ctx: Context) {
  ctx.io.println(format("{} {}", twice(3), helper(4)))
}
PROG
rex=$(./build/opo run $SCRATCH/opo_reexp_main.opo 2>&1 | tr -d '\n')
if [ "$rex" = "60 40" ]; then
  printf "  ok    pub import { X } from a.b re-exports X to this module's importers\n"
else
  printf "  FAIL  pub import re-export printed: %s\n" "$rex"; status=1
fi

echo
echo "== a '[N]T' local owns N elements in both backends =="
# The native backend sized a '[N]T' local from its initializer, not from N: an
# array declared without one was stored as {NULL, 0}, so '.len' was 0 and every
# index read through a null pointer, and a literal shorter than N left the view
# spanning only the values given. It also read '[N]T''s element type from the
# length expression (kids[0] is N, not T), so a '[2]f32' parameter lost its
# float flag and its elements came back as the integers their bits spell.
cat > $SCRATCH/opo_narr.opo <<'NAEOF'
profile app
func total(xs: []u8) -> i64 {
  var s: i64 = 0
  for x in xs { s = s + i64(x) }
  return s
}
func second(s: [2]f32) -> f64 { return f64(s[1]) }
func main(ctx: Context) {
  var buf: [8]u8
  var n: i64
  buf[0] = 5
  buf[3] = 7
  ctx.io.println(format("{} {} {} {} {}", n, buf.len, buf[0], buf[1], total(buf)))
  var short: [4]i64 = [1, 2]
  ctx.io.println(format("{} {} {}", short.len, short[1], short[3]))
  var fs: [2]f32 = [1.5, 2.5]
  ctx.io.println(format("{}", second(fs)))
  var names: [2]string
  ctx.io.println(format("[{}] {}", names[0], names.len))
}
NAEOF
naexp="0 8 5 0 12|4 2 0|2.5|[] 2|"
nac=$(./build/opo run $SCRATCH/opo_narr.opo 2>&1 | tr '\n' '|' || true)
if [ "$nac" = "$naexp" ]; then
  printf "  ok    C: an array declared without a literal is N zeroed elements\n"
else
  printf "  FAIL  C array-local output: %s (want %s)\n" "$nac" "$naexp"; status=1
fi
nan=$(./build/opo native $SCRATCH/opo_narr.opo 2>&1 | tr '\n' '|' || true)
if [ "$nan" = "$naexp" ]; then
  printf "  ok    native: a '[N]T' local matches the C backend exactly\n"
else
  printf "  FAIL  native array-local output: %s (want %s)\n" "$nan" "$naexp"; status=1
fi
# the old bugs, precisely: len 0 for a declared-but-uninitialized array, and a
# f32 element read as an integer
case "$nan" in
  *"0 0 "*) printf "  FAIL  native still sizes an array local from its initializer\n"; status=1 ;;
  *) printf "  ok    native: '.len' of an uninitialized '[8]u8' is 8, not 0\n" ;;
esac
case "$nan" in
  *e+1*) printf "  FAIL  native still reads a [2]f32 element as an integer\n"; status=1 ;;
  *) printf "  ok    native: a '[2]f32' parameter keeps its elements as floats\n" ;;
esac
# a '[N]T' whose length is a const folds; one that is not a constant is refused
cat > $SCRATCH/opo_narr_const.opo <<'NAEOF'
profile app
const N = 3
func main(ctx: Context) {
  var buf: [N]i64
  buf[2] = 9
  ctx.io.println(format("{} {} {}", buf.len, buf[0], buf[2]))
}
NAEOF
ncexp="3 0 9|"
ncc=$(./build/opo run $SCRATCH/opo_narr_const.opo 2>&1 | tr '\n' '|' || true)
if [ "$ncc" = "$ncexp" ]; then
  printf "  ok    C: a '[N]T' length written as a const folds\n"
else
  printf "  FAIL  C const-length array: %s (want %s)\n" "$ncc" "$ncexp"; status=1
fi
fdef_native_loud "a const-length array local" "$ncexp" $SCRATCH/opo_narr_const.opo
# more values than the array holds is a diagnostic in both backends, never a
# silently longer array
printf 'profile app\nfunc main(ctx: Context) {\n  var buf: [2]i64 = [1, 2, 3]\n  ctx.io.println(buf.len)\n}\n' \
  > $SCRATCH/opo_narr_over.opo
if ./build/opo run $SCRATCH/opo_narr_over.opo >$SCRATCH/nao.txt 2>&1; then
  printf "  FAIL  C accepted more values than the array holds\n"; status=1
elif grep -q "opo_narr_over.opo:3:7: error\[E9001\]" $SCRATCH/nao.txt; then
  printf "  ok    C: more values than a '[2]i64' holds is error[E9001] at 3:7\n"
else
  printf "  FAIL  C overlong array literal: %s\n" "$(tr '\n' ' ' < $SCRATCH/nao.txt)"; status=1
fi
if ./build/opo native $SCRATCH/opo_narr_over.opo >$SCRATCH/naon.txt 2>&1; then
  printf "  FAIL  native accepted more values than the array holds\n"; status=1
elif grep -q "opo_narr_over.opo:3:7: error\[E9001\]" $SCRATCH/naon.txt; then
  printf "  ok    native: more values than a '[2]i64' holds is error[E9001] at 3:7\n"
else
  printf "  FAIL  native overlong array literal: %s\n" "$(tr '\n' ' ' < $SCRATCH/naon.txt)"; status=1
fi

echo
echo "== F27: nested type arguments (List<List<i64>>) =="
# The lexer reads the closing >> of a nested type-argument list as a shift, so
# every nested generic was a parse error ("expected an expression (near {)").
# The parser now consumes >> in halves wherever type arguments close, and
# a >> b is still a shift because a speculative parse that backtracks drops the
# half it took.
mxex="rows 3, cols 3, m[2][1] = 7|trace 12, total 36, halved 18|"
mx=$(./build/opo run ../examples/matrix.opo 2>&1 | tr '\n' '|' || true)
if [ "$mx" = "$mxex" ]; then
  printf "  ok    examples/matrix.opo: a List<List<i64>> builds, indexes and iterates\n"
else
  printf "  FAIL  matrix.opo printed: %s (want %s)\n" "$mx" "$mxex"; status=1
fi
fdef_native_loud "examples/matrix.opo" "$mxex" ../examples/matrix.opo
cat > $SCRATCH/opo_nest.opo <<'NGEOF'
profile app
struct Grid {
  rows: List<List<i64>>
}
func total(m: List<List<i64>>) -> i64 {
  var t: i64 = 0
  for row in m {
    for x in row {
      t += x
    }
  }
  return t
}
func main(ctx: Context) {
  var grid = List<List<i64>>{}
  for r in 0..<3 {
    var row = List<i64>{}
    for c in 0..<3 {
      row.append(r * 3 + c)
    }
    grid.append(row)
  }
  ctx.io.println(format("{} {} {} {}", grid.len, grid[2].len, grid[2][2], total(grid)))
  var words = List<List<string>>{}
  var w = List<string>{}
  w.append("ab")
  w.append("cde")
  words.append(w)
  ctx.io.println(format("{} {} {}", words.len, words[0][1], words[0][1].len))
  var deep = List<List<List<i64>>>{}
  var mid = List<List<i64>>{}
  var leaf = List<i64>{}
  leaf.append(7)
  mid.append(leaf)
  deep.append(mid)
  ctx.io.println(format("{} {} {} {}", deep.len, deep[0].len, deep[0][0].len, deep[0][0][0]))
  var g = Grid{ rows: List<List<i64>>{} }
  var gr = List<i64>{}
  gr.append(6)
  gr.append(7)
  g.rows.append(gr)
  ctx.io.println(format("{} {} {}", g.rows.len, g.rows[0][1], total(g.rows)))
  var a = List<i64>{}
  a.append(3)
  var xs: []List<i64> = [a, gr]
  ctx.io.println(format("{} {} {}", xs.len, xs[1].len, xs[1][1]))
  ctx.io.println(format("{} {} {}", 64 >> 3, 1 << 4, 5 > 2))
}
NGEOF
ngexp="3 3 8 36|1 cde 3|1 1 1 7|1 7 13|2 2 7|8 16 true|"
ng=$(./build/opo run $SCRATCH/opo_nest.opo 2>&1 | tr '\n' '|' || true)
if [ "$ng" = "$ngexp" ]; then
  printf "  ok    C: nested lists append, index twice, count and iterate; >> still shifts\n"
else
  printf "  FAIL  nested type args printed: %s (want %s)\n" "$ng" "$ngexp"; status=1
fi
# the old bug, precisely: >> closing two type-argument lists was a parse error
if ./build/opo ast $SCRATCH/opo_nest.opo >/dev/null 2>$SCRATCH/ngast.txt; then
  printf "  ok    List<List<i64>> parses (the closing >> is split, not a shift)\n"
else
  printf "  FAIL  nested type args still fail to parse: %s\n" "$(tr '\n' ' ' < $SCRATCH/ngast.txt)"; status=1
fi
# ...and a real shift is still a shift, not a half-consumed type-argument close
printf 'profile app\nfunc main(ctx: Context) {\n  let a = 64\n  let b = 2\n  ctx.io.println(format("{} {}", a >> b, a >> 2 >> 1))\n}\n' \
  > $SCRATCH/opo_shift.opo
sh1=$(./build/opo run $SCRATCH/opo_shift.opo 2>&1 | tr '\n' '|' || true)
if [ "$sh1" = "16 8|" ]; then
  printf "  ok    a >> b and a >> 2 >> 1 are shifts, not type arguments\n"
else
  printf "  FAIL  shift after the >> split printed: %s (want 16 8|)\n" "$sh1"; status=1
fi
# a nested type argument in a return type and a generic struct literal
printf 'profile app\nfunc rows() -> List<List<i64>> {\n  var m = List<List<i64>>{}\n  var r = List<i64>{}\n  r.append(5)\n  m.append(r)\n  return m\n}\nfunc main(ctx: Context) {\n  let m = rows()\n  ctx.io.println(format("{} {}", m.len, m[0][0]))\n}\n' \
  > $SCRATCH/opo_nestret.opo
nr=$(./build/opo run $SCRATCH/opo_nestret.opo 2>&1 | tr '\n' '|' || true)
if [ "$nr" = "1 5|" ]; then
  printf "  ok    C: a nested type argument works in a return type\n"
else
  printf "  FAIL  nested return type printed: %s (want 1 5|)\n" "$nr"; status=1
fi
fdef_native_loud "nested type arguments" "$ngexp" $SCRATCH/opo_nest.opo

echo
echo "== a generic instantiated with a parameterized type (Box<List<i64>>) =="
# Substitution replaced a type parameter with the head token of its argument
# only, so `T` bound to `List<i64>` became a bare `List` whose element type was
# then unknown — `b.value[0]` printed through %s and segfaulted. Mangling used
# the head token too, so Box<List<i64>> and Box<List<string>> were one
# specialization named Box_List, whichever was seen first.
cat > $SCRATCH/opo_gennest.opo <<'GNEOF'
profile app
struct Box<T> {
  value: T
}
struct Pair<A, B> {
  first: A
  second: B
}
func main(ctx: Context) {
  var a = List<i64>{}
  a.append(7)
  a.append(8)
  var b = List<string>{}
  b.append("hi")
  let x = Box<List<i64>>{ value: a }
  let y = Box<List<string>>{ value: b }
  ctx.io.println(format("{} {} {}", x.value.len, x.value[1], y.value[0]))
  let p = Pair<i64, string>{ first: 3, second: "x" }
  let q = Box<Pair<i64, string>>{ value: p }
  ctx.io.println(format("{} {}", q.value.first, q.value.second))
}
GNEOF
gnexp="2 8 hi|3 x|"
gn=$(./build/opo run $SCRATCH/opo_gennest.opo 2>&1 | tr '\n' '|' || true)
if [ "$gn" = "$gnexp" ]; then
  printf "  ok    C: a generic keeps its argument's own type arguments\n"
else
  printf "  FAIL  Box<List<T>> printed: %s (want %s)\n" "$gn" "$gnexp"; status=1
fi
# the old bug, precisely: the two Box specializations shared one C struct
if ./build/opo run $SCRATCH/opo_gennest.opo >$SCRATCH/gns.txt 2>&1; then
  if grep -q "^2 8 hi$" $SCRATCH/gns.txt; then
    printf "  ok    Box<List<i64>> and Box<List<string>> are distinct specializations\n"
  else
    printf "  FAIL  the two Box specializations still collide: %s\n" "$(tr '\n' ' ' < $SCRATCH/gns.txt)"; status=1
  fi
else
  printf "  FAIL  Box<List<T>> did not run: %s\n" "$(tr '\n' ' ' < $SCRATCH/gns.txt)"; status=1
fi
fdef_native_loud "a generic over a parameterized type" "$gnexp" $SCRATCH/opo_gennest.opo

echo
echo "== a Map of anything but strings is rejected, not mistyped =="
# The runtime Map is a pair of string arrays, so `m.put("a", 7)` emitted
# opo_map_put(&m, "a", 7) — an integer where a `const char *` is expected. clang
# calls that -Wint-conversion, which is an error in this clang and a warning in
# others, where the 7 would have been dereferenced as a pointer.
for mcase in 'var m = Map<string, i64>{}
  m.put("a", 7)' 'var m = Map<i64, string>{}
  m.put(1, "v")'; do
  printf 'profile app\nfunc main(ctx: Context) {\n  %s\n  ctx.io.println(m.len)\n}\n' "$mcase" > $SCRATCH/opo_mapty.opo
  if ./build/opo run $SCRATCH/opo_mapty.opo >$SCRATCH/mt.txt 2>&1; then
    printf "  FAIL  a non-string Map was accepted: %s\n" "$mcase"; status=1
  elif grep -q "error\[E9001\]: code generation does not support a Map whose keys or values are not strings" $SCRATCH/mt.txt; then
    printf "  ok    C: a non-string Map key/value is error[E9001], not an int passed as a pointer\n"
  else
    printf "  FAIL  non-string Map: expected E9001, got: %s\n" "$(tr '\n' ' ' < $SCRATCH/mt.txt)"; status=1
  fi
done
# and a Map<string, string> — the one shape the runtime has — still works, as a
# local and as a struct field
cat > $SCRATCH/opo_mapok.opo <<'MPEOF'
profile app
struct Cfg {
  values: Map<string, string>
}
func main(ctx: Context) {
  var m = Map<string, string>{}
  m.put("a", "v")
  var c = Cfg{ values: Map<string, string>{} }
  c.values.put("k", "w")
  ctx.io.println(format("{} {} {} {}", m.len, m.get("a") orelse "none", c.values.len, c.values.get("k") orelse "none"))
}
MPEOF
mo=$(./build/opo run $SCRATCH/opo_mapok.opo 2>&1 | tr '\n' '|' || true)
if [ "$mo" = "1 v 1 w|" ]; then
  printf "  ok    C: a Map<string, string> local and field still put and get\n"
else
  printf "  FAIL  Map<string, string> printed: %s (want 1 v 1 w|)\n" "$mo"; status=1
fi

echo
echo "== §6: an integer conversion T(x) is checked, not truncating (both backends) =="
# `i32(5_000_000_000)` printed 705032704 and `u8(-1)` printed 255: a narrowing
# or signedness-changing conversion silently produced a different number, the
# exact bug SYNTAX.md §6 names ("narrowing -- checked: traps in debug if out of
# range"). Now every integer T(x) that can lose the value is checked: it traps,
# an out-of-range constant is a compile error, and a conversion that cannot lose
# anything still emits no check at all. A literal argument is a constant sema has
# already range-checked, so it is not checked again -- in particular it is not
# checked as an i64, which would refuse `u64(18446744073709551615)`.
cat > $SCRATCH/opo_conv_ok.opo <<'CVEOF'
profile app
func main(ctx: Context) {
  let n: i64 = 1234
  ctx.io.println(i32(n))                  // narrowing, in range
  let b: u8 = 200
  ctx.io.println(format("{} {} {}", u64(b), i64(b), i16(b)))
  let s: i8 = -5
  ctx.io.println(format("{} {}", i64(s), i16(s)))
  let big: u64 = 9223372036854775807
  ctx.io.println(i64(big))                // exactly the i64 maximum
  let m: i64 = -9223372036854775808
  ctx.io.println(i64(m))
  let z: u32 = 4294967295
  ctx.io.println(format("{} {}", u64(z), i64(z)))
  ctx.io.println(format("{} {}", u8(255), i32(2147483647)))
  ctx.io.println(format("{} {}", u64(18446744073709551615), u64(0xFFFFFFFFFFFFFFFF)))
  ctx.io.println(format("{} {}", i64(-9223372036854775808), i8(-128)))
  let c: char = 'a'
  ctx.io.println(format("{} {} {}", u8(c), i32(c), char(b)))
}
CVEOF
cvexp="1234 200 200 200 -5 -5 9223372036854775807 -9223372036854775808 4294967295 4294967295 255 2147483647 18446744073709551615 18446744073709551615 -9223372036854775808 -128 97 97 200 "
cvc=$(./build/opo run $SCRATCH/opo_conv_ok.opo 2>/dev/null | tr '\n' ' ')
if [ "$cvc" = "$cvexp" ]; then
  printf "  ok    a conversion that fits keeps its value, widening or narrowing (C)\n"
else
  printf "  FAIL  in-range conversions (C backend) printed: %s\n" "$cvc"; status=1
fi
cvn=$(./build/opo native $SCRATCH/opo_conv_ok.opo 2>/dev/null | tr '\n' ' ')
if [ "$cvn" = "$cvexp" ]; then
  printf "  ok    a conversion that fits keeps its value, widening or narrowing (native)\n"
else
  printf "  FAIL  in-range conversions (native) printed: %s\n" "$cvn"; status=1
fi
# a conversion that cannot lose the value must stay free: no helper in the C.
# Of the conversions above only i32(n), i64(big), u8(c) and i32(c) can fail at
# run time -- widening and literals are bare casts.
OPO_TMP_PREFIX=$GEN ./build/opo run $SCRATCH/opo_conv_ok.opo >/dev/null 2>&1 || true
cvcalls=$(grep -oE "opo_(i2s|i2u|u2s|u2u)\(\(" $GEN.c | wc -l | tr -d ' ')
cvwide=$(grep -cE "\(int64_t\)\(b\)|\(uint64_t\)\(b\)" $GEN.c || true)
if [ "$cvcalls" = "4" ] && [ "$cvwide" -ge 1 ]; then
  printf "  ok    only the 4 conversions that can lose a value are checked; widening and literals are bare casts\n"
else
  printf "  FAIL  checked-conversion helper calls in the C: %s (expected 4), widening casts %s\n" "$cvcalls" "$cvwide"; status=1
fi
# every conversion that cannot hold its value traps, in both backends, with the
# same message and the opossum source location -- never a wrong number
# (the cases are kept in a file: the self-hosted backend is held to them too)
cat > $SCRATCH/opo_conv_cases.txt <<'CVCASES'
let n: i64 = 5000000000|i32(n)
let n: i64 = 2147483648|i32(n)
let n: i64 = 256|u8(n)
let n: i64 = -1|u8(n)
let n: i64 = -1|u32(n)
let n: i64 = -1|u64(n)
let n: i64 = -1|usize(n)
let n: i32 = 70000|u16(n)
let n: u8 = 200|i8(n)
let n: u32 = 40000|i16(n)
let n: u32 = 3000000000|i32(n)
let n: u64 = 18446744073709551615|i64(n)
let n: u64 = 9223372036854775808|isize(n)
let n: u64 = 4294967295|i32(n)
let n: u16 = 300|byte(n)
let n: i64 = -1|char(n)
let n: i64 = 4294967296|char(n)
let n: char = 'a'|i8(n + 100)
CVCASES
cvtc=0; cvtn=0; cvtotal=0
while IFS='|' read -r cvdecl cvexpr; do
  [ -n "$cvexpr" ] || continue
  cvtotal=$((cvtotal + 1))
  cat > $SCRATCH/opo_conv_t.opo <<EOF
profile app
func main(ctx: Context) {
  $cvdecl
  ctx.io.println($cvexpr)
}
EOF
  set +e
  ./build/opo run $SCRATCH/opo_conv_t.opo > $SCRATCH/cvt.out 2> $SCRATCH/cvt.err; cvrc=$?
  set -e
  if [ "$cvrc" != "0" ] && [ ! -s $SCRATCH/cvt.out ] && grep -q "does not fit in" $SCRATCH/cvt.err; then
    cvtc=$((cvtc + 1))
  else
    printf "  FAIL  %s did not trap in the C backend (rc=%s out=%s)\n" "$cvexpr" "$cvrc" \
           "$(tr '\n' ' ' < $SCRATCH/cvt.out)"; status=1
  fi
  set +e
  ./build/opo native $SCRATCH/opo_conv_t.opo > $SCRATCH/cvt.nout 2> $SCRATCH/cvt.nerr; cvrc=$?
  set -e
  if [ "$cvrc" != "0" ] && [ ! -s $SCRATCH/cvt.nout ] && grep -q "does not fit in" $SCRATCH/cvt.nerr; then
    if cmp -s $SCRATCH/cvt.err $SCRATCH/cvt.nerr; then
      cvtn=$((cvtn + 1))
    else
      printf "  FAIL  %s: the backends trap with different messages (C: %s, native: %s)\n" "$cvexpr" \
             "$(tr '\n' ' ' < $SCRATCH/cvt.err)" "$(tr '\n' ' ' < $SCRATCH/cvt.nerr)"; status=1
    fi
  else
    printf "  FAIL  %s did not trap natively (rc=%s out=%s)\n" "$cvexpr" "$cvrc" \
           "$(tr '\n' ' ' < $SCRATCH/cvt.nout)"; status=1
  fi
done < $SCRATCH/opo_conv_cases.txt
if [ "$cvtc" = "$cvtotal" ]; then
  printf "  ok    all %s out-of-range conversions trap in the C backend (u8(-1), i64 of the u64 max, …)\n" "$cvtotal"
fi
if [ "$cvtn" = "$cvtotal" ]; then
  printf "  ok    all %s trap natively too, same message, same file:line:col\n" "$cvtotal"
fi
# the precise old wrong answers are gone
cat > $SCRATCH/opo_conv_old.opo <<'CVEOF'
profile app
func main(ctx: Context) {
  let n: i64 = 5000000000
  ctx.io.println(i32(n))
}
CVEOF
set +e
cvold=$(./build/opo run $SCRATCH/opo_conv_old.opo 2>/dev/null)
cvoldn=$(./build/opo native $SCRATCH/opo_conv_old.opo 2>/dev/null)
set -e
if [ "$cvold" != "705032704" ] && [ "$cvoldn" != "705032704" ]; then
  printf "  ok    i32(5_000_000_000) no longer answers 705032704 in either backend\n"
else
  printf "  FAIL  a narrowing conversion still truncates silently (C=%s native=%s)\n" "$cvold" "$cvoldn"; status=1
fi
# an out-of-range *constant* never reaches run time: it is a compile error, and
# a conversion of a constant folds, so i8(u8(200)) is caught too. A conversion
# that fails is not a value, so `let f: u8 = u8(300)` is one error, not two.
cat > $SCRATCH/opo_conv_const.opo <<'CVEOF'
profile app
func main(ctx: Context) {
  let a = i32(5_000_000_000)
  let b = u8(-1)
  let c = i8(u8(200))
  let d = u16(70000)
  let e = i64(u64(18446744073709551615))
  let f: u8 = u8(300)
  ctx.io.println(format("{} {} {} {} {} {}", a, b, c, d, e, f))
}
CVEOF
cvn44=$(./build/opo check $SCRATCH/opo_conv_const.opo 2>&1 | grep -c "error\[E0044\]" || true)
cvf44=$(./build/opo check $SCRATCH/opo_conv_const.opo 2>&1 | grep -c ":8:.*error\[E0044\]" || true)
if [ "$cvn44" = "6" ] && [ "$cvf44" = "1" ]; then
  printf "  ok    an out-of-range constant conversion is error[E0044] (once), not a runtime trap\n"
else
  printf "  FAIL  constant conversions: expected 6 E0044 (1 on line 8), got %s (%s): %s\n" "$cvn44" "$cvf44" \
         "$(./build/opo check $SCRATCH/opo_conv_const.opo 2>&1 | tr '\n' ' ')"; status=1
fi
# the self-hosted aarch64 backend checks T(x) the same way (F28): each case
# above traps with the C backend's exact message, file:line:col and exit
# status, the two whose source is a u64 literal of 2^63 or more too (a u64 is
# unsigned there now; they were E9001)
./build/opo build selfhost/codegen_arm.opo -o $SCRATCH/opo_cg_bin >/dev/null 2>&1 || true
cvss=0; cvse=0
while IFS='|' read -r cvdecl cvexpr; do
  [ -n "$cvexpr" ] || continue
  printf 'profile app\nfunc main(ctx: Context) {\n  %s\n  ctx.io.println(%s)\n}\n' "$cvdecl" "$cvexpr" \
    > $SCRATCH/opo_conv_s.opo
  ./build/opo build $SCRATCH/opo_conv_s.opo -o $SCRATCH/opo_conv_s_c >/dev/null 2>&1 || true
  set +e
  { sh -c '"$0" > "$1" 2> "$2"' $SCRATCH/opo_conv_s_c $SCRATCH/cvs.cout $SCRATCH/cvs.cerr; cvsc=$?; } 2>/dev/null
  $SCRATCH/opo_cg_bin $SCRATCH/opo_conv_s.opo > $SCRATCH/opo_conv_s.s 2> $SCRATCH/cvs.serr; cvsr=$?
  set -e
  if [ "$cvsr" != "0" ]; then
    if [ ! -s $SCRATCH/opo_conv_s.s ] && grep -qF "(2^63 or more: a u64 this large would read as negative here)" $SCRATCH/cvs.serr; then
      cvse=$((cvse + 1))
    else
      printf "  FAIL  self-hosted %s was refused: %s\n" "$cvexpr" "$(head -1 $SCRATCH/cvs.serr)"; status=1
    fi
  elif clang $SCRATCH/opo_conv_s.s -o $SCRATCH/opo_conv_s_n 2>/dev/null; then
    set +e
    { sh -c '"$0" > "$1" 2> "$2"' $SCRATCH/opo_conv_s_n $SCRATCH/cvs.nout $SCRATCH/cvs.nerr; cvsn=$?; } 2>/dev/null
    set -e
    if [ "$cvsn" = "$cvsc" ] && [ "$cvsn" != "0" ] && cmp -s $SCRATCH/cvs.cerr $SCRATCH/cvs.nerr && \
       cmp -s $SCRATCH/cvs.cout $SCRATCH/cvs.nout; then
      cvss=$((cvss + 1))
    else
      printf "  FAIL  self-hosted %s: rc %s err '%s' (C rc %s err '%s')\n" "$cvexpr" "$cvsn" \
             "$(tr '\n' ' ' < $SCRATCH/cvs.nerr)" "$cvsc" "$(tr '\n' ' ' < $SCRATCH/cvs.cerr)"; status=1
    fi
  else
    printf "  FAIL  self-hosted %s did not assemble\n" "$cvexpr"; status=1
  fi
done < $SCRATCH/opo_conv_cases.txt
if [ "$cvss" = "18" ] && [ "$cvse" = "0" ]; then
  printf "  ok    self-hosted: 18 out-of-range T(x) trap exactly as in C (message, file:line:col, exit)\n"
else
  printf "  FAIL  self-hosted checked conversions: %s/18 identical traps, %s refused\n" "$cvss" "$cvse"; status=1
fi
# …and a conversion that fits, or an explicit wrapTruncate, prints what C prints
cat > $SCRATCH/opo_conv_sin.opo <<'CVEOF'
profile app
func bucket(h: u64) -> u16 { return wrapTruncate(u16, h) }
func main(ctx: Context) {
  let n: i64 = 1234
  let b: u8 = 200
  ctx.io.println(format("{} {} {} {}", i32(n), u16(n), i64(b), u64(b)))
  let s: i8 = -5
  ctx.io.println(format("{} {} {}", i64(s), i16(s), i32(s)))
  let big: u64 = 9223372036854775807
  ctx.io.println(format("{} {}", i64(big), f64(big)))
  let z: u32 = 4294967295
  ctx.io.println(format("{} {} {}", u64(z), i64(z), f64(z)))
  let c: char = 'a'
  ctx.io.println(format("{} {} {}", u8(c), i32(c), char(b)))
  let m: i64 = -9223372036854775808
  ctx.io.println(format("{} {}", i64(m), f64(m)))
  ctx.io.println(format("{} {} {}", bucket(70000), bucket(65535), wrapTruncate(i8, n)))
  ctx.io.println(format("{} {} {}", wrapTruncate(u8, 0 - 1), wrapTruncate(i32, 5000000000), wrapTruncate(i64, big)))
}
CVEOF
$SCRATCH/opo_cg_bin $SCRATCH/opo_conv_sin.opo > $SCRATCH/opo_conv_sin.s 2> $SCRATCH/cvsin.err || true
if clang $SCRATCH/opo_conv_sin.s -o $SCRATCH/opo_conv_sin_n 2>/dev/null; then
  cvsig=$($SCRATCH/opo_conv_sin_n 2>&1 | tr '\n' ' ')
  cvsiw=$(./build/opo run $SCRATCH/opo_conv_sin.opo 2>&1 | tr '\n' ' ')
  if [ "$cvsig" = "1234 1234 200 200 -5 -5 -5 9223372036854775807 9.22337e+18 4294967295 4294967295 4.29497e+09 97 97 200 -9223372036854775808 -9.22337e+18 4464 65535 -46 255 705032704 9223372036854775807 " ] && \
     [ "$cvsig" = "$cvsiw" ]; then
    printf "  ok    self-hosted: in-range conversions and wrapTruncate match the C backend\n"
  else
    printf "  FAIL  self-hosted in-range conversions: '%s' (C '%s')\n" "$cvsig" "$cvsiw"; status=1
  fi
else
  printf "  FAIL  self-hosted in-range conversions did not assemble (%s)\n" "$(head -1 $SCRATCH/cvsin.err)"; status=1
fi

echo
echo "== §6: wrapTruncate(T, x) opts into truncation explicitly (both backends) =="
# SYNTAX.md §6 gives a narrowing conversion two halves: `i32(n)` is checked and
# `wrapTruncate(i32, n)` keeps the low bits. Only the silent half existed: the
# builtin was unknown, so the C backend emitted a call to an undefined
# `wrapTruncate()` and `opo native` refused the program -- there was no way to
# ask for truncation, and no way to tell asking for it from forgetting.
cat > $SCRATCH/opo_wrapt.opo <<'WTEOF'
profile app
func main(ctx: Context) {
  let n: i64 = 5_000_000_000
  ctx.io.println(wrapTruncate(i32, n))
  ctx.io.println(wrapTruncate(u16, 70000))
  let w: i64 = -1
  ctx.io.println(wrapTruncate(u64, w))
  ctx.io.println(wrapTruncate(u32, w))
  ctx.io.println(wrapTruncate(i8, u8(200)))
  let q: u16 = 65535
  ctx.io.println(wrapTruncate(u16, i32(q) + 1))
  ctx.io.println(wrapTruncate(u8, 300) + 1)
  ctx.io.println(wrapTruncate(byte, 511))
  ctx.io.println(wrapTruncate(i64, w))
}
WTEOF
wtexp="705032704 4464 18446744073709551615 4294967295 -56 0 45 255 -1 "
wtc=$(./build/opo run $SCRATCH/opo_wrapt.opo 2>/dev/null | tr '\n' ' ')
if [ "$wtc" = "$wtexp" ]; then
  printf "  ok    wrapTruncate keeps the low bits and the target's signedness (C)\n"
else
  printf "  FAIL  wrapTruncate (C backend) printed: %s\n" "$wtc"; status=1
fi
wtn=$(./build/opo native $SCRATCH/opo_wrapt.opo 2>/dev/null | tr '\n' ' ')
if [ "$wtn" = "$wtexp" ]; then
  printf "  ok    wrapTruncate keeps the low bits and the target's signedness (native)\n"
else
  printf "  FAIL  wrapTruncate (native) printed: %s\n" "$wtn"; status=1
fi
# the old behaviour is gone: neither backend may reach an undefined function
if ./build/opo run $SCRATCH/opo_wrapt.opo 2>&1 >/dev/null | grep -qi "wrapTruncate"; then
  printf "  FAIL  wrapTruncate still reaches C as an undefined call\n"; status=1
else
  printf "  ok    wrapTruncate no longer lowers to an undefined C function\n"
fi
if ./build/opo native $SCRATCH/opo_wrapt.opo >/dev/null 2>$SCRATCH/wt.nerr; then
  printf "  ok    native lowers wrapTruncate instead of refusing it with E9001\n"
else
  printf "  FAIL  native still refuses wrapTruncate: %s\n" "$(tr '\n' ' ' < $SCRATCH/wt.nerr)"; status=1
fi
# a misuse is a diagnostic, never a guess: the type must be a sized integer
cat > $SCRATCH/opo_wrapt_bad.opo <<'WTEOF'
profile app
func main(ctx: Context) {
  ctx.io.println(wrapTruncate(f32, 1))
  ctx.io.println(wrapTruncate(300))
  ctx.io.println(wrapTruncate(i32, 1.5))
}
WTEOF
wtb=$(./build/opo check $SCRATCH/opo_wrapt_bad.opo 2>&1 | tr '\n' ' ')
wt48=$(./build/opo check $SCRATCH/opo_wrapt_bad.opo 2>&1 | grep -c "error\[E0048\]" || true)
wt45=$(./build/opo check $SCRATCH/opo_wrapt_bad.opo 2>&1 | grep -c "error\[E0045\]" || true)
if [ "$wt48" = "2" ] && [ "$wt45" = "1" ]; then
  printf "  ok    wrapTruncate(f32, …) and a missing type are E0048; a float value is E0045\n"
else
  printf "  FAIL  wrapTruncate misuse diagnostics: %s\n" "$wtb"; status=1
fi

echo
echo "== numeric type of orelse / switch / catch results agrees across backends =="
# Printing, comparing and checking a conversion all ask an expression for its
# sized type. Three shapes lost it in one backend, so a u64 above the i64
# maximum came back negative: `o orelse 0` and `f() catch 0` natively (the
# untyped default/nothing won), and `f() orelse 0` and a switch expression in
# the C backend. With T(x) checked, the lost type also flipped the check:
# `u64(o orelse 0)` trapped natively while `i64(...)` let the value through.
cat > $SCRATCH/opo_nty_shapes.opo <<'NTEOF'
profile app
error E { Bad }
func big() -> u64? {
  let v: u64 = 9223372036854775808
  return v
}
func tu() throws -> u64 {
  let v: u64 = 9223372036854775808
  return v
}
func main(ctx: Context) {
  let u: u64 = 9223372036854775808
  let o: u64? = u
  let k = 1
  ctx.io.println(o orelse 0)
  ctx.io.println(big() orelse 0)
  ctx.io.println(tu() catch 0)
  ctx.io.println(format("{} {} {} {}", (o orelse 0) > 1, (big() orelse 0) > 1, (switch k { 1 => u, else => u }) > 1, (tu() catch 0) > 1))
  ctx.io.println(format("{} {} {}", u64(o orelse 0), u64(switch k { 1 => u, else => u }), u64(tu() catch 0)))
}
NTEOF
ntexp="9223372036854775808 9223372036854775808 9223372036854775808 true true true true 9223372036854775808 9223372036854775808 9223372036854775808 "
ntc=$(./build/opo run $SCRATCH/opo_nty_shapes.opo 2>&1 | tr '\n' ' ')
ntn=$(./build/opo native $SCRATCH/opo_nty_shapes.opo 2>&1 | tr '\n' ' ')
if [ "$ntc" = "$ntexp" ]; then
  printf "  ok    orelse, switch and catch keep a u64 unsigned (C)\n"
else
  printf "  FAIL  orelse/switch/catch numeric type (C backend) printed: %s\n" "$ntc"; status=1
fi
if [ "$ntn" = "$ntexp" ]; then
  printf "  ok    orelse, switch and catch keep a u64 unsigned (native)\n"
else
  printf "  FAIL  orelse/switch/catch numeric type (native) printed: %s\n" "$ntn"; status=1
fi
# and i64(...) of each is the refusal it should be, in both backends
ntt=0
for ntx in "o orelse 0" "big() orelse 0" "switch k { 1 => u, else => u }" "tu() catch 0"; do
  sed '/^  ctx.io.println/d; $d' $SCRATCH/opo_nty_shapes.opo > $SCRATCH/opo_nty_t.opo
  printf '  ctx.io.println(i64(%s))\n}\n' "$ntx" >> $SCRATCH/opo_nty_t.opo
  for ntcmd in run native; do
    set +e
    ./build/opo $ntcmd $SCRATCH/opo_nty_t.opo > $SCRATCH/ntt.out 2> $SCRATCH/ntt.err; ntrc=$?
    set -e
    if [ "$ntrc" != "0" ] && [ ! -s $SCRATCH/ntt.out ] && grep -q "does not fit in i64" $SCRATCH/ntt.err; then
      ntt=$((ntt + 1))
    else
      printf "  FAIL  i64(%s) did not trap under opo %s (rc=%s out=%s)\n" "$ntx" "$ntcmd" "$ntrc" \
             "$(tr '\n' ' ' < $SCRATCH/ntt.out)"; status=1
    fi
  done
done
if [ "$ntt" = "8" ]; then
  printf "  ok    i64 of each traps in both backends instead of answering a negative number\n"
fi

echo
echo "== §6: float <-> integer conversions are checked and exact (both backends) =="
# `i32(f)` on an f64 of 1e10 printed 8475408512 from the C backend -- a C cast of
# an out-of-range double is undefined, so clang made up a number wider than an
# i32 -- and 1410065408 natively (saturate to 64 bits, then keep the low 32).
# `u64(-5.0)`, `u8(300.7)`, NaN: the same, two different wrong answers. A float
# now truncates toward zero and must then fit, or the program traps; and
# `f64(u)` of a u64 above the i64 maximum is no longer negative natively (scvtf
# read it as signed; it is ucvtf now).
cat > $SCRATCH/opo_fconv_ok.opo <<'FCEOF'
profile app
func main(ctx: Context) {
  let a: f64 = 2147483647.9
  let b: f64 = -9223372036854775808.0
  let c: f64 = 18446744073709549568.0
  let d: f64 = 255.9
  let e: f64 = -128.9
  let h: f64 = -0.5
  let g: f32 = 100.75
  ctx.io.println(format("{} {} {}", i32(a), i64(b), u64(c)))
  ctx.io.println(format("{} {} {} {}", u8(d), i8(e), u8(h), u8(g)))
  let u: u64 = 18446744073709551615
  let m: u64 = 9223372036854775808
  ctx.io.println(format("{} {} {}", f64(u), f32(m), f64(m) > 0.0))
}
FCEOF
fcexp="2147483647 -9223372036854775808 18446744073709549568 255 -128 0 100 1.84467e+19 9.22337e+18 true "
fcc=$(./build/opo run $SCRATCH/opo_fconv_ok.opo 2>&1 | tr '\n' ' ')
fcn=$(./build/opo native $SCRATCH/opo_fconv_ok.opo 2>&1 | tr '\n' ' ')
if [ "$fcc" = "$fcexp" ]; then
  printf "  ok    a float that fits truncates toward zero; a u64 converts to float unsigned (C)\n"
else
  printf "  FAIL  float conversions (C backend) printed: %s\n" "$fcc"; status=1
fi
if [ "$fcn" = "$fcexp" ]; then
  printf "  ok    a float that fits truncates toward zero; a u64 converts to float unsigned (native)\n"
else
  printf "  FAIL  float conversions (native) printed: %s\n" "$fcn"; status=1
fi
# our own encoder had no ucvtf or fcvtzu, so `opo obj` refused every program
# that converts between a u64 and a float ("can't encode: ucvtf d0, x0")
fco=$(./build/opo obj $SCRATCH/opo_fconv_ok.opo 2>&1 | tr '\n' ' ')
if [ "$fco" = "$fcexp" ]; then
  printf "  ok    a float that fits truncates toward zero; a u64 converts to float unsigned (opo obj)\n"
else
  printf "  FAIL  float conversions (opo obj) printed: %s\n" "$fco"; status=1
fi
fct=0; fctotal=0
while IFS='|' read -r fcdecl fcexpr; do
  [ -n "$fcexpr" ] || continue
  fctotal=$((fctotal + 1))
  printf 'profile app\nfunc main(ctx: Context) {\n  let z: f64 = 0.0\n  %s\n  ctx.io.println(%s)\n}\n' \
    "$fcdecl" "$fcexpr" > $SCRATCH/opo_fconv_t.opo
  set +e
  ./build/opo run $SCRATCH/opo_fconv_t.opo > $SCRATCH/fct.out 2> $SCRATCH/fct.err; fcrc=$?
  ./build/opo native $SCRATCH/opo_fconv_t.opo > $SCRATCH/fct.nout 2> $SCRATCH/fct.nerr; fcnrc=$?
  set -e
  if [ "$fcrc" != "0" ] && [ "$fcnrc" != "0" ] && [ ! -s $SCRATCH/fct.out ] && [ ! -s $SCRATCH/fct.nout ] &&
     grep -q "does not fit in" $SCRATCH/fct.err && cmp -s $SCRATCH/fct.err $SCRATCH/fct.nerr; then
    fct=$((fct + 1))
  else
    printf "  FAIL  %s (%s) did not trap alike: C rc=%s out=%s / native rc=%s out=%s\n" "$fcexpr" "$fcdecl" \
           "$fcrc" "$(tr '\n' ' ' < $SCRATCH/fct.out)" "$fcnrc" "$(tr '\n' ' ' < $SCRATCH/fct.nout)"; status=1
  fi
done <<'FCCASES'
let f: f64 = 10000000000.0|i32(f)
let f: f64 = 300.7|u8(f)
let f: f64 = -1.0|u8(f)
let f: f64 = -5.0|u64(f)
let f: f64 = -129.0|i8(f)
let f: f64 = 9223372036854775808.0|i64(f)
let f: f64 = 18446744073709551616.0|u64(f)
let f: f64 = 4294967296.0|u32(f)
let f: f64 = z / z|i32(f)
let f: f64 = 1e300 * 1e300|i64(f)
let f: f32 = -129.0|i8(f)
FCCASES
if [ "$fct" = "$fctotal" ]; then
  printf "  ok    all %s out-of-range floats (NaN and inf too) trap in both backends, same message\n" "$fctotal"
fi
# wrapTruncate keeps an integer's low bits; a float variable has none
printf 'profile app\nfunc main(ctx: Context) {\n  let f: f64 = 300.5\n  ctx.io.println(wrapTruncate(u8, f))\n}\n' \
  > $SCRATCH/opo_fconv_wt.opo
if ./build/opo check $SCRATCH/opo_fconv_wt.opo 2>&1 | grep -q "opo_fconv_wt.opo:4:35: error\[E0045\]"; then
  printf "  ok    wrapTruncate(u8, f) of a float variable is error[E0045], like a float literal\n"
else
  printf "  FAIL  wrapTruncate of a float variable: %s\n" \
         "$(./build/opo check $SCRATCH/opo_fconv_wt.opo 2>&1 | tr '\n' ' ')"; status=1
fi

echo
echo "== F28: safe_math.opo parity — static methods, contracts, conversions =="
# examples/lib/safe_math.opo needed four things the self-hosted backend refused:
# a static constructor (`NonZero.from(2)` — it would have passed a bogus receiver
# in x0 and shifted every argument along), `x == null` on a struct-typed optional
# (the field-wise compare dereferenced the 0), explicit conversions u8()/u64()
# (checked as in the C backend) and wrapTruncate(T, x), and `requires` (which the C backend lowers to an entry assertion, so ignoring
# it meant a violated precondition trapped under one backend and returned a value
# under the other). All four now work, and the example matches byte for byte.
if command -v clang >/dev/null 2>&1; then
  ./build/opo run selfhost/codegen_arm.opo ../examples/lib/safe_math.opo \
      > $SCRATCH/smp.s 2>$SCRATCH/smp.err || true
  ./build/opo run selfhost/codegen_arm.opo --test ../examples/lib/safe_math.opo \
      > $SCRATCH/smpt.s 2>/dev/null || true
  if clang $SCRATCH/smp.s -o $SCRATCH/smp_bin 2>/dev/null && \
     clang $SCRATCH/smpt.s -o $SCRATCH/smpt_bin 2>/dev/null; then
    set +e
    $SCRATCH/smp_bin > $SCRATCH/smp.got 2>&1; smrc=$?
    $SCRATCH/smpt_bin > $SCRATCH/smpt.got 2>&1; smtrc=$?
    ./build/opo run ../examples/lib/safe_math.opo > $SCRATCH/smp.want 2>&1; smwrc=$?
    ./build/opo test ../examples/lib/safe_math.opo > $SCRATCH/smpt.want 2>&1; smtwrc=$?
    set -e
    if [ "$smrc" = "$smwrc" ] && diff -q $SCRATCH/smp.got $SCRATCH/smp.want >/dev/null; then
      printf "  ok    examples/lib/safe_math.opo native output matches opo run (3 tests, exit %s)\n" "$smrc"
    else
      printf "  FAIL  safe_math.opo native '%s' rc %s vs C '%s' rc %s\n" \
             "$(tr '\n' ' ' < $SCRATCH/smp.got)" "$smrc" \
             "$(tr '\n' ' ' < $SCRATCH/smp.want)" "$smwrc"; status=1
    fi
    if [ "$smtrc" = "$smtwrc" ] && diff -q $SCRATCH/smpt.got $SCRATCH/smpt.want >/dev/null; then
      printf "  ok    examples/lib/safe_math.opo --test matches opo test exactly\n"
    else
      printf "  FAIL  safe_math.opo --test '%s' rc %s vs opo test '%s' rc %s\n" \
             "$(tr '\n' ' ' < $SCRATCH/smpt.got)" "$smtrc" \
             "$(tr '\n' ' ' < $SCRATCH/smpt.want)" "$smtwrc"; status=1
    fi
  else
    printf "  FAIL  safe_math.opo did not assemble (%s)\n" "$(head -1 $SCRATCH/smp.err)"; status=1
  fi
  # each ingredient on its own, against the C backend as the oracle
  cat > $SCRATCH/sm_feat.opo <<'PROG'
profile app
error E { Empty, Bad }
struct Pos {
  v: i32
  pub func of(x: i32) -> Pos? {
    if x <= 0 { return null }
    return Pos{ v: x }
  }
  func doubled(self: *Pos) -> i32 { return self.v * 2 }
}
func widen(b: i32) -> i32 { return i32(wrapTruncate(u8, b)) }
func fails(t: string) throws -> i32 {
  if t.len == 0 { throw error.Empty }
  let n = t.toInt() catch { throw error.Bad }
  return i32(n)
}
func clampTo(x: i32, lo: i32, hi: i32) -> i32
  requires lo <= hi
  ensures  result >= lo && result <= hi
{
  if x < lo { return lo }
  if x > hi { return hi }
  return x
}
func main(ctx: Context) {
  var p = Pos.of(21) orelse unreachable
  ctx.io.println(format("{} {}", p.v, p.doubled()))
  ctx.io.println(format("{} {}", Pos.of(0) == null, Pos.of(3) == null))
  ctx.io.println(format("{} {} {}", wrapTruncate(u8, 300), i32(0 - 1), u16(1000)))
  ctx.io.println(format("{}", f64(7) / 2.0))
  fails("") catch (e) { ctx.io.println(format("empty {}", e == error.Empty)) }
  fails("zz") catch (e) { ctx.io.println(format("bad {}", e == error.Bad)) }
  ctx.io.println(format("{} {} {}", widen(511), clampTo(99, 0, 10), clampTo(0 - 5, 0, 10)))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/sm_feat.opo > $SCRATCH/sm_feat.s 2>$SCRATCH/sm_feat.err || true
  if clang $SCRATCH/sm_feat.s -o $SCRATCH/sm_feat_bin 2>/dev/null; then
    set +e
    $SCRATCH/sm_feat_bin > $SCRATCH/sm_feat.got 2>&1; sfrc=$?
    set -e
    ./build/opo run $SCRATCH/sm_feat.opo > $SCRATCH/sm_feat.want 2>&1
    sfgot=$(tr '\n' ' ' < $SCRATCH/sm_feat.got)
    if [ "$sfrc" = "0" ] && \
       [ "$sfgot" = "21 42 true false 44 -1 1000 3.5 empty true bad true 255 10 0 " ] && \
       diff -q $SCRATCH/sm_feat.got $SCRATCH/sm_feat.want >/dev/null; then
      printf "  ok    static ctor, null test, checked casts and wrapTruncate, error values: %s\n" "$sfgot"
    else
      printf "  FAIL  safe_math ingredients gave '%s' rc %s (C backend '%s')\n" "$sfgot" "$sfrc" \
             "$(tr '\n' ' ' < $SCRATCH/sm_feat.want)"; status=1
    fi
  else
    printf "  FAIL  the safe_math ingredient probe did not assemble (%s)\n" "$(head -1 $SCRATCH/sm_feat.err)"; status=1
  fi
  # a VIOLATED precondition must trap under both backends, not return a value
  cat > $SCRATCH/sm_req.opo <<'PROG'
profile app
func clampTo(x: i32, lo: i32, hi: i32) -> i32
  requires lo <= hi
{
  if x < lo { return lo }
  if x > hi { return hi }
  return x
}
func main(ctx: Context) {
  ctx.io.println(format("{}", clampTo(5, 0, 10)))
  ctx.io.println(format("{}", clampTo(5, 10, 0)))
  ctx.io.println("never")
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/sm_req.opo > $SCRATCH/sm_req.s 2>/dev/null || true
  ./build/opo build $SCRATCH/sm_req.opo -o $SCRATCH/sm_req_c >/dev/null 2>&1 || true
  if clang $SCRATCH/sm_req.s -o $SCRATCH/sm_req_bin 2>/dev/null; then
    set +e
    { sh -c '"$0" > "$1" 2> "$2"' $SCRATCH/sm_req_bin \
         $SCRATCH/sm_req.nout $SCRATCH/sm_req.nerr; rqn=$?; } 2>/dev/null
    { sh -c '"$0" > "$1" 2> "$2"' $SCRATCH/sm_req_c \
         $SCRATCH/sm_req.cout $SCRATCH/sm_req.cerr; rqc=$?; } 2>/dev/null
    set -e
    if [ "$rqn" = "$rqc" ] && [ "$rqn" != "0" ] && \
       diff -q $SCRATCH/sm_req.nout $SCRATCH/sm_req.cout >/dev/null && \
       grep -q "^opossum: requires failed at .*sm_req.opo:[0-9]*:[0-9]*$" $SCRATCH/sm_req.nerr && \
       ! grep -q never $SCRATCH/sm_req.nout; then
      printf '  ok    a violated "requires" traps under both backends (exit %s)\n' "$rqn"
    else
      printf "  FAIL  violated requires: native rc %s out '%s' err '%s'; C rc %s out '%s'\n" \
             "$rqn" "$(tr '\n' ' ' < $SCRATCH/sm_req.nout)" \
             "$(tr '\n' ' ' < $SCRATCH/sm_req.nerr)" "$rqc" \
             "$(tr '\n' ' ' < $SCRATCH/sm_req.cout)"; status=1
    fi
  else
    printf "  FAIL  the precondition probe did not assemble\n"; status=1
  fi
  # a conversion of something that is not a number is still refused, loudly
  cat > $SCRATCH/sm_badconv.opo <<'PROG'
profile app
struct P { x: i64, y: i64 }
func main(ctx: Context) {
  var q = P{ x: 1, y: 2 }
  ctx.io.println(format("{}", u8(q)))
}
PROG
  set +e
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/sm_badconv.opo \
      > $SCRATCH/sm_badconv.s 2> $SCRATCH/sm_badconv.err
  bcrc=$?
  set -e
  if [ "$bcrc" != "0" ] && [ ! -s $SCRATCH/sm_badconv.s ] && \
     grep -q "error\[E9001\]: self-hosted backend does not support converting a .P. to .u8." $SCRATCH/sm_badconv.err; then
    printf "  ok    converting a struct to u8 is still E9001, and emits nothing\n"
  else
    printf "  FAIL  struct-to-u8 conversion: rc %s (%s)\n" "$bcrc" \
           "$(tr '\n' ' ' < $SCRATCH/sm_badconv.err)"; status=1
  fi
else
  printf "  skip  clang not installed — safe_math parity not exercised\n"
fi

echo
echo "== F28: string toInt/contains, and catch reads only the error flag =="
# `text.toInt()` was rejected outright, so parsing a number self-hosted was
# impossible. And `catch` fired on a 0 RESULT as well as on a pending error,
# because the capability runtime signalled failure that way: a builtin that
# legitimately answers 0 took the handler. `"0".toInt() catch 7` answered 7 —
# it compiled, it exited 0, and it was wrong. Every failing builtin now sets the
# pending-error word, and only that word decides.
if command -v clang >/dev/null 2>&1; then
  cat > $SCRATCH/sb_str.opo <<'PROG'
profile app
error P { bad }
func parse(t: string) throws -> i32 {
  let n = t.toInt() catch { throw error.bad }
  return i32(n)
}
func main(ctx: Context) throws {
  ctx.io.println(format("{}", "8080".toInt() catch 0 - 1))
  ctx.io.println(format("{}", "0".toInt() catch 7))
  ctx.io.println(format("{}", "nope".toInt() catch 0 - 1))
  ctx.io.println(format("{}", "".toInt() catch 0 - 2))
  ctx.io.println(format("{}", (try parse("42"))))
  parse("x") catch (e) { ctx.io.println("caught") }
  ctx.io.println(format("{} {}", "hello world".contains("lo w"), "abc".contains("z")))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/sb_str.opo > $SCRATCH/sb_str.s 2>$SCRATCH/sb_str.err || true
  if clang $SCRATCH/sb_str.s -o $SCRATCH/sb_str_bin 2>/dev/null; then
    set +e
    $SCRATCH/sb_str_bin > $SCRATCH/sb_str.got 2>&1; sbrc=$?
    set -e
    ./build/opo run $SCRATCH/sb_str.opo > $SCRATCH/sb_str.want 2>&1
    sbgot=$(tr '\n' ' ' < $SCRATCH/sb_str.got)
    if [ "$sbrc" = "0" ] && [ "$sbgot" = "8080 0 -1 -2 42 caught true false " ] && \
       diff -q $SCRATCH/sb_str.got $SCRATCH/sb_str.want >/dev/null; then
      printf '  ok    toInt/contains match the C backend, and "0".toInt() catch 7 is 0\n'
    else
      printf "  FAIL  string builtins gave '%s' rc %s (C backend '%s')\n" "$sbgot" "$sbrc" \
             "$(tr '\n' ' ' < $SCRATCH/sb_str.want)"; status=1
    fi
  else
    printf "  FAIL  the string-builtin probe did not assemble (%s)\n" "$(head -1 $SCRATCH/sb_str.err)"; status=1
  fi
  # a failing capability still reaches its handler, now through the flag
  cat > $SCRATCH/sb_cap.opo <<'PROG'
profile app
func main(ctx: Context) {
  let missing = ctx.fs.readAll("no/such/file.txt") catch "fallback"
  ctx.io.println(missing)
  ctx.io.println(format("{}", missing.len))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/sb_cap.opo > $SCRATCH/sb_cap.s 2>/dev/null || true
  if clang $SCRATCH/sb_cap.s -o $SCRATCH/sb_cap_bin 2>/dev/null; then
    cgot=$($SCRATCH/sb_cap_bin 2>&1 | tr '\n' ' ')
    cwant=$(./build/opo run $SCRATCH/sb_cap.opo 2>&1 | tr '\n' ' ')
    if [ "$cgot" = "fallback 8 " ] && [ "$cgot" = "$cwant" ]; then
      printf "  ok    a failed readAll still reaches its catch handler (%s)\n" "$cgot"
    else
      printf "  FAIL  failed readAll gave '%s' (C backend '%s')\n" "$cgot" "$cwant"; status=1
    fi
  else
    printf "  FAIL  the capability-catch probe did not assemble\n"; status=1
  fi
else
  printf "  skip  clang not installed — string builtins not exercised\n"
fi

echo
echo "== F28: profile core is hosted; arena.alloc is a real slice =="
# Two wrongs met in examples/lib/arena.opo. The self-hosted backend read
# `profile core` as "bare metal, no libc" — a target property the bootstrap only
# sets for `opo elf` — so a perfectly ordinary hosted program was compiled with
# _start, UART output and no libc, and did not even link. And arena.alloc(T, n)
# was a bare malloc(n*8), which the program then indexed, looped over and .len-ed
# as a slice: _opo_list_len read the first element as a length, so the loop ran a
# garbage number of times. It compiled, it exited 0, and the answer was wrong.
if command -v clang >/dev/null 2>&1; then
  for ex in arena; do
    ./build/opo run selfhost/codegen_arm.opo "../examples/lib/$ex.opo" \
        > "$SCRATCH/ar_$ex.s" 2> "$SCRATCH/ar_$ex.err" || true
    if clang "$SCRATCH/ar_$ex.s" -o "$SCRATCH/ar_${ex}_bin" 2>"$SCRATCH/ar_$ex.ld"; then
      set +e
      "$SCRATCH/ar_${ex}_bin" > "$SCRATCH/ar_$ex.got" 2>&1; arrc=$?
      set -e
      ./build/opo run "../examples/lib/$ex.opo" > "$SCRATCH/ar_$ex.want" 2>&1
      if [ "$arrc" = "0" ] && diff -q "$SCRATCH/ar_$ex.got" "$SCRATCH/ar_$ex.want" >/dev/null; then
        printf "  ok    examples/lib/%s.opo native output matches opo run (%s)\n" "$ex" \
               "$(tr '\n' ' ' < "$SCRATCH/ar_$ex.got")"
      else
        printf "  FAIL  %s.opo native '%s' rc %s vs C '%s'\n" "$ex" \
               "$(tr '\n' ' ' < "$SCRATCH/ar_$ex.got")" "$arrc" \
               "$(tr '\n' ' ' < "$SCRATCH/ar_$ex.want")"; status=1
      fi
    else
      printf "  FAIL  %s.opo did not link (%s)\n" "$ex" \
             "$(tr '\n' ' ' < "$SCRATCH/ar_$ex.ld" | cut -c1-90)"; status=1
    fi
    ./build/opo run selfhost/codegen_arm.opo --test "../examples/lib/$ex.opo" \
        > "$SCRATCH/art_$ex.s" 2>/dev/null || true
    if clang "$SCRATCH/art_$ex.s" -o "$SCRATCH/art_${ex}_bin" 2>/dev/null; then
      set +e
      "$SCRATCH/art_${ex}_bin" > "$SCRATCH/art_$ex.got" 2>&1; atrc=$?
      ./build/opo test "../examples/lib/$ex.opo" > "$SCRATCH/art_$ex.want" 2>&1; atwrc=$?
      set -e
      if [ "$atrc" = "$atwrc" ] && diff -q "$SCRATCH/art_$ex.got" "$SCRATCH/art_$ex.want" >/dev/null; then
        printf "  ok    examples/lib/%s.opo --test matches opo test exactly\n" "$ex"
      else
        printf "  FAIL  %s.opo --test '%s' rc %s vs opo test '%s' rc %s\n" "$ex" \
               "$(tr '\n' ' ' < "$SCRATCH/art_$ex.got")" "$atrc" \
               "$(tr '\n' ' ' < "$SCRATCH/art_$ex.want")" "$atwrc"; status=1
      fi
    else
      printf "  FAIL  %s.opo --test did not assemble\n" "$ex"; status=1
    fi
  done
  # the arena slice itself: length, zero fill, indexing and for-in, all four of
  # which the old malloc block got wrong while exiting 0
  cat > $SCRATCH/ar_slice.opo <<'PROG'
profile core
pub func fill(n: i32) -> i32 {
  var arena = Arena.init(std.testing.allocator)
  defer arena.deinit()
  var xs: []i32 = arena.alloc(i32, n)
  var zeroes = 0
  for v in xs { if v == 0 { zeroes += 1 } }
  for i in 0..<n { xs[i] = i * i }
  var total = 0
  for v in xs { total += i64(v) }
  return i32(total * 100 + zeroes * 10 + xs.len)
}
func main(ctx: Context) {
  ctx.io.println(format("{} {} {}", fill(5), fill(1), fill(4)))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/ar_slice.opo > $SCRATCH/ar_slice.s 2>/dev/null || true
  if clang $SCRATCH/ar_slice.s -o $SCRATCH/ar_slice_bin 2>/dev/null; then
    slgot=$($SCRATCH/ar_slice_bin 2>&1 | tr '\n' ' ')
    slwant=$(./build/opo run $SCRATCH/ar_slice.opo 2>&1 | tr '\n' ' ')
    # 0+1+4+9+16=30 → 3055, 0 → 11, 0+1+4+9=14 → 1444
    if [ "$slgot" = "3055 11 1444 " ] && [ "$slgot" = "$slwant" ]; then
      printf "  ok    an arena slice is n zeroed elements: %s\n" "$slgot"
    else
      printf "  FAIL  arena slice gave '%s' (C backend '%s'), want '3055 11 1444 '\n" \
             "$slgot" "$slwant"; status=1
    fi
  else
    printf "  FAIL  the arena slice probe did not assemble\n"; status=1
  fi
  # a `profile core` program is hosted: it links against libc and has a _main
  if grep -q "	.globl	_main" $SCRATCH/ar_slice.s && ! grep -q "	.globl	_start" $SCRATCH/ar_slice.s; then
    printf "  ok    profile core emits a hosted _main, not a bare-metal _start\n"
  else
    printf "  FAIL  profile core was still compiled bare-metal\n"; status=1
  fi
else
  printf "  skip  clang not installed — arena slices not exercised\n"
fi

echo
echo "== arenas natively (§11c): Arena.init, alloc, deinit (C, native, obj) =="
# Natively Arena.init, arena.alloc and arena.deinit were E9001 ("this call",
# "this slice expression"). An Arena is now one word, the head of a chain of
# blocks: alloc(T, n) chains a zeroed block of n elements (words, as a slice's
# are) and is a []T over it; deinit frees the chain at once. An untyped
# `let xs = a.alloc(T, n)` is E9001, as in C.
cat > $SCRATCH/opo_narena.opo <<'NAEOF'
profile core
func work(n: i64) -> f64 {
  var arena = Arena.init(std.testing.allocator)
  defer arena.deinit()
  var xs: []i64 = arena.alloc(i64, n)
  var ys: []f64 = arena.alloc(f64, n)
  var zero: i64 = 0
  for x in xs { zero += x }
  for i in 0..<n {
    xs[i] = i * 3
    ys[i] = f64(i) / 2.0
  }
  var t: f64 = 0.0
  for i in 0..<n { t += f64(xs[i]) + ys[i] }
  return t + f64(zero) + f64(ys.len)
}
func main() {
  println(work(4))
  println(work(1000))
  var a = Arena.init(std.testing.allocator)
  var us: []u8 = a.alloc(u8, 3)
  us[0] = 250
  us[1] = us[0] + 5
  println(us[1])
  a.deinit()
  let vs: []bool = a.alloc(bool, 2)
  println(vs[1])
  a.deinit()
}
NAEOF
printf 'profile core\nfunc main() {\n  var a = Arena.init(std.testing.allocator)\n  let ys = a.alloc(f64, 2)\n  println(ys.len)\n}\n' > $SCRATCH/opo_narena2.opo
for be in run native obj; do
  nag=$(./build/opo $be $SCRATCH/opo_narena.opo 2>&1 | tr '\n' '|' || true)
  nae=$(./build/opo $be ../examples/lib/arena.opo 2>&1 || true)
  if [ "$nag" = "25|1.74925e+06|255|false|" ] && [ "$nae" = "scratchSum(5) = 30" ] &&
     ./build/opo $be $SCRATCH/opo_narena2.opo 2>&1 | grep -q "opo_narena2.opo:4:7: error\[E9001\]"; then
    printf "  ok    %s: arena slices of i64, f64, u8 and bool, zeroed, reused after deinit; examples/lib/arena.opo\n" "$be"
  else
    printf "  FAIL  %s arenas: '%s' / '%s'\n" "$be" "$nag" "$nae"; status=1
  fi
done
if [ -f /usr/lib/libgmalloc.dylib ] && OPO_TMP_PREFIX=$SCRATCH/gm_arena ./build/opo native $SCRATCH/opo_narena.opo >/dev/null 2>&1 &&
   clang -o $SCRATCH/gm_arena.bin $SCRATCH/gm_arena.s >/dev/null 2>&1; then
  gma=$(DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib $SCRATCH/gm_arena.bin 2>&1 | grep -v '^GuardMalloc\[' | tr '\n' '|' || true)
  if [ "$gma" = "25|1.74925e+06|255|false|" ]; then
    printf "  ok    native: the arena program runs clean under Guard Malloc\n"
  else
    printf "  FAIL  native arenas under Guard Malloc: %s\n" "$gma"; status=1
  fi
fi

echo
echo "== F28: the self-hosted backend runs test blocks (--test) =="
# `test "…" { … }` was thrown away by the self-hosted parser, so no self-hosted
# program could be tested and a file that holds only tests compiled to nothing at
# all (an empty object with no entry point). Test blocks are now declarations, and
# `--test` — or having no entry point of its own, which is what `opo run` does —
# emits a runner main whose output is byte-for-byte what `opo test` prints.
if command -v clang >/dev/null 2>&1; then
  # 1. a library example: --test output must equal `opo test` exactly
  ./build/opo run selfhost/codegen_arm.opo --test ../examples/lib/stdlib.opo \
      > $SCRATCH/tm_stdlib.s 2>$SCRATCH/tm_stdlib.err || true
  if clang $SCRATCH/tm_stdlib.s -o $SCRATCH/tm_stdlib_bin 2>/dev/null; then
    set +e
    $SCRATCH/tm_stdlib_bin > $SCRATCH/tm_stdlib.got 2>&1; tmrc=$?
    ./build/opo test ../examples/lib/stdlib.opo > $SCRATCH/tm_stdlib.want 2>&1; tmwrc=$?
    set -e
    if [ "$tmrc" = "$tmwrc" ] && diff -q $SCRATCH/tm_stdlib.got $SCRATCH/tm_stdlib.want >/dev/null; then
      printf "  ok    stdlib.opo --test prints exactly what opo test prints (exit %s)\n" "$tmrc"
    else
      printf "  FAIL  stdlib.opo --test: '%s' rc %s vs opo test '%s' rc %s\n" \
             "$(tr '\n' ' ' < $SCRATCH/tm_stdlib.got)" "$tmrc" \
             "$(tr '\n' ' ' < $SCRATCH/tm_stdlib.want)" "$tmwrc"; status=1
    fi
  else
    printf "  FAIL  stdlib.opo --test did not assemble (%s)\n" "$(head -1 $SCRATCH/tm_stdlib.err)"; status=1
  fi
  # 2. a test-only file: no main, no run — it used to emit no entry point at all
  cat > $SCRATCH/tm_only.opo <<'PROG'
profile app
func triple(n: i32) -> i32 { return n * 3 }
test "triple multiplies by three" {
  assert(triple(4) == 12)
  assert(triple(0) == 0)
}
test "triple of a negative" {
  assert(triple(0 - 2) == 0 - 6)
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/tm_only.opo \
      > $SCRATCH/tm_only.s 2>$SCRATCH/tm_only.err || true
  if clang $SCRATCH/tm_only.s -o $SCRATCH/tm_only_bin 2>/dev/null; then
    set +e
    $SCRATCH/tm_only_bin > $SCRATCH/tm_only.got 2>&1; orc=$?
    set -e
    ./build/opo run $SCRATCH/tm_only.opo > $SCRATCH/tm_only.want 2>&1
    if [ "$orc" = "0" ] && diff -q $SCRATCH/tm_only.got $SCRATCH/tm_only.want >/dev/null; then
      printf "  ok    a test-only file runs its tests with no flag, like opo run (2 tests)\n"
    else
      printf "  FAIL  test-only file: '%s' rc %s (opo run '%s')\n" \
             "$(tr '\n' ' ' < $SCRATCH/tm_only.got)" "$orc" \
             "$(tr '\n' ' ' < $SCRATCH/tm_only.want)"; status=1
    fi
  else
    printf "  FAIL  the test-only file did not assemble (%s)\n" "$(head -1 $SCRATCH/tm_only.err)"; status=1
  fi
  # 3. a failing test: FAIL on stderr, the count on stderr, exit 1 — and the
  #    passing tests around it still report, in order
  cat > $SCRATCH/tm_fail.opo <<'PROG'
profile app
error Boom { bad }
func risky(n: i32) throws -> i32 {
  if n < 0 { throw error.bad }
  return n * 2
}
test "a passing test" { assert((risky(3) catch 0) == 6) }
test "a throwing test fails" {
  let v = try risky(0 - 1)
  assert(v == 0)
}
test "another passing test" { assert((risky(5) catch 0) == 10) }
PROG
  ./build/opo run selfhost/codegen_arm.opo --test $SCRATCH/tm_fail.opo \
      > $SCRATCH/tm_fail.s 2>$SCRATCH/tm_fail.cerr || true
  if clang $SCRATCH/tm_fail.s -o $SCRATCH/tm_fail_bin 2>/dev/null; then
    set +e
    $SCRATCH/tm_fail_bin > $SCRATCH/tm_fail.out 2> $SCRATCH/tm_fail.errout; frc=$?
    ./build/opo test $SCRATCH/tm_fail.opo > $SCRATCH/tm_fail.cout 2> $SCRATCH/tm_fail.cerrout; fcrc=$?
    set -e
    if [ "$frc" = "1" ] && [ "$fcrc" = "1" ] && \
       diff -q $SCRATCH/tm_fail.out $SCRATCH/tm_fail.cout >/dev/null && \
       diff -q $SCRATCH/tm_fail.errout $SCRATCH/tm_fail.cerrout >/dev/null; then
      printf "  ok    a failing test reports FAIL on stderr and exits 1, exactly as opo test does\n"
    else
      printf "  FAIL  failing test: rc %s/%s out '%s' err '%s' (C out '%s' err '%s')\n" \
             "$frc" "$fcrc" "$(tr '\n' ' ' < $SCRATCH/tm_fail.out)" \
             "$(tr '\n' ' ' < $SCRATCH/tm_fail.errout)" \
             "$(tr '\n' ' ' < $SCRATCH/tm_fail.cout)" \
             "$(tr '\n' ' ' < $SCRATCH/tm_fail.cerrout)"; status=1
    fi
  else
    printf "  FAIL  the failing-test file did not assemble (%s)\n" "$(head -1 $SCRATCH/tm_fail.cerr)"; status=1
  fi
  # 4. without --test a program with main runs main, and the test blocks are gone
  cat > $SCRATCH/tm_both.opo <<'PROG'
profile app
func twice(n: i32) -> i32 { return n + n }
test "twice doubles" { assert(twice(21) == 42) }
func main(ctx: Context) { ctx.io.println(format("main {}", twice(4))) }
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/tm_both.opo > $SCRATCH/tm_both.s 2>/dev/null || true
  ./build/opo run selfhost/codegen_arm.opo --test $SCRATCH/tm_both.opo > $SCRATCH/tm_both_t.s 2>/dev/null || true
  if clang $SCRATCH/tm_both.s -o $SCRATCH/tm_both_bin 2>/dev/null && \
     clang $SCRATCH/tm_both_t.s -o $SCRATCH/tm_both_tbin 2>/dev/null; then
    bgot=$($SCRATCH/tm_both_bin 2>&1 | tr '\n' ' ')
    bwant=$(./build/opo run $SCRATCH/tm_both.opo 2>&1 | tr '\n' ' ')
    tgot=$($SCRATCH/tm_both_tbin 2>&1 | tr '\n' ' ')
    twant=$(./build/opo test $SCRATCH/tm_both.opo 2>&1 | tr '\n' ' ')
    if [ "$bgot" = "main 8 " ] && [ "$bgot" = "$bwant" ] && \
       [ "$tgot" = "ok   twice doubles all 1 tests passed " ] && [ "$tgot" = "$twant" ]; then
      printf "  ok    the same file runs main by default and its tests under --test\n"
    else
      printf "  FAIL  main-vs-test: default '%s' (C '%s'), --test '%s' (C '%s')\n" \
             "$bgot" "$bwant" "$tgot" "$twant"; status=1
    fi
  else
    printf "  FAIL  the main+test file did not assemble\n"; status=1
  fi
  # 5. the payoff: the self-hosted front end's OWN test suites, run natively
  for comp in lexer parser sema minilang; do
    ./build/opo run selfhost/codegen_arm.opo --test "selfhost/$comp.opo" \
        > "$SCRATCH/tm_$comp.s" 2>/dev/null || true
    if clang "$SCRATCH/tm_$comp.s" -o "$SCRATCH/tm_${comp}_bin" 2>/dev/null; then
      set +e
      "$SCRATCH/tm_${comp}_bin" > "$SCRATCH/tm_$comp.got" 2>&1
      set -e
      ./build/opo test "selfhost/$comp.opo" > "$SCRATCH/tm_$comp.want" 2>&1
      if diff -q "$SCRATCH/tm_$comp.got" "$SCRATCH/tm_$comp.want" >/dev/null; then
        printf "  ok    selfhost/%s.opo's own tests run natively with identical output\n" "$comp"
      else
        printf "  FAIL  selfhost/%s.opo native test output differs from opo test\n" "$comp"; status=1
      fi
    else
      printf "  FAIL  selfhost/%s.opo --test did not assemble\n" "$comp"; status=1
    fi
  done
else
  printf "  skip  clang not installed — the self-hosted test runner is not exercised\n"
fi

echo
echo "== F28: assert and unreachable trap in the self-hosted backend =="
# `assert(cond)` used to be reported as "a call to `assert`, which is defined
# nowhere" and `unreachable` as an undefined name, so no program that states an
# invariant could be compiled self-hosted at all. Both are now trapping builtins
# with the C runtime's wording and its exit status (abort → 134).
cat > $SCRATCH/trap_as.opo <<'PROG'
profile app
func half(n: i32) -> i32 {
  assert(n % 2 == 0)
  return n / 2
}
func main(ctx: Context) {
  ctx.io.println(format("half {}", half(10)))
  ctx.io.println(format("half {}", half(7)))
  ctx.io.println("never printed")
}
PROG
cat > $SCRATCH/trap_un.opo <<'PROG'
profile app
func sign(x: i32) -> i32 {
  if x > 0 { return 1 }
  if x < 0 { return 0 - 1 }
  unreachable
}
func main(ctx: Context) {
  ctx.io.println(format("sign {}", sign(5)))
  ctx.io.println(format("sign {}", sign(0)))
}
PROG
trap_diff() {   # $1 = probe, $2 = the message opo_fail() prints
  ./build/opo run selfhost/codegen_arm.opo "$SCRATCH/$1.opo" \
      > "$SCRATCH/$1.s" 2> "$SCRATCH/$1.cerr" || true
  if [ ! -s "$SCRATCH/$1.s" ]; then
    printf "  FAIL  %s: the self-hosted backend still refuses it (%s)\n" "$1" \
           "$(head -1 "$SCRATCH/$1.cerr")"; status=1
    return
  fi
  if ! clang "$SCRATCH/$1.s" -o "$SCRATCH/${1}_bin" 2>/dev/null; then
    printf "  FAIL  %s: the emitted assembly did not link\n" "$1"; status=1
    return
  fi
  ./build/opo build "$SCRATCH/$1.opo" -o "$SCRATCH/${1}_c" >/dev/null 2>&1 || true
  # both binaries die on SIGABRT; the `{ … } 2>/dev/null` keeps the shell's
  # "Abort trap: 6" job notice out of this log without hiding their own stderr
  set +e
  { sh -c '"$0" > "$1" 2> "$2"' "$SCRATCH/${1}_bin" \
       "$SCRATCH/$1.nout" "$SCRATCH/$1.nerr"; nrc=$?; } 2>/dev/null
  { sh -c '"$0" > "$1" 2> "$2"' "$SCRATCH/${1}_c" \
       "$SCRATCH/$1.cout" "$SCRATCH/$1.cerr2"; crc=$?; } 2>/dev/null
  set -e
  if [ "$nrc" != "$crc" ]; then
    printf "  FAIL  %s: native exit %s, C backend exit %s\n" "$1" "$nrc" "$crc"; status=1
  elif [ "$nrc" = "0" ]; then
    printf "  FAIL  %s: the trap did not fire (exit 0)\n" "$1"; status=1
  elif ! diff -q "$SCRATCH/$1.nout" "$SCRATCH/$1.cout" >/dev/null; then
    printf "  FAIL  %s: stdout before the trap differs ('%s' vs '%s')\n" "$1" \
           "$(tr '\n' ' ' < "$SCRATCH/$1.nout")" "$(tr '\n' ' ' < "$SCRATCH/$1.cout")"; status=1
  elif ! grep -q "^opossum: $2 at " "$SCRATCH/$1.nerr"; then
    printf "  FAIL  %s: native trap message was '%s'\n" "$1" \
           "$(tr '\n' ' ' < "$SCRATCH/$1.nerr")"; status=1
  elif ! grep -q "^opossum: $2 at " "$SCRATCH/$1.cerr2"; then
    printf "  FAIL  %s: the C backend's own message changed ('%s')\n" "$1" \
           "$(tr '\n' ' ' < "$SCRATCH/$1.cerr2")"; status=1
  else
    printf "  ok    %s traps identically under both backends (exit %s, \"%s\")\n" "$1" "$nrc" "$2"
  fi
}
if command -v clang >/dev/null 2>&1; then
  trap_diff trap_as "assertion failed"
  trap_diff trap_un "reached unreachable code"
  # the trap names the .opo source, not the generated C file
  if grep -q "trap_as\.opo:3" $SCRATCH/trap_as.nerr; then
    printf "  ok    the self-hosted trap quotes the opossum source line (trap_as.opo:3)\n"
  else
    printf "  FAIL  the trap did not name the .opo source (%s)\n" \
           "$(tr '\n' ' ' < $SCRATCH/trap_as.nerr)"; status=1
  fi
  # a satisfied assertion must cost nothing observable: same output, exit 0
  cat > $SCRATCH/trap_ok.opo <<'PROG'
profile app
func main(ctx: Context) {
  var t = 0
  for i in 1..=4 {
    assert(i > 0)
    t += i
  }
  assert(t == 10)
  ctx.io.println(format("t {}", t))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/trap_ok.opo > $SCRATCH/trap_ok.s 2>/dev/null || true
  if clang $SCRATCH/trap_ok.s -o $SCRATCH/trap_ok_bin 2>/dev/null; then
    set +e
    $SCRATCH/trap_ok_bin > $SCRATCH/trap_ok.got 2>&1; okrc=$?
    set -e
    okgot=$(tr '\n' ' ' < $SCRATCH/trap_ok.got)
    okwant=$(./build/opo run $SCRATCH/trap_ok.opo 2>&1 | tr '\n' ' ')
    if [ "$okrc" = "0" ] && [ "$okgot" = "t 10 " ] && [ "$okgot" = "$okwant" ]; then
      printf "  ok    satisfied assertions do not trap: %s\n" "$okgot"
    else
      printf "  FAIL  satisfied assertions: got '%s' rc %s (C backend '%s')\n" "$okgot" "$okrc" "$okwant"; status=1
    fi
  else
    printf "  FAIL  the satisfied-assertion program did not assemble\n"; status=1
  fi
else
  printf "  skip  clang not installed — assert/unreachable traps not exercised\n"
fi

echo
echo "== F28: the self-hosted backend resolves dotted imports like the bootstrap =="
# `import { … } from std.math` names the file std/math.opo. The self-hosted
# Merger used to take only the FIRST dotted segment and look for it beside the
# main file, so examples/lib/stdlib.opo resolved "std" → examples/lib/std.opo,
# found nothing, and every imported function was reported as defined nowhere.
# Now the dotted name becomes a relative path and is searched for under the main
# file's directory and up to three parents of it, exactly as resolve_imports()
# in src/main.c does — so the answer is the same from any working directory.
./build/opo run selfhost/codegen_arm.opo ../examples/lib/stdlib.opo \
    > $SCRATCH/imp_stdlib.s 2> $SCRATCH/imp_stdlib.err || true
if [ ! -s $SCRATCH/imp_stdlib.s ]; then
  printf "  FAIL  stdlib.opo still does not compile self-hosted (%s)\n" \
         "$(head -1 $SCRATCH/imp_stdlib.err)"; status=1
else
  # the wrong behaviour is gone: the imported bodies are really in the output
  impdefs=0
  for sym in absI minI maxI clampI powI gcdI isEven; do
    if grep -q "^_$sym:" $SCRATCH/imp_stdlib.s; then impdefs=$((impdefs + 1)); fi
  done
  if [ "$impdefs" = "7" ]; then
    printf "  ok    std/math.opo's 7 imported functions are defined in the emitted assembly\n"
  else
    printf "  FAIL  only %s/7 imported std.math functions were emitted\n" "$impdefs"; status=1
  fi
  if clang $SCRATCH/imp_stdlib.s -o $SCRATCH/imp_stdlib_bin 2>$SCRATCH/imp_stdlib.ld; then
    set +e
    $SCRATCH/imp_stdlib_bin > $SCRATCH/imp_stdlib.got 2>&1
    imprc=$?
    set -e
    ./build/opo run ../examples/lib/stdlib.opo > $SCRATCH/imp_stdlib.want 2>&1
    if [ "$imprc" = "0" ] && diff -q $SCRATCH/imp_stdlib.got $SCRATCH/imp_stdlib.want >/dev/null; then
      printf "  ok    examples/lib/stdlib.opo native output matches opo run byte for byte\n"
    else
      printf "  FAIL  stdlib.opo native output (rc %s): %s\n" "$imprc" \
             "$(tr '\n' ' ' < $SCRATCH/imp_stdlib.got)"; status=1
    fi
  else
    printf "  FAIL  stdlib.opo assembly did not link (%s)\n" \
           "$(tr '\n' ' ' < $SCRATCH/imp_stdlib.ld | cut -c1-90)"; status=1
  fi
fi
# resolution must not depend on the working directory: the same file compiled
# from / through an absolute path has to give byte-identical assembly, once
# the path a trap message names (the file as it was given, as in C) is the same
HERE=$(pwd)
(cd / && "$HERE/build/opo" run "$HERE/selfhost/codegen_arm.opo" \
    "$HERE/../examples/lib/stdlib.opo" > $SCRATCH/imp_abs0.s 2>/dev/null) || true
sed "s|$HERE/||g" $SCRATCH/imp_abs0.s > $SCRATCH/imp_abs.s
if [ -s $SCRATCH/imp_abs.s ] && diff -q $SCRATCH/imp_stdlib.s $SCRATCH/imp_abs.s >/dev/null 2>&1; then
  printf "  ok    the same program resolves std.math identically from another working directory\n"
else
  printf "  FAIL  import resolution depends on the working directory\n"; status=1
fi
# a module with no .opo on disk (std.collections, std.io, …) names a builtin the
# runtime provides: it must be skipped silently, not reported as missing
cat > $SCRATCH/imp_builtin.opo <<'PROG'
profile app
import { List } from std.collections
func main(ctx: Context) {
  var xs = List<i64>{}
  xs.append(4)
  xs.append(38)
  ctx.io.println(format("{} {}", xs.len, xs[0] + xs[1]))
}
PROG
./build/opo run selfhost/codegen_arm.opo $SCRATCH/imp_builtin.opo \
    > $SCRATCH/imp_builtin.s 2>$SCRATCH/imp_builtin.err || true
if clang $SCRATCH/imp_builtin.s -o $SCRATCH/imp_builtin_bin 2>/dev/null; then
  bgot=$($SCRATCH/imp_builtin_bin 2>&1 | tr '\n' ' ')
  bwant=$(./build/opo run $SCRATCH/imp_builtin.opo 2>&1 | tr '\n' ' ')
  if [ "$bgot" = "2 42 " ] && [ "$bgot" = "$bwant" ]; then
    printf "  ok    an import of a builtin module (std.collections) is skipped, not an error\n"
  else
    printf "  FAIL  builtin-module import gave '%s' (C backend '%s')\n" "$bgot" "$bwant"; status=1
  fi
else
  printf "  FAIL  builtin-module import program did not assemble (%s)\n" \
         "$(head -1 $SCRATCH/imp_builtin.err)"; status=1
fi

echo
echo "== F28: integer literals wider than 16 bits load whole in the self-hosted backend =="
# Every integer literal was emitted as one `mov x0, #N`, which carries 16 bits:
# clang refused `mov x0, #100000` outright, and selfhost/assembler.opo encoded
# MOVZ with only the low 16 bits — 100000 silently became 34464. A wider literal
# is now built with movz/movk, which both assemblers encode identically.
if command -v clang >/dev/null 2>&1; then
  cat > $SCRATCH/wl.opo <<'PROG'
profile app
func scale(x: i64) -> i64 { return x * 1000000 }
func main(ctx: Context) {
  let a = 100000
  let b = 0x1_0000_0002
  let c: i64 = 9223372036854775807
  let m: i64 = -9223372036854775808
  ctx.io.println(format("{} {} {} {} {} {}", a, b, c, m, 65536, 65535))
  ctx.io.println(format("{} {}", scale(3), a * 3 + 4294967296))
  ctx.io.println(format("{}", 1_000_000_000_000 / 7))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/wl.opo > $SCRATCH/wl.s 2>$SCRATCH/wl.err || true
  if clang $SCRATCH/wl.s -o $SCRATCH/wl_bin 2>/dev/null; then
    wlgot=$($SCRATCH/wl_bin 2>&1 | tr '\n' ' ')
    wlwant=$(./build/opo run $SCRATCH/wl.opo 2>&1 | tr '\n' ' ')
    if [ "$wlgot" = "100000 4294967298 9223372036854775807 -9223372036854775808 65536 65535 3000000 4295267296 142857142857 " ] && \
       [ "$wlgot" = "$wlwant" ]; then
      printf "  ok    wide literals match the C backend: %s\n" "$wlgot"
    else
      printf "  FAIL  wide literals gave '%s' (C backend '%s')\n" "$wlgot" "$wlwant"; status=1
    fi
  else
    printf "  FAIL  the wide-literal program did not assemble (%s)\n" "$(head -1 $SCRATCH/wl.err)"; status=1
  fi
  # the C-free path: our own assembler must encode the same words clang does
  if command -v otool >/dev/null 2>&1; then
    ./build/opo run selfhost/assembler.opo $SCRATCH/wl.s $SCRATCH/wl.bin >/dev/null 2>&1 || true
    clang -c $SCRATCH/wl.s -o $SCRATCH/wl.o 2>/dev/null || true
    od -An -tx4 -v $SCRATCH/wl.bin | tr -s ' ' '\n' | grep -v '^$' > $SCRATCH/wl_ours.txt || true
    otool -s __TEXT __text $SCRATCH/wl.o | tail -n +3 | awk '{for(i=2;i<=NF;i++) print $i}' > $SCRATCH/wl_clang.txt
    if [ -s $SCRATCH/wl_ours.txt ] && diff -q $SCRATCH/wl_ours.txt $SCRATCH/wl_clang.txt >/dev/null 2>&1; then
      printf "  ok    our assembler encodes the movz/movk sequences exactly as clang does\n"
    else
      printf "  FAIL  our assembler differs from clang on the wide-literal program\n"; status=1
    fi
  else
    printf "  --    skipped the wide-literal byte comparison (no otool)\n"
  fi
  # a u64 literal of 2^63 or more loads its bits, and a u64 prints and compares
  # unsigned, so where a u64 is wanted it is that number; where none is (an
  # untyped constant is an i64) it is refused, never printed as -1
  printf 'profile app\nfunc main(ctx: Context) {\n  let u: u64 = 18446744073709551615\n  ctx.io.println(format("{}", u))\n}\n' \
    > $SCRATCH/wl_u64.opo
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/wl_u64.opo > $SCRATCH/wl_u64.s 2> $SCRATCH/wl_u64.err || true
  wuout=$( clang $SCRATCH/wl_u64.s -o $SCRATCH/wl_u64_bin 2>/dev/null && $SCRATCH/wl_u64_bin || true)
  printf 'profile app\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", 18446744073709551615))\n}\n' \
    > $SCRATCH/wl_i64.opo
  set +e
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/wl_i64.opo > $SCRATCH/wl_i64.s 2> $SCRATCH/wl_i64.err
  wurc=$?
  set -e
  if [ "$wuout" = "18446744073709551615" ] && [ "$wurc" != "0" ] && [ ! -s $SCRATCH/wl_i64.s ] && \
     grep -q "wl_i64.opo:[0-9]*:[0-9]*: error\[E9001\]: .*18446744073709551615" $SCRATCH/wl_i64.err; then
    printf "  ok    a u64 literal of 2^63 or more prints as itself where a u64 is wanted, and is E9001 elsewhere\n"
  else
    printf "  FAIL  u64 max literal: printed '%s'; untyped: rc %s (%s)\n" "$wuout" "$wurc" "$(tr '\n' ' ' < $SCRATCH/wl_i64.err)"; status=1
  fi
else
  printf "  skip  clang not installed — wide literals not exercised\n"
fi

echo
echo "== F28: +% -% *% wrap at the declared width in the self-hosted backend =="
# The self-hosted codegen lowered the wrapping operators to a plain 64-bit
# add/sub/mul, which is right only for an i64: a u8 checksum at 200 +% 100 would
# have been 300, not 44. The verifier refused them, so nothing compiled wrong,
# but neither did examples/lib/safe_math.opo. They now truncate to the operand's
# declared width; where this backend cannot know the width (an i32 and an
# untyped integer read the same here) or cannot represent the result (u64), the
# operator stays E9001.
if command -v clang >/dev/null 2>&1; then
  cat > $SCRATCH/wr.opo <<'PROG'
profile app
func checksum(data: []byte) -> u8 {
  var sum: u8 = 0
  for b in data {
    sum = sum +% b
  }
  return sum
}
func mix(seed: u32, x: u32) -> u32 {
  return seed *% 31 +% x -% 1
}
func down(a: i8) -> i8 { return a -% 1 }
func up16(a: i16) -> i16 { return a *% 3 }
func mid(a: u16, b: u16) -> u16 { return a -% b }
func big(a: i64) -> i64 { return a +% 1 }
func main(ctx: Context) {
  let data: []byte = [200, 100, 7]
  ctx.io.println(format("{} {}", checksum(data), mix(4294967295, 2)))
  ctx.io.println(format("{} {} {}", down(0 - 128), up16(20000), mid(1, 2)))
  ctx.io.println(format("{}", big(9223372036854775807)))
  let w = mix(1, 2) +% 4294967295
  ctx.io.println(format("{}", w))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/wr.opo > $SCRATCH/wr.s 2>$SCRATCH/wr.err || true
  if clang $SCRATCH/wr.s -o $SCRATCH/wr_bin 2>/dev/null; then
    wrgot=$($SCRATCH/wr_bin 2>&1 | tr '\n' ' ')
    wrwant=$(./build/opo run $SCRATCH/wr.opo 2>&1 | tr '\n' ' ')
    if [ "$wrgot" = "51 4294967266 127 -5536 65535 -9223372036854775808 31 " ] && \
       [ "$wrgot" = "$wrwant" ]; then
      printf "  ok    u8/u16/u32/i8/i16/i64 wrapping matches the C backend: %s\n" "$wrgot"
    else
      printf "  FAIL  wrapping operators gave '%s' (C backend '%s')\n" "$wrgot" "$wrwant"; status=1
    fi
  else
    printf "  FAIL  the wrapping program did not assemble (%s)\n" "$(head -1 $SCRATCH/wr.err)"; status=1
  fi
  # an untyped local is an i64, an i32 and a u64 have their own widths (a u64
  # prints unsigned now), so these wrap as the C backend wraps them; only two
  # literals, whose width the context decides, are refused
  cat > $SCRATCH/wr_w.opo <<'PROG'
profile app
func main(ctx: Context) {
  var n = 5
  ctx.io.println(format("{}", n +% 1))
  let m: i32 = 2147483647
  ctx.io.println(format("{}", m +% 1))
  var z: u64 = 0
  ctx.io.println(format("{}", z -% 1))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/wr_w.opo > $SCRATCH/wr_w.s 2>$SCRATCH/wr_w.err || true
  wrw=$( clang $SCRATCH/wr_w.s -o $SCRATCH/wr_w_bin 2>/dev/null && $SCRATCH/wr_w_bin | tr '\n' ' ' || true)
  wrwc=$(./build/opo run $SCRATCH/wr_w.opo 2>&1 | tr '\n' ' ')
  if [ "$wrw" = "6 -2147483648 18446744073709551615 " ] && [ "$wrw" = "$wrwc" ]; then
    printf "  ok    +%% on an untyped local, an i32 and a u64 wraps as the C backend does: %s\n" "$wrw"
  else
    printf "  FAIL  +%% on i64/i32/u64 gave '%s' (C '%s') %s\n" "$wrw" "$wrwc" "$(head -1 $SCRATCH/wr_w.err)"; status=1
  fi
  printf 'profile app\nfunc main(ctx: Context) {\n  let x: u8 = 200 +%% 100\n  ctx.io.println(format("{}", x))\n}\n' > $SCRATCH/wr_no.opo
  set +e
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/wr_no.opo > $SCRATCH/wr_no.s 2> $SCRATCH/wr_no.err
  wnrc=$?
  set -e
  if [ "$wnrc" != "0" ] && [ ! -s $SCRATCH/wr_no.s ] && \
     grep -q "error\[E9001\]: self-hosted backend does not support the wrapping" $SCRATCH/wr_no.err; then
    printf "  ok    +%% on two untyped literals is E9001 and emits nothing\n"
  else
    printf "  FAIL  +%% on two literals was not refused: %s\n" "$(cat $SCRATCH/wr_no.err)"; status=1
  fi
else
  printf "  skip  clang not installed — wrapping operators not exercised\n"
fi

echo
echo "== F38: every format() result is its own string (all backends) =="
# format() handed out slots of a shared static buffer: eight static 1024-byte
# buffers in the C runtime and the self-hosted one, a single buffer natively.
# A result held across later calls was overwritten (`first=1` printed `tmp7`,
# and natively `a` and `b` both read `second`) and every result was cut to
# 1,023 bytes. Each call now returns a fresh heap string of exactly its length.
cat > $SCRATCH/opo_fmt_own.opo <<'PROG'
profile app
func main(ctx: Context) {
  let a = format("{}", "first")
  let b = format("{}", "second")
  ctx.io.println(format("{} {}", a, b))
  let first = format("first={}", 1)
  var i = 0
  while i < 8 {
    let t = format("tmp{}", i)
    i = i + 1
  }
  ctx.io.println(first)
  let big = "0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789"
  let s = format("{}{}{}{}{}{}", big, big, big, big, big, big)
  let s2 = format("{}{}", s, s)
  ctx.io.println(format("{}", s2.len))
}
PROG
fmtexp="first second|first=1|1200|"
fmtc=$(./build/opo run $SCRATCH/opo_fmt_own.opo 2>&1 | tr '\n' '|' || true)
if [ "$fmtc" = "$fmtexp" ]; then
  printf "  ok    C: a held format() result survives later calls, and is not cut at 1023 bytes\n"
else
  printf "  FAIL  C format() results: %s (want %s)\n" "$fmtc" "$fmtexp"; status=1
fi
fmtn=$(./build/opo native $SCRATCH/opo_fmt_own.opo 2>&1 | tr '\n' '|' || true)
if [ "$fmtn" = "$fmtexp" ]; then
  printf "  ok    native: each format() result is its own string\n"
else
  printf "  FAIL  native format() results: %s (want %s)\n" "$fmtn" "$fmtexp"; status=1
fi
fmto=$(./build/opo obj $SCRATCH/opo_fmt_own.opo 2>&1 | tr '\n' '|' || true)
if [ "$fmto" = "$fmtexp" ]; then
  printf "  ok    opo obj: the malloc'd format() encodes in our own Mach-O object\n"
else
  printf "  FAIL  opo obj format() results: %s (want %s)\n" "$fmto" "$fmtexp"; status=1
fi
# bare metal has no heap and no snprintf: refused by name, not a link error
printf 'profile core\nfunc main() {\n  let a = format("{}", 7)\n  println(a)\n}\n' > $SCRATCH/opo_fmt_free.opo
if ./build/opo elf $SCRATCH/opo_fmt_free.opo -o $SCRATCH/opo_fmt_free.elf >$SCRATCH/fmtfree.txt 2>&1; then
  printf "  FAIL  opo elf accepted format() with no heap\n"; status=1
elif grep -q "opo_fmt_free.opo:3:17: error\[E9001\]: native backend does not support format() in a freestanding program" $SCRATCH/fmtfree.txt; then
  printf "  ok    opo elf: format() on bare metal is error[E9001] at 3:17\n"
else
  printf "  FAIL  opo elf format(): %s\n" "$(tr '\n' ' ' < $SCRATCH/fmtfree.txt)"; status=1
fi
if command -v clang >/dev/null 2>&1; then
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_fmt_own.opo > $SCRATCH/fmt_sh.s 2>/dev/null || true
  clang $SCRATCH/fmt_sh.s -o $SCRATCH/fmt_sh_bin 2>/dev/null || true
  fmts=$($SCRATCH/fmt_sh_bin 2>&1 | tr '\n' '|' || true)
  if [ "$fmts" = "$fmtexp" ]; then
    printf "  ok    self-hosted: each format() result is its own string\n"
  else
    printf "  FAIL  self-hosted format() results: %s (want %s)\n" "$fmts" "$fmtexp"; status=1
  fi
  set +e
  ./build/opo run selfhost/codegen_arm.opo --free $SCRATCH/opo_fmt_free.opo > $SCRATCH/fmt_shf.s 2> $SCRATCH/fmt_shf.err
  fsrc=$?
  set -e
  if [ "$fsrc" -ne 0 ] && [ ! -s $SCRATCH/fmt_shf.s ] && grep -q "opo_fmt_free.opo:3:11: error\[E9001\]: self-hosted backend does not support format() without libc" $SCRATCH/fmt_shf.err; then
    printf "  ok    self-hosted --free: format() is E9001 and emits nothing\n"
  else
    printf "  FAIL  self-hosted --free format() gave rc %s: %s\n" "$fsrc" "$(tr '\n' ' ' < $SCRATCH/fmt_shf.err)"; status=1
  fi
fi
# The self-hosted compiler builds each diagnostic with format() and keeps it in
# a List, so under the shared buffers a report of more than eight E9001s came
# out as bare fragments and repeats of the last few lines (uart.opo's ten did).
# Every line must now carry its own location, and no line may repeat.
fmt_sh_diags() {  # $1 = label, $2 = file, $3 = expected line count ("" = any)
  set +e; ./build/opo run selfhost/codegen_arm.opo "$2" > /dev/null 2> $SCRATCH/fmt_diag.err; set -e
  dall=$(grep -c . $SCRATCH/fmt_diag.err || true)
  dloc=$(grep -c ':[0-9]*:[0-9]*: error\[E9001\]: self-hosted backend does not support ' $SCRATCH/fmt_diag.err || true)
  duniq=$(sort -u $SCRATCH/fmt_diag.err | grep -c . || true)
  if [ "$dall" -gt 0 ] && [ "$dall" = "$dloc" ] && [ "$dall" = "$duniq" ] && { [ -z "$3" ] || [ "$dall" = "$3" ]; }; then
    printf "  ok    self-hosted: all %s E9001 lines on %s are located and distinct\n" "$dall" "$1"
  else
    printf "  FAIL  self-hosted %s diagnostics: %s lines, %s located, %s distinct (want %s)\n" "$1" "$dall" "$dloc" "$duniq" "${3:-all}"; status=1
  fi
}
{ printf 'profile app\nfunc run() -> i32 {\n'
  for k in 1 2 3 4 5 6 7 8 9 10 11 12; do printf '  nope%s()\n' "$k"; done
  printf '  return 0\n}\n'; } > $SCRATCH/opo_fmt_diags.opo
fmt_sh_diags "twelve undefined calls" $SCRATCH/opo_fmt_diags.opo 12
if grep -q 'opo_fmt_diags.opo:3:3: .*`nope1`' $SCRATCH/fmt_diag.err && grep -q 'opo_fmt_diags.opo:14:3: .*`nope12`' $SCRATCH/fmt_diag.err; then
  printf "  ok    self-hosted: the first diagnostic still names nope1 at 3:3 after eleven more\n"
else
  printf "  FAIL  self-hosted: the first of twelve diagnostics was overwritten: %s\n" "$(head -1 $SCRATCH/fmt_diag.err)"; status=1
fi
fmt_sh_diags "uart.opo" ../examples/kernel/uart.opo ""

echo
echo "== F35: a switch expression is a value of its arms' type (all backends) =="
# C typed every switch expression as a string: format() handed an int, bool or
# float switch to %s (a segfault that lost earlier output) and `let x = switch`
# was E9001. Natively a string arm printed its pointer and a bool arm 1/0. A
# switch now takes its arms' type -- with payload names bound and block-arm
# locals resolved -- as a let initializer, an argument, a format() or println
# argument and a return value; and a block arm runs its statements before
# yielding its value (natively they were skipped, so `q * 2` read garbage).
cat > $SCRATCH/opo_swval.opo <<'PROG'
profile app
enum Color { red, green, blue }
func name(c: Color) -> string {
  return switch c {
    Color.red => "R"
    Color.green => "G"
    Color.blue => "B"
  }
}
func weight(n: i64) -> i64 {
  return switch n {
    0 => 10
    1 => 20
    else => 30
  }
}
func half(n: i64) -> f64 {
  return switch n {
    0 => 0.5
    else => 1.5
  }
}
func isRed(c: Color) -> bool {
  return switch c {
    Color.red => true
    else => false
  }
}
func show(s: string) -> string { return format("<{}>", s) }
func twice(n: i64) -> i64 { return n * 2 }
func main(ctx: Context) {
  let c = Color.green
  let n: i64 = 1
  let a = switch c {
    Color.red => 1
    Color.green => 2
    Color.blue => 3
  }
  let b = switch c {
    Color.red => "red"
    Color.green => "green"
    Color.blue => "blue"
  }
  let d = switch n {
    0 => false
    else => true
  }
  let e = switch n {
    0 => 0.25
    else => 2.75
  }
  ctx.io.println(format("{} {} {} {}", a, b, d, e))
  ctx.io.println(format("{} {}", switch c {
    Color.red => 1
    else => 7
  }, switch c {
    Color.red => "x"
    else => "y"
  }))
  ctx.io.println(format("{} {}", switch n {
    1 => true
    else => false
  }, switch n {
    1 => 3.5
    else => 0.0
  }))
  ctx.io.println(switch c {
    Color.green => "println-str"
    else => "no"
  })
  ctx.io.println(switch n {
    1 => 42
    else => 0
  })
  ctx.io.println(switch n {
    1 => true
    else => false
  })
  ctx.io.println(switch n {
    1 => 1.25
    else => 0.0
  })
  ctx.io.println(format("{} {} {} {}", name(c), weight(n), half(n), isRed(c)))
  ctx.io.println(show(switch c {
    Color.red => "r"
    else => "notred"
  }))
  ctx.io.println(twice(switch n {
    1 => 21
    else => 0
  }))
}
PROG
swexp="2 green true 2.75|7 y|true 3.5|println-str|42|true|1.25|G 20 1.5 false|<notred>|42|"
cat > $SCRATCH/opo_swval2.opo <<'PROG'
profile app
enum Tag { a(s: string), b(t: string) }
enum Flag { on(x: bool), off(y: bool) }
enum Shape { circle(r: f64), rect(w: f64, h: f64) }
func main(ctx: Context) {
  let n: i64 = 1
  let tg = Tag.b(t: "bee")
  let ts = switch tg {
    a(s) => s
    b(t) => t
  }
  ctx.io.println(ts)
  ctx.io.println(format("[{}]", switch tg {
    a(s) => s
    b(t) => t
  }))
  let fl = Flag.on(x: true)
  ctx.io.println(format("{}", switch fl {
    on(x) => x
    off(y) => y
  }))
  let sh = Shape.circle(r: 2.0)
  ctx.io.println(format("{}", switch sh {
    circle(r) => r
    rect(w, h) => w + h
  }))
  ctx.io.println(switch sh {
    circle(r) => r
    rect(w, h) => w + h
  })
  let blk = switch n {
    1 => {
      let q = 3
      q * 2
    }
    else => 0
  }
  ctx.io.println(format("blk={}", blk))
  let blks = switch n {
    1 => {
      let q2 = "inner"
      q2
    }
    else => "outer"
  }
  ctx.io.println(format("blks={}", blks))
  ctx.io.println(format("{}", switch n {
    1 => {
      let z = 2.5
      z * 2.0
    }
    else => 0.0
  }))
  let big: u64 = 18446744073709551615
  let u = switch n {
    0 => 0
    else => big
  }
  ctx.io.println(format("{} {}", u, switch n {
    0 => 0
    else => big
  }))
}
PROG
swexp2="bee|[bee]|true|2|2|blk=6|blks=inner|5|18446744073709551615 18446744073709551615|"
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  swo=$(./build/opo $b $SCRATCH/opo_swval.opo 2>&1 | tr '\n' '|' || true)
  if [ "$swo" = "$swexp" ]; then
    printf "  ok    %s: int, string, bool and float switches as lets, arguments, format() and returns\n" "$bl"
  else
    printf "  FAIL  %s switch values: %s (want %s)\n" "$bl" "$swo" "$swexp"; status=1
  fi
  swo=$(./build/opo $b $SCRATCH/opo_swval2.opo 2>&1 | tr '\n' '|' || true)
  if [ "$swo" = "$swexp2" ]; then
    printf "  ok    %s: payload-binding arms, block arms and a u64 switch keep their type\n" "$bl"
  else
    printf "  FAIL  %s switch values (payloads, blocks): %s (want %s)\n" "$bl" "$swo" "$swexp2"; status=1
  fi
done
# a struct-valued switch is a struct local in C (natively, returning a struct
# from an expression is still E9001)
printf 'profile app\nstruct P { x: i64 }\nfunc main(ctx: Context) {\n  let n: i64 = 1\n  let q = switch n {\n    1 => P{ x: 5 }\n    else => P{ x: 6 }\n  }\n  ctx.io.println(q.x)\n}\n' > $SCRATCH/opo_swval_st.opo
swo=$(./build/opo run $SCRATCH/opo_swval_st.opo 2>&1 | tr '\n' '|' || true)
if [ "$swo" = "5|" ]; then
  printf "  ok    C: a switch over struct literals initializes a struct local\n"
else
  printf "  FAIL  C struct-valued switch: %s (want 5|)\n" "$swo"; status=1
fi
if command -v clang >/dev/null 2>&1; then
  # the self-hosted backend typed a switch by its first arm alone, before the
  # arm's payload names or the block's locals were known: a string from a block
  # arm printed as its pointer
  sed -e 's/let tg = Tag/let tg: Tag = Tag/' -e 's/let fl = Flag/let fl: Flag = Flag/' \
      -e 's/let sh = Shape/let sh: Shape = Shape/' \
      -e 's/let big: u64 = 18446744073709551615/let big: i64 = 77/' $SCRATCH/opo_swval2.opo > $SCRATCH/opo_swval_sh.opo
  swexp3="bee|[bee]|true|2|2|blk=6|blks=inner|5|77 77|"
  for f in opo_swval opo_swval_sh; do
    ./build/opo run selfhost/codegen_arm.opo $SCRATCH/$f.opo > $SCRATCH/$f.s 2>$SCRATCH/$f.err || true
    clang $SCRATCH/$f.s -o $SCRATCH/${f}_bin 2>/dev/null || true
    swo=$($SCRATCH/${f}_bin 2>&1 | tr '\n' '|' || true)
    want="$swexp"; [ "$f" = opo_swval_sh ] && want="$swexp3"
    if [ "$swo" = "$want" ]; then
      printf "  ok    self-hosted: %s switch values match\n" "$f"
    else
      printf "  FAIL  self-hosted %s: %s (want %s) %s\n" "$f" "$swo" "$want" "$(head -2 $SCRATCH/$f.err | tr '\n' ' ')"; status=1
    fi
  done
fi

echo
echo "== F32: a name resolves to the innermost declaration in scope (all backends) =="
# Codegen looked names up without their block scope. Natively a name had one
# frame slot per function, so an inner `let x` overwrote the outer x (in `for`
# bodies too) and a `for i` clobbered an outer `i`. C took a value's type from
# the last declaration of its name anywhere, so an outer string shadowed by an
# inner i64 printed a pointer and the reverse would not compile; `let y = y + 1`
# read its own uninitialized C variable; a body `let` could not shadow a
# parameter; and a call through a lambda local went to whichever same-named
# lambda captured last.
cat > $SCRATCH/opo_scope.opo <<'PROG'
profile app
enum Shape { circle(r: f64), rect(w: f64, h: f64) }
error Bad { Neg }
func twice(x: i64) -> i64 {
  let x = x * 2
  return x
}
func checkv(n: i64) throws {
  if n < 0 { throw error.Neg }
}
func sib() -> string {
  var out = ""
  if true {
    let v = 5
    out = format("{}", v)
  }
  if true {
    let v = "five"
    out = format("{}-{}", out, v)
  }
  if true {
    let v = 2.5
    out = format("{}-{}", out, v)
  }
  return out
}
func main(ctx: Context) {
  let x = 10
  if true {
    let x = 20
    ctx.io.println(format("inner {}", x))
  }
  ctx.io.println(format("outer {}", x))
  var total = 0
  for i in 0..<3 {
    let x = i * 100
    total = total + x
  }
  ctx.io.println(format("after for {} {}", x, total))
  let s = "str"
  if true {
    let s = 42
    ctx.io.println(format("inner s {}", s))
  }
  ctx.io.println(format("outer s {}", s))
  let k = 7
  if true {
    let k = "seven"
    ctx.io.println(k)
  }
  ctx.io.println(k)
  let y = 1
  if true {
    let y = y + 1
    ctx.io.println(format("shadow-from-outer {}", y))
  }
  ctx.io.println(format("y {}", y))
  var i = 5
  for i in 0..<2 {
    total = total + i
  }
  ctx.io.println(format("i {} total {}", i, total))
  ctx.io.println(format("{} {}", twice(21), sib()))
  var acc = 0
  for j in 0..<3 {
    for j in 10..<12 {
      acc = acc + j
    }
    acc = acc + j
  }
  ctx.io.println(acc)
  let n: i64 = 2
  let r = switch n {
    2 => {
      let n = 40
      n + 2
    }
    else => 0
  }
  ctx.io.println(format("{} {}", r, n))
  let v = "outer-v"
  let mv: i64? = 7
  if let v = mv {
    ctx.io.println(format("iflet {}", v + 1))
  }
  ctx.io.println(v)
  let e = 3.5
  checkv(-1) catch (e) {
    ctx.io.println(format("caught {}", e))
  }
  ctx.io.println(e)
  let sh = Shape.circle(r: 1.5)
  let w = 9
  let area = switch sh {
    circle(r) => r * 2.0
    rect(w, h) => w * h
  }
  ctx.io.println(format("{} {}", area, w))
  var q = 0
  while q < 2 {
    let w = q * 10
    acc = acc + w
    q = q + 1
  }
  ctx.io.println(format("{} {}", acc, w))
}
PROG
scexp="inner 20|outer 10|after for 10 300|inner s 42|outer s str|seven|7|shadow-from-outer 2|y 1|i 5 total 301|42 5-five-2.5|66|42 2|iflet 8|outer-v|caught Neg|3.5|3 9|76 9|"
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  sco=$(./build/opo $b $SCRATCH/opo_scope.opo 2>&1 | tr '\n' '|' || true)
  if [ "$sco" = "$scexp" ]; then
    printf "  ok    %s: blocks, loops, if-let, catch, switch arms and parameters each scope their names\n" "$bl"
  else
    printf "  FAIL  %s scoping: %s (want %s)\n" "$bl" "$sco" "$scexp"; status=1
  fi
done
# an inner `let x` and a later outer `let x: i64?` (two slots) shared one
# 1-slot frame slot natively, so the optional's flag overwrote the next local
printf 'profile app\nfunc main(ctx: Context) {\n  if true {\n    let x = 5\n    ctx.io.println(x)\n  }\n  let x: i64? = 9\n  let y = 100\n  ctx.io.println((x orelse 0) + y)\n}\n' > $SCRATCH/opo_scope_opt.opo
for b in run native obj; do
  sco=$(./build/opo $b $SCRATCH/opo_scope_opt.opo 2>&1 | tr '\n' '|' || true)
  if [ "$sco" = "5|109|" ]; then
    printf "  ok    opo %s: a sibling scope's 1-slot x and a later optional x keep their own slots\n" "$b"
  else
    printf "  FAIL  opo %s: 1-slot x then optional x: %s (want 5|109|)\n" "$b" "$sco"; status=1
  fi
done
# a deferred statement runs at a later exit, where an inner declaration may
# hide a name it reads: native resolves it where it was written; C emits it as
# text at the exit, so it refuses rather than print the inner one
cat > $SCRATCH/opo_scope_defer.opo <<'PROG'
profile app
func deferred(ctx: Context) -> i64 {
  let x = 1
  defer ctx.io.println(format("defer sees {}", x))
  if true {
    let x = 2
    return x
  }
  return 0
}
func main(ctx: Context) {
  ctx.io.println(deferred(ctx))
}
PROG
sco=$(./build/opo native $SCRATCH/opo_scope_defer.opo 2>&1 | tr '\n' '|' || true)
if [ "$sco" = "defer sees 1|2|" ]; then
  printf "  ok    native: a defer reads the x it was written beside, not the inner one\n"
else
  printf "  FAIL  native defer scoping: %s (want defer sees 1|2|)\n" "$sco"; status=1
fi
if ./build/opo run $SCRATCH/opo_scope_defer.opo >$SCRATCH/scd.txt 2>&1; then
  printf "  FAIL  C ran a defer under a shadowing name: %s\n" "$(tr '\n' ' ' < $SCRATCH/scd.txt)"; status=1
elif grep -q "opo_scope_defer.opo:4:48: error\[E9001\].*defer that runs where an inner declaration hides" $SCRATCH/scd.txt; then
  printf "  ok    C: a defer whose name is shadowed at the exit is E9001, not the inner value\n"
else
  printf "  FAIL  C shadowed defer: %s\n" "$(tr '\n' ' ' < $SCRATCH/scd.txt)"; status=1
fi
# sibling lambdas of one name: the second call went through the first one's
# closure; and `let K = K + 10` over a top-level const read the new local
cat > $SCRATCH/opo_scope_lam.opo <<'PROG'
profile app
const K = 3
func useK() -> i64 {
  let K = K + 10
  return K
}
func main(ctx: Context) {
  let base = 100
  if true {
    let f = (n: i64) => n + base
    ctx.io.println(f(1))
  }
  if true {
    let f = (n: i64) => n * 2
    ctx.io.println(f(21))
  }
  if true {
    let g = (n: i64) => n * 3
    ctx.io.println(g(2))
  }
  if true {
    let g = (n: i64) => n + base + 1
    ctx.io.println(g(2))
  }
  ctx.io.println(useK())
}
PROG
sco=$(./build/opo run $SCRATCH/opo_scope_lam.opo 2>&1 | tr '\n' '|' || true)
if [ "$sco" = "101|42|6|103|13|" ]; then
  printf "  ok    C: same-named lambdas in sibling blocks each call their own body\n"
else
  printf "  FAIL  C sibling lambdas: %s (want 101|42|6|103|13|)\n" "$sco"; status=1
fi
fdef_native_loud "same-named sibling lambdas" "101|42|6|103|13|" $SCRATCH/opo_scope_lam.opo
if command -v clang >/dev/null 2>&1; then
  # the self-hosted backend still gives a name one frame slot per function: a
  # shadowing declaration, or a sibling of another type, is refused; a
  # same-typed sibling reuses the slot and runs
  set +e
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_scope.opo > $SCRATCH/sc_sh.s 2> $SCRATCH/sc_sh.err
  scrc=$?
  set -e
  if [ "$scrc" -ne 0 ] && [ ! -s $SCRATCH/sc_sh.s ] \
     && grep -q "opo_scope.opo:30:9: error\[E9001\]: self-hosted backend does not support redeclaring \`x\` while an outer \`x\` is in scope" $SCRATCH/sc_sh.err \
     && grep -q "opo_scope.opo:18:9: error\[E9001\]: self-hosted backend does not support \`v\` declared again as a \`string\`" $SCRATCH/sc_sh.err; then
    printf "  ok    self-hosted: shadowing and a retyped sibling are E9001 and emit nothing\n"
  else
    printf "  FAIL  self-hosted scoping gave rc %s: %s\n" "$scrc" "$(head -3 $SCRATCH/sc_sh.err | tr '\n' ' ')"; status=1
  fi
  cat > $SCRATCH/opo_scope_sib.opo <<'PROG'
profile app
func run() -> i32 {
  var total = 0
  for i in 0..<3 {
    let t = i * 2
    total = total + t
  }
  for i in 0..<2 {
    let t = i * 10
    total = total + t
  }
  if total > 0 {
    let msg = "positive"
    println(msg)
  } else {
    let msg = "not"
    println(msg)
  }
  println(total)
  return 0
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_scope_sib.opo > $SCRATCH/sc_sib.s 2>/dev/null || true
  clang $SCRATCH/sc_sib.s -o $SCRATCH/sc_sib_bin 2>/dev/null || true
  sco=$($SCRATCH/sc_sib_bin 2>&1 | tr '\n' '|' || true)
  if [ "$sco" = "positive|16|" ]; then
    printf "  ok    self-hosted: same-typed siblings share a slot and run correctly\n"
  else
    printf "  FAIL  self-hosted sibling reuse: %s (want positive|16|)\n" "$sco"; status=1
  fi
fi

echo
echo "== F30: a fixed array is a value; copying it copies the elements (all backends) =="
# `[N]T` is a value type (§5, §11d) but both backends copied only its
# {ptr,len} view: `var ys = xs; ys[0] = 9` changed xs, `ws = xs` made ws a
# second name for xs, and a by-value `[3]i64` parameter copied into a `var`
# wrote through to the caller. A returned local array was a view of a dead
# frame (C printed garbage for `viewSum(make(1))`). Slices stay views.
cat > $SCRATCH/opo_arrval.opo <<'PROG'
profile app
func bump(xs: [3]i64) -> i64 {
  var ys = xs
  ys[0] = 99
  return ys[0] + xs[0]
}
func main(ctx: Context) {
  var xs: [3]i64 = [1, 2, 3]
  var ys = xs
  ys[0] = 9
  ctx.io.println(format("{} {}", xs[0], ys[0]))
  let zs = xs
  xs[1] = 50
  ctx.io.println(format("{} {}", zs[1], xs[1]))
  var ws: [3]i64 = [0, 0, 0]
  ws = xs
  ws[2] = 77
  ctx.io.println(format("{} {}", xs[2], ws[2]))
  ctx.io.println(format("{} {}", bump(xs), xs[0]))
  var lit = [7, 8, 9]
  var lit2 = lit
  lit2[0] = 70
  ctx.io.println(format("{} {}", lit[0], lit2[0]))
  let view = xs[0..<2]
  xs[0] = 1000
  ctx.io.println(format("{} {}", view[0], view.len))
}
PROG
avexp="1 9|2 50|3 77|100 1|7 70|1000 2|"
cat > $SCRATCH/opo_arrret.opo <<'PROG'
profile app
func make(seed: i64) -> [3]i64 {
  var a: [3]i64 = [seed, seed + 1, seed + 2]
  return a
}
func tail(xs: []i64) -> []i64 {
  return xs[1..<xs.len]
}
func viewSum(xs: []i64) -> i64 {
  var s = 0
  for x in xs { s = s + x }
  return s
}
func main(ctx: Context) {
  var xs: [3]i64 = [1, 50, 3]
  let m = make(10)
  let m2 = make(20)
  ctx.io.println(format("{} {} {} {}", m[0], m[2], m2[0], m.len))
  ctx.io.println(format("{} {}", viewSum(make(1)), viewSum(tail(xs))))
}
PROG
arexp="10 12 20 3|6 53|"
for b in run native obj; do
  bl=C; [ "$b" = native ] && bl=native; [ "$b" = obj ] && bl="opo obj"
  avo=$(./build/opo $b $SCRATCH/opo_arrval.opo 2>&1 | tr '\n' '|' || true)
  if [ "$avo" = "$avexp" ]; then
    printf "  ok    %s: let/var copies, assignment and a by-value parameter copy an array; a slice stays a view\n" "$bl"
  else
    printf "  FAIL  %s array copies: %s (want %s)\n" "$bl" "$avo" "$avexp"; status=1
  fi
  avo=$(./build/opo $b $SCRATCH/opo_arrret.opo 2>&1 | tr '\n' '|' || true)
  if [ "$avo" = "$arexp" ]; then
    printf "  ok    %s: a returned array outlives its frame, and a returned slice keeps its length\n" "$bl"
  else
    printf "  FAIL  %s returned arrays: %s (want %s)\n" "$bl" "$avo" "$arexp"; status=1
  fi
done
# a slice stays a view when reassigned: natively that was E9001, and an array
# assignment must not turn into one
printf 'profile app\nfunc main(ctx: Context) {\n  var a: [4]i64 = [1, 2, 3, 4]\n  var s: []i64 = a[0..<2]\n  s = a[1..<4]\n  a[1] = 20\n  ctx.io.println(format("{} {}", s[0], s.len))\n}\n' > $SCRATCH/opo_slre.opo
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  avo=$(./build/opo $b $SCRATCH/opo_slre.opo 2>&1 | tr '\n' '|' || true)
  if [ "$avo" = "20 3|" ]; then
    printf "  ok    %s: a reassigned slice views its new range\n" "$bl"
  else
    printf "  FAIL  %s slice reassignment: %s (want 20 3|)\n" "$bl" "$avo"; status=1
  fi
done
# C: a by-value parameter does not see a later write to the caller's (global)
# array, and an array field copies both ways — `var ys = b.v` shared the
# field's storage, and `b.v = xs` assigned a temporary and changed nothing
cat > $SCRATCH/opo_arrval_c.opo <<'PROG'
profile app
var g: [3]i64 = [5, 6, 7]
struct Box3 { v: [3]i64 }
func peek(xs: [3]i64) -> i64 {
  g[0] = 500
  return xs[0]
}
func main(ctx: Context) {
  ctx.io.println(format("{} {}", peek(g), g[0]))
  var b = Box3{ v: [4, 5, 6] }
  var ys = b.v
  ys[0] = 40
  ctx.io.println(format("{} {}", b.v[0], ys[0]))
  var xs: [3]i64 = [1, 2, 3]
  b.v = xs
  xs[0] = 100
  ctx.io.println(format("{} {}", b.v[0], xs[0]))
}
PROG
avo=$(./build/opo run $SCRATCH/opo_arrval_c.opo 2>&1 | tr '\n' '|' || true)
if [ "$avo" = "5 500|4 40|1 100|" ]; then
  printf "  ok    C: a by-value array parameter and array fields copy their elements\n"
else
  printf "  FAIL  C array parameter/field copies: %s (want 5 500|4 40|1 100|)\n" "$avo"; status=1
fi
nd_runs "array fields and a global array argument" "5 500|4 40|1 100|" $SCRATCH/opo_arrval_c.opo native obj
if command -v clang >/dev/null 2>&1; then
  # self-hosted arrays are heap lists shared by reference: a copy would alias
  set +e
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_arrval.opo > $SCRATCH/av_sh.s 2> $SCRATCH/av_sh.err
  avrc=$?
  set -e
  avn=$(grep -c "error\[E9001\]: self-hosted backend does not support copying the array" $SCRATCH/av_sh.err || true)
  if [ "$avrc" -ne 0 ] && [ ! -s $SCRATCH/av_sh.s ] && [ "$avn" = "5" ]; then
    printf "  ok    self-hosted: each of the 5 array copies is E9001 and nothing is emitted\n"
  else
    printf "  FAIL  self-hosted array copies gave rc %s, %s refusals: %s\n" "$avrc" "$avn" "$(head -2 $SCRATCH/av_sh.err | tr '\n' ' ')"; status=1
  fi
fi

echo
echo "== a returned [N]T goes into the caller's storage: no heap (all backends) =="
# A function returning `[N]T` copied its result to the heap and never freed
# it (F30). It now writes into storage the caller provides — a hidden result
# pointer in C, x8 natively (the AAPCS64 indirect result register) — so a
# returned array allocates nothing, and works on bare metal, which has no heap.
cat > $SCRATCH/opo_sret.opo <<'PROG'
profile app
struct Grid {
  k: i64
  func row(self: Grid, m: i64) -> [3]i64 {
    var r: [3]i64 = [self.k * m, self.k * m + 1, self.k * m + 2]
    return r
  }
}
func make(seed: i64) -> [3]i64 {
  var a: [3]i64 = [seed, seed + 1, seed + 2]
  return a
}
func again(seed: i64) -> [3]i64 {
  let t = make(seed * 2)
  return t
}
func echo(xs: [3]i64) -> [3]i64 { return xs }
func viewSum(xs: []i64) -> i64 {
  var s = 0
  for x in xs { s = s + x }
  return s
}
func main(ctx: Context) {
  let m = make(10)
  ctx.io.println(m[0] + m[2] * 100 + m.len * 10000)
  ctx.io.println(viewSum(make(1)))
  var t = 0
  for x in make(100) { t = t + x }
  ctx.io.println(t)
  let a2 = again(3)
  ctx.io.println(a2[0] * 100 + a2[2])
  let e = echo(m)
  ctx.io.println(e[0] * 100 + viewSum(echo(make(2))))
  var mm: [3]i64 = [0, 0, 0]
  mm = make(7)
  ctx.io.println(mm[0] * 100 + mm[2])
  let g = Grid{ k: 5 }
  let rw = g.row(10)
  ctx.io.println(rw[0] * 100 + rw[2])
  ctx.io.println(viewSum(g.row(1)))
  var i = 0
  var acc = 0
  while i < 1000000 {
    let q = make(i)
    acc = acc + q[2]
    i = i + 1
  }
  ctx.io.println(acc)
}
PROG
sretexp="31210|6|303|608|1009|709|5052|18|500001500000|"
for b in run native obj; do
  bl=C; [ "$b" = native ] && bl=native; [ "$b" = obj ] && bl="opo obj"
  so=$(OPO_TMP_PREFIX=$SCRATCH/sret_$b ./build/opo $b $SCRATCH/opo_sret.opo 2>&1 | tr '\n' '|' || true)
  if [ "$so" = "$sretexp" ]; then
    printf "  ok    %s: a returned [N]T from a function, a method, a nested call and a loop of 1M calls\n" "$bl"
  else
    printf "  FAIL  %s returned arrays through caller storage: %s (want %s)\n" "$bl" "$so" "$sretexp"; status=1
  fi
done
# nothing on the heap: C calls opo_arr_dup nowhere (its one mention is the
# runtime's definition), and the native program links no malloc at all
sdup=$(grep -c 'opo_arr_dup(' $SCRATCH/sret_run.c || true)
smal=$(grep -c '_malloc' $SCRATCH/sret_native.s || true)
if [ "$sdup" = "1" ] && [ "$smal" = "0" ] && grep -q '__opo_sret' $SCRATCH/sret_run.c; then
  printf "  ok    C passes a result pointer and copies nothing to the heap; native calls no malloc\n"
else
  printf "  FAIL  returned arrays still reach the heap: %s opo_arr_dup in C, %s malloc natively\n" "$sdup" "$smal"; status=1
fi
# an array struct field set from a returned array, and arrays of strings and
# structs, in C
cat > $SCRATCH/opo_sret_c.opo <<'PROG'
profile app
struct Pt { x: i64, y: i64 }
struct Cells { cells: [3]i64 }
func make(seed: i64) -> [3]i64 {
  var a: [3]i64 = [seed, seed + 1, seed + 2]
  return a
}
func mk(v: i64) -> Cells { return Cells{ cells: make(v) } }
func names(a: string) -> [2]string { return [a, "z"] }
func pts() -> [2]Pt { return [Pt{ x: 1, y: 2 }, Pt{ x: 3, y: 4 }] }
func main(ctx: Context) {
  let c = mk(4)
  ctx.io.println(format("{} {}", c.cells[0], c.cells[2]))
  let ns = names("q")
  ctx.io.println(format("{} {}", ns[0], ns[1]))
  let ps = pts()
  ctx.io.println(format("{} {} {}", ps[0].x, ps[1].y, make(5)[1]))
}
PROG
sco=$(./build/opo run $SCRATCH/opo_sret_c.opo 2>&1 | tr '\n' '|' || true)
if [ "$sco" = "4 6|q z|1 4 6|" ]; then
  printf "  ok    C: an array field from a returned array, and returned arrays of strings and structs\n"
else
  printf "  FAIL  C returned arrays of other shapes: %s (want 4 6|q z|1 4 6|)\n" "$sco"; status=1
fi
nd_runs "an array field from a returned array; returned arrays of strings and structs" "4 6|q z|1 4 6|" $SCRATCH/opo_sret_c.opo native obj
# bare metal has no heap, so a returned array was E9001 there; it needs none now
printf 'profile core\nfunc make(s: i64) -> [3]i64 {\n  var a: [3]i64 = [s, s + 1, s + 2]\n  return a\n}\nfunc main() {\n  let m = make(4)\n  if m[2] == 6 { println("six") } else { println("bad") }\n}\n' > $SCRATCH/opo_sret_bare.opo
if ./build/opo elf $SCRATCH/opo_sret_bare.opo -o $SCRATCH/opo_sret_bare.elf >/dev/null 2>&1 && [ -s $SCRATCH/opo_sret_bare.elf ]; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_sret_bare.elf >$SCRATCH/opo_sret_bare_q.txt 2>&1 &
    sbpid=$!
    sleep 3
    kill "$sbpid" >/dev/null 2>&1; wait "$sbpid" 2>/dev/null
    if grep -q "^six" $SCRATCH/opo_sret_bare_q.txt; then
      printf "  ok    opo elf: a returned array needs no heap and boots on QEMU\n"
    else
      printf "  FAIL  opo elf returned array on QEMU printed: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_sret_bare_q.txt)"; status=1
    fi
  else
    printf "  ok    opo elf: a returned array needs no heap (built; no QEMU to boot it)\n"
  fi
else
  printf "  FAIL  opo elf refused a function returning an array\n"; status=1
fi

echo
echo "== native: a function or method returns a struct into the caller's storage =="
# Returning a struct was E9001 natively, and so was reading a field of one
# returned (`mk(4).name`). It now goes the way a `[N]T` result does (4ecc0af):
# the call site reserves the struct's words in its own frame and passes their
# address in x8; the callee builds or copies the value there (strings with
# references of their own) and returns the address in x0. The slots own those
# strings until the call runs again or the caller returns. A static method
# call, `V.zero()`, passes no receiver, and a method takes a struct or a
# slice argument as a free function does: a slice went over as one word.
cat > $SCRATCH/opo_nd_ret.opo <<'PROG'
profile app
struct V {
  x: f64
  y: f64
  func add(self, o: V) -> V {
    return V{ x: self.x + o.x, y: self.y + o.y }
  }
  func scaled(self, k: f64) -> V {
    let r = V{ x: self.x * k, y: self.y * k }
    return r
  }
  func zero() -> V {
    return V{ x: 0.0, y: 0.0 }
  }
}
struct Named {
  name: string
  pos: V
  n: i64
}
func mk(i: i64) -> Named {
  return Named{ name: format("n{}", i), pos: V{ x: 1.0, y: 2.0 }, n: i }
}
func pass(p: Named) -> Named {
  return p
}
func relabel(p: Named, s: string) -> Named {
  var q = p
  q.name = s
  return q
}
func sumN(xs: []i64, base: Named) -> i64 {
  var t = base.n
  for x in xs { t += x }
  return t
}
func main(ctx: Context) {
  let a = mk(3)
  ctx.io.println(format("{} {} {} {}", a.name, a.pos.x, a.pos.y, a.n))
  ctx.io.println(mk(4).name)
  ctx.io.println(mk(5).pos.y)
  let b = pass(mk(6))
  ctx.io.println(format("{} {}", b.name, relabel(b, "renamed").name))
  ctx.io.println(b.name)
  let v = V{ x: 1.0, y: 1.0 }.add(V{ x: 2.0, y: 3.0 }).scaled(2.0)
  ctx.io.println(format("{} {}", v.x, v.y))
  let z = V.zero()
  ctx.io.println(format("{} {}", z.x, z.y))
  var acc = V.zero()
  var i = 0
  while i < 4 {
    acc = acc.add(mk(i).pos)
    ctx.io.println(mk(i).name)
    i += 1
  }
  ctx.io.println(format("{} {}", acc.x, acc.y))
  let xs = [1, 2, 3]
  ctx.io.println(sumN(xs, mk(10)))
}
PROG
ndret="n3 1 2 3|n4|2|n6 renamed|n6|6 8|0 0|n0|n1|n2|n3|4 8|16|"
nd_runs "struct results from functions, methods and static methods" "$ndret" $SCRATCH/opo_nd_ret.opo run native obj
# no string a returned struct carried outlives it (C keeps the one a field
# read of a call result holds, `mk(4).name`)
sed -e 's/^func main(ctx: Context) {/func body(ctx: Context) {/' $SCRATCH/opo_nd_ret.opo > $SCRATCH/opo_nd_retarc.opo
printf 'func main(ctx: Context) {\n  let s0 = strLive()\n  body(ctx)\n  ctx.io.println(strLive() - s0)\n}\n' >> $SCRATCH/opo_nd_retarc.opo
nd_runs "no string a returned struct held outlives it" "${ndret}0|" $SCRATCH/opo_nd_retarc.opo native obj
cat > $SCRATCH/opo_nd_ret3.opo <<'PROG'
struct P {
  x: i64
  y: i64
}
struct Line {
  a: P
  b: P
  func flip(self) -> Line {
    return Line{ a: self.b, b: self.a }
  }
  func len2(self) -> i64 {
    let dx = self.b.x - self.a.x
    let dy = self.b.y - self.a.y
    return dx * dx + dy * dy
  }
}
func fib(n: i64) -> P {
  if n == 0 { return P{ x: 0, y: 1 } }
  let p = fib(n - 1)
  return P{ x: p.y, y: p.x + p.y }
}
func deferred() -> P {
  var p = P{ x: 1, y: 1 }
  defer { p.x = 99 }
  return p
}
func midpoint(l: Line) -> P {
  return P{ x: (l.a.x + l.b.x) / 2, y: (l.a.y + l.b.y) / 2 }
}
func mkline(k: i64) -> Line {
  return Line{ a: P{ x: k, y: 0 }, b: fib(k) }
}
func main() {
  println(fib(10).x)
  println(deferred().x)
  let l = mkline(6)
  println(l.b.y)
  println(l.flip().a.x)
  println(midpoint(mkline(8).flip()).y)
  println(mkline(5).flip().len2())
  var t = 0
  for i in 0..<100 {
    t += midpoint(mkline(i % 10)).x
  }
  println(t)
}
PROG
nd_runs "recursion, a defer after the value, chained struct results" "55|1|13|8|17|64|640|" $SCRATCH/opo_nd_ret3.opo run native obj
nd_elf "struct results, no heap" "55|1|13|8|17|64|640|" $SCRATCH/opo_nd_ret3.opo
cat > $SCRATCH/opo_nd_margs.opo <<'PROG'
struct S {
  k: i64
  func total(self, xs: []i64) -> i64 {
    var t = self.k
    for x in xs { t += x }
    return t
  }
  func make(k: i64, xs: []i64) -> S {
    var t = k
    for x in xs { t += x }
    return S{ k: t }
  }
}
struct V {
  x: i64
}
struct W {
  k: i64
  func dot(self, v: V) -> i64 { return self.k * v.x }
  func scale(self: *W, v: V, f: f64) {
    self.k = self.k * v.x + i64(f)
  }
}
func main(ctx: Context) {
  let s = S{ k: 100 }
  let xs = [1, 2, 3]
  ctx.io.println(s.total(xs))
  ctx.io.println(s.total(xs[1..<3]))
  let w = W{ k: 3 }
  let v = V{ x: 5 }
  ctx.io.println(w.dot(v))
  ctx.io.println(w.dot(V{ x: 7 }))
  var w2 = W{ k: 2 }
  w2.scale(v, 2.5)
  ctx.io.println(w2.k)
  ctx.io.println(S.make(10, xs).k)
  ctx.io.println(S.make(1, xs).total(xs))
}
PROG
nd_runs "a method takes slice and struct arguments; a static method returns a struct" "106|105|15|21|12|16|13|" $SCRATCH/opo_nd_margs.opo run native obj
# what still cannot be lowered is said, where it is (ndrefuse, above)
# A throwing function returns a struct the same way, its error in x0 (0 when
# it returned): `try` propagates, `catch` runs a handler that leaves, or
# copies the struct it yields into the call's slots. It was E9001.
cat > $SCRATCH/opo_nd_thr.opo <<'PROG'
profile app
error Bad { neg, big }
struct Cfg {
  name: string
  n: i64
}
func parse(i: i64) throws -> Cfg {
  if i < 0 { throw error.neg }
  if i > 100 { throw error.big }
  return Cfg{ name: format("c{}", i), n: i }
}
func twice(i: i64) throws -> Cfg {
  defer { println("defer") }
  errdefer { println("errdefer") }
  let c = try parse(i)
  return Cfg{ name: c.name, n: c.n * 2 }
}
func describe(c: Cfg) -> string { return format("{}:{}", c.name, c.n) }
func body() -> i64 {
  let a = parse(3) catch Cfg{ name: "none", n: 0 }
  println(describe(a))
  let b = parse(-1) catch Cfg{ name: "neg", n: -1 }
  println(describe(b))
  let d = twice(4) catch (e) {
    println(format("caught {}", e))
    return 1
  }
  println(describe(d))
  let f = twice(500) catch (e) {
    println(format("caught {}", e))
    return 2
  }
  println(describe(f))
  return 0
}
func main(ctx: Context) {
  let s0 = strLive()
  println(body())
  println(strLive() - s0)
}
PROG
nd_runs "a throwing function's struct through catch, defers and errdefers" "c3:3|neg:-1|defer|c4:8|errdefer|defer|caught big|2|0|" $SCRATCH/opo_nd_thr.opo native obj
ndthc=$(./build/opo run $SCRATCH/opo_nd_thr.opo 2>&1 | sed '$d' | tr '\n' '|') || true
if [ "$ndthc" = "c3:3|neg:-1|defer|c4:8|errdefer|defer|caught big|2|" ]; then
  printf "  ok    run: a throwing function's struct through catch, defers and errdefers\n"
else
  printf "  FAIL  run: throwing struct results printed %s\n" "$ndthc"; status=1
fi
cat > $SCRATCH/opo_nd_thr2.opo <<'PROG'
error Bad { neg }
struct P {
  x: i64
  y: i64
}
func mk(i: i64) throws -> P {
  if i < 0 { throw error.neg }
  return P{ x: i, y: i * 10 }
}
func relay(i: i64) throws -> P {
  return try mk(i)
}
func sum(p: P) -> i64 { return p.x + p.y }
func run() throws -> i64 {
  try mk(1)
  let a = try relay(2)
  let m = try mk(3)
  let n = m.y
  let b = relay(-5) catch {
    let k = 7
    P{ x: k, y: k }
  }
  return a.x + n + sum(b) + sum(try mk(4))
}
func main() {
  let r = run() catch -1
  println(r)
  let q = relay(-1) catch P{ x: 9, y: 9 }
  println(sum(q))
}
PROG
nd_runs "try, return try, a catch block's struct value" "90|18|" $SCRATCH/opo_nd_thr2.opo run native obj
nd_elf "a throwing function's struct result" "90|18|" $SCRATCH/opo_nd_thr2.opo
# a switch's value travels in one register: an arm that is a struct call
# left the address of the call's slots there, a struct-shaped pointer
ndrefuse "a switch value that is a struct" 7:11 'a `switch` value that is a struct' 'struct P {
  x: i64
}
func mk() -> P { return P{ x: 1 } }
func take(p: P) -> i64 { return p.x }
func main(ctx: Context) {
  let v = switch 1 {
    1 => mk()
    else => mk()
  }
  ctx.io.println(take(v))
}'
ndrefuse "an if value that is a struct" 6:11 'an `if` value that is not a scalar' 'struct S {
  n: i64
}
func mk(i: i64) -> S { return S{ n: i } }
func main(ctx: Context) {
  let v = if true { mk(1) } else { mk(2) }
  ctx.io.println(v.n)
}'

echo
echo "== ARC: strings are reference-counted (C) =="
# §11a: strings are ARC-managed in the app profile, but nothing ever freed
# one: every format() result, string method result and copy leaked (F38), so
# 10M format() calls grew to 323 MB. A heap string now carries a header with
# its count; literals are immortal. Locals, struct fields, `string?` values,
# List elements and Map entries own what they hold and release it on
# overwrite and where they go out of scope (on early returns, break and
# continue too); a fresh string only read by its statement is released when
# the statement ends. strLive() counts the heap strings alive.
cat > $SCRATCH/opo_arcs.opo <<'PROG'
profile app
error Bad { neg }
struct Person {
  name: string
  nick: string?
  age: i64
}
struct Team {
  lead: Person
  title: string
}
func greet(p: Person) -> string { return format("hi {}", p.name) }
func pick(i: i64) -> string {
  if i % 2 == 0 { return "even" }
  return format("odd {}", i)
}
func maybe(i: i64) -> string? {
  if i % 3 == 0 { return null }
  return format("m{}", i)
}
func check(i: i64) throws -> string {
  if i % 5 == 0 { throw error.neg }
  return format("ok{}", i)
}
func firstLong(xs: List<string>) -> string {
  for x in xs {
    if x.len > 6 { return x }
  }
  return "none"
}
func listWork(n: i64) -> i64 {
  var xs = List<string>{}
  var i = 0
  while i < n {
    xs.append(format("item {}", i))
    i += 1
  }
  var total = 0
  for x in xs {
    if x.len > 100 { break }
    let y = format("<{}>", x)
    if y.len == 0 { continue }
    total += y.len
  }
  xs[0] = "replaced"
  xs[1] = format("again {}", n)
  return total + xs[0].len + xs[1].len
}
func structWork(i: i64) -> i64 {
  var p = Person{ name: format("p{}", i), nick: null, age: i }
  p.name = format("renamed {}", i)
  p.nick = format("n{}", i)
  let q = p
  var t = Team{ lead: q, title: format("t{}", i) }
  t.lead.name = "lit"
  t.lead = Person{ name: format("new {}", i), nick: q.nick, age: 1 }
  var ps = List<Person>{}
  ps.append(p)
  ps.append(Person{ name: format("x{}", i), nick: null, age: 0 })
  ps[0].name = format("edited {}", i)
  return greet(p).len + t.title.len + ps[1].name.len + ps[0].name.len + t.lead.name.len
}
func optWork(i: i64) -> i64 {
  var o: string? = maybe(i)
  if let v = o { return v.len }
  o = format("again {}", i)
  let w = o orelse "none"
  o = null
  let z = maybe(i + 1) orelse format("dflt {}", i)
  return w.len + z.len
}
func valueWork(i: i64) -> i64 {
  let a = if i % 2 == 0 { format("a{}", i) } else { "b" }
  let b = check(i) catch "bad"
  let c = check(i + 1) catch format("caught {}", i)
  var m = Map<string, string>{}
  m.put(format("k{}", i), format("v{}", i))
  m.put(format("k{}", i), format("w{}", i))
  let got = m.get(format("k{}", i)) orelse "missing"
  return a.len + b.len + c.len + got.len
}
func tryWork(i: i64) throws -> i64 {
  let s = try check(i)
  let t = format("{}!", s)
  return t.len
}
func main(ctx: Context) {
  let start = strLive()
  var held = List<string>{}
  var i = 0
  var acc = 0
  while i < 100000 {
    let s = format("{} {}", i, "x")
    var t = s
    t = format("{}!", t)
    acc += t.len + pick(i).len
    acc += structWork(i) + optWork(i) + valueWork(i)
    acc += tryWork(i) catch 7
    if i % 1000 == 0 {
      acc += listWork(10)
      held.append(format("held {}", i))
    }
    i += 1
  }
  var ok = 0
  var k = 0
  for h in held {
    if h == format("held {}", k * 1000) { ok += 1 }
    k += 1
  }
  ctx.io.println(format("acc {} held {}/{} {}", acc, ok, held.len, firstLong(held)))
  ctx.io.println(format("live {}", strLive() - start - held.len))
}
PROG
cat > $SCRATCH/opo_arcs2.opo <<'PROG'
profile app
error Bad { neg }
struct Box2 {
  name: string
  func get(self: Box2) -> string { return self.name }
  func set(self: *Box2, n: string) { self.name = n }
}
func passOpt(o: string?) -> string? { return o }
func relay(s: string) -> string { return s }
func deep(i: i64) -> string { return relay(relay(format("d{}", i))) }
func worker(ch: Channel<string>, n: i64) {
  var i = 0
  while i < n {
    ch <- format("msg {}", i)
    i += 1
  }
  ch.close()
}
func withDefer(i: i64) -> i64 {
  let s = format("def {}", i)
  var out = 0
  defer { out = s.len }
  if i % 2 == 0 { return s.len }
  return 1
}
func nested(n: i64) -> i64 {
  var found = 0
  outer: for i in 0..<n {
    let a = format("a{}", i)
    for j in 0..<n {
      let b = format("{}-{}", a, j)
      if j == 3 { continue }
      if b.len > 5 && i == 2 { found += b.len
        break :outer }
    }
  }
  return found
}
func shadow(i: i64) -> i64 {
  let s = format("outer {}", i)
  if i > 0 {
    let s = format("inner {}", i)
    if i % 2 == 0 { return s.len }
  }
  return s.len
}
func sw(i: i64) -> string {
  let k = i % 3
  return switch k {
    0 => format("zero {}", i)
    1 => "one"
    else => relay(format("other {}", i))
  }
}
func loopVal(i: i64) -> string {
  var j = 0
  let r = loop {
    j += 1
    if j > 3 { break format("loop {}", i) }
  }
  return r
}
func blockCatch(i: i64) -> string {
  let v = check(i) catch {
    let t = format("handler {}", i)
    t
  }
  return v
}
func check(i: i64) throws -> string {
  if i % 2 == 0 { throw error.neg }
  return format("checked {}", i)
}
func main(ctx: Context) {
  let start = strLive()
  var acc = 0
  var i = 0
  while i < 20000 {
    var b = Box2{ name: format("box {}", i) }
    acc += b.get().len
    b.set(format("set {}", i))
    b.set("lit")
    acc += b.name.len + deep(i).len
    let o = passOpt(format("p{}", i))
    if let v = o { acc += v.len }
    let none: string? = null
    let o2 = passOpt(none)
    acc += (o2 orelse "x").len
    acc += withDefer(i) + nested(5) + shadow(i) + sw(i).len + loopVal(i).len + blockCatch(i).len
    let f = (x: i64) => format("lam {}", x)
    acc += f(i).len
    i += 1
  }
  let ch = Channel<string>(buffer: 4)
  go worker(ch, 1000)
  for m in ch { acc += m.len }
  ctx.io.println(format("acc {}", acc))
  ctx.io.println(format("live {}", strLive() - start))
}
PROG
arcsout=$(OPO_TMP_PREFIX=$SCRATCH/arcs_c ./build/opo run $SCRATCH/opo_arcs.opo 2>&1 | tr '\n' '|' || true)
if [ "$arcsout" = "acc 10343697 held 100/100 held 1000|live 0|" ]; then
  printf "  ok    C: 100k iterations through locals, structs, optionals, Lists and Maps leave no string alive\n"
else
  printf "  FAIL  C string ARC: %s (want acc 10343697 held 100/100 held 1000|live 0|)\n" "$arcsout"; status=1
fi
arcsout2=$(OPO_TMP_PREFIX=$SCRATCH/arcs2_c ./build/opo run $SCRATCH/opo_arcs2.opo 2>&1 | tr '\n' '|' || true)
if [ "$arcsout2" = "acc 1536154|live 0|" ]; then
  printf "  ok    C: methods, defer, labeled break, shadowing, switch/loop/catch values, lambdas and a channel free their strings\n"
else
  printf "  FAIL  C string ARC (control flow): %s (want acc 1536154|live 0|)\n" "$arcsout2"; status=1
fi
# no use-after-free: the same programs under AddressSanitizer, same output
if [ -s $SCRATCH/arcs_c.c ] && clang -std=c11 -O1 -g -fsanitize=address -fwrapv -Wno-parentheses-equality \
     -o $SCRATCH/arcs_asan $SCRATCH/arcs_c.c >/dev/null 2>&1 && \
   clang -std=c11 -O1 -g -fsanitize=address -fwrapv -Wno-parentheses-equality \
     -o $SCRATCH/arcs2_asan $SCRATCH/arcs2_c.c >/dev/null 2>&1; then
  aso=$($SCRATCH/arcs_asan 2>&1 | tr '\n' '|' || true)
  aso2=$($SCRATCH/arcs2_asan 2>&1 | tr '\n' '|' || true)
  if [ "$aso" = "acc 10343697 held 100/100 held 1000|live 0|" ] && [ "$aso2" = "acc 1536154|live 0|" ]; then
    printf "  ok    C: both run clean under -fsanitize=address (no use-after-free or double free)\n"
  else
    printf "  FAIL  C string ARC under ASan: %s / %s\n" "$(printf '%s' "$aso" | head -c 300)" "$(printf '%s' "$aso2" | head -c 300)"; status=1
  fi
else
  printf "  --    skipped the AddressSanitizer run (clang cannot build with -fsanitize=address here)\n"
fi
# 10M format() calls stay in a small fixed amount of memory
cat > $SCRATCH/opo_arcrss.opo <<'PROG'
profile app
func main(ctx: Context) {
  var i = 0
  var total = 0
  var last = ""
  while i < 10000000 {
    let s = format("format call {}", i)
    total += s.len
    last = s
    i += 1
  }
  ctx.io.println(format("{} {}", total, last))
}
PROG
if ./build/opo build $SCRATCH/opo_arcrss.opo -o $SCRATCH/opo_arcrss >/dev/null 2>&1 && \
   [ "$(uname)" = Darwin ] && [ -x /usr/bin/time ]; then
  /usr/bin/time -l $SCRATCH/opo_arcrss > $SCRATCH/arcrss.out 2> $SCRATCH/arcrss.err || true
  rssb=$(grep "maximum resident set size" $SCRATCH/arcrss.err | awk '{print $1}')
  if [ "$(cat $SCRATCH/arcrss.out)" = "188888890 format call 9999999" ] && [ -n "$rssb" ] && [ "$rssb" -lt 33554432 ]; then
    printf "  ok    C: 10M format() calls peak at %s KB of RSS (under 32 MB; 323 MB when nothing was freed)\n" "$((rssb / 1024))"
  else
    printf "  FAIL  C: 10M format() calls: output '%s', max RSS %s bytes (want under 33554432)\n" "$(cat $SCRATCH/arcrss.out)" "$rssb"; status=1
  fi
else
  printf "  --    skipped the RSS bound (needs macOS /usr/bin/time -l)\n"
fi

echo
echo "== ARC: strings are reference-counted (native) =="
# The same rules natively. A string slot that owns its string holds +1 or
# NULL: owning slots are zeroed on entry, a store releases what the slot held,
# and the epilogue every return goes through releases them all; a fresh
# string only read by its statement waits in a slot of its own. Literals sit
# in __data behind an immortal header (our encoder now takes bytes there).
cat > $SCRATCH/opo_narc.opo <<'PROG'
profile app
error Bad { neg }
struct Person {
  name: string
  age: i64
  func label(self: Person) -> string { return format("{}#{}", self.name, self.age) }
  func rename(self: *Person, s: string) { self.name = s }
}
func pick(i: i64) -> string {
  if i % 2 == 0 { return "even" }
  return format("odd {}", i)
}
func relay(s: string) -> string { return s }
func maybe(i: i64) -> string? {
  if i % 3 == 0 { return null }
  return format("m{}", i)
}
func check(i: i64) throws -> string {
  if i % 5 == 0 { throw error.neg }
  return format("ok{}", i)
}
func tryIt(i: i64) throws -> i64 {
  let s = try check(i)
  return s.len
}
func structWork(i: i64) -> i64 {
  var p = Person{ name: format("p{}", i), age: i }
  p.name = format("renamed {}", i)
  p.rename(format("r{}", i))
  p.rename(p.name)
  let l = p.label()
  var q = Person{ name: "lit", age: 1 }
  q = Person{ name: format("q{}", i), age: 2 }
  return l.len + q.name.len + relay(p.name).len
}
func optWork(i: i64) -> i64 {
  var o: string? = maybe(i)
  if let v = o { return v.len }
  o = format("again {}", i)
  let w = o orelse "none"
  o = null
  let z = maybe(i + 1) orelse format("dflt {}", i)
  return w.len + z.len
}
func valueWork(i: i64) -> i64 {
  let a = if i % 2 == 0 { format("a{}", i) } else { "b" }
  let k = i % 3
  let b = switch k {
    0 => format("zero {}", i)
    1 => "one"
    else => relay(format("other {}", i))
  }
  let c = check(i) catch "bad"
  var j = 0
  let d = loop {
    j += 1
    if j > 2 { break format("loop {}", j) }
  }
  var words: [3]string = ["x", "yy", "zzz"]
  var t = 0
  for w in words { t += w.len }
  return a.len + b.len + c.len + d.len + t
}
func early(i: i64) -> i64 {
  let s = format("early {}", i)
  var n = 0
  while n < 10 {
    let t = format("{}-{}", s, n)
    if n == 3 { return t.len }
    n += 1
  }
  return 0
}
func work(ctx: Context) -> string {
  var i = 0
  var acc = 0
  var keep = "start"
  while i < 20000 {
    let s = format("{} {}", i, "x")
    var t = s
    t = format("{}!", t)
    acc += t.len + pick(i).len
    acc += structWork(i) + optWork(i) + valueWork(i) + early(i)
    acc += tryIt(i) catch 7
    if i % 1000 == 0 { keep = format("kept {}", i) }
    if i % 5000 == 0 { ctx.io.println(format("{}", i)) }
    i += 1
  }
  return format("acc {} {}", acc, keep)
}
func main(ctx: Context) {
  let start = strLive()
  let r = work(ctx)
  let live = strLive() - start
  ctx.io.println(r)
  ctx.io.println(format("live {}", live))
}
PROG
narcexp="0|5000|10000|15000|acc 1839568 kept 19000|live 1|"
for b in native obj run; do
  bl=C; [ "$b" = native ] && bl=native; [ "$b" = obj ] && bl="opo obj"
  no=$(OPO_TMP_PREFIX=$SCRATCH/narc_$b ./build/opo $b $SCRATCH/opo_narc.opo 2>&1 | tr '\n' '|' || true)
  if [ "$no" = "$narcexp" ]; then
    printf "  ok    %s: locals, structs, optionals, if/switch/loop/catch values and early returns free their strings\n" "$bl"
  else
    printf "  FAIL  %s string ARC: %s (want %s)\n" "$bl" "$no" "$narcexp"; status=1
  fi
done
# no use-after-free natively: Guard Malloc unmaps freed memory, so touching a
# released string faults
if [ -s $SCRATCH/narc_native.s ] && [ -f /usr/lib/libgmalloc.dylib ] && \
   clang -o $SCRATCH/narc_gm $SCRATCH/narc_native.s >/dev/null 2>&1; then
  gmo=$(DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib $SCRATCH/narc_gm 2>/dev/null | tr '\n' '|' || true)
  if [ "$gmo" = "$narcexp" ]; then
    printf "  ok    native: the same program runs clean under Guard Malloc (no use-after-free)\n"
  else
    printf "  FAIL  native string ARC under Guard Malloc: %s\n" "$gmo"; status=1
  fi
else
  printf "  --    skipped the Guard Malloc run (no libgmalloc here)\n"
fi
if OPO_TMP_PREFIX=$SCRATCH/narcrss ./build/opo native $SCRATCH/opo_arcrss.opo >/dev/null 2>&1 && \
   clang -o $SCRATCH/narcrss $SCRATCH/narcrss.s >/dev/null 2>&1 && \
   [ "$(uname)" = Darwin ] && [ -x /usr/bin/time ]; then
  /usr/bin/time -l $SCRATCH/narcrss > $SCRATCH/narcrss.out 2> $SCRATCH/narcrss.err || true
  rssn=$(grep "maximum resident set size" $SCRATCH/narcrss.err | awk '{print $1}')
  if [ "$(cat $SCRATCH/narcrss.out)" = "188888890 format call 9999999" ] && [ -n "$rssn" ] && [ "$rssn" -lt 33554432 ]; then
    printf "  ok    native: 10M format() calls peak at %s KB of RSS (under 32 MB; 323 MB when nothing was freed)\n" "$((rssn / 1024))"
  else
    printf "  FAIL  native: 10M format() calls: output '%s', max RSS %s bytes (want under 33554432)\n" "$(cat $SCRATCH/narcrss.out)" "$rssn"; status=1
  fi
else
  printf "  --    skipped the native RSS bound (needs macOS /usr/bin/time -l)\n"
fi

echo
echo "== §7: named and default arguments bind by name and fill in (both backends) =="
# A named argument was bound by position and its name never read, so
# `f(1, c: 5, b: 2)` printed 152 in both backends and `g(1, zz: 5, qq: 2)` on a
# function of three required parameters compiled. An omitted defaulted argument
# was never filled in: C called `f` one argument short (a clang error), native
# read whatever the registers held (67786353828), and a string default
# segfaulted with no message. Sema now binds every call it can resolve to the
# declaration's parameters and rewrites it positional, splicing in a copy of
# each omitted default, so every backend sees one argument per parameter.
argsout=$(./build/opo run ../examples/args.opo 2>&1 | tr '\n' ' ')
argsnat=$(./build/opo native ../examples/args.opo 2>&1 | tr '\n' ' ')
if [ "$argsout" = "125 100 409 0 -7 item done! 7 " ] && [ "$argsnat" = "$argsout" ]; then
  printf "  ok    examples/args.opo prints 125 100 409 0 -7 item done! 7 in both backends\n"
else
  printf "  FAIL  examples/args.opo printed: C [%s] native [%s]\n" "$argsout" "$argsnat"; status=1
fi
cat > $SCRATCH/opo_args.opo <<'PROG'
profile app
error Bad { negative }
enum Color { red, green, blue }
const BASE: i64 = 7
const TAG = "tag"
struct Box<T> {
  v: T
  func scaled(self: Box<T>, k: i64 = 2) -> i64 { return k * 10 }
}
struct Acc {
  total: i64
  func add(self: *Acc, n: i64, times: i64 = 1, note: string = "none") -> string {
    self.total = self.total + n * times
    return note
  }
  func get(self: Acc, scale: i64 = 1, off: i64 = 0) -> i64 { return self.total * scale + off }
  func twice(self: Acc) -> i64 { return self.get(scale: 2) + self.get() }
}
func f(a: i64, b: i64 = 0, c: i64 = 0) -> i64 { return a * 100 + b * 10 + c }
func neg(n: i64 = -3, m: i64 = BASE) -> i64 { return n * 1000 + m }
func greet(who: string = "world", tag: string = TAG) -> string { return format("{}-{}", who, tag) }
func pick(c: Color = Color.green) -> i64 {
  if c == Color.red { return 1 }
  if c == Color.green { return 2 }
  return 3
}
func avg(x: f64, w: f64 = 0.5) -> f64 { return x * w }
func rep<T>(x: T, n: i64 = 3, sep: i64 = 0) -> i64 { return n * 10 + sep }
func half(n: i64, by: i64 = 2) throws -> i64 {
  if n < 0 { throw error.negative }
  return n / by
}
func lim(n: i64, cap: i64 = 10) -> i64 requires cap > 0 {
  if n > cap { return cap }
  return n
}
func main(ctx: Context) {
  ctx.io.println(f(1, c: 5, b: 2))
  ctx.io.println(f(1))
  ctx.io.println(f(c: 9, a: 4))
  ctx.io.println(f(1, 2))
  ctx.io.println(neg())
  let BASE = 1000
  ctx.io.println(neg(n: 0))
  ctx.io.println(greet())
  ctx.io.println(greet(tag: "x", who: "me"))
  ctx.io.println(pick())
  ctx.io.println(pick(c: Color.blue))
  ctx.io.println(avg(3.0))
  ctx.io.println(rep(1.5))
  ctx.io.println(rep("s", sep: 4))
  ctx.io.println(rep(n: 5, x: 7))
  var acc = Acc{ total: 0 }
  ctx.io.println(acc.add(3))
  ctx.io.println(acc.add(2, note: "n"))
  ctx.io.println(acc.add(times: 10, n: 1))
  ctx.io.println(acc.get(off: 1, scale: 2))
  ctx.io.println(acc.twice())
  let b = Box<i64>{ v: 3 }
  ctx.io.println(b.scaled())
  ctx.io.println(b.scaled(k: 4))
  ctx.io.println(half(by: 5, n: 10) catch 0)
  ctx.io.println(half(-1) catch -9)
  ctx.io.println(lim(50))
  ctx.io.println(comp f(1, c: 2))
  ctx.io.println(BASE)
}
PROG
# named out of order, every kind of default (negative, const, string, enum,
# float), a local that shadows the const a default names, a generic function
# (specialized after sema's rewrite), methods through a value, `*self` and
# `self`, a generic struct's method, throws + catch, a contract, and `comp`
argswant="125 100 409 120 -2993 7 world-tag me-x 2 3 1.5 30 34 50 none n none 31 45 20 40 2 -9 10 102 1000 "
for drv in run native; do
  ao=$(./build/opo $drv $SCRATCH/opo_args.opo 2>&1 | tr '\n' ' ')
  if [ "$ao" = "$argswant" ]; then
    printf "  ok    opo %s: defaults filled and names bound in functions, methods and generics\n" "$drv"
  else
    printf "  FAIL  opo %s: named/default probe printed: %s\n" "$drv" "$ao"; status=1
  fi
done
# `Type.make(…)`, `Type.method(value, …)`, a struct-literal default (direct and
# through a const) and an optional parameter's default: right in C; the native
# backend lowers none of these shapes and must say so rather than guess
cat > $SCRATCH/opo_args_c.opo <<'PROG'
profile app
const ORIGIN = Point{ x: 1 }
struct Point {
  x: i64
  y: i64 = 7
}
struct Acc {
  total: i64
  func make(start: i64 = 5, mult: i64 = 2) -> Acc { return Acc{ total: start * mult } }
  func get(self: Acc, scale: i64 = 1, off: i64 = 0) -> i64 { return self.total * scale + off }
}
func px(p: Point = Point{ x: 2 }) -> i64 { return p.x * 10 + p.y }
func po(p: Point = ORIGIN) -> i64 { return p.x * 10 + p.y }
func opt(x: i64? = 7, y: i64? = 5) -> i64 { return (x orelse 100) + (y orelse 1000) }
func main(ctx: Context) {
  ctx.io.println(Acc.make().total)
  ctx.io.println(Acc.make(mult: 3).total)
  let a = Acc{ total: 4 }
  ctx.io.println(Acc.get(a))
  ctx.io.println(Acc.get(a, off: 1, scale: 3))
  ctx.io.println(px())
  ctx.io.println(px(p: Point{ x: 3, y: 1 }))
  ctx.io.println(po())
  ctx.io.println(opt())
  ctx.io.println(opt(y: 1))
}
PROG
aco=$(./build/opo run $SCRATCH/opo_args_c.opo 2>&1 | tr '\n' ' ')
if [ "$aco" = "10 15 4 13 27 31 17 12 8 " ]; then
  printf "  ok    C: static and Type.method calls, struct-literal and optional defaults\n"
else
  printf "  FAIL  C: static/struct-literal/optional defaults printed: %s\n" "$aco"; status=1
fi
set +e; ./build/opo native $SCRATCH/opo_args_c.opo >$SCRATCH/argsn.txt 2>&1; anrc=$?; set -e
if [ "$anrc" -ne 0 ] && grep -q "error\[E9001\]" $SCRATCH/argsn.txt; then
  printf "  ok    native: the shapes it cannot lower are E9001, not miscompiled\n"
else
  printf "  FAIL  native: static/struct-literal defaults gave: %s\n" "$(tr '\n' ' ' < $SCRATCH/argsn.txt)"; status=1
fi
# across an import, in every spelling of one: the defaults name a private const
# and a private enum of the module, which the caller could not name itself, and
# a local of the same name as that const must not capture it
cat > $SCRATCH/opo_argmod.opo <<'PROG'
profile app
const BASE: i64 = 7
enum Mode { slow, fast }
pub func mix(a: i64, b: i64 = BASE, c: i64 = -1) -> i64 { return a * 100 + b * 10 + c }
pub func speed(m: Mode = Mode.fast) -> i64 {
  if m == Mode.fast { return 2 }
  return 1
}
PROG
cat > $SCRATCH/opo_argmain.opo <<'PROG'
profile app
import opo_argmod
import opo_argmod as am
import { mix } from opo_argmod

func main(ctx: Context) {
  let BASE = 1000
  ctx.io.println(mix(1))
  ctx.io.println(opo_argmod.mix(2, c: 3))
  ctx.io.println(am.mix(c: 4, a: 3))
  ctx.io.println(opo_argmod.speed())
  ctx.io.println(BASE)
}
PROG
for drv in run native; do
  ao=$(./build/opo $drv $SCRATCH/opo_argmain.opo 2>&1 | tr '\n' ' ')
  if [ "$ao" = "169 273 374 2 1000 " ]; then
    printf "  ok    opo %s: defaults and names across an import (whole, aliased, selective)\n" "$drv"
  else
    printf "  FAIL  opo %s: imported defaults printed: %s\n" "$drv" "$ao"; status=1
  fi
done
# every misuse is a diagnostic at the call (or the default), in every driver
ARGS_HDR='enum Color { red, green }
struct P {
  x: i64
  func m(self: P, k: i64 = 1) -> i64 { return self.x * k }
}
func f(a: i64, b: i64 = 0, c: i64 = 0) -> i64 { return a * 100 + b * 10 + c }
func g(a: i64, b: i64, c: i64) -> i64 { return a + b + c }
func seed() -> i64 { return 1 }'
args_rejects() {  # $1 = label, $2 = error code, $3 = line:col, $4 = program
  printf '%s\n' "$4" > $SCRATCH/opo_args_bad.opo
  set +e
  ./build/opo check $SCRATCH/opo_args_bad.opo >$SCRATCH/argsb.txt 2>&1; abc=$?
  ./build/opo run $SCRATCH/opo_args_bad.opo >/dev/null 2>&1; abr=$?
  ./build/opo native $SCRATCH/opo_args_bad.opo >/dev/null 2>&1; abn=$?
  set -e
  if [ "$abc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif ! grep -q "opo_args_bad.opo:$3: error\[$2\]" $SCRATCH/argsb.txt; then
    printf "  FAIL  %s: expected error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/argsb.txt)"; status=1
  elif [ "$abr" -eq 0 ] || [ "$abn" -eq 0 ]; then
    printf "  FAIL  %s was accepted by opo run or opo native\n" "$1"; status=1
  else
    printf "  ok    %s is error[%s] at %s\n" "$1" "$2" "$3"
  fi
}
args_rejects "a name that is no parameter" E0050 9:28 "$ARGS_HDR
func main() { println(f(1, zz: 5)) }"
args_rejects "names on a function of three required parameters" E0050 9:28 "$ARGS_HDR
func main() { println(g(1, zz: 5, qq: 2)) }"
args_rejects "a parameter given twice" E0051 9:28 "$ARGS_HDR
func main() { println(f(1, a: 5)) }"
args_rejects "a positional argument after a named one" E0052 9:31 "$ARGS_HDR
func main() { println(f(a: 1, 2)) }"
args_rejects "a required parameter left out" E0013 9:23 "$ARGS_HDR
func main() { println(f(c: 1)) }"
args_rejects "one argument too many" E0013 9:23 "$ARGS_HDR
func main() { println(f(1, 2, 3, 4)) }"
args_rejects "a name that is no parameter of a method" E0050 11:15 "$ARGS_HDR
func main() {
  let p = P{ x: 2 }
  println(p.m(j: 2))
}"
args_rejects "Type.method(value, …) binding one twice" E0051 11:24 "$ARGS_HDR
func main() {
  let p = P{ x: 2 }
  println(P.m(p, k: 3, k: 2))
}"
args_rejects "a named argument to a builtin" E0050 9:26 "$ARGS_HDR
func main() { println(1, x: 2) }"
args_rejects "a named argument to a function value" E0050 11:13 "$ARGS_HDR
func main() {
  let k = (x: i64) => x
  println(k(x: 1))
}"
args_rejects "a call as a parameter default" E0053 9:17 "$ARGS_HDR
func h(a: i64 = seed()) -> i64 { return a }
func main() { println(h()) }"
args_rejects "another parameter as a default" E0053 9:25 "$ARGS_HDR
func h(a: i64, b: i64 = a) -> i64 { return b }
func main() { println(h(1)) }"
args_rejects "a default for a type-variable parameter" E0053 9:24 "$ARGS_HDR
func h<T>(x: T, y: T = 1) -> T { return y }
func main() { println(h(2.5)) }"
args_rejects "an enum case as an i64 default" E0012 9:17 "$ARGS_HDR
func h(a: i64 = Color.red) -> i64 { return a }
func main() { println(h()) }"
args_rejects "an integer as an enum default" E0012 9:19 "$ARGS_HDR
func h(c: Color = 3) -> i64 { return 1 }
func main() { println(h()) }"
args_rejects "a default that does not fit its u8" E0044 9:16 "$ARGS_HDR
func h(a: u8 = 300) -> u8 { return a }
func main() { println(h()) }"
args_rejects "Channel<T>(size: n) for (buffer: n)" E0050 11:23 "profile app
$ARGS_HDR
func main(ctx: Context) {
  let ch = Channel<P>(size: 3)
}"
# a method on a List element: sema did not track the element's type, so the
# call was left as written, and a backend had to refuse the short argument list
# rather than pass one (C used to stop at a clang error). Sema now knows the
# element is an `Acc`, binds the call, and the default fills `scale`.
cat > $SCRATCH/opo_args_unres.opo <<'PROG'
profile app
struct Acc {
  total: i64
  func get(self: Acc, scale: i64 = 1) -> i64 { return self.total * scale }
}
func main(ctx: Context) {
  var xs = List<Acc>{}
  xs.append(Acc{ total: 2 })
  ctx.io.println(xs[0].get())
}
PROG
set +e; ./build/opo run $SCRATCH/opo_args_unres.opo >$SCRATCH/argsu.txt 2>&1; aurc=$?; set -e
if [ "$aurc" -eq 0 ] && [ "$(tr '\n' ' ' < $SCRATCH/argsu.txt)" = "2 " ]; then
  printf "  ok    C: a method on a List element binds its default argument (prints 2)\n"
else
  printf "  FAIL  C: unresolved short call gave: %s\n" "$(tr '\n' ' ' < $SCRATCH/argsu.txt)"; status=1
fi
# natively a List<Acc> element is an Acc in place now, so the bound call runs
set +e; ./build/opo native $SCRATCH/opo_args_unres.opo >$SCRATCH/argsu.txt 2>&1; aurc=$?; set -e
if [ "$aurc" -eq 0 ] && [ "$(tr '\n' ' ' < $SCRATCH/argsu.txt)" = "2 " ]; then
  printf "  ok    native: the same call on a List element binds its default (prints 2)\n"
else
  printf "  FAIL  native: unresolved short call gave: %s\n" "$(tr '\n' ' ' < $SCRATCH/argsu.txt)"; status=1
fi
# opo fmt never runs sema: it prints the names and defaults as written
./build/opo fmt ../examples/args.opo > $SCRATCH/args_fmt.opo
if grep -q "mix(1, c: 5, b: 2)" $SCRATCH/args_fmt.opo && grep -q "func mix(a: i64, b: i64 = 0, c: i64 = 0)" $SCRATCH/args_fmt.opo \
   && grep -q "level: Level = Level.mid" $SCRATCH/args_fmt.opo && grep -q "by: i64 = -STEP" $SCRATCH/args_fmt.opo; then
  printf "  ok    opo fmt keeps named arguments and parameter defaults as written\n"
else
  printf "  FAIL  opo fmt rewrote named arguments or defaults\n"; status=1
fi
# The self-hosted backend reads every argument in the order written and never
# fills a default: `f(1, c: 5, b: 2)` compiled to 152 and `f(1, 2, 3)` against a
# defaulted `f` to 121 (the parser read `= 0` as two more parameters). Both are
# now E9001 with no assembly; a payload enum case keeps its labels.
if command -v clang >/dev/null 2>&1; then
  sh_args_refuses() {  # $1 = label, $2 = expected message fragment, $3 = program
    printf '%s\n' "$3" > $SCRATCH/sh_args.opo
    set +e
    ./build/opo run selfhost/codegen_arm.opo $SCRATCH/sh_args.opo > $SCRATCH/sh_args.s 2> $SCRATCH/sh_args.err
    sarc=$?
    set -e
    if [ "$sarc" -ne 0 ] && [ ! -s $SCRATCH/sh_args.s ] && grep -q "error\[E9001\]: self-hosted backend does not support $2" $SCRATCH/sh_args.err; then
      printf "  ok    self-hosted: %s is E9001 and emits nothing\n" "$1"
    else
      printf "  FAIL  self-hosted: %s gave rc %s: %s\n" "$1" "$sarc" "$(tr '\n' ' ' < $SCRATCH/sh_args.err)"; status=1
    fi
  }
  sh_args_refuses "a named argument" "named arguments (\`c: …\`)" 'profile app
func f(a: i64, b: i64, c: i64) -> i64 { return a * 100 + b * 10 + c }
func run() -> i32 {
  println(f(1, c: 5, b: 2))
  return 0
}'
  sh_args_refuses "a default parameter value" "a default parameter value in \`f\`" 'profile app
func f(a: i64, b: i64 = 0, c: i64 = 0) -> i64 { return a * 100 + b * 10 + c }
func run() -> i32 {
  println(f(1, 2, 3))
  return 0
}'
  cat > $SCRATCH/sh_case.opo <<'PROG'
profile app
enum Shape { circle(r: i32), rect(w: i32, h: i32) }
func area(s: Shape) -> i32 {
  return switch s { circle(r) => r * 3  rect(w, h) => w * h }
}
func run() -> i32 {
  let s = Shape.rect(w: 3, h: 4)
  return area(s) + area(Shape.circle(r: 2))
}
PROG
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/sh_case.opo > $SCRATCH/sh_case.s 2>/dev/null || true
  clang $SCRATCH/sh_case.s -o $SCRATCH/sh_case_bin 2>/dev/null || true
  set +e; $SCRATCH/sh_case_bin; screc=$?; set -e
  if [ "$screc" = "18" ]; then
    printf "  ok    self-hosted: a payload enum case still takes its labels (3*4 + 2*3 = 18)\n"
  else
    printf "  FAIL  self-hosted: labelled payload case exited %s (expected 18)\n" "$screc"; status=1
  fi
else
  printf "  skip  clang not installed — self-hosted named/default refusals not exercised\n"
fi

echo
echo "== F29: arguments, return values and struct fields have their declared type (§6) =="
# Sema checked `let` and assignment (E0012) but never compared an argument, a
# `return` value or a struct-literal field with its declared type, so §6's "no
# implicit numeric coercion" stopped at a function's boundary: `takes(n)` with
# `takes(x: i32)` and `n: i64 = 5000000000` printed 705032704 in both backends,
# an i64 -1 passed to a u8 printed 255, `return n` from `-> i32` truncated, an
# f64 argument to an i64 parameter truncated and a bool became 0/1. Generic
# functions took the type of their last argument, so `first(n_i64, k_i32)`
# truncated `n`, `first(1.5, 2)` printed 1 and `first(big_u64, 1)` printed -1.
F29_HDR='protocol Sink {
  func put(self, v: i32) -> i64
}
struct Acc: Sink {
  total: i64
  b: u8
  func put(self, v: i32) -> i64 { return i64(v) }
  func add(self: *Acc, v: i32) { self.total = self.total + i64(v) }
  func make(v: u8) -> Acc { return Acc{ total: i64(v), b: 0 } }
}
struct Other { x: f64 }
struct Box<T> {
  v: T
  func set(self: *Box<T>, x: T) { self.v = x }
}
enum Shape { circle(f64), rect(i32, i32) }
func takes(x: i32) -> i64 { return i64(x) }
func takeu(x: u8) -> i64 { return i64(x) }
func takei(x: i64) -> i64 { return x }
func takeacc(a: Acc) -> i64 { return a.total }
func opt(x: u8?) -> i64 { return i64(x orelse 0) }
func first<T>(a: T, b: T) -> T { return a }
func h<T>(x: T) -> i32 { return x }
func apply(f: func(i64) -> i64, v: i64) -> i64 { return f(v) }
func half(x: i32) -> i64 { return i64(x) }'
f29_rejects() {  # $1 = label, $2 = error code, $3 = line:col, $4 = declarations, $5 = body of main
  printf '%s\n%s\nfunc main() {\n  let n: i64 = 5000000000\n  let m: i64 = -1\n%s\n}\n' "$F29_HDR" "$4" "$5" > $SCRATCH/opo_f29.opo
  set +e
  ./build/opo check $SCRATCH/opo_f29.opo >$SCRATCH/f29.txt 2>&1; fc=$?
  ./build/opo run $SCRATCH/opo_f29.opo >/dev/null 2>&1; fr=$?
  ./build/opo native $SCRATCH/opo_f29.opo >/dev/null 2>&1; fn=$?
  set -e
  if [ "$fc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif ! grep -q "opo_f29.opo:$3: error\[$2\]" $SCRATCH/f29.txt; then
    printf "  FAIL  %s: expected error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/f29.txt)"; status=1
  elif [ "$fr" -eq 0 ] || [ "$fn" -eq 0 ]; then
    printf "  FAIL  %s was accepted by opo run or opo native\n" "$1"; status=1
  else
    printf "  ok    %s is error[%s] at %s\n" "$1" "$2" "$3"
  fi
}
# line 26 is the declarations slot, main's body starts at line 30
f29_rejects "an i64 argument to an i32 parameter" E0012 30:17 '' '  println(takes(n))'
f29_rejects "an i64 argument to a u8 parameter" E0012 30:17 '' '  println(takeu(m))'
f29_rejects "an f64 argument to an i64 parameter" E0012 31:17 '' '  let f: f64 = 2.5
  println(takei(f))'
f29_rejects "a bool argument to an i64 parameter" E0012 30:17 '' '  println(takei(true))'
f29_rejects "a string argument to an i64 parameter" E0012 30:17 '' '  println(takei("s"))'
f29_rejects "an Other where an Acc is declared" E0012 30:19 '' '  println(takeacc(Other{ x: 1.0 }))'
f29_rejects "a method argument" E0012 31:17 '' '  let a = Acc{ total: 0, b: 0 }
  println(a.put(n))'
f29_rejects "a mutating method argument" E0012 31:9 '' '  var a = Acc{ total: 0, b: 0 }
  a.add(n)'
f29_rejects "a static method argument" E0012 30:20 '' '  println(Acc.make(m).total)'
f29_rejects "a receiver passed to Type.method" E0012 31:22 '' '  let a = Acc{ total: 0, b: 0 }
  println(Acc.put(a, n))'
f29_rejects "an i64 argument to a u8? parameter" E0012 30:15 '' '  println(opt(m))'
f29_rejects "a named u8 field" E0012 30:29 '' '  let s = Acc{ total: 0, b: m }'
f29_rejects "a positional u8 field" E0012 30:19 '' '  let s = Acc{ 0, m }'
f29_rejects "an i64 returned from -> i32" E0012 26:32 'func r(x: i64) -> i32 { return x }' '  println(r(n))'
f29_rejects "an i64 and an i32 for one type variable" E0012 30:20 '' '  println(first(n, i32(1)))'
f29_rejects "a constant the type variable's type cannot hold" E0044 31:20 '' '  let k: i32 = 1
  println(first(k, 5000000000))'
f29_rejects "a generic body that only fits its i32 instance" E0012 30:11 '' '  println(h(n))'
f29_rejects "a generic struct's method" E0012 31:9 '' '  var b = Box<i32>{ v: 1 }
  b.set(n)'
f29_rejects "a generic struct literal's field" E0012 30:24 '' '  let b = Box<i32>{ v: n }'
f29_rejects "a lambda's parameter" E0012 31:13 '' '  let k = (x: i32) => i64(x)
  println(k(n))'
f29_rejects "a call through a function-typed binding" E0012 31:13 '' '  let g: func(i32) -> i64 = (x: i32) => i64(x)
  println(g(n))'
f29_rejects "a lambda of another parameter type" E0012 30:18 '' '  println(apply((x: i32) => i64(x), n))'
f29_rejects "a function of another parameter type" E0012 30:17 '' '  println(apply(half, n))'
f29_rejects "a protocol method (dynamic dispatch)" E0012 26:49 'func bad(s: Sink, n: i64) -> i64 { return s.put(n) }' '  println(1)'
f29_rejects "a protocol-constrained type variable" E0012 26:55 'func bad<T: Sink>(s: T, n: i64) -> i64 { return s.put(n) }' '  println(1)'
f29_rejects "an enum payload" E0012 30:22 '' '  let s = Shape.rect(n, 2)'
f29_rejects "an assignment to a u8 field" E0012 31:9 '' '  var a = Acc{ total: 0, b: 0 }
  a.b = m'
f29_rejects "an i64 for a u8? binding" E0012 30:7 '' '  let x: u8? = m'
# what stays legal, and prints the right thing: explicit conversions, a `T`
# where `T?` is declared, `byte` and `u8` as one type, and generic calls whose
# literals adapt to the concrete argument (or, alone, make the float the type)
cat > $SCRATCH/opo_f29ok.opo <<'PROG'
struct S { b: u8, n: i32 }
struct Acc {
  total: i64
  func add(self: *Acc, v: i32) { self.total = self.total + i64(v) }
}
func takes(x: i32) -> i64 { return i64(x) }
func ret32(n: i64) -> i32 { return i32(n) }
func tb(b: byte) -> i64 { return i64(b) }
func first<T>(a: T, b: T) -> T { return a }
func h<T>(x: T) -> i32 { return x }
func main() {
  let n: i64 = 5000
  let small: i32 = 7
  let u: u8 = 200
  println(takes(i32(n)))
  println(takes(small))
  println(ret32(n))
  let s = S{ b: u, n: 3 }
  println(i64(s.b) + i64(s.n))
  println(tb(u))
  var a = Acc{ total: 1 }
  a.add(small)
  a.add(2)
  println(a.total)
  println(first(1.5, 2))
  let big: u64 = 18446744073709551615
  println(first(big, 1))
  println(first(n, 1))
  println(h(small))
}
PROG
for drv in run native; do
  fo=$(./build/opo $drv $SCRATCH/opo_f29ok.opo 2>&1 | tr '\n' ' ')
  if [ "$fo" = "5000 7 5000 203 200 10 1.5 18446744073709551615 5000 7 " ]; then
    printf "  ok    opo %s: explicit conversions, byte = u8, and literals that adapt in a generic call\n" "$drv"
  else
    printf "  FAIL  opo %s: F29 accept probe printed: %s\n" "$drv" "$fo"; status=1
  fi
done
# shapes the native backend does not lower yet: C only
cat > $SCRATCH/opo_f29okc.opo <<'PROG'
struct Box<T> {
  v: T
  func set(self: *Box<T>, x: T) { self.v = x }
}
struct Acc {
  total: i64
  func make(v: u8) -> Acc { return Acc{ total: i64(v) } }
}
func opt(x: u8?) -> i64 { return i64(x orelse 0) }
func main() {
  let u: u8 = 200
  let small: i32 = 7
  println(opt(u))
  println(opt(5))
  let none: u8? = null
  println(opt(none))
  println(Acc.make(u).total)
  var b = Box<i32>{ v: small }
  b.set(9)
  println(b.v)
  b.set(small)
  println(b.v)
  let k = (x: i32) => i64(x) * 2
  println(k(small))
}
PROG
fo=$(./build/opo run $SCRATCH/opo_f29okc.opo 2>&1 | tr '\n' ' ')
if [ "$fo" = "200 5 0 200 9 7 14 " ]; then
  printf "  ok    C: a T or an optional for T?, static methods, generic struct methods, lambdas\n"
else
  printf "  FAIL  C: F29 accept probe printed: %s\n" "$fo"; status=1
fi

echo
echo "== F34: every path of a function with a result returns one; @extern calls out =="
# There was no missing-return check: `f(n: i64) -> i64 { if n > 0 { return 1 } }`
# returned whatever the register held for f(-3) (C 8475408512, native 0). A
# body-less `func g(n: i64) -> i64` compiled as an empty function, and so did a
# body-less `@extern func`, which shadowed the outside symbol it names. A
# `-> never` function that returned let its caller carry on.
f34_rejects() {  # $1 = label, $2 = error code, $3 = line:col, $4 = program
  printf '%s\n' "$4" > $SCRATCH/opo_f34.opo
  set +e
  ./build/opo check $SCRATCH/opo_f34.opo >$SCRATCH/f34.txt 2>&1; fc=$?
  ./build/opo run $SCRATCH/opo_f34.opo >/dev/null 2>&1; fr=$?
  ./build/opo native $SCRATCH/opo_f34.opo >/dev/null 2>&1; fn=$?
  set -e
  if [ "$fc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif ! grep -q "opo_f34.opo:$3: error\[$2\]" $SCRATCH/f34.txt; then
    printf "  FAIL  %s: expected error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/f34.txt)"; status=1
  elif [ "$fr" -eq 0 ] || [ "$fn" -eq 0 ]; then
    printf "  FAIL  %s was accepted by opo run or opo native\n" "$1"; status=1
  else
    printf "  ok    %s is error[%s] at %s\n" "$1" "$2" "$3"
  fi
}
f34_rejects "an if without an else" E0007 1:6 'func f(n: i64) -> i64 { if n > 0 { return 1 } }
func main() { println(f(-3)) }'
f34_rejects "a switch with no arm for every value" E0007 1:6 'func f(n: i64) -> i64 {
  switch n {
    1 => { return 10 }
    2 => { return 20 }
  }
}
func main() { println(f(3)) }'
f34_rejects "a loop that breaks" E0007 1:6 'func f(n: i64) -> i64 {
  loop { if n > 0 { break } }
}
func main() { println(f(3)) }'
f34_rejects "a loop left by a labeled break" E0007 1:6 'func f(n: i64) -> i64 {
  outer: loop { loop { break :outer } }
}
func main() { println(f(3)) }'
f34_rejects "a while loop" E0007 1:6 'func f(n: i64) -> i64 {
  while n > 0 { return 1 }
}
func main() { println(f(-3)) }'
f34_rejects "an empty body" E0007 1:6 'func f() -> i64 { }
func main() { println(f()) }'
f34_rejects "a method" E0007 3:8 'struct P {
  x: i64
  func get(self) -> i64 { if self.x > 0 { return self.x } }
}
func main() { println(P{ x: -1 }.get()) }'
f34_rejects "a function with no body" E0054 1:6 'func g(n: i64) -> i64
func main() { println(g(4)) }'
f34_rejects "a method with no body" E0054 3:8 'struct P {
  x: i64
  func get(self) -> i64
}
func main() { println(P{ x: 1 }.get()) }'
f34_rejects "a -> never function that returns" E0055 2:14 'func die(n: i64) -> never {
  if n > 0 { return }
  loop { }
}
func main() { die(1)  println("after") }'
f34_rejects "a -> never function that can reach its end" E0055 1:6 'func die() -> never { println("x") }
func main() { die()  println("after") }'
# every way a path can end stays legal, and both backends agree on the values
cat > $SCRATCH/opo_f34ok.opo <<'PROG'
func die(msg: string) -> never {
  println(msg)
  loop { }
}
func a(n: i64) -> i64 {
  if n > 0 { return 1 } else if n < 0 { return -1 } else { return 0 }
}
func c(n: i64) -> i64 {
  var i = 0
  while true {
    i += 1
    if i > n { return i }
  }
}
func d(n: i64) -> i64 {
  loop {
    if n > 0 { return n }
    die("negative")
  }
}
func f(n: i64) -> i64 {
  if n > 0 { return n }
  die("f")
}
func m(n: i64) -> i64 {
  outer: loop {
    loop {
      if n > 0 { break }
      return 0
    }
    return n
  }
}
func main() {
  println(a(5))
  println(a(-5))
  println(c(3))
  println(d(4))
  println(f(7))
  println(m(11))
  println(m(-1))
}
PROG
for drv in run native; do
  fo=$(./build/opo $drv $SCRATCH/opo_f34ok.opo 2>/dev/null | tr '\n' ' ')
  if [ "$fo" = "1 -1 4 4 7 11 0 " ]; then
    printf "  ok    opo %s: if/else, while true, loop, -> never and labeled loops end every path\n" "$drv"
  else
    printf "  FAIL  opo %s: F34 accept probe printed: %s\n" "$drv" "$fo"; status=1
  fi
done
cat > $SCRATCH/opo_f34okc.opo <<'PROG'
enum Color { red, green, blue }
error Bad { negative }
func b(c: Color) -> i64 {
  switch c {
    Color.red => { return 1 }
    Color.green => { return 2 }
    Color.blue => { return 3 }
  }
}
func b2(n: i64) -> i64 {
  switch n {
    1 => { return 10 }
    else => { return 20 }
  }
}
func e(n: i64) throws -> i64 {
  if n >= 0 { return n }
  throw error.negative
}
func h(x: i64?) -> i64 {
  if let v = x { return v } else { return -1 }
}
func g(n: i64) -> i64 {
  if n > 0 { return n }
  unreachable
}
func main() {
  println(b(Color.green))
  println(b2(1))
  println(b2(5))
  println(e(2) catch -1)
  println(e(-2) catch -1)
  println(h(9))
  println(g(8))
}
PROG
fo=$(./build/opo run $SCRATCH/opo_f34okc.opo 2>/dev/null | tr '\n' ' ')
if [ "$fo" = "2 10 20 2 -1 9 8 " ]; then
  printf "  ok    C: exhaustive switches, throw, if-let/else and unreachable end every path\n"
else
  printf "  FAIL  C: F34 accept probe printed: %s\n" "$fo"; status=1
fi
# a body-less `@extern func` calls the outside symbol: C declares it under an
# asm label (a libc header's own `long labs(long)` does not conflict), native
# branches to it and extends a narrow result, and `-> never` ends a path
cat > $SCRATCH/opo_f34ext.opo <<'PROG'
@extern func labs(n: i64) -> i64
@extern func abs(n: i32) -> i32
@extern func atoi(s: string) -> i32
@extern func exit(code: i32) -> never
func check(n: i64) -> i64 {
  if n > 0 { return n * 2 }
  exit(3)
}
func main() {
  println(labs(-7000000000))
  let k: i32 = -5
  println(abs(k))
  println(atoi("-42") * 2)
  println(atoi("-42") < 0)
  println(check(21))
  println(check(-1))
  println("not reached")
}
PROG
for drv in run native; do
  set +e; fo=$(./build/opo $drv $SCRATCH/opo_f34ext.opo 2>&1 | tr '\n' ' '); set -e
  set +e; ./build/opo $drv $SCRATCH/opo_f34ext.opo >/dev/null 2>&1; frc=$?; set -e
  if [ "$fo" = "7000000000 5 -84 true 42 " ] && [ "$frc" = "3" ]; then
    printf "  ok    opo %s: @extern labs/abs/atoi/exit reach libc (exit status 3)\n" "$drv"
  else
    printf "  FAIL  opo %s: @extern probe printed [%s], exit %s\n" "$drv" "$fo" "$frc"; status=1
  fi
done
# a bare-metal image has no linker to resolve an outside symbol: refuse it
cat > $SCRATCH/opo_f34elf.opo <<'PROG'
@extern func ackInterrupt(irq: u32)
func main() {
  ackInterrupt(3)
}
PROG
set +e; ./build/opo elf $SCRATCH/opo_f34elf.opo -o $SCRATCH/opo_f34.elf >$SCRATCH/f34elf.txt 2>&1; fe=$?; set -e
if [ "$fe" -ne 0 ] && grep -q "opo_f34elf.opo:3:3: error\[E9001\].*@extern" $SCRATCH/f34elf.txt; then
  printf "  ok    opo elf: an @extern call in a bare-metal image is E9001, not a branch to nothing\n"
else
  printf "  FAIL  opo elf: @extern call gave rc %s: %s\n" "$fe" "$(tr '\n' ' ' < $SCRATCH/f34elf.txt)"; status=1
fi

echo
echo "== F4: an attribute a backend would ignore is E9001; @export names the C symbol =="
# Every attribute but @extern was parsed and ignored: @align(4096) aligned
# nothing, @section placed nothing, @naked kept its prologue, @interrupt
# returned with a plain ret, @export("kfoo") kept the symbol foo, and a
# packed struct got the ordinary padded layout (the spec's PageEntry passed
# check and the C binary segfaulted). Each is E9001 at the attribute (or the
# struct) in every backend that would ignore it, until it is implemented.
# @inline is a hint and stays accepted; @noreturn on a `-> never` function
# says what sema already checks. The C backend implements
# @export("sym"): the function's symbol is sym.
cat > $SCRATCH/opo_f4exp.opo <<'PROG'
profile app
@export("kfoo")
func foo() -> i64 {
  return 42
}
@inline
func fast() -> i64 {
  return 1
}
@noreturn
func stop() -> never {
  unreachable
}
func main(ctx: Context) {
  ctx.io.println(foo() + fast())
}
PROG
if ./build/opo build $SCRATCH/opo_f4exp.opo -o $SCRATCH/opo_f4exp >/dev/null 2>&1; then
  f4o=$($SCRATCH/opo_f4exp 2>&1 || true)
  f4k=$(nm $SCRATCH/opo_f4exp 2>/dev/null | grep -c ' T _kfoo$' || true)
  f4f=$(nm $SCRATCH/opo_f4exp 2>/dev/null | grep -c ' T _foo$' || true)
  if [ "$f4o" = "43" ] && [ "$f4k" = "1" ] && [ "$f4f" = "0" ]; then
    printf "  ok    C: @export(\"kfoo\") defines the symbol _kfoo (nm), not _foo; @inline and @noreturn build\n"
  else
    printf "  FAIL  C @export: output %s, _kfoo %s, _foo %s\n" "$f4o" "$f4k" "$f4f"; status=1
  fi
else
  printf "  FAIL  C: the @export program did not build\n"; status=1
fi
cat > $SCRATCH/opo_f4attr.opo <<'PROG'
profile app
packed struct H {
  a: u8
  b: u32
  c: u16
}
@naked
func n1() {
}
@interrupt
func irq() {
}
@align(4096)
var page: [4]i64 = [1, 2, 3, 4]
@section(".boot")
func early() -> i64 {
  return 1
}
@noreturn
func notnever() -> i64 {
  return 3
}
@export
func plain() -> i64 {
  return 2
}
func main(ctx: Context) {
  ctx.io.println(early() + plain() + notnever())
}
PROG
f4want="2:15=packed 7:2=@naked 10:2=@interrupt 13:2=@align 15:2=@section 19:2=@noreturn 23:2=@export"
for b in run native; do
  set +e; ./build/opo $b $SCRATCH/opo_f4attr.opo >$SCRATCH/f4attr.txt 2>&1; f4x=$?; set -e
  f4ok=1
  for f4p in $f4want; do
    grep -q "opo_f4attr.opo:${f4p%%=*}: error\[E9001\].*${f4p#*=}" $SCRATCH/f4attr.txt || f4ok=0
  done
  if [ "$f4x" -ne 0 ] && [ "$f4ok" = 1 ] && grep -q ': 7 error(s)' $SCRATCH/f4attr.txt; then
    printf "  ok    %s: packed, @naked, @interrupt, @align, @section, @noreturn (not never) and @export are located E9001s\n" "$b"
  else
    printf "  FAIL  %s attributes: exit %s, %s\n" "$b" "$f4x" "$(tr '\n' ' ' < $SCRATCH/f4attr.txt)"; status=1
  fi
done
# @extern means a body-less function defined outside, and @inline a function:
# `@extern var` and `@extern func` with a body were ignored like the rest
printf 'profile app\n@extern var myx: i64 = 3\n@inline\nstruct P { x: i64 }\n@extern func myabs(n: i64) -> i64 {\n  return 99\n}\nfunc main(ctx: Context) {\n  ctx.io.println(myx + myabs(-5))\n}\n' > $SCRATCH/opo_f4misc.opo
for b in run native; do
  set +e; ./build/opo $b $SCRATCH/opo_f4misc.opo >$SCRATCH/f4misc.txt 2>&1; f4x=$?; set -e
  if [ "$f4x" -ne 0 ] && grep -q 'opo_f4misc.opo:2:2: error\[E9001\].*`@extern` attribute here' $SCRATCH/f4misc.txt &&
     grep -q 'opo_f4misc.opo:3:2: error\[E9001\].*`@inline` attribute here' $SCRATCH/f4misc.txt &&
     grep -q 'opo_f4misc.opo:5:2: error\[E9001\].*`@extern` attribute here' $SCRATCH/f4misc.txt; then
    printf "  ok    %s: @extern on a var or a function with a body, and @inline on a struct, are E9001\n" "$b"
  else
    printf "  FAIL  %s misplaced @extern/@inline: exit %s, %s\n" "$b" "$f4x" "$(tr '\n' ' ' < $SCRATCH/f4misc.txt)"; status=1
  fi
done
set +e; ./build/opo native $SCRATCH/opo_f4exp.opo >$SCRATCH/f4nexp.txt 2>&1; f4x=$?; set -e
if [ "$f4x" -ne 0 ] && grep -q 'opo_f4exp.opo:2:2: error\[E9001\].*`@export` attribute' $SCRATCH/f4nexp.txt &&
   grep -q ': 1 error(s)' $SCRATCH/f4nexp.txt; then
  printf "  ok    native: @export is E9001 (only C lowers it); @inline and @noreturn on never pass\n"
else
  printf "  FAIL  native @export: exit %s, %s\n" "$f4x" "$(tr '\n' ' ' < $SCRATCH/f4nexp.txt)"; status=1
fi
set +e; ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_f4attr.opo >/dev/null 2>$SCRATCH/f4sh.txt; set -e
f4ok=1
for f4p in 2:1=packed 7:2=@naked 10:2=@interrupt 13:2=@align 15:2=@section 19:2=@noreturn 23:2=@export; do
  grep -q "opo_f4attr.opo:${f4p%%=*}: error\[E9001\].*${f4p#*=}" $SCRATCH/f4sh.txt || f4ok=0
done
if [ "$f4ok" = 1 ]; then
  printf "  ok    self-hosted: packed and every attribute but @inline are located E9001s\n"
else
  printf "  FAIL  self-hosted attributes: %s\n" "$(tr '\n' ' ' < $SCRATCH/f4sh.txt)"; status=1
fi
# the kernel examples still pass `opo check`, and now stop with E9001 instead
# of reaching clang as invalid C
for b in run native; do
  set +e; ./build/opo $b ../examples/kernel/uart.opo >$SCRATCH/f4uart.txt 2>&1; f4x=$?; set -e
  if [ "$f4x" -ne 0 ] && grep -q 'uart.opo:7:15: error\[E9001\].*`packed struct`' $SCRATCH/f4uart.txt &&
     ! grep -q 'clang\|C backend compilation failed' $SCRATCH/f4uart.txt; then
    printf "  ok    %s: kernel/uart.opo stops at its packed struct with E9001\n" "$b"
  else
    printf "  FAIL  %s kernel/uart.opo: exit %s, %s\n" "$b" "$f4x" "$(tr '\n' ' ' < $SCRATCH/f4uart.txt)"; status=1
  fi
  set +e; ./build/opo $b ../examples/kernel/boot.opo >$SCRATCH/f4boot.txt 2>&1; f4x=$?; set -e
  if [ "$f4x" -ne 0 ] && grep -q 'boot.opo:11:2: error\[E9001\].*`@naked`' $SCRATCH/f4boot.txt &&
     grep -q 'boot.opo:41:2: error\[E9001\].*`@interrupt`' $SCRATCH/f4boot.txt &&
     ! grep -q 'C backend compilation failed' $SCRATCH/f4boot.txt; then
    printf "  ok    %s: kernel/boot.opo stops at @naked and @interrupt with E9001\n" "$b"
  else
    printf "  FAIL  %s kernel/boot.opo: exit %s, %s\n" "$b" "$f4x" "$(tr '\n' ' ' < $SCRATCH/f4boot.txt)"; status=1
  fi
done

echo
echo "== F37: a top-level name a built-in type already has is an error =="
# `func byte(b: i64) -> i64 { return b * 2 }` passed `opo check`, and `byte(21)`
# printed 21 in both backends: the call was taken as the `u8` conversion, so
# the function could never be called. The same held for every built-in type.
f37_rejects() {  # $1 = label, $2 = line:col, $3 = program
  printf '%s\n' "$3" > $SCRATCH/opo_f37.opo
  set +e
  ./build/opo check $SCRATCH/opo_f37.opo >$SCRATCH/f37.txt 2>&1; fc=$?
  ./build/opo run $SCRATCH/opo_f37.opo >/dev/null 2>&1; fr=$?
  ./build/opo native $SCRATCH/opo_f37.opo >/dev/null 2>&1; fn=$?
  set -e
  if [ "$fc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif ! grep -q "opo_f37.opo:$2: error\[E0056\]" $SCRATCH/f37.txt; then
    printf "  FAIL  %s: expected error[E0056] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/f37.txt)"; status=1
  elif [ "$fr" -eq 0 ] || [ "$fn" -eq 0 ]; then
    printf "  FAIL  %s was accepted by opo run or opo native\n" "$1"; status=1
  else
    printf "  ok    %s is error[E0056] at %s\n" "$1" "$2"
  fi
}
f37_rejects "func byte" 1:6 'func byte(b: i64) -> i64 { return b * 2 }
func main() { println(byte(21)) }'
f37_rejects "func i32" 1:6 'func i32(b: i64) -> i64 { return b + 1 }
func main() { println(i32(41)) }'
f37_rejects "func string" 2:6 'profile app
func string(n: i64) -> string { return "s" }
func main() { println(string(1)) }'
f37_rejects "func bool" 1:6 'func bool(n: i64) -> bool { return n > 0 }
func main() { println(bool(1)) }'
f37_rejects "struct i32" 1:8 'struct i32 { x: i64 }
func main() { println(1) }'
f37_rejects "enum u8" 1:6 'enum u8 { a, b }
func main() { println(1) }'
f37_rejects "const u8" 1:7 'const u8 = 5
func main() { println(u8) }'
f37_rejects "func f64 among other declarations" 3:6 'struct P { x: i64 }
func ok(n: i64) -> i64 { return n }
func f64(x: i64) -> i64 { return x }
func main() { println(ok(1)) }'
# a name that merely starts like one stays legal, and is the function called
cat > $SCRATCH/opo_f37ok.opo <<'PROG'
func bytes(b: i64) -> i64 { return b * 2 }
func i32x(b: i64) -> i64 { return b + 1 }
func main() {
  println(bytes(21))
  println(i32x(41))
  println(i64(i32(7)))
}
PROG
for drv in run native; do
  fo=$(./build/opo $drv $SCRATCH/opo_f37ok.opo 2>&1 | tr '\n' ' ')
  if [ "$fo" = "42 42 7 " ]; then
    printf "  ok    opo %s: bytes() and i32x() are ordinary functions\n" "$drv"
  else
    printf "  FAIL  opo %s: F37 accept probe printed: %s\n" "$drv" "$fo"; status=1
  fi
done

echo
echo "== F31: an enum case's payload binds by its labels =="
# The parser read `rect(w: f64, h: f64)` and dropped the labels, so
# `Shape.rect(h: 4.0, w: 3.0)` bound by position and built w = 4, h = 3; a name
# that is no label, a label given twice, or a payload left out all compiled,
# and `opo fmt` printed the case as `rect(f64, f64)`. A payload now binds like
# a function's parameters (§7): by position first, then by label.
cat > $SCRATCH/opo_f31.opo <<'PROG'
enum Shape { circle(r: f64), rect(w: f64, h: f64), tri(f64, f64) }
func code(s: Shape) -> f64 {
  return switch s {
    circle(r) => r
    rect(w, h) => w * 10.0 + h
    tri(a, b) => a * 100.0 + b
  }
}
func main() {
  let a = Shape.rect(h: 4.0, w: 3.0)
  let b = Shape.rect(w: 3.0, h: 4.0)
  let c = Shape.rect(3.0, h: 4.0)
  let d = Shape.tri(1.0, 2.0)
  let e = Shape.circle(r: 5.0)
  println(code(a))
  println(code(b))
  println(code(c))
  println(code(d))
  println(code(e))
}
PROG
for drv in run native; do
  fo=$(./build/opo $drv $SCRATCH/opo_f31.opo 2>&1 | tr '\n' ' ')
  if [ "$fo" = "34 34 34 102 5 " ]; then
    printf "  ok    opo %s: Shape.rect(h: 4.0, w: 3.0) is w = 3, h = 4\n" "$drv"
  else
    printf "  FAIL  opo %s: labelled payload probe printed: %s\n" "$drv" "$fo"; status=1
  fi
done
f31_rejects() {  # $1 = label, $2 = error code, $3 = line:col, $4 = body of main
  printf 'enum Shape { circle(r: f64), rect(w: f64, h: f64), tri(f64, f64), point }\nfunc main() {\n%s\n}\n' "$4" > $SCRATCH/opo_f31b.opo
  set +e
  ./build/opo check $SCRATCH/opo_f31b.opo >$SCRATCH/f31.txt 2>&1; fc=$?
  ./build/opo run $SCRATCH/opo_f31b.opo >/dev/null 2>&1; fr=$?
  ./build/opo native $SCRATCH/opo_f31b.opo >/dev/null 2>&1; fn=$?
  set -e
  if [ "$fc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif ! grep -q "opo_f31b.opo:$3: error\[$2\]" $SCRATCH/f31.txt; then
    printf "  FAIL  %s: expected error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/f31.txt)"; status=1
  elif [ "$fr" -eq 0 ] || [ "$fn" -eq 0 ]; then
    printf "  FAIL  %s was accepted by opo run or opo native\n" "$1"; status=1
  else
    printf "  ok    %s is error[%s] at %s\n" "$1" "$2" "$3"
  fi
}
f31_rejects "a name that is no label" E0050 3:30 '  let s = Shape.rect(w: 3.0, hh: 4.0)'
f31_rejects "a label given twice" E0051 3:30 '  let s = Shape.rect(w: 3.0, w: 4.0)'
f31_rejects "a positional payload after a labelled one" E0052 3:30 '  let s = Shape.rect(w: 3.0, 4.0)'
f31_rejects "a payload left out" E0013 3:17 '  let s = Shape.rect(w: 3.0)'
f31_rejects "one payload too many" E0013 3:17 '  let s = Shape.rect(3.0, 4.0, 5.0)'
f31_rejects "a label on an unlabelled payload" E0050 3:21 '  let s = Shape.tri(a: 1.0, b: 2.0)'
f31_rejects "a payload for a case without one" E0013 3:17 '  let s = Shape.point(1.0)'
f31_rejects "a labelled payload of the wrong type" E0012 4:25 '  let n: i64 = 5
  let s = Shape.rect(h: n, w: 1.0)'
# opo fmt never runs sema, and keeps the labels of the declaration
./build/opo fmt ../examples/geometry.opo > $SCRATCH/f31_fmt.opo
if grep -q "rect(width: f32, height: f32)" $SCRATCH/f31_fmt.opo && grep -q "circle(radius: f32)" $SCRATCH/f31_fmt.opo; then
  printf "  ok    opo fmt keeps an enum case's payload labels\n"
else
  printf "  FAIL  opo fmt dropped payload labels: %s\n" "$(grep -E 'circle|rect' $SCRATCH/f31_fmt.opo | head -2 | tr '\n' ' ')"; status=1
fi

echo
echo "== a let/var holding an untyped constant is an i64 or an f64 (§3) =="
# A binding inferred from an untyped literal stayed untyped in sema and adapted
# to any integer type, so `let n = 5000000000` passed to an `i32` parameter
# printed 705032704 in both backends, and `let y: i32 = n` was accepted. A
# `let`/`var` is a runtime binding (§3): it takes the default type, as both
# backends already gave it. A `const` stays an untyped constant, range-checked
# where it is used — a local one too, which was not followed at all.
lit_rejects() {  # $1 = label, $2 = error code, $3 = line:col, $4 = body of main
  printf 'func takes(x: i32) -> i64 { return i64(x) }\nfunc first<T>(a: T, b: T) -> T { return a }\nfunc main() {\n%s\n}\n' "$4" > $SCRATCH/opo_lit.opo
  set +e
  ./build/opo check $SCRATCH/opo_lit.opo >$SCRATCH/lit.txt 2>&1; fc=$?
  ./build/opo run $SCRATCH/opo_lit.opo >/dev/null 2>&1; fr=$?
  ./build/opo native $SCRATCH/opo_lit.opo >/dev/null 2>&1; fn=$?
  set -e
  if [ "$fc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif ! grep -q "opo_lit.opo:$3: error\[$2\]" $SCRATCH/lit.txt; then
    printf "  FAIL  %s: expected error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/lit.txt)"; status=1
  elif [ "$fr" -eq 0 ] || [ "$fn" -eq 0 ]; then
    printf "  FAIL  %s was accepted by opo run or opo native\n" "$1"; status=1
  else
    printf "  ok    %s is error[%s] at %s\n" "$1" "$2" "$3"
  fi
}
lit_rejects "let n = 5000000000 passed to an i32 parameter" E0012 5:17 '  let n = 5000000000
  println(takes(n))'
lit_rejects "let n = 5000000000 bound to an i32" E0012 5:7 '  let n = 5000000000
  let y: i32 = n'
lit_rejects "var f = 1.5 bound to an f32" E0012 5:7 '  var f = 1.5
  let g: f32 = f'
lit_rejects "an i32 assigned to var x = 0" E0012 6:3 '  var x = 0
  let k: i32 = 3
  x = k'
lit_rejects "let n = -1 and an i32 for one type variable" E0012 6:20 '  let n = -1
  let k: i32 = 3
  println(first(n, k))'
lit_rejects "a local const that does not fit an i32 parameter" E0044 5:17 '  const K = 5000000000
  println(takes(K))'
# what stays legal: a const adapts where it fits, a literal-inferred binding is
# an i64 (or f64) everywhere it goes, and an annotation picks another type
cat > $SCRATCH/opo_litok.opo <<'PROG'
func takes(x: i32) -> i64 { return i64(x) }
func takel(x: i64) -> i64 { return x }
func first<T>(a: T, b: T) -> T { return a }
func main() {
  const K = 7
  println(takes(K))
  let n = 5000000000
  println(takel(n))
  var acc = 0
  acc = acc + n
  println(acc)
  let s: i32 = 40
  var t: i32 = 2
  t = t + s
  println(takes(t))
  let f = 1.5
  let d: f64 = f * 2
  println(d)
  println(first(n, 1))
  let m = K * 3
  println(takel(m))
}
PROG
for drv in run native; do
  fo=$(./build/opo $drv $SCRATCH/opo_litok.opo 2>&1 | tr '\n' ' ')
  if [ "$fo" = "7 5000000000 5000000000 42 3 5000000000 21 " ]; then
    printf "  ok    opo %s: a const adapts, a literal-inferred let/var is an i64 or f64\n" "$drv"
  else
    printf "  FAIL  opo %s: literal-binding accept probe printed: %s\n" "$drv" "$fo"; status=1
  fi
done

echo
echo "== a top-level let/var/const has its type wherever it is used =="
# Sema registered every top-level binding with an unknown type and checked
# only its initializer's expressions, so `var g: i64 = 5000000000` passed to an
# `i32` parameter printed 705032704, `var u: u8 = 300` and `var s: i32 = "x"`
# passed `opo check`, and `let w = 5000000000` adapted like a literal. A
# top-level binding now has its annotation's type, or its initializer's by the
# rule a local follows, and its initializer is checked against the annotation.
top_rejects() {  # $1 = label, $2 = error code, $3 = line:col, $4 = declarations, $5 = body of main
  printf 'func takes(x: i32) -> i64 { return i64(x) }\n%s\nfunc main() {\n%s\n}\n' "$4" "$5" > $SCRATCH/opo_top.opo
  set +e
  ./build/opo check $SCRATCH/opo_top.opo >$SCRATCH/top.txt 2>&1; fc=$?
  ./build/opo run $SCRATCH/opo_top.opo >/dev/null 2>&1; fr=$?
  ./build/opo native $SCRATCH/opo_top.opo >/dev/null 2>&1; fn=$?
  set -e
  if [ "$fc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif ! grep -q "opo_top.opo:$3: error\[$2\]" $SCRATCH/top.txt; then
    printf "  FAIL  %s: expected error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/top.txt)"; status=1
  elif [ "$fr" -eq 0 ] || [ "$fn" -eq 0 ]; then
    printf "  FAIL  %s was accepted by opo run or opo native\n" "$1"; status=1
  else
    printf "  ok    %s is error[%s] at %s\n" "$1" "$2" "$3"
  fi
}
top_rejects "a top-level var: i64 passed to an i32 parameter" E0012 4:17 'var g: i64 = 5000000000' '  println(takes(g))'
top_rejects "a top-level let: i64 passed to an i32 parameter" E0012 4:17 'let g: i64 = 5000000000' '  println(takes(g))'
top_rejects "a top-level let = 5000000000 passed to an i32 parameter" E0012 4:17 'let g = 5000000000' '  println(takes(g))'
top_rejects "a top-level var = 1.5 bound to an f32" E0012 4:7 'var fl = 1.5' '  let f: f32 = fl'
top_rejects "a top-level var: u8 = 300" E0044 2:13 'var u: u8 = 300' '  println(u)'
top_rejects "a top-level var: i32 = \"x\"" E0012 2:5 'var s: i32 = "x"' '  println(s)'
top_rejects "an i32 assigned to a top-level var = 0" E0012 5:3 'var acc = 0' '  let k: i32 = 3
  acc = k'
# what stays legal (C only: the native backend has no top-level var yet)
cat > $SCRATCH/opo_topok.opo <<'PROG'
var count: i32 = 0
let big: i64 = 5000000000
let w = 5000000000
var fl = 1.5
const S = 7
let small: u8 = 200
func takes(x: i32) -> i64 { return i64(x) }
func takel(x: i64) -> i64 { return x }
func takeu(x: u8) -> i64 { return i64(x) }
func bump(k: i32) { count = count + k }
func main() {
  bump(3)
  bump(S)
  println(takes(count))
  println(takel(big))
  println(takel(w + 1))
  let d: f64 = fl * 2
  println(d)
  println(takes(S))
  println(takeu(small))
}
PROG
fo=$(./build/opo run $SCRATCH/opo_topok.opo 2>&1 | tr '\n' ' ')
if [ "$fo" = "10 5000000000 5000000001 3 7 200 " ]; then
  printf "  ok    C: top-level bindings used at their declared and inferred types\n"
else
  printf "  FAIL  C: top-level binding accept probe printed: %s\n" "$fo"; status=1
fi

echo
echo "== a method body has self's type, and a generic struct's methods are checked per instance =="
# `self` was untyped in every method, so nothing a method body read through it
# was checked: `-> i32 { return self.v }` with `v: i64` truncated, for a plain
# struct as much as for a generic one. And a generic struct's methods were only
# checked with `T` unknown, so `Box<i64>`'s `get(self) -> i32 { return self.v }`
# printed 705032704 for v = 5000000000 in both backends. `self` is now a value
# of its struct (`Box<T>`), a field or method result read through a receiver's
# type arguments has the substituted type (`b.v` on a `Box<i64>` is an i64,
# which also ends a false E0011 on `b.v + 1`), and a method called on a
# receiver whose type arguments are known is checked again as monomorphization
# will give it, its error reported at the call.
GM_HDR='struct Box<T> {
  v: T
  func get(self) -> i32 { return self.v }
  func get2(self) -> i64 { return i64(self.get()) }
  func pget(self: *Box<T>) -> i32 { return self.v }
  func put(self: *Box<T>, x: i64) { self.v = x }
  func raw(self) -> T { return self.v }
}
struct P {
  v: i64
  func ok(self) -> i64 { return self.v }
}
func takes(x: i32) -> i64 { return i64(x) }'
gm_rejects() {  # $1 = label, $2 = error code, $3 = line:col, $4 = declarations, $5 = body of main
  printf '%s\n%s\nfunc main() {\n%s\n}\n' "$GM_HDR" "$4" "$5" > $SCRATCH/opo_gm.opo
  set +e
  ./build/opo check $SCRATCH/opo_gm.opo >$SCRATCH/gm.txt 2>&1; fc=$?
  ./build/opo run $SCRATCH/opo_gm.opo >/dev/null 2>&1; fr=$?
  ./build/opo native $SCRATCH/opo_gm.opo >/dev/null 2>&1; fn=$?
  set -e
  if [ "$fc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif ! grep -q "opo_gm.opo:$3: error\[$2\]" $SCRATCH/gm.txt; then
    printf "  FAIL  %s: expected error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/gm.txt)"; status=1
  elif [ "$fr" -eq 0 ] || [ "$fn" -eq 0 ]; then
    printf "  FAIL  %s was accepted by opo run or opo native\n" "$1"; status=1
  else
    printf "  ok    %s is error[%s] at %s\n" "$1" "$2" "$3"
  fi
}
# line 14 is the declarations slot, main's body starts at line 16
gm_rejects "Box<i64>'s get(self) -> i32 { return self.v }" E0012 17:13 '' '  let b = Box<i64>{ v: 5000000000 }
  println(b.get())'
gm_rejects "a method of Box<i64> that calls get" E0012 17:13 '' '  let b = Box<i64>{ v: 5000000000 }
  println(b.get2())'
gm_rejects "a *Box<T> receiver of a Box<i64>" E0012 17:13 '' '  var b = Box<i64>{ v: 5000000000 }
  println(b.pget())'
gm_rejects "an i64 stored into Box<i32>'s field" E0012 17:5 '' '  var b = Box<i32>{ v: 1 }
  b.put(5000000000)'
gm_rejects "Box<i64>'s field passed to an i32 parameter" E0012 17:17 '' '  let b = Box<i64>{ v: 5000000000 }
  println(takes(b.v))'
gm_rejects "Box<i64>'s -> T result passed to an i32 parameter" E0012 17:17 '' '  let b = Box<i64>{ v: 5000000000 }
  println(takes(b.raw()))'
gm_rejects "a plain struct's self.v returned as an i32" E0012 14:43 'extend P { func bad(self) -> i32 { return self.v } }' '  println(P{ v: 5000000000 }.bad())'
# what stays legal: an instance the body fits, and fields and results read
# at their substituted types
cat > $SCRATCH/opo_gmok.opo <<'PROG'
struct Box<T> {
  v: T
  func get(self) -> i32 { return self.v }
  func raw(self) -> T { return self.v }
  func put(self: *Box<T>, x: T) { self.v = x }
  func twice(self) -> T { return self.raw() }
}
struct P {
  v: i64
  func get(self) -> i64 { return self.v + 1 }
}
func takes(x: i32) -> i64 { return i64(x) }
func takel(x: i64) -> i64 { return x }
func main() {
  let a = Box<i32>{ v: 7 }
  println(a.get())
  println(takes(a.raw()))
  var b = Box<i64>{ v: 5000000000 }
  b.put(6000000000)
  println(takel(b.raw()))
  println(b.v + 1)
  println(b.twice())
  let p = P{ v: 41 }
  println(p.get())
}
PROG
for drv in run native; do
  fo=$(./build/opo $drv $SCRATCH/opo_gmok.opo 2>&1 | tr '\n' ' ')
  if [ "$fo" = "7 7 6000000000 6000000001 6000000000 42 " ]; then
    printf "  ok    opo %s: generic methods at an instance their bodies fit, typed self\n" "$drv"
  else
    printf "  FAIL  opo %s: generic-method accept probe printed: %s\n" "$drv" "$fo"; status=1
  fi
done

echo
echo "== a lambda has the result and parameter types of its function type =="
# F29 checked a lambda's declared parameter types against a function type, but
# never its result: `let f: func(i64) -> i32 = (x: i64) => x` was accepted,
# and so was the same lambda passed to, returned as or stored in a
# `func(i64) -> i32`, and a named `-> i64` function passed where one returning
# `i32` is declared. A call through a function-typed binding or parameter had
# no type, so `-> i32 { return f(v) }` with `f: func(i64) -> i64` truncated.
# A lambda's `return` was held to the enclosing function's type: `return x` in
# a lambda inside `func main()` was E0006.
LAM_HDR='struct S { cb: func(i64) -> i32 }
func apply32(f: func(i64) -> i32, v: i64) -> i64 { return i64(f(v)) }
func id64(x: i64) -> i64 { return x }
func takes(x: i32) -> i64 { return i64(x) }'
lam_rejects() {  # $1 = label, $2 = error code, $3 = line:col, $4 = declarations, $5 = body of main
  printf '%s\n%s\nfunc main() {\n  let n: i64 = 5000000000\n%s\n}\n' "$LAM_HDR" "$4" "$5" > $SCRATCH/opo_lam.opo
  set +e
  ./build/opo check $SCRATCH/opo_lam.opo >$SCRATCH/lam.txt 2>&1; fc=$?
  ./build/opo run $SCRATCH/opo_lam.opo >/dev/null 2>&1; fr=$?
  ./build/opo native $SCRATCH/opo_lam.opo >/dev/null 2>&1; fn=$?
  set -e
  if [ "$fc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif ! grep -q "opo_lam.opo:$3: error\[$2\]" $SCRATCH/lam.txt; then
    printf "  FAIL  %s: expected error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/lam.txt)"; status=1
  elif [ "$fr" -eq 0 ] || [ "$fn" -eq 0 ]; then
    printf "  FAIL  %s was accepted by opo run or opo native\n" "$1"; status=1
  else
    printf "  ok    %s is error[%s] at %s\n" "$1" "$2" "$3"
  fi
}
# line 5 is the declarations slot, main's body starts at line 8
lam_rejects "(x: i64) => x held as func(i64) -> i32" E0012 8:41 '' '  let f: func(i64) -> i32 = (x: i64) => x
  println(f(n))'
lam_rejects "a lambda argument returning i64 for func(i64) -> i32" E0012 8:31 '' '  println(apply32((x: i64) => x, n))'
lam_rejects "a named -> i64 function for func(i64) -> i32" E0012 8:19 '' '  println(apply32(id64, n))'
lam_rejects "a lambda returned as func(i64) -> i32" E0012 5:52 'func mk() -> func(i64) -> i32 { return (x: i64) => x }' '  println(mk()(n))'
lam_rejects "a lambda stored in a func(i64) -> i32 field" E0012 8:30 '' '  let s = S{ cb: (x: i64) => x }'
lam_rejects "a lambda assigned to a func(i64) -> i32 var" E0012 9:19 '' '  var g: func(i64) -> i32 = (x: i64) => i32(x)
  g = (x: i64) => x'
lam_rejects "a block lambda returning i64 for func(i64) -> i32" E0012 8:50 '' '  let h: func(i64) -> i32 = (x: i64) => { return x }'
lam_rejects "a block lambda that falls off its end" E0007 8:29 '' '  let k: func(i64) -> i32 = (x: i64) => { println(x) }'
lam_rejects "a constant result that does not fit func(i64) -> u8" E0044 8:40 '' '  let u: func(i64) -> u8 = (x: i64) => 300'
lam_rejects "an untyped lambda parameter has the declared type" E0012 8:42 '' '  let p: func(i64) -> i64 = (x) => takes(x)'
lam_rejects "a call through func(i64) -> i64 returned as an i32" E0012 5:55 'func bad(f: func(i64) -> i64, v: i64) -> i32 { return f(v) }' '  println(1)'
# what stays legal (in C, natively and through our own encoder)
cat > $SCRATCH/opo_lamok.opo <<'PROG'
func takes(x: i32) -> i64 { return i64(x) }
func main() {
  let n: i64 = 21
  let f: func(i64) -> i64 = (x: i64) => x * 3
  let r: i64 = f(n)
  println(r)
  let g: func(i64) -> i32 = (x: i64) => i32(x + 1)
  println(takes(g(n)))
  let k = (x: i64) => x + 2
  println(k(n))
}
PROG
for b in run native obj; do
  fo=$(./build/opo $b $SCRATCH/opo_lamok.opo 2>&1 | tr '\n' ' ')
  if [ "$fo" = "63 22 23 " ]; then
    printf "  ok    %s: lambdas of their function type, and calls through one at its result type\n" "$b"
  else
    printf "  FAIL  %s: lambda accept probe printed: %s\n" "$b" "$fo"; status=1
  fi
done

echo
echo "== an if expression's block runs its statements before its value (all backends) =="
# C took only a block branch's last expression: `hits += 1` before the value
# never ran (a silent wrong count), and a local the branch declared was
# undeclared C. Natively an `if` in value position was E9001. Every statement
# of a branch now runs, in order, before its value, and the value is typed with
# the branch's own locals in scope (C typed it by the then-branch alone,
# against the outer names: a shadowing `let q: i64 = 300` read as an outer u8).
cat > $SCRATCH/opo_ifval.opo <<'PROG'
profile app
func main(ctx: Context) {
  var hits: i64 = 0
  let c: bool = true
  let v: i64 = if c {
    hits += 1
    10
  } else {
    hits += 100
    0
  }
  ctx.io.println(format("v={} hits={}", v, hits))
}
PROG
cat > $SCRATCH/opo_ifval2.opo <<'PROG'
profile app
func pick(n: i64) -> i64 {
  var t: i64 = 0
  return if n > 0 {
    t += n
    t * 2
  } else if n == 0 {
    t += 100
    t
  } else {
    t -= 1
    t
  }
}
func twice(n: i64) -> i64 { return n * 2 }
func main(ctx: Context) {
  var hits: i64 = 0
  let n: i64 = 3
  let x: i64 = 7
  ctx.io.println(format("{} {} {}", pick(5), pick(0), pick(-2)))
  let s = if n > 2 {
    hits += 1
    let lbl = "big"
    lbl
  } else {
    "small"
  }
  ctx.io.println(format("{} {}", s, hits))
  let f = if n > 2 {
    hits += 1
    let x = 1.25
    x * 2.0
  } else {
    0.5
  }
  ctx.io.println(format("{} {} {}", f, hits, x))
  let b = if n > 2 {
    hits += 1
    n == 3
  } else {
    false
  }
  ctx.io.println(format("{} {}", b, hits))
  ctx.io.println(twice(if n > 2 {
    hits += 10
    n
  } else {
    0
  }))
  ctx.io.println(hits)
  var k: i64 = 0
  let r = loop {
    k += 1
    if k > 3 {
      break if k > 0 {
        hits += 1
        k * 10
      } else {
        0
      }
    }
  }
  ctx.io.println(format("{} {} {}", r, k, hits))
  let sw = switch n {
    3 => {
      hits += 1
      let inner = if n > 0 {
        hits += 1
        n + 1
      } else {
        0
      }
      inner * 2
    }
    else => 0
  }
  ctx.io.println(format("{} {}", sw, hits))
  let nested = if n > 0 {
    hits += 1
    if n > 1 {
      hits += 1
      n * 100
    } else {
      1
    }
  } else {
    2
  }
  ctx.io.println(format("{} {}", nested, hits))
  ctx.io.println(if n > 2 { "yes" } else { "no" })
  ctx.io.println(if n > 2 { n == 3 } else { false })
  ctx.io.println(if n > 2 { 1.5 } else { 2.5 })
  let q: u8 = 9
  let wide = if n > 0 {
    let q: i64 = 300
    q
  } else {
    1
  }
  ctx.io.println(format("{} {}", wide + 1, q))
  let big: u64 = 18446744073709551615
  let bb = if n > 100 { 0 } else { big }
  ctx.io.println(bb)
}
PROG
ifexp2="10 100 -1|big 1|2.5 2 7|true 3|6|13|40 4 14|8 16|300 18|yes|true|1.5|301 9|18446744073709551615|"
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  ifo=$(./build/opo $b $SCRATCH/opo_ifval.opo 2>&1 | tr '\n' '|' || true)
  if [ "$ifo" = "v=10 hits=1|" ]; then
    printf "  ok    %s: an if branch's statements run before its value\n" "$bl"
  else
    printf "  FAIL  %s if-expression statements: %s (want v=10 hits=1|)\n" "$bl" "$ifo"; status=1
  fi
  ifo=$(./build/opo $b $SCRATCH/opo_ifval2.opo 2>&1 | tr '\n' '|' || true)
  if [ "$ifo" = "$ifexp2" ]; then
    printf "  ok    %s: if values in returns, arguments, else-if chains, loops and switch arms\n" "$bl"
  else
    printf "  FAIL  %s if values: %s (want %s)\n" "$bl" "$ifo" "$ifexp2"; status=1
  fi
done

echo
echo "== a catch handler block yields its last expression (all backends) =="
# C ran a handler block's statements and dropped its trailing value, so
# `let got: i64 = f() catch (e) { logged += 1; -1 }` was 0 (the binding's
# uninitialized C variable), and a block handler anywhere but a `let` --
# a return, an argument, an assignment -- was E9001 with its capture
# undeclared. A handler block whose value is read but that ends in no value
# (and does not leave) took garbage in every backend; it is now E9001. (A
# `let` that nothing reads, as in examples/defer.opo, still just runs it.)
cat > $SCRATCH/opo_catchval.opo <<'PROG'
profile app
error E { Bad }
func f(n: i64) throws -> i64 {
  if n < 0 { throw error.Bad }
  return n
}
func main(ctx: Context) {
  var logged: i64 = 0
  let got: i64 = f(-1) catch (e) {
    logged += 1
    -1
  }
  let ok: i64 = f(5) catch (e) {
    logged += 10
    -2
  }
  ctx.io.println(format("got={} ok={} logged={}", got, ok, logged))
}
PROG
cat > $SCRATCH/opo_catchval2.opo <<'PROG'
profile app
error E { Bad }
func f(n: i64) throws -> i64 {
  if n < 0 { throw error.Bad }
  return n
}
func fs(n: i64) throws -> string {
  if n < 0 { throw error.Bad }
  return "fine"
}
func ff(n: i64) throws -> f64 {
  if n < 0 { throw error.Bad }
  return 1.5
}
func add3(a: i64, b: i64, c: i64) -> i64 { return a * 100 + b * 10 + c }
func viaReturn(n: i64) -> i64 {
  return f(n) catch (e) {
    let k: i64 = 40
    k + 2
  }
}
func leaves(n: i64) -> i64 {
  let v = f(n) catch (e) {
    return 77
  }
  return v
}
func main(ctx: Context) {
  var logged: i64 = 0
  let s = fs(-1) catch (e) {
    logged += 1
    "fallback"
  }
  let x = ff(-1) catch (e) {
    logged += 1
    2.5
  }
  ctx.io.println(format("{} {} {}", s, x, logged))
  ctx.io.println(format("{} {} {} {}", viaReturn(-1), viaReturn(7), leaves(-1), leaves(3)))
  ctx.io.println(add3(1, f(-1) catch (e) {
    logged += 1
    add3(7, 7, 7) - 770
  }, 3))
  ctx.io.println(format("{} {} {}", 4, f(-1) catch (e) {
    ctx.io.println(format("handled {}", e))
    -1
  }, 6))
  var acc: i64 = 0
  acc = f(-1) catch (e) {
    logged += 1
    -9
  }
  ctx.io.println(format("acc={} logged={}", acc, logged))
  var sum: i64 = 0
  for i in -2..<3 {
    let v = f(i) catch (e) {
      logged += 1
      continue
    }
    sum += v
  }
  let w: i64 = f(-1) catch (e) {
    if logged > 2 {
      logged += 10
      100
    } else {
      200
    }
  }
  ctx.io.println(format("{} {} {}", sum, w, logged))
  f(-1) catch (e) {
    logged += 1
  }
  ctx.io.println(logged)
}
PROG
cvexp2="fallback 2.5 2|42 7 77 3|173|handled Bad|4 -1 6|acc=-9 logged=4|3 100 16|17|"
cat > $SCRATCH/opo_catchnoval.opo <<'PROG'
profile app
error E { Bad }
func f(n: i64) throws -> i64 {
  if n < 0 { throw error.Bad }
  return n
}
func main(ctx: Context) {
  var logged: i64 = 0
  let got: i64 = f(-1) catch (e) {
    logged += 1
  }
  ctx.io.println(got)
}
PROG
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  cvo=$(./build/opo $b $SCRATCH/opo_catchval.opo 2>&1 | tr '\n' '|' || true)
  if [ "$cvo" = "got=-1 ok=5 logged=1|" ]; then
    printf "  ok    %s: a let binds a catch handler block's last expression\n" "$bl"
  else
    printf "  FAIL  %s catch handler value: %s (want got=-1 ok=5 logged=1|)\n" "$bl" "$cvo"; status=1
  fi
  cvo=$(./build/opo $b $SCRATCH/opo_catchval2.opo 2>&1 | tr '\n' '|' || true)
  if [ "$cvo" = "$cvexp2" ]; then
    printf "  ok    %s: catch handler blocks as strings, floats, returns, arguments and assignments\n" "$bl"
  else
    printf "  FAIL  %s catch handler blocks: %s (want %s)\n" "$bl" "$cvo" "$cvexp2"; status=1
  fi
  cvo=$(./build/opo $b $SCRATCH/opo_catchnoval.opo 2>&1 || true)
  if echo "$cvo" | grep -q "opo_catchnoval.opo:9:34: error\[E9001\].*ends without a value"; then
    printf "  ok    %s: a used catch handler block with no value is E9001\n" "$bl"
  else
    printf "  FAIL  %s valueless catch handler: %s\n" "$bl" "$(echo "$cvo" | head -2 | tr '\n' ' ')"; status=1
  fi
done
if command -v clang >/dev/null 2>&1; then
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_catchnoval.opo > $SCRATCH/catchnoval.s 2>$SCRATCH/catchnoval.err || true
  if grep -q "opo_catchnoval.opo:9:34: error\[E9001\].*ends without a value" $SCRATCH/catchnoval.err && [ ! -s $SCRATCH/catchnoval.s ]; then
    printf "  ok    self-hosted: a used catch handler block with no value is E9001\n"
  else
    printf "  FAIL  self-hosted valueless catch handler: %s\n" "$(head -2 $SCRATCH/catchnoval.err | tr '\n' ' ')"; status=1
  fi
fi

echo
echo "== self-hosted: an operator that starts a line begins the next statement =="
# SYNTAX.md §2: a newline ends a statement, and parse_binary (parser.c) stops
# at an operator on a new line. The self-hosted parser read it as a
# continuation: a catch handler's `log(e)` then `-1` became `log(e) - 1`, and
# `var c: i64 = b` then `-4` initialized c to b - 4.
cat > $SCRATCH/opo_nlop.opo <<'PROG'
profile app
error E { Bad }
func f(n: i64) throws -> i64 {
  if n < 0 { throw error.Bad }
  return n
}
func main(ctx: Context) {
  var logged: i64 = 0
  let got: i64 = f(-1) catch (e) {
    logged += 1
    -1
  }
  let b: i64 = 10
  var c: i64 = b
  -4
  c += 1
  ctx.io.println(format("got={} logged={} c={}", got, logged, c))
}
PROG
if command -v clang >/dev/null 2>&1; then
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_nlop.opo > $SCRATCH/nlop.s 2>$SCRATCH/nlop.err || true
  clang $SCRATCH/nlop.s -o $SCRATCH/nlop_bin 2>/dev/null || true
  nlo=$($SCRATCH/nlop_bin 2>&1 | tr '\n' '|' || true)
  if [ "$nlo" = "got=-1 logged=1 c=11|" ]; then
    printf "  ok    self-hosted: a leading -1 is its own statement, in a catch handler and after a let\n"
  else
    printf "  FAIL  self-hosted leading operator: %s (want got=-1 logged=1 c=11|) %s\n" "$nlo" "$(head -2 $SCRATCH/nlop.err | tr '\n' ' ')"; status=1
  fi
fi

echo
echo "== self-hosted: a throwing function keeps its return type =="
# The self-hosted parser captured a return type only right after `)`, so
# `throws -> string` lost it: `let s = fs(-1) catch "fb"` printed a pointer,
# an f64 one printed its bits, and so did `try` inside another throwing
# function. C and native already printed the values.
cat > $SCRATCH/opo_thrret.opo <<'PROG'
profile app
error E { Bad }
func fs(n: i64) throws -> string {
  if n < 0 { throw error.Bad }
  return "fine"
}
func ff(n: i64) throws -> f64 {
  if n < 0 { throw error.Bad }
  return 1.5
}
func twice(n: i64) throws -> string {
  let s = try fs(n)
  return format("{}{}", s, s)
}
func main(ctx: Context) {
  let s1 = fs(-1) catch "fb1"
  let s2 = fs(1) catch "fb2"
  let x1 = ff(-1) catch 2.5
  let x2 = ff(1) catch 2.5
  ctx.io.println(format("{} {} {} {}", s1, s2, x1, x2))
  ctx.io.println(s2)
  let t = twice(1) catch "none"
  ctx.io.println(t)
  ctx.io.println(x2 * 2.0)
}
PROG
thexp="fb1 fine 2.5 1.5|fine|finefine|3|"
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  tho=$(./build/opo $b $SCRATCH/opo_thrret.opo 2>&1 | tr '\n' '|' || true)
  if [ "$tho" != "$thexp" ]; then
    printf "  FAIL  %s throwing string/f64 returns: %s (want %s)\n" "$bl" "$tho" "$thexp"; status=1
  fi
done
if command -v clang >/dev/null 2>&1; then
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_thrret.opo > $SCRATCH/thrret.s 2>$SCRATCH/thrret.err || true
  clang $SCRATCH/thrret.s -o $SCRATCH/thrret_bin 2>/dev/null || true
  tho=$($SCRATCH/thrret_bin 2>&1 | tr '\n' '|' || true)
  if [ "$tho" = "$thexp" ]; then
    printf "  ok    self-hosted: string and f64 results of throwing calls, through catch and try\n"
  else
    printf "  FAIL  self-hosted throwing returns: %s (want %s) %s\n" "$tho" "$thexp" "$(head -2 $SCRATCH/thrret.err | tr '\n' ' ')"; status=1
  fi
fi

echo
echo "== a call returning T? is an optional where an optional is wanted (all backends) =="
# Natively `let mv: i64? = f()`, with f declared `-> T?`, wrapped f's
# {has, val} as a present value whose payload was the presence flag: mv
# printed 1 for f's 7, `orelse 99` gave 0 for its null, and so did an
# assignment and `return f(n)`. C did not recognise a free function's T? and
# wrapped the Opt_T in another one, which clang rejected, for lets, arguments,
# struct fields and returns; an unannotated `let w = f()` was E9001 in both.
# Natively an optional is still one word as an argument or a field, so an
# optional value there is E9001 instead of its flag.
cat > $SCRATCH/opo_optcall.opo <<'PROG'
profile app
func f(n: i64) -> i64? {
  if n > 0 { return n }
  return null
}
func g(n: i64) -> i64? { return f(n) }
func h(n: i64) -> i64? {
  let v: i64? = f(n)
  return v
}
func main(ctx: Context) {
  let mv: i64? = f(7)
  let nv: i64? = f(-1)
  ctx.io.println(format("{} {}", mv orelse 99, nv orelse 99))
  var av: i64? = null
  av = f(3)
  let a1 = av orelse 99
  av = f(-3)
  ctx.io.println(format("{} {}", a1, av orelse 98))
  ctx.io.println(format("{} {} {} {}", g(5) orelse 99, g(-5) orelse 99, h(6) orelse 99, h(-6) orelse 99))
  if let x = mv { ctx.io.println(x) }
}
PROG
cat > $SCRATCH/opo_optcall2.opo <<'PROG'
profile app
struct Box1 {
  k: i64
  func get(self: Box1, n: i64) -> i64? {
    if n > 0 { return n + self.k }
    return null
  }
}
func f(n: i64) -> i64? {
  if n > 0 { return n }
  return null
}
func main(ctx: Context) {
  let w = f(9)
  let z = f(-9)
  let w2 = w
  ctx.io.println(format("{} {} {}", w orelse 99, z orelse 97, w2 orelse 96))
  if let x = f(8) { ctx.io.println(x) }
  let b = Box1{ k: 100 }
  let m: i64? = b.get(5)
  let m2: i64? = b.get(-5)
  ctx.io.println(format("{} {} {}", m orelse 9, m2 orelse 9, b.get(6) orelse 8))
  let um = b.get(1)
  ctx.io.println(um orelse 7)
}
PROG
cat > $SCRATCH/opo_optcallc.opo <<'PROG'
profile app
struct Holder { v: i64? }
func f(n: i64) -> i64? {
  if n > 0 { return n }
  return null
}
func take(x: i64?) -> i64 { return x orelse 99 }
func main(ctx: Context) {
  ctx.io.println(format("{} {}", take(f(4)), take(f(-4))))
  let hh = Holder{ v: f(6) }
  let h2 = Holder{ v: f(-6) }
  ctx.io.println(format("{} {}", hh.v orelse 99, h2.v orelse 97))
}
PROG
cat > $SCRATCH/opo_optcalln.opo <<'PROG'
profile app
func f(n: i64) -> i64? {
  if n > 0 { return n }
  return null
}
func pass(x: i64?) -> i64? { return x }
func main(ctx: Context) {
  ctx.io.println(pass(f(-4)) orelse 99)
}
PROG
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  oco=$(./build/opo $b $SCRATCH/opo_optcall.opo 2>&1 | tr '\n' '|' || true)
  if [ "$oco" = "7 99|3 98|5 99 6 99|7|" ]; then
    printf "  ok    %s: a T? call into an annotated let, an assignment and a return\n" "$bl"
  else
    printf "  FAIL  %s T? call into an optional: %s (want 7 99|3 98|5 99 6 99|7|)\n" "$bl" "$oco"; status=1
  fi
  oco=$(./build/opo $b $SCRATCH/opo_optcall2.opo 2>&1 | tr '\n' '|' || true)
  if [ "$oco" = "9 97 9|8|105 9 106|101|" ]; then
    printf "  ok    %s: unannotated lets of T? calls, and methods returning T?\n" "$bl"
  else
    printf "  FAIL  %s T? lets and methods: %s (want 9 97 9|8|105 9 106|101|)\n" "$bl" "$oco"; status=1
  fi
done
oco=$(./build/opo run $SCRATCH/opo_optcallc.opo 2>&1 | tr '\n' '|' || true)
if [ "$oco" = "4 99|6 97|" ]; then
  printf "  ok    C: a T? call as a T? argument and a T? struct field\n"
else
  printf "  FAIL  C T? call as an argument or field: %s (want 4 99|6 97|)\n" "$oco"; status=1
fi
oco=$(./build/opo native $SCRATCH/opo_optcalln.opo 2>&1 || true)
if echo "$oco" | grep -q "opo_optcalln.opo:8:24: error\[E9001\].*passing an optional value as an argument"; then
  printf "  ok    native: an optional argument is E9001, not its presence flag\n"
else
  printf "  FAIL  native optional argument: %s\n" "$(echo "$oco" | head -2 | tr '\n' ' ')"; status=1
fi
oco=$(./build/opo native $SCRATCH/opo_optcallc.opo 2>&1 || true)
if echo "$oco" | grep -q "opo_optcallc.opo:10:24: error\[E9001\].*an optional value in a struct field"; then
  printf "  ok    native: an optional value in a struct field is E9001\n"
else
  printf "  FAIL  native optional field: %s\n" "$(echo "$oco" | head -2 | tr '\n' ' ')"; status=1
fi

echo
echo "== a switch arm block's value names its own shadowing local (C, native) =="
# C typed a block arm's value against the outer names, before the arm's own
# `let`s were bindings: under an outer `x: i64`, the arm `{ let x = 3.5; x }`
# made the switch a long long 3, a shadowing bool printed 1, an i64 shadowing
# a u8 wrapped to 44, and a string did not compile. Native was right.
cat > $SCRATCH/opo_armshadow.opo <<'PROG'
profile app
enum Shape {
  circle(f64)
  square(i64)
}
func main(ctx: Context) {
  let x: i64 = 1
  let n: i64 = 1
  let f = switch n {
    1 => {
      let x = 3.5
      x
    }
    else => 0.25
  }
  ctx.io.println(f)
  ctx.io.println(format("{}", switch n {
    1 => {
      let x = 2.5
      x * 2.0
    }
    else => 0.5
  }))
  let s = switch n {
    1 => {
      let x = "inner"
      x
    }
    else => "other"
  }
  ctx.io.println(s)
  let b = switch n {
    1 => {
      let x = true
      x
    }
    else => false
  }
  ctx.io.println(b)
  let q: u8 = 9
  let w = switch n {
    1 => {
      let q: i64 = 300
      q
    }
    else => 1
  }
  ctx.io.println(format("{} {}", w + 1, q))
  let y: i64 = 7
  let sh = Shape.circle(1.5)
  let area = switch sh {
    circle(r) => {
      let x = r * 2.0
      x
    }
    square(r) => {
      let x = 0.5
      x
    }
  }
  let z: i64 = 2
  let vol = switch sh {
    circle(rr) => {
      let y = rr + 0.25
      y
    }
    square(rr) => 0.5
  }
  ctx.io.println(format("{} {} {} {} {}", area, vol, x, y, z))
}
PROG
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  aso=$(./build/opo $b $SCRATCH/opo_armshadow.opo 2>&1 | tr '\n' '|' || true)
  if [ "$aso" = "3.5|5|inner|true|301 9|3 1.75 1 7 2|" ]; then
    printf "  ok    %s: a switch arm's value is its own shadowing local's type\n" "$bl"
  else
    printf "  FAIL  %s switch arm shadowing: %s (want 3.5|5|inner|true|301 9|3 1.75 1 7 2|)\n" "$bl" "$aso"; status=1
  fi
done

echo
echo "== a switch evaluates its subject once (C, native, obj) =="
# Each pattern evaluated the subject again: `switch next(ctx, 6) { 5 => … 6 =>
# … }` called next() once per arm and a range pattern twice, in both
# backends, so a subject with an effect ran it again and each test could see
# another value. It is evaluated once now, before any arm is tested.
cat > $SCRATCH/opo_swonce.opo <<'PROG'
profile app
func next(ctx: Context, k: i64) -> i64 {
  ctx.io.println("called")
  return k
}
func main(ctx: Context) {
  let v = switch next(ctx, 6) {
    5 => "five"
    6 => "six"
    else => "other"
  }
  ctx.io.println(v)
  let w = switch next(ctx, 3) {
    1..<3 => "low"
    3..=4 => "mid"
    else => "high"
  }
  ctx.io.println(w)
  var r: i64 = 0
  switch next(ctx, 9) {
    1, 2 => { r = 1 }
    7..=8 => { r = 2 }
    else => { r = 3 }
  }
  ctx.io.println(r)
}
PROG
for b in run native obj; do
  swo=$(./build/opo $b $SCRATCH/opo_swonce.opo 2>&1 | tr '\n' '|' || true)
  if [ "$swo" = "called|six|called|mid|called|3|" ]; then
    printf "  ok    %s: a switch subject with an effect runs it once\n" "$b"
  else
    printf "  FAIL  %s: switch subject evaluated more than once: %s (want called|six|called|mid|called|3|)\n" "$b" "$swo"; status=1
  fi
done

echo
echo "== a switch statement runs natively (C, native, obj) =="
# Natively every switch in statement position was E9001 ("this statement").
# It lowers like the expression form now, each arm's body run as a statement:
# blocks, a `return`, `break`/`continue` out of an enclosing loop, a tagged
# subject with payload names, an enum, a float and an unsigned range (whose
# bounds compare unsigned: 18446744073709551615 is not below 10).
cat > $SCRATCH/opo_swstmt.opo <<'PROG'
profile app
enum Shape {
  circle(f64)
  square(i64)
}
enum Color { red, green, blue }
func kind(k: i64) -> i64 {
  let sq = Shape.square(7)
  if k == 2 {
    switch sq {
      circle(r) => { return 0 }
      square(n) => { return n }
    }
  }
  var rr = 2.0
  if k == 1 { rr = 0.5 }
  let sh = Shape.circle(rr)
  switch sh {
    circle(r) => {
      if r > 1.0 { return 10 }
      return 11
    }
    square(n) => { return n }
  }
  return -1
}
func cname(c: Color) -> string {
  var out = "?"
  switch c {
    Color.red => { out = "red" }
    Color.green, Color.blue => { out = "gb" }
  }
  return out
}
func f(x: f64) -> string {
  var r = "none"
  switch x {
    0.5 => { r = "half" }
    1.0..<2.0 => { r = "one-ish" }
    else => { r = "big" }
  }
  return r
}
func u(x: u64) -> string {
  return switch x {
    0..<10 => "small"
    10..=18446744073709551615 => "large"
    else => "?"
  }
}
func main(ctx: Context) {
  ctx.io.println(kind(0))
  ctx.io.println(kind(1))
  ctx.io.println(kind(2))
  ctx.io.println(cname(Color.red))
  ctx.io.println(cname(Color.blue))
  ctx.io.println(f(0.5))
  ctx.io.println(f(1.5))
  ctx.io.println(f(9.0))
  ctx.io.println(u(5))
  ctx.io.println(u(18446744073709551615))
  var i: i64 = 0
  var acc = ""
  while i < 6 {
    i = i + 1
    switch i {
      2 => continue
      5 => break
      else => { acc = format("{}{}", acc, i) }
    }
  }
  ctx.io.println(acc)
}
PROG
for b in run native obj; do
  sso=$(./build/opo $b $SCRATCH/opo_swstmt.opo 2>&1 | tr '\n' '|' || true)
  if [ "$sso" = "10|11|7|red|gb|half|one-ish|big|small|large|134|" ]; then
    printf "  ok    %s: switch statements (tagged, enum, float, unsigned range, break/continue)\n" "$b"
  else
    printf "  FAIL  %s switch statements: %s (want 10|11|7|red|gb|half|one-ish|big|small|large|134|)\n" "$b" "$sso"; status=1
  fi
done

echo
echo "== F46: a switch on a string compares contents (C, native, obj) =="
# An arm compared the subject's address with its literal's: pick(format("{}",
# "a")) printed "missed" in both backends, though the two strings are ==, and
# natively even pick("a") missed (each literal use has its own address). A
# string pattern matches by contents now, as == does, in an expression or a
# statement switch, for every value of a multi-value arm.
cat > $SCRATCH/opo_swstr.opo <<'PROG'
profile app
func pick(s: string) -> string {
  return switch s {
    "a" => "matched"
    "b", "c" => "bc"
    else => "missed"
  }
}
func stmt(s: string) -> i64 {
  var r: i64 = 0
  switch s {
    "a" => { r = 1 }
    "b", "c" => { r = 2 }
    else => { r = 3 }
  }
  return r
}
func main(ctx: Context) {
  ctx.io.println(pick("a"))
  ctx.io.println(pick(format("{}", "a")))
  ctx.io.println(pick(format("{}", "c")))
  ctx.io.println(pick("ab"))
  ctx.io.println(pick(""))
  ctx.io.println(stmt(format("{}", "b")))
  ctx.io.println(stmt("a"))
  ctx.io.println(stmt("a "))
  let k: i64 = 4
  let v = switch format("a{}", k) {
    "a3" => "three"
    "a4" => "four"
    else => "other"
  }
  ctx.io.println(v)
  let ws = ["x", "yy", "x"]
  for w in ws {
    switch w {
      "x" => ctx.io.println("an x")
      else => ctx.io.println(format("other {}", w))
    }
  }
}
PROG
for b in run native obj; do
  sso=$(./build/opo $b $SCRATCH/opo_swstr.opo 2>&1 | tr '\n' '|' || true)
  if [ "$sso" = "matched|matched|bc|missed|missed|2|1|3|four|an x|other yy|an x|" ]; then
    printf "  ok    %s: a string switch arm matches by contents\n" "$b"
  else
    printf "  FAIL  %s string switch: %s (want matched|matched|bc|missed|missed|2|1|3|four|an x|other yy|an x|)\n" "$b" "$sso"; status=1
  fi
done
# bare metal has no libc: a string switch, == and < called a strcmp that was
# not there, so opo elf failed at its last step ("undefined symbol
# '_strcmp'"). The image carries its own strcmp now.
cat > $SCRATCH/opo_bstr.opo <<'PROG'
profile core
func name(n: i64) -> string {
  var r = "other"
  switch n {
    1 => { r = "one" }
    2, 3 => { r = "two-three" }
    else => {}
  }
  return r
}
func main() {
  println(name(1))
  println(name(3))
  let s = name(2)
  let m = switch s {
    "two-three" => "matched"
    else => "missed"
  }
  println(m)
  println(s == "two-three")
  println(s == "two")
  println(s < "zz")
  println("b" < "a")
}
PROG
if ./build/opo elf $SCRATCH/opo_bstr.opo -o $SCRATCH/opo_bstr.elf >/dev/null 2>&1; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_bstr.elf >$SCRATCH/opo_bstr_q.txt 2>&1 &
    bstrpid=$!
    sleep 3
    kill "$bstrpid" >/dev/null 2>&1; wait "$bstrpid" 2>/dev/null
    bstro=$(grep -v '^qemu-system-aarch64: ' $SCRATCH/opo_bstr_q.txt | tr '\n' '|' || true)
    if [ "$bstro" = "one|two-three|matched|true|false|true|false|" ]; then
      printf "  ok    opo elf: a string switch, == and < compare contents on bare metal (its own strcmp)\n"
    else
      printf "  FAIL  bare-metal string compare on QEMU printed: %s\n" "$bstro"; status=1
    fi
  else
    printf "  skip  QEMU not installed — bare-metal string compare not booted\n"
  fi
else
  printf "  FAIL  opo elf rejected the string-compare program: %s\n" "$(./build/opo elf $SCRATCH/opo_bstr.opo -o $SCRATCH/opo_bstr.elf 2>&1 | tr '\n' ' ')"; status=1
fi

echo
echo "== a tagged arm of several patterns (C, native, obj) =="
# Natively only an arm's first variant was tested, so `square(s), tri(s) => 2`
# trapped "no switch arm matched" for a tri. Such an arm binds no payload (in
# C either), so a body that reads one read an outer local of that name: with
# `let s = 100`, `square(s), tri(s) => s` printed 100 for tri(3). That is
# E9001 in both backends now.
cat > $SCRATCH/opo_swmulti.opo <<'PROG'
profile app
enum Shape {
  circle(f64)
  square(i64)
  tri(i64)
}
func main(ctx: Context) {
  let sh = Shape.tri(3)
  let a = switch sh {
    circle(r) => 1
    square(s), tri(s) => 2
  }
  ctx.io.println(a)
  switch sh {
    circle(r) => ctx.io.println("circle")
    square(_), tri(_) => ctx.io.println("square or tri")
  }
}
PROG
for b in run native obj; do
  smo=$(./build/opo $b $SCRATCH/opo_swmulti.opo 2>&1 | tr '\n' '|' || true)
  if [ "$smo" = "2|square or tri|" ]; then
    printf "  ok    %s: a tagged arm matches any of its variants\n" "$b"
  else
    printf "  FAIL  %s tagged arm of several variants: %s (want 2|square or tri|)\n" "$b" "$smo"; status=1
  fi
done
cat > $SCRATCH/opo_swmbind.opo <<'PROG'
profile app
enum Shape {
  circle(f64)
  square(i64)
  tri(i64)
}
func main(ctx: Context) {
  let s: i64 = 100
  let sh = Shape.tri(3)
  let a = switch sh {
    circle(r) => 1
    square(s), tri(s) => s
  }
  ctx.io.println(a)
}
PROG
for b in run native; do
  set +e; ./build/opo $b $SCRATCH/opo_swmbind.opo >$SCRATCH/swmbind.txt 2>&1; smb=$?; set -e
  if [ "$smb" -ne 0 ] && grep -q 'opo_swmbind.opo:12:12: error\[E9001\].*a payload binding in an arm with several patterns' $SCRATCH/swmbind.txt &&
     ! grep -q '^100$' $SCRATCH/swmbind.txt; then
    printf "  ok    %s: reading a payload an arm of several patterns binds is E9001 at 12:12\n" "$b"
  else
    printf "  FAIL  %s multi-pattern binding: exit %s, %s\n" "$b" "$smb" "$(tr '\n' ' ' < $SCRATCH/swmbind.txt)"; status=1
  fi
done

echo
echo "== a \`break\` value names the innermost binding (C, native) =="
# A value loop was typed by its `break` value against the names outside the
# loop, before the body's own names were bindings: under an outer `x: i64`,
# `loop { let x = 2.5 … break x }` made the loop an integer and printed 2 in
# both backends, and a shadowing string did not compile in C and printed a
# pointer natively. The names in scope at the `break` (its blocks' lets, an
# if-let, a for variable, a tagged arm's payload) now type it.
cat > $SCRATCH/opo_breakshadow.opo <<'PROG'
profile app
func main(ctx: Context) {
  let x: i64 = 1
  var k: i64 = 0
  let f = loop {
    let x = 2.5
    k += 1
    if k > 2 {
      break x
    }
  }
  ctx.io.println(format("{} {} {}", f, x, k))
  let s = outer: loop {
    let x = "deep"
    loop {
      break :outer x
    }
  }
  ctx.io.println(s)
  let b = loop {
    if k > 0 {
      let x = true
      break x
    }
  }
  ctx.io.println(b)
  let name = "outer"
  let maybe: i64? = 42
  let got = loop {
    if let name = maybe {
      break name
    }
  }
  ctx.io.println(format("{} {}", got, name))
  let i = "str"
  let idx = scan: loop {
    for i in 0..<5 {
      if k > 0 {
        break :scan i
      }
    }
  }
  ctx.io.println(format("{} {}", idx, i))
}
PROG
cat > $SCRATCH/opo_breakshadow2.opo <<'PROG'
profile app
enum Shape {
  circle(f64)
  square(i64)
}
func main(ctx: Context) {
  let x: i64 = 1
  let sh = Shape.circle(1.25)
  let area = loop {
    switch sh {
      circle(rad) => {
        let x = rad * 2.0
        break x
      }
      square(side) => {
        break 0.5
      }
    }
  }
  ctx.io.println(format("{} {}", area, x))
}
PROG
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  bso=$(./build/opo $b $SCRATCH/opo_breakshadow.opo 2>&1 | tr '\n' '|' || true)
  if [ "$bso" = "2.5 1 3|deep|true|42 outer|0 str|" ]; then
    printf "  ok    %s: a break value is its innermost binding's type\n" "$bl"
  else
    printf "  FAIL  %s break value shadowing: %s (want 2.5 1 3|deep|true|42 outer|0 str|)\n" "$bl" "$bso"; status=1
  fi
done
bso=$(./build/opo run $SCRATCH/opo_breakshadow2.opo 2>&1 | tr '\n' '|' || true)
if [ "$bso" = "2.5 1|" ]; then
  printf "  ok    C: a break value in a tagged switch arm reads the arm's own local\n"
else
  printf "  FAIL  C break value in a tagged arm: %s (want 2.5 1|)\n" "$bso"; status=1
fi

echo
echo "== an optional of float type keeps its payload a float (C, native, self-hosted) =="
# Natively an f64? stored whatever x0 held after a float expression (the
# value was in d0), and `orelse` and an if-let binding read the payload word
# as an integer: `let v: f64? = 2.5; v orelse 0.25` printed 1, a `-> f64?`
# function's 1.5 printed 1 and its null 0, an f32? 0.1 printed 4, and an
# `f64?` parameter got 2.5 as the integer 2. The payload word now holds the
# double's bits, and orelse, if-let, lets, assignments, returns and
# parameters take it through the float registers. C was right. The
# self-hosted backend's null was the 0 sentinel, so a present 0.0 read as null
# (`orelse` gave the default, `== null` was true); that was E9001 until its
# optionals got a presence flag (F45), and now it prints what C does.
cat > $SCRATCH/opo_optfloat.opo <<'PROG'
profile app
struct Gauge {
  scale: f64
  func read(self: Gauge, n: i64) -> f64? {
    if n > 0 { return self.scale * 1.5 }
    return null
  }
}
func half(n: i64) -> f64? {
  if n > 0 { return 2.5 }
  return null
}
func pass(n: i64) -> f64? { return half(n) }
func keep(x: f64?) -> f64? { return x }
func keep32(x: f32?) -> f32? { return x }
func third(n: i64) -> f32? {
  if n > 0 { return 0.1 }
  return null
}
func main(ctx: Context) {
  let v: f64? = 2.5
  let w: f64? = null
  ctx.io.println(format("{} {}", v orelse 0.25, w orelse 0.25))
  var m: f64? = null
  let m0 = m orelse 0.5
  m = 3.75
  let m1 = m orelse 0.5
  m = half(1)
  let m2 = m orelse 0.5
  m = half(0)
  ctx.io.println(format("{} {} {} {}", m0, m1, m2, m orelse 0.125))
  ctx.io.println(format("{} {} {} {}", half(1) orelse 0.25, half(0) orelse 0.25, pass(1) orelse 0.25, pass(0) orelse 0.25))
  ctx.io.println(keep(4.5) orelse 0.25)
  let g = Gauge{ scale: 3.0 }
  ctx.io.println(format("{} {}", g.read(1) orelse 0.25, g.read(0) orelse 0.25))
  if let x = v {
    ctx.io.println(x * 2.0)
  }
  if let y = half(1) {
    ctx.io.println(y + 0.25)
  } else {
    ctx.io.println("none")
  }
  if let z = w {
    ctx.io.println(z)
  } else {
    ctx.io.println("none")
  }
  let i: f64? = 2
  ctx.io.println((i orelse 0.5) / 4.0)
  let t: f32? = 0.1
  let t2 = third(1)
  ctx.io.println(format("{} {} {}", t orelse 0.5, t2 orelse 0.5, third(0) orelse 0.5))
  ctx.io.println(f64(t orelse 0.5) == f64(f32(0.1)))
  let zero: f64? = 0.0
  ctx.io.println(format("{} {}", zero orelse 9.5, keep32(0.1) orelse 0.5))
}
PROG
cat > $SCRATCH/opo_optfloatsh.opo <<'PROG'
profile app
func main(ctx: Context) {
  let z: f64? = 0.0
  ctx.io.println(z orelse 9.5)
  if let x = z {
    ctx.io.println(x * 2.0)
  }
  if z == null {
    ctx.io.println("null")
  }
}
PROG
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  ofo=$(./build/opo $b $SCRATCH/opo_optfloat.opo 2>&1 | tr '\n' '|' || true)
  if [ "$ofo" = "2.5 0.25|0.5 3.75 2.5 0.125|2.5 0.25 2.5 0.25|4.5|4.5 0.25|5|2.75|none|0.5|0.1 0.1 0.5|true|0 0.1|" ]; then
    printf "  ok    %s: f64? and f32? lets, orelse, if-let, returns and parameters\n" "$bl"
  else
    printf "  FAIL  %s float optionals: %s (want 2.5 0.25|0.5 3.75 2.5 0.125|2.5 0.25 2.5 0.25|4.5|4.5 0.25|5|2.75|none|0.5|0.1 0.1 0.5|true|0 0.1|)\n" "$bl" "$ofo"; status=1
  fi
done
rm -f $SCRATCH/optfloatsh_bin
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_optfloatsh.opo > $SCRATCH/optfloatsh.s 2>$SCRATCH/optfloatsh.err || true
clang $SCRATCH/optfloatsh.s -o $SCRATCH/optfloatsh_bin 2>/dev/null || true
ofs=$( [ -x $SCRATCH/optfloatsh_bin ] && $SCRATCH/optfloatsh_bin | tr '\n' '|' || true)
if [ "$ofs" = "0|0|" ]; then
  printf "  ok    self-hosted: a present 0.0 is present to orelse, if-let and == null\n"
else
  printf "  FAIL  self-hosted float optional printed '%s' (want 0|0|) %s\n" "$ofs" "$(head -1 $SCRATCH/optfloatsh.err)"; status=1
fi

echo
echo "== an optional's string, bool and sized payloads keep their class (C, native, self-hosted) =="
# Natively an if-let binding was a plain i64 and `orelse` was classed by its
# default alone: a string? printed its address, a bool? printed 0/1, and a
# u64? bound by if-let printed -1 and compared as signed. The self-hosted
# backend typed every if-let binding i32 (a string? printed its address), and
# its null was the 0 sentinel, so a present `false` read as null (E9001 until
# F45 gave its optionals a presence flag).
cat > $SCRATCH/opo_optclass.opo <<'PROG'
profile app
struct Shelf {
  k: i64
  func label(self: Shelf, n: i64) -> string? {
    if n > self.k { return "tall" }
    return null
  }
  func open(self: Shelf, n: i64) -> bool? {
    if n > 0 { return n > self.k }
    return null
  }
}
func name(n: i64) -> string? {
  if n > 0 { return "some" }
  return null
}
func flag(n: i64) -> bool? {
  if n > 0 { return true }
  return null
}
func big(n: i64) -> u64? {
  if n > 0 { return 18446744073709551615 }
  return null
}
func main(ctx: Context) {
  let s: string? = "hi"
  let ns: string? = null
  ctx.io.println(format("{} {} {} {}", s orelse "x", ns orelse "x", name(1) orelse "x", name(0) orelse "x"))
  if let t = s {
    ctx.io.println(t)
  }
  if let t2 = name(2) {
    ctx.io.println(t2)
  }
  let b: bool? = false
  ctx.io.println(format("{} {} {}", b orelse true, flag(1) orelse false, flag(0) orelse false))
  if let c = b {
    ctx.io.println(c)
  }
  let u: u64? = 18446744073709551615
  if let x = u {
    ctx.io.println(x)
  }
  if let y = big(1) {
    ctx.io.println(y > 0)
  }
  let w = name(3)
  ctx.io.println(w orelse "none")
  let sh = Shelf{ k: 2 }
  ctx.io.println(format("{} {} {}", sh.label(5) orelse "short", sh.label(1) orelse "short", sh.open(5) orelse false))
  if let lb = sh.label(9) {
    ctx.io.println(lb)
  }
}
PROG
cat > $SCRATCH/opo_optclasssh.opo <<'PROG'
profile app
struct Shelf {
  k: i64
  func label(self: Shelf, n: i64) -> string? {
    if n > self.k { return "tall" }
    return null
  }
}
func name(n: i64) -> string? {
  if n > 0 { return "some" }
  return null
}
func main(ctx: Context) {
  let s: string? = "hi"
  let ns: string? = null
  ctx.io.println(format("{} {} {} {}", s orelse "x", ns orelse "x", name(1) orelse "x", name(0) orelse "x"))
  if let t = s {
    ctx.io.println(t)
  }
  if let t2 = name(2) {
    ctx.io.println(t2)
  }
  let sh = Shelf{ k: 2 }
  if let lb = sh.label(9) {
    ctx.io.println(lb)
  }
}
PROG
cat > $SCRATCH/opo_optboolsh.opo <<'PROG'
profile app
func main(ctx: Context) {
  let b: bool? = false
  ctx.io.println(b orelse true)
  if let c = b {
    ctx.io.println(c)
  }
}
PROG
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  oco=$(./build/opo $b $SCRATCH/opo_optclass.opo 2>&1 | tr '\n' '|' || true)
  if [ "$oco" = "hi x some x|hi|some|false true false|false|18446744073709551615|true|some|tall short true|tall|" ]; then
    printf "  ok    %s: string?, bool? and u64? payloads through orelse and if-let\n" "$bl"
  else
    printf "  FAIL  %s optional payload class: %s (want hi x some x|hi|some|false true false|false|18446744073709551615|true|some|tall short true|tall|)\n" "$bl" "$oco"; status=1
  fi
done
rm -f $SCRATCH/optclasssh_bin
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_optclasssh.opo > $SCRATCH/optclasssh.s 2>/dev/null || true
clang $SCRATCH/optclasssh.s -o $SCRATCH/optclasssh_bin 2>/dev/null || true
oco=$( [ -x $SCRATCH/optclasssh_bin ] && $SCRATCH/optclasssh_bin | tr '\n' '|' || true)
if [ "$oco" = "hi x some x|hi|some|tall|" ]; then
  printf "  ok    self-hosted: an if-let binding of a string? is a string\n"
else
  printf "  FAIL  self-hosted if-let string binding: %s (want hi x some x|hi|some|tall|)\n" "$oco"; status=1
fi
rm -f $SCRATCH/optboolsh_bin
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_optboolsh.opo > $SCRATCH/optboolsh.s 2>$SCRATCH/optboolsh.err || true
clang $SCRATCH/optboolsh.s -o $SCRATCH/optboolsh_bin 2>/dev/null || true
obs=$( [ -x $SCRATCH/optboolsh_bin ] && $SCRATCH/optboolsh_bin | tr '\n' '|' || true)
if [ "$obs" = "false|false|" ]; then
  printf "  ok    self-hosted: a present false is present to orelse and if-let\n"
else
  printf "  FAIL  self-hosted bool optional printed '%s' (want false|false|) %s\n" "$obs" "$(head -1 $SCRATCH/optboolsh.err)"; status=1
fi

echo
echo "== F45: a self-hosted optional has a presence flag of its own =="
# codegen_arm.opo's null was the 0 sentinel, so `let k: i64? = 0` then
# `k orelse 5` gave 5 and `k == null` held, and the same for a 0 returned
# from a `-> i64?` or passed to an `i64?` parameter. An optional local is now
# two words (the payload, then presence), a `-> T?` returns presence in x1, a
# `T?` parameter takes two registers, and `?.` reads a field of an optional
# struct. What still has one word refuses an optional: a scalar `T?` field,
# a `List<T?>`, and a presence test on a value that is not a declared optional.
cat > $SCRATCH/opo_f45.opo <<'PROG'
profile app
struct Cfg {
  port: i64
  func portIf(self: Cfg, on: bool) -> i64? {
    if on { return self.port }
    return null
  }
  func bump(self: Cfg, d: i64?, by: i64) -> i64 {
    return (d orelse 100) + by
  }
}
func find(v: i64) -> i64? {
  if v < 0 { return null }
  return v
}
func show(o: i64?) -> i64 {
  return o orelse 99
}
func portOr(c: Cfg?, dflt: i64) -> i64 {
  return c?.port orelse dflt
}
func twice(n: i64?) -> i64? {
  defer { println("deferred") }
  if let v = n { return v * 2 }
  return null
}
func main(ctx: Context) {
  let k: i64? = 0
  println(k orelse 5)
  if k == null { println("null") } else { println("present") }
  if let v = k { println(v) } else { println("none") }
  var m: i64? = null
  println(m orelse 7)
  m = 0
  println(m orelse 7)
  if m != null { println("m present") }
  let f = find(0)
  println(f orelse 3)
  println(find(0 - 1) orelse 3)
  println(show(0))
  println(show(k))
  let c = Cfg{ port: 0 }
  println(c.portIf(true) orelse 9)
  println(c.portIf(false) orelse 9)
  println(c.bump(m, 1))
  println(portOr(c, 7))
  let none: Cfg? = null
  println(portOr(none, 7))
  let t = twice(0)
  println(t orelse 5)
}
PROG
cat > $SCRATCH/opo_f45r.opo <<'PROG'
profile app
struct P {
  n: i64?
}
struct A {
  v: i64
  func put(self: A, x: i64?, y: i64) -> i64 { return (x orelse 0) + y }
}
struct B {
  v: i64
  func put(self: B, x: i64, y: i64) -> i64 { return x + y }
}
func find(v: i64) -> i64? {
  if v < 0 { return null }
  return v
}
func main(ctx: Context) {
  let a: i64 = 0
  println(a orelse 5)
  let k: i64? = 3
  println(k + 1)
  var xs = List<i64?>{}
  xs.append(1)
  println(find(0) * 2)
  let b = B{ v: 1 }
  println(b.put(5, 6))
}
PROG
f45want="0|present|0|7|0|m present|0|3|0|0|0|9|1|0|7|deferred|0|"
f45c=$(./build/opo run $SCRATCH/opo_f45.opo 2>&1 | tr '\n' '|' || true)
rm -f $SCRATCH/opo_f45_bin
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_f45.opo > $SCRATCH/opo_f45.s 2>$SCRATCH/opo_f45.err || true
clang $SCRATCH/opo_f45.s -o $SCRATCH/opo_f45_bin 2>/dev/null || true
f45s=$( [ -x $SCRATCH/opo_f45_bin ] && $SCRATCH/opo_f45_bin | tr '\n' '|' || true)
if [ "$f45c" = "$f45want" ] && [ "$f45s" = "$f45want" ]; then
  printf "  ok    self-hosted: a present 0 through let, assignment, orelse, if-let, == null, ?., returns and arguments\n"
else
  printf "  FAIL  self-hosted optionals: C '%s', self-hosted '%s' (want %s) %s\n" "$f45c" "$f45s" "$f45want" "$(head -1 $SCRATCH/opo_f45.err)"; status=1
fi
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_f45r.opo > $SCRATCH/opo_f45r.s 2>$SCRATCH/opo_f45r.err || true
f45r=$(grep -c "error\[E9001\]" $SCRATCH/opo_f45r.err || true)
f45rm=0
for f45pat in "3:3: error\[E9001\]: self-hosted backend does not support the optional field \`n: i64?\`" \
              "17:10: error\[E9001\]: self-hosted backend does not support \`xs\`, a container of optionals" \
              "19:13: error\[E9001\]: self-hosted backend does not support a presence test on a \`i64\` value that is not a declared optional" \
              "21:11: error\[E9001\]: self-hosted backend does not support reading the optional \`k\` as a plain value" \
              "24:11: error\[E9001\]: self-hosted backend does not support using an optional result as a plain value" \
              "26:17: error\[E9001\]: self-hosted backend does not support a call to \`put\`, which two declarations make optional in different places"; do
  if grep -q "opo_f45r.opo:$f45pat" $SCRATCH/opo_f45r.err; then f45rm=$((f45rm + 1)); fi
done
if [ "$f45r" = "6" ] && [ "$f45rm" = "6" ] && [ ! -s $SCRATCH/opo_f45r.s ]; then
  printf "  ok    self-hosted: a scalar T? field, a List<T?>, a presence test on an i64, a T? read plain and a name optional two ways are E9001\n"
else
  printf "  FAIL  self-hosted optional refusals: %s E9001s (%s as expected), %s bytes of assembly (want 6, 6, 0): %s\n" "$f45r" "$f45rm" "$(wc -c < $SCRATCH/opo_f45r.s)" "$(tr '\n' ' ' < $SCRATCH/opo_f45r.err)"; status=1
fi

echo
echo "== native: an optional read as a plain value is E9001, not its presence flag =="
# An optional local is two words natively, {has, val}; read where a plain
# value was wanted (printed, formatted) it loaded the first, so an i64? 7 and
# an f64? 2.5 both printed 1. C rejects these in clang.
cat > $SCRATCH/opo_optplain.opo <<'PROG'
profile app
func main(ctx: Context) {
  let k: i64? = 7
  let v: f64? = 2.5
  ctx.io.println(k)
  ctx.io.println(format("{}", v))
}
PROG
opo=$(./build/opo native $SCRATCH/opo_optplain.opo 2>&1 || true)
if echo "$opo" | grep -q "opo_optplain.opo:5:18: error\[E9001\].*an optional read as a plain value" &&
   echo "$opo" | grep -q "opo_optplain.opo:6:31: error\[E9001\].*an optional read as a plain value"; then
  printf "  ok    native: printing an optional local is E9001, not its presence flag\n"
else
  printf "  FAIL  native optional read as a value: %s\n" "$(echo "$opo" | head -2 | tr '\n' ' ')"; status=1
fi

echo
echo "== \`== null\` and \`!= null\` on an optional (C, native, obj) =="
# Natively an optional compared with null was read as a plain value and
# refused (E9001). It tests the presence flag of an optional local, a call
# returning T? (a function's or a method's) and a `string?`; a `T?` parameter
# only ever holds a present value natively. A fresh string? result is not
# released by the test in C, so the count shows the same 2 everywhere.
cat > $SCRATCH/opo_nulltest.opo <<'PROG'
profile app
func f(n: i64) -> string? {
  if n > 0 { return format("v{}", n) }
  return null
}
func g(n: i64) -> i64? {
  if n > 0 { return n }
  return null
}
struct S {
  a: i64
  func m(self, n: i64) -> i64? {
    if n > self.a { return n }
    return null
  }
}
func p(x: i64?) -> bool { return x == null }
func main(ctx: Context) {
  let b = strLive()
  ctx.io.println(format("{} {} {} {}", f(1) == null, f(0) == null, f(2) != null, strLive() - b))
  var o: i64? = null
  ctx.io.println(format("{} {}", o == null, null != o))
  o = 5
  ctx.io.println(format("{} {} {} {}", o == null, o != null, g(3) != null, g(0) != null))
  let s = S{ a: 2 }
  ctx.io.println(format("{} {} {}", s.m(1) == null, s.m(3) == null, p(4)))
  var t: string? = "x"
  let t1 = t == null
  t = null
  ctx.io.println(format("{} {}", t1, t == null))
  if o != null && t == null { ctx.io.println("both") }
}
PROG
ntexp="false true true 2|true false|false true true false|true false false|false true|both|"
for be in run native obj; do
  ntg=$(./build/opo $be $SCRATCH/opo_nulltest.opo 2>&1 | tr '\n' '|' || true)
  if [ "$ntg" = "$ntexp" ]; then
    printf "  ok    %s: == null / != null test an optional's presence\n" "$be"
  else
    printf "  FAIL  %s null tests printed: %s (want %s)\n" "$be" "$ntg" "$ntexp"; status=1
  fi
done

echo
echo "== a \`loop\` value keeps its break value's sized type (C, native) =="
# A value loop was typed int, float, bool or string, never sized: `break big`
# on a u64 printed -1 and compared below 0 in both backends.
cat > $SCRATCH/opo_loopsized.opo <<'PROG'
profile app
func main(ctx: Context) {
  let big: u64 = 18446744073709551615
  let r = loop {
    break big
  }
  ctx.io.println(r)
  ctx.io.println(r > 0)
  let k: i64 = 3
  var n: i64 = 0
  let s = loop {
    n += 1
    if n > 2 {
      let k: u64 = 18446744073709551614
      break k
    }
  }
  ctx.io.println(format("{} {} {}", s, s > 1, k))
  let w: u32 = 4000000000
  let t = loop {
    break w
  }
  ctx.io.println(t)
}
PROG
for b in run native; do
  bl=C; [ "$b" = native ] && bl=native
  lso=$(./build/opo $b $SCRATCH/opo_loopsized.opo 2>&1 | tr '\n' '|' || true)
  if [ "$lso" = "18446744073709551615|true|18446744073709551614 true 3|4000000000|" ]; then
    printf "  ok    %s: a u64 loop value prints and compares unsigned\n" "$bl"
  else
    printf "  FAIL  %s sized loop value: %s (want 18446744073709551615|true|18446744073709551614 true 3|4000000000|)\n" "$bl" "$lso"; status=1
  fi
done

echo
echo "== an element, a loop variable, an unwrap or a call result has its type =="
# F29 checked a value against the type it is handed to only when sema knew the
# value's type, and these it did not: a range's loop variable, `opt orelse 0`,
# an array, slice or List element and a `for` variable over one, a string's
# byte, `p?.v`, `*p`, `<-ch`, an if-let or switch-payload binding, `try f()`,
# `f() catch v`, an if/switch expression, and the result of a generic function,
# a protocol or static method or a lambda. Each passed silently to an `i32`
# parameter, and 5000000000 printed 705032704 in both backends.
VAL_HDR='struct P { v: i64 }
struct W<T> { v: T  func get(self) -> T { return self.v } }
enum Sh { circle(i64), rect(w: i64, h: i64) }
protocol Src { func val(self) -> i64 }
error E { Bad }
func takes(x: i32) -> i64 { return i64(x) }
func takeb(x: i8) -> i64 { return i64(x) }
func big() throws -> i64 { return 5000000000 }
func bigOpt() -> i64? { return 5000000000 }
func idg<T>(x: T) -> T { return x }'
val_rejects() {  # $1 = label, $2 = error code, $3 = line:col, $4 = declarations, $5 = body of main
  printf '%s\n%s\nfunc main() {\n  let n: i64 = 5000000000\n%s\n}\n' "$VAL_HDR" "$4" "$5" > $SCRATCH/opo_val.opo
  set +e
  ./build/opo check $SCRATCH/opo_val.opo >$SCRATCH/val.txt 2>&1; vc=$?
  ./build/opo run $SCRATCH/opo_val.opo >/dev/null 2>&1; vr=$?
  ./build/opo native $SCRATCH/opo_val.opo >/dev/null 2>&1; vn=$?
  set -e
  if [ "$vc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif ! grep -q "opo_val.opo:$3: error\[$2\]" $SCRATCH/val.txt; then
    printf "  FAIL  %s: expected error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/val.txt)"; status=1
  elif [ "$vr" -eq 0 ] || [ "$vn" -eq 0 ]; then
    printf "  FAIL  %s was accepted by opo run or opo native\n" "$1"; status=1
  else
    printf "  ok    %s is error[%s] at %s\n" "$1" "$2" "$3"
  fi
}
# line 11 is the declarations slot, main's body starts at line 14
val_rejects "an i64 range's loop variable" E0012 15:35 '' '  let hi: i64 = n + 1
  for i in n..<hi { println(takes(i)) }'
val_rejects "a loop variable over constants (an i64)" E0012 14:34 '' '  for i in 0..<3 { println(takes(i)) }'
val_rejects "a constant bound the other bound cannot hold" E0044 15:16 '' '  let b: u8 = 1
  for i in b..<300 { println(i) }'
val_rejects "opt orelse 0 with opt: i64?" E0012 15:17 '' '  let o: i64? = n
  println(takes(o orelse 0))'
val_rejects "an orelse default of another type" E0012 15:26 '' '  let o: i32? = 1
  println(takes(o orelse n))'
val_rejects "an orelse default the payload cannot hold" E0044 15:26 '' '  let o: i32? = 1
  println(takes(o orelse 5000000000))'
val_rejects "an element of a [2]i64" E0012 15:17 '' '  let a: [2]i64 = [n, 1]
  println(takes(a[0]))'
val_rejects "a for variable over a []i64" E0012 16:30 '' '  let a: [2]i64 = [n, 1]
  let s: []i64 = a[0..<2]
  for v in s { println(takes(v)) }'
val_rejects "an element of a List<i64>" E0012 16:17 '' '  var l = List<i64>{}
  l.append(n)
  println(takes(l[0]))'
val_rejects "a for variable over a List<i64>" E0012 15:30 '' '  var l = List<i64>{}
  for v in l { println(takes(v)) }'
val_rejects "an element through enumerate()" E0012 16:47 '' '  let a: [1]i64 = [n]
  let s: []i64 = a[0..<1]
  for (i, v) in s.enumerate() { println(takes(v)) }'
val_rejects "a string's byte (a u8) for an i8" E0012 15:17 '' '  let s = "abc"
  println(takeb(s[0]))'
val_rejects "p?.v orelse 0 on a P?" E0012 15:17 '' '  let p: P? = P{ v: n }
  println(takes(p?.v orelse 0))'
val_rejects "a pointee" E0012 16:17 '' '  var m = n
  let pm: *i64 = &m
  println(takes(*pm))'
val_rejects "a channel receive" E0012 16:17 '' '  let ch = Channel<i64>(buffer: 1)
  ch <- n
  println(takes(<-ch))'
val_rejects "a for variable over a Channel<i64>" E0012 16:31 '' '  let ch = Channel<i64>(buffer: 1)
  ch.close()
  for v in ch { println(takes(v)) }'
val_rejects "an if-let binding of an i64?" E0012 15:32 '' '  let o: i64? = n
  if let v = o { println(takes(v)) }'
val_rejects "a switch arm's payload binding" E0012 15:41 '' '  let s = Sh.circle(n)
  switch s { circle(r) => println(takes(r))  rect(w, h) => println(w) }'
val_rejects "a call returning i64? unwrapped" E0012 14:17 '' '  println(takes(bigOpt() orelse 0))'
val_rejects "a generic function's result" E0012 14:17 '' '  println(takes(idg(n)))'
val_rejects "a generic method's result on a List element" E0012 15:17 '' '  var l = List<W<i64>>{}
  println(takes(l[0].get()))'
val_rejects "try f()" E0012 11:44 'func viaTry() throws -> i64 { return takes(try big()) }' '  println(1)'
val_rejects "f() catch 0" E0012 14:17 '' '  println(takes(big() catch 0))'
val_rejects "a catch value the result cannot hold" E0044 14:25 'func small() throws -> i32 { return 1 }' '  println(small() catch 5000000000)'
val_rejects "a protocol method's result" E0012 11:43 'func viaSrc(s: Src) -> i64 { return takes(s.val()) }' '  println(1)'
val_rejects "a static method's result" E0012 14:17 'extend P { func mk(x: i64) -> i64 { return x } }' '  println(takes(P.mk(n)))'
val_rejects "a lambda's result" E0012 15:17 '' '  let f = (x: i64) => x
  println(takes(f(n)))'
val_rejects "an if expression" E0012 15:24 '' '  let c = true
  println(takes(if c { n } else { 1 }))'
val_rejects "a switch expression's arm" E0012 15:44 '' '  let k: i32 = 1
  println(takes(switch k { 1 => k  else => n }))'
val_rejects "a binding of switch arms of two types" E0012 15:38 '' '  let k: i32 = 1
  let z = switch k { 1 => k  else => n }'
val_rejects "an optional compared with a constant its payload cannot hold" E0044 15:16 '' '  let o: u8? = 1
  println(o == 300)'
# what stays legal, and prints the right thing in both backends
cat > $SCRATCH/opo_valok.opo <<'PROG'
func takes(x: i32) -> i64 { return i64(x) }
func main() {
  let n: i32 = 7
  var t: i64 = 0
  for i in 0..<n { t = t + takes(i) }
  for i in 0..<3 { t = t + i }
  let o: i32? = 5
  t = t + takes(o orelse 0)
  let a: [2]i32 = [1, 2]
  for v in a { t = t + takes(v) }
  t = t + takes(a[1])
  println(t)
}
PROG
vo=$(./build/opo run $SCRATCH/opo_valok.opo 2>&1 | tr '\n' ' ')
vno=$(./build/opo native $SCRATCH/opo_valok.opo 2>&1 | tr '\n' ' ')
if [ "$vo" = "34 " ] && [ "$vno" = "$vo" ]; then
  printf "  ok    i32 loop variables, unwraps and elements pass as i32 (C and native: 34)\n"
else
  printf "  FAIL  typed-value accept probe: C '%s' native '%s' (want 34)\n" "$vo" "$vno"; status=1
fi
# a string's byte is a u8, and `opt == v` compares the payload (C)
cat > $SCRATCH/opo_valok2.opo <<'PROG'
func byteOf(b: u8) -> i64 { return i64(b) }
func main() {
  let s = "AB"
  var t: i64 = 0
  for b in s { t = t + byteOf(b) }
  t = t + byteOf(s[1])
  let o: i64? = 8080
  println(format("{} {} {}", t, o == 8080, o == 8081))
}
PROG
vo2=$(./build/opo run $SCRATCH/opo_valok2.opo 2>&1 | tr '\n' ' ')
if [ "$vo2" = "197 true false " ]; then
  printf "  ok    C: a string's bytes are u8s, and an optional compares with its payload\n"
else
  printf "  FAIL  C: string-byte / optional-compare probe printed: %s (want 197 true false)\n" "$vo2"; status=1
fi

echo
echo "== an optional compared with a value compares its payload (all backends) =="
# `opt == v` is present-and-equal and `opt != v` absent-or-different (§10).
# C emitted `!(has || !(val == v))` for `!=`, so `o != 8081` was false for a
# present 8080; natively an optional read as a word is its presence flag, so
# `o == 8080` was false and `o == 1` true for every present `o`. Sema rejected
# the comparison (E0011) wherever it could type `opt`, which hid both.
cat > $SCRATCH/opo_optcmp.opo <<'PROG'
func f() -> i64? { return 8080 }
func g() -> i64? { return null }
func neg() -> i32? { return -1 }
func main() {
  let o: i64? = 8080
  let z: i64? = null
  let b: i32? = -1
  let k: i32 = -1
  let u: u8? = 200
  println(format("{} {} {} {} {}", o == 8080, o == 1, o != 8081, o != 8080, z != 8080))
  println(format("{} {} {} {} {}", z == 8080, f() != 1, g() != 1, f() == 8080, g() == 8080))
  println(format("{} {} {}", neg() == k, b != k, u == 200))
}
PROG
ocwant="true false true false true|false true true true false|true false true|"
for drv in run native obj; do
  oco=$(./build/opo $drv $SCRATCH/opo_optcmp.opo 2>&1 | tr '\n' '|' || true)
  if [ "$oco" = "$ocwant" ]; then
    printf "  ok    opo %s: opt == v is present-and-equal, opt != v absent-or-different\n" "$drv"
  else
    printf "  FAIL  opo %s: optional compares printed %s (want %s)\n" "$drv" "$oco" "$ocwant"; status=1
  fi
done

echo
echo "== an error value is error.X, not ErrorSet.X (§10) =="
# `error E { bad }` and `throw E.bad` passed sema, and the C backend emitted
# `E` as an identifier it never declared (a clang error, after `opo check` said
# ok). An error value is spelled `error.bad` (§10); the set's name is E0057.
errset_rejects() {  # $1 = label, $2 = line:col, $3 = program
  printf '%s\n' "$3" > $SCRATCH/opo_errset.opo
  set +e
  ./build/opo check $SCRATCH/opo_errset.opo >$SCRATCH/errset.txt 2>&1; ec=$?
  set -e
  if [ "$ec" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif grep -q "opo_errset.opo:$2: error\[E0057\].*error\.bad" $SCRATCH/errset.txt; then
    printf "  ok    %s is error[E0057] at %s\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected error[E0057] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/errset.txt)"; status=1
  fi
}
errset_rejects "throw E.bad" 3:20 'error E { bad }
func f(n: i64) throws -> i64 {
  if n < 0 { throw E.bad }
  return n
}
func main() { println(f(1) catch 0) }'
errset_rejects "e == E.bad in a catch" 7:34 'error E { bad }
func f(n: i64) throws -> i64 {
  if n < 0 { throw error.bad }
  return n
}
func main() {
  f(-1) catch (e) { println(e == E.bad) }
}'
cat > $SCRATCH/opo_errsetok.opo <<'PROG'
error E { bad }
func f(n: i64) throws -> i64 {
  if n < 0 { throw error.bad }
  return n
}
func main() {
  f(-1) catch (e) { println(e == error.bad) }
}
PROG
eso=$(./build/opo run $SCRATCH/opo_errsetok.opo 2>&1 | tr '\n' ' ')
if [ "$eso" = "true " ]; then
  printf "  ok    C: error.bad is still the error value (prints true)\n"
else
  printf "  FAIL  C: error.bad probe printed: %s\n" "$eso"; status=1
fi

echo
echo "== what a container holds and where a pointer points are one type =="
# A value sema could type only as "a slice", "an optional", "a pointer" was
# never compared with the declared type beyond that: a `[]i64` passed where a
# `[]i32` is declared, an `i64?` where an `i32?` is, a `[1]i64` for a `[1]i32`,
# a `List<i64>` for a `List<i32>`, a `W<i64>` for a `W<i32>` and `&n` for an
# `i32` all compiled, and read the wrong bytes (C printed 705032704; native
# 5000000000 through an `i32`-typed parameter).
CMP_HDR='struct W<T> { v: T }
struct S { o: i32? }
func takes(x: i32) -> i64 { return i64(x) }
func takeo(x: i32?) -> i64 { return i64(x orelse 0) }
func takea(x: [1]i32) -> i64 { return i64(x[0]) }
func takesl(x: []i32) -> i64 { return i64(x[0]) }
func takep(x: *i32) -> i64 { return i64(*x) }
func takel(x: List<i32>) -> i64 { return i64(x[0]) }
func takew(x: W<i32>) -> i64 { return i64(x.v) }'
cmp_rejects() {  # $1 = label, $2 = line:col, $3 = declarations, $4 = body of main
  printf '%s\n%s\nfunc main() {\n  let n: i64 = 5000000000\n%s\n}\n' "$CMP_HDR" "$3" "$4" > $SCRATCH/opo_cmp.opo
  set +e
  ./build/opo check $SCRATCH/opo_cmp.opo >$SCRATCH/cmp.txt 2>&1; cc=$?
  ./build/opo run $SCRATCH/opo_cmp.opo >/dev/null 2>&1; cr=$?
  ./build/opo native $SCRATCH/opo_cmp.opo >/dev/null 2>&1; cn=$?
  set -e
  if [ "$cc" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif ! grep -q "opo_cmp.opo:$2: error\[E0012\]" $SCRATCH/cmp.txt; then
    printf "  FAIL  %s: expected error[E0012] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/cmp.txt)"; status=1
  elif [ "$cr" -eq 0 ] || [ "$cn" -eq 0 ]; then
    printf "  FAIL  %s was accepted by opo run or opo native\n" "$1"; status=1
  else
    printf "  ok    %s is error[E0012] at %s\n" "$1" "$2"
  fi
}
# line 10 is the declarations slot, main's body starts at line 13
cmp_rejects "an i64? for an i32? parameter" 14:17 '' '  let o: i64? = n
  println(takeo(o))'
cmp_rejects "a [1]i64 for a [1]i32 parameter" 14:17 '' '  let a: [1]i64 = [n]
  println(takea(a))'
cmp_rejects "a []i64 for a []i32 parameter" 15:18 '' '  let a: [1]i64 = [n]
  let s: []i64 = a[0..<1]
  println(takesl(s))'
cmp_rejects "a [1]i64 for a []i32 parameter" 14:18 '' '  let a: [1]i64 = [n]
  println(takesl(a))'
cmp_rejects "a *i64 for a *i32 parameter" 14:17 '' '  var m = n
  println(takep(&m))'
cmp_rejects "a pointer for an i32 parameter" 14:17 '' '  var m = n
  println(takes(&m))'
cmp_rejects "a List<i64> for a List<i32> parameter" 14:17 '' '  var l = List<i64>{}
  println(takel(l))'
cmp_rejects "a W<i64> for a W<i32> parameter" 14:17 '' '  let w = W<i64>{ v: n }
  println(takew(w))'
cmp_rejects "a [1]i64 for a [1]i32 binding" 14:7 '' '  let a: [1]i64 = [n]
  let b: [1]i32 = a'
cmp_rejects "an i64? assigned to an i32?" 15:3 '' '  let o: i64? = n
  var p: i32? = null
  p = o'
cmp_rejects "an i64? returned as an i32?" 10:34 'func r(o: i64?) -> i32? { return o }' '  println(1)'
cmp_rejects "an i64? for an i32? field" 14:17 '' '  let o: i64? = n
  let s = S{ o: o }'
# what stays legal: the same types, an array for a slice of its element and a
# `T` for a `T?` (C and native), and `&x` of a `var` for a `*const T` (C)
cat > $SCRATCH/opo_cmpok.opo <<'PROG'
func sum(xs: []i64) -> i64 {
  var t: i64 = 0
  for x in xs { t = t + x }
  return t
}
func main() {
  let a: [3]i64 = [1, 2, 3]
  var m: i64 = 10
  let o: i64? = 5
  let p: i64? = m
  println(sum(a) + sum(a[1..<3]) + (o orelse 0) + (p orelse 0))
}
PROG
cko=$(./build/opo run $SCRATCH/opo_cmpok.opo 2>&1 | tr '\n' ' ')
ckn=$(./build/opo native $SCRATCH/opo_cmpok.opo 2>&1 | tr '\n' ' ')
if [ "$cko" = "26 " ] && [ "$ckn" = "$cko" ]; then
  printf "  ok    an array for a slice of its element and a T for a T? still pass (C and native: 26)\n"
else
  printf "  FAIL  compound accept probe: C '%s' native '%s' (want 26)\n" "$cko" "$ckn"; status=1
fi
printf 'func first(p: *const i64) -> i64 { return *p }\nfunc main() {\n  var m: i64 = 10\n  println(first(&m))\n}\n' > $SCRATCH/opo_cmpok2.opo
cko2=$(./build/opo run $SCRATCH/opo_cmpok2.opo 2>&1 | tr '\n' ' ')
if [ "$cko2" = "10 " ]; then
  printf "  ok    C: &x of an i64 var passes for a *const i64\n"
else
  printf "  FAIL  C: pointer accept probe printed: %s\n" "$cko2"; status=1
fi

echo
echo "== what goes into a List, a Map or a Channel has its element type =="
# `l.append(n)` on a `List<i32>` and `ch <- n` on a `Channel<i32>` with
# `n: i64 = 5000000000` passed sema, and C stored 705032704; a select arm's
# `v = <- ch` binding was never declared, so it passed as anything.
coll_rejects() {  # $1 = label, $2 = error code, $3 = line:col, $4 = body of main
  printf 'profile app\nfunc takes(x: i32) -> i64 { return i64(x) }\nfunc main() {\n  let n: i64 = 5000000000\n%s\n}\n' "$4" > $SCRATCH/opo_coll.opo
  set +e
  ./build/opo check $SCRATCH/opo_coll.opo >$SCRATCH/coll.txt 2>&1; lc=$?
  ./build/opo run $SCRATCH/opo_coll.opo >/dev/null 2>&1; lr=$?
  set -e
  if [ "$lc" -eq 0 ] || [ "$lr" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif grep -q "opo_coll.opo:$3: error\[$2\]" $SCRATCH/coll.txt; then
    printf "  ok    %s is error[%s] at %s\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: expected error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/coll.txt)"; status=1
  fi
}
coll_rejects "an i64 appended to a List<i32>" E0012 6:12 '  var l = List<i32>{}
  l.append(n)'
coll_rejects "a constant a List<u8> cannot hold" E0044 6:12 '  var l = List<u8>{}
  l.append(300)'
coll_rejects "an i64 sent on a Channel<i32>" E0012 6:9 '  let ch = Channel<i32>(buffer: 1)
  ch <- n'
coll_rejects "an i64 key for a Map<string, string>" E0012 6:9 '  var m = Map<string, string>{}
  m.put(n, "v")'
coll_rejects "a select arm's binding" E0012 8:32 '  let ch = Channel<i64>(buffer: 1)
  ch <- n
  select {
    v = <- ch => println(takes(v))
  }'

echo
echo "== a string method's result has the type the runtime returns =="
# `s.toInt()` was untyped, so `takes(s.toInt() catch 0)` for `takes(x: i32)`
# printed 705032704 for "5000000000"; `indexOf` returns an `i64?`.
strm_rejects() {  # $1 = label, $2 = line:col, $3 = body of main
  printf 'func takes(x: i32) -> i64 { return i64(x) }\nfunc main() {\n  let s = "5000000000"\n%s\n}\n' "$3" > $SCRATCH/opo_strm.opo
  set +e
  ./build/opo check $SCRATCH/opo_strm.opo >$SCRATCH/strm.txt 2>&1; sc=$?
  ./build/opo run $SCRATCH/opo_strm.opo >/dev/null 2>&1; sr=$?
  set -e
  if [ "$sc" -eq 0 ] || [ "$sr" -eq 0 ]; then
    printf "  FAIL  %s was accepted\n" "$1"; status=1
  elif grep -q "opo_strm.opo:$2: error\[E0012\]" $SCRATCH/strm.txt; then
    printf "  ok    %s is error[E0012] at %s\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected error[E0012] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/strm.txt)"; status=1
  fi
}
strm_rejects "s.toInt() catch 0 (an i64)" 4:17 '  println(takes(s.toInt() catch 0))'
strm_rejects "s.indexOf(x) orelse 0 (an i64)" 4:17 '  println(takes(s.indexOf("0") orelse 0))'

echo
echo "== a function-typed parameter takes a function or a lambda (C, native, obj) =="
# `apply(f: func(i64) -> i64, …)` emitted `void f`: invalid C, for every caller.
cat > $SCRATCH/opo_fnparam.opo <<'PROG'
struct Op { f: func(i64) -> i64 }
func apply(f: func(i64) -> i64, v: i64) -> i64 { return f(v) }
func dbl(x: i64) -> i64 { return x * 2 }
func pick() -> func(i64) -> i64 { return dbl }
func main() {
  let g = (x: i64) => x + 1
  let h: func(i64) -> i64 = dbl
  let op = Op{ f: dbl }
  println(apply(dbl, 21))
  println(apply(g, 41))
  println(apply(h, 5))
  println(apply(pick(), 4))
  println(apply(op.f, 3))
}
PROG
for b in run native obj; do
  fpo=$(./build/opo $b $SCRATCH/opo_fnparam.opo 2>&1 | tr '\n' ' ')
  if [ "$fpo" = "42 42 10 8 6 " ]; then
    printf "  ok    %s: functions and lambdas pass through func-typed parameters (42 42 10 8 6)\n" "$b"
  else
    printf "  FAIL  %s: func-typed parameter probe printed: %s\n" "$b" "$(echo "$fpo" | cut -c1-200)"; status=1
  fi
done

echo
echo "== extend methods (§9) run in every backend (C, native, obj) =="
# Native never emitted an `extend` block's methods, so calling one failed to
# link (`_P_sum` undefined), and an enum's were E9001 at the call. A struct's
# 25th method was never recorded either, so natively its f64 result was read
# as an integer: `m.half()` printed 5 for 2.5.
nf3() {  # $1 = label, $2 = expected stdout (lines joined by |), $3 = program file
  for b in run native obj; do
    got=$(./build/opo $b "$3" 2>&1 | tr '\n' '|' || true)
    if [ "$got" = "$2" ]; then
      printf "  ok    %s: %s\n" "$b" "$1"
    else
      printf "  FAIL  %s: %s printed %s (want %s)\n" "$b" "$1" "$got" "$2"; status=1
    fi
  done
}
nf_elf() {  # $1 = label, $2 = expected UART output (lines joined by |), $3 = program file
  if ! ./build/opo elf "$3" -o $SCRATCH/nf.elf > $SCRATCH/nf_elf.log 2>&1; then
    printf "  FAIL  elf: %s: %s\n" "$1" "$(tr '\n' ' ' < $SCRATCH/nf_elf.log)"; status=1
  elif command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/nf.elf >$SCRATCH/nf_q.txt 2>&1 &
    nfpid=$!
    sleep 3
    kill "$nfpid" >/dev/null 2>&1; wait "$nfpid" 2>/dev/null
    nfgot=$(grep -v '^qemu-system-aarch64: ' $SCRATCH/nf_q.txt | tr -d '\r' | tr '\n' '|' || true)
    if [ "$nfgot" = "$2" ]; then
      printf "  ok    elf: %s\n" "$1"
    else
      printf "  FAIL  elf: %s printed %s (want %s)\n" "$1" "$nfgot" "$2"; status=1
    fi
  else
    printf "  skip  QEMU not installed — %s not booted\n" "$1"
  fi
}
cat > $SCRATCH/opo_ext.opo <<'PROG'
profile app
struct P {
  x: i64
  y: i64
}
extend P {
  func sum(self) -> i64 { return self.x + self.y }
  func scaled(self, k: i64) -> i64 { return self.sum() * k }
  func bump(self: *P, d: i64) { self.x = self.x + d }
  func avg(self) -> f64 { return f64(self.sum()) / 2.0 }
  func name(self) -> string { return format("P({}, {})", self.x, self.y) }
  func big(self) -> bool { return self.sum() > 10 }
  func zero() -> i64 { return 0 }
  func low(self) -> u8 { return u8(self.x) }
}
enum Color { red, green, blue }
extend Color {
  func code(self) -> i64 {
    return switch self {
      Color.red => 1
      Color.green => 2
      Color.blue => 3
    }
  }
  func next(self) -> Color {
    return switch self {
      Color.red => Color.green
      Color.green => Color.blue
      Color.blue => Color.red
    }
  }
  func label(self) -> string {
    return switch self {
      Color.red => "r"
      Color.green => "g"
      Color.blue => "b"
    }
  }
  func isRed(self) -> bool { return self == Color.red }
  func fromCode(n: i64) -> Color {
    if n == 1 { return Color.red }
    if n == 2 { return Color.green }
    return Color.blue
  }
}
enum Sh { circle(r: f64), sq(s: f64) }
extend Sh {
  func area(self) -> f64 {
    return switch self {
      circle(r) => 3.0 * r * r
      sq(s) => s * s
    }
  }
  func scaled(self, k: f64) -> f64 { return self.area() * k }
}
func paint(c: Color) -> string { return c.next().label() }
func main(ctx: Context) {
  var p = P{ x: 3, y: 4 }
  ctx.io.println(p.sum())
  ctx.io.println(p.scaled(10))
  p.bump(5)
  ctx.io.println(format("{} {} {} {} {}", p.sum(), p.avg(), p.name(), p.big(), P.zero()))
  ctx.io.println(format("{} {}", p.low(), P.scaled(p, 2)))
  let c = Color.green
  ctx.io.println(format("{} {} {} {}", c.code(), c.label(), c.isRed(), c.next().code()))
  let d: Color = Color.fromCode(1)
  ctx.io.println(format("{} {} {}", d.label(), paint(d), Color.fromCode(3).label()))
  ctx.io.println(format("{} {}", Color.blue.code(), Color.code(Color.green)))
  let s = Sh.sq(s: 3.0)
  ctx.io.println(format("{} {}", s.area(), s.scaled(0.5)))
  let k = Sh.circle(r: 1.0)
  ctx.io.println(k.area())
}
PROG
nf3 "extend methods on a struct, a plain enum and a tagged enum" \
  "7|70|12 6 P(8, 4) true 0|8 24|2 g false 3|r g b|3 2|9 4.5|3|" $SCRATCH/opo_ext.opo
# an `extend` of a type another module declares: its methods are this
# program's, the type's own still come from its module
mkdir -p $SCRATCH/extmod
cat > $SCRATCH/extmod/geo.opo <<'PROG'
profile app
pub struct Pt {
  pub x: i64
  pub y: i64
  pub func sum(self) -> i64 { return self.x + self.y }
}
pub enum Dir { north, south }
PROG
cat > $SCRATCH/extmod/main.opo <<'PROG'
profile app
import { Pt, Dir } from geo
extend Pt {
  func prod(self) -> i64 { return self.x * self.y }
}
extend Dir {
  func flip(self) -> Dir {
    return switch self {
      Dir.north => Dir.south
      Dir.south => Dir.north
    }
  }
  func code(self) -> i64 {
    return switch self {
      Dir.north => 1
      Dir.south => 2
    }
  }
}
func main(ctx: Context) {
  let p = Pt{ x: 3, y: 4 }
  ctx.io.println(p.prod() + p.sum())
  let d = Dir.north
  let e = d.flip()
  ctx.io.println(format("{} {}", e.code(), d.flip().flip().code()))
}
PROG
nf3 "extend on an imported struct and enum" "19|2 1|" $SCRATCH/extmod/main.opo
# a struct of 25 methods: the last one's f64 result is a float natively too
{ echo 'profile app'; echo 'struct M {'; echo '  v: i64'
  for i in $(seq 1 24); do echo "  func m$i(self) -> i64 { return self.v + $i }"; done
  echo '  func half(self) -> f64 { return f64(self.v) / 2.0 }'; echo '}'
  echo 'func main(ctx: Context) {'; echo '  let m = M{ v: 5 }'
  echo '  ctx.io.println(format("{} {}", m.half(), m.m24()))'; echo '}'; } > $SCRATCH/opo_m25.opo
nf3 "the 25th method of a struct keeps its f64 result" "2.5 29|" $SCRATCH/opo_m25.opo
# bare metal: an extend method is an ordinary function in the image
cat > $SCRATCH/opo_ext_bare.opo <<'PROG'
profile core
enum Color { red, green }
extend Color {
  func code(self) -> i64 {
    return switch self {
      Color.red => 7
      Color.green => 9
    }
  }
}
struct P {
  x: i64
}
extend P {
  func twice(self) -> i64 { return self.x * 2 }
}
func main() {
  let c = Color.green
  let p = P{ x: 21 }
  println(c.code() + p.twice())
}
PROG
nf_elf "an extend method on an enum and a struct" "51|" $SCRATCH/opo_ext_bare.opo

echo
echo "== F7: a generic call binds its type variables from what sema knows (C, native, obj) =="
# Monomorphization worked out a generic call's type arguments again from the
# syntax alone, and a field, a method's result, an element, a conversion, an
# enum or struct argument, and any argument to a `[]T` or `Wrap<T>` parameter
# bound nothing: the call went to an undeclared `id` in C and an undefined
# `_id` natively. sema writes the binding it checked onto the call.
cat > $SCRATCH/opo_f7.opo <<'PROG'
profile app
struct Wrap<T> {
  v: T
  func get(self) -> T { return self.v }
  func viaGet(self) -> T { return id(self.get()) }
}
struct Num<T> {
  v: T
  func twice(self) -> T { return add2(self.v, self.v) }
  func conv(self) -> i64 { return id(i64(self.v)) }
}
struct P {
  x: i64
  y: i64
  func gx(self) -> i64 { return self.x }
}
enum Color { red, green, blue }
func add2<T>(a: T, b: T) -> T { return a + b }
func id<T>(x: T) -> T { return x }
func unwrap<T>(b: Wrap<T>) -> T { return b.v }
func second<T>(xs: []T) -> T { return xs[1] }
func count<T>(xs: []T) -> i64 { return xs.len }
func pick<T>(c: bool, a: T, b: T) -> T {
  if c { return a }
  return b
}
func outer<T>(x: T) -> T { return id(id(x)) }
func zero<T>() -> T { return 0 }
func main(ctx: Context) {
  let p = P{ x: 3, y: 4 }
  ctx.io.println(format("{} {}", id(p.x) + id(p.y), id(p.gx())))
  let xs = [7, 8, 9]
  let ys: []i64 = [4, 5, 6]
  ctx.io.println(format("{} {} {} {}", id(xs[1]), second(xs), second(ys), second(xs[1..<3])))
  ctx.io.println(format("{} {}", id(i32(7)), pick(false, u8(3), u8(250))))
  ctx.io.println(format("{} {}", id(Color.green) == Color.green, id(Color.blue) == Color.red))
  let names = ["a", "bb", "ccc"]
  ctx.io.println(format("{} {}", second(names), count(names)))
  let b = Wrap<i64>{ v: 21 }
  let s = Wrap<string>{ v: "hi" }
  let f = Wrap<f64>{ v: 1.25 }
  ctx.io.println(format("{} {} {}", unwrap(b), unwrap(s), unwrap(f)))
  let nb = Num<i64>{ v: 21 }
  let nf = Num<f64>{ v: 1.25 }
  ctx.io.println(format("{} {} {}", nb.twice(), b.viaGet(), nb.conv()))
  ctx.io.println(format("{} {}", nf.twice(), nf.conv()))
  ctx.io.println(format("{} {} {}", outer(u8(9)), zero<i64>(), zero<f64>()))
}
PROG
nf3 "generic calls on fields, methods, elements, conversions, enums, slices, Wrap<T>" \
  "7 3|8 8 5 9|7 250|true false|bb 3|21 hi 1.25|42 21 21|2.5 1|9 0 0|" $SCRATCH/opo_f7.opo
# a struct argument, and an array literal for a `[]T`: C runs both; natively a
# struct result and an array literal argument are E9001, not a link error
cat > $SCRATCH/opo_f7b.opo <<'PROG'
profile app
struct P {
  x: i64
}
func id<T>(x: T) -> T { return x }
func second<T>(xs: []T) -> T { return xs[1] }
func main(ctx: Context) {
  let p = P{ x: 3 }
  let q = id(p)
  ctx.io.println(q.x)
  ctx.io.println(second([1, 2.5]))
}
PROG
f7b=$(./build/opo run $SCRATCH/opo_f7b.opo 2>&1 | tr '\n' '|' || true)
if [ "$f7b" = "3|2.5|" ]; then
  printf "  ok    C: id(p) of a struct, and second([1, 2.5]) of a literal (3, 2.5)\n"
else
  printf "  FAIL  C: struct/literal generic arguments printed %s\n" "$f7b"; status=1
fi
fdef_native_loud "a generic call on a struct and on an array literal" "3|2.5|" $SCRATCH/opo_f7b.opo
# a type variable no argument decides is written by the caller (§13 infers
# from the arguments only); it went to clang as a call to an undeclared `zero`
f7_rejects() {  # $1 = label, $2 = code, $3 = line:col, $4 = message fragment, $5 = body of main
  printf 'func id<T>(x: T) -> T { return x }\nfunc zero<T>() -> T { return 0 }\nfunc main() {\n%s\n}\n' "$5" > $SCRATCH/opo_f7r.opo
  for b in check run native; do
    if ./build/opo $b $SCRATCH/opo_f7r.opo > $SCRATCH/f7r.txt 2>&1; then
      printf "  FAIL  %s: %s was accepted\n" "$b" "$1"; status=1
    elif grep -q "opo_f7r.opo:$3: error\[$2\]: .*$4" $SCRATCH/f7r.txt; then
      printf "  ok    %s: %s is %s at %s\n" "$b" "$1" "$2" "$3"
    else
      printf "  FAIL  %s: %s: %s\n" "$b" "$1" "$(tr '\n' ' ' < $SCRATCH/f7r.txt)"; status=1
    fi
  done
}
f7_rejects "zero() with nothing to bind T" E0075 4:16 'no argument of this call decides `T` of `zero`: write it, as in `zero<i64>(…)`' '  let v: i64 = zero()
  println(v)'
f7_rejects "id(xs) with T an array" E9001 5:11 '`T` of `id` stands for an array here' '  let xs = [1, 2]
  println(id(xs).len)'
f7_rejects "id(o) with T an optional" E9001 5:11 '`T` of `id` stands for an optional here' '  let o: i64? = 3
  println(id(o) orelse 0)'
# type arguments written on a call are its binding, so the arguments are
# checked against them: `id<i32>(big)` printed 705032704 once it ran
f7_rejects "id<i32>(big) of an i64" E0012 5:19 'parameter `x` of `id` is `i32`, but this value is `i64`' '  let big: i64 = 5000000000
  println(id<i32>(big))'
f7_rejects "id<u8>(300)" E0044 4:18 '300 does not fit in `u8`' '  println(id<u8>(300))'
f7_rejects "id<i64, i64>(3)" E0013 4:11 '`id` takes 1 type argument, but this call writes 2' '  println(id<i64, i64>(3))'

echo
echo "== && and || print true or false natively (C, native, obj) =="
# Natively a bool made by `&&` or `||` printed 1 or 0 where C prints true or
# false: println(x > 0 && x < 5) printed 1.
cat > $SCRATCH/opo_andor.opo <<'PROG'
profile app
func main(ctx: Context) {
  let x = 3
  ctx.io.println(x > 0 && x < 5)
  let b = x > 5 || x < 0
  ctx.io.println(b)
  ctx.io.println(format("{} {}", x > 0 && x < 2, !(x > 5) || b))
}
PROG
nf3 "&& and || print as bools" "true|false|false true|" $SCRATCH/opo_andor.opo

echo
echo "== lambdas and function values run natively, as in C (C, native, obj) =="
# Native had no lambdas: `let f = (x) => …` was E9001, and so was any call
# through a `func(A) -> R` parameter. A lambda is now a function of its own,
# and what it captures (an integer or bool local, as C allows) is copied when
# it is made and passed ahead of the arguments; a function value is a code
# address called with `blr`.
cat > $SCRATCH/opo_lam.opo <<'PROG'
profile app
func apply(f: func(i64) -> i64, v: i64) -> i64 { return f(v) }
func dbl(x: i64) -> i64 { return x * 2 }
func pick() -> func(i64) -> i64 { return dbl }
struct Op { f: func(i64) -> i64 }
struct P {
  x: i64
  y: i64
}
enum Color { red, green }
func main(ctx: Context) {
  let inc = (x: i64) => x + 1
  let half = (x: f64) => x / 2.0
  let big = (x: i64) => x > 10
  let shout = (s: string) => format("{}!", s)
  let k = 7
  let flag = true
  let addk = (x: i64) => x + k
  let both = (x: i64) => flag && x > 0
  let same = (x: i64) => flag
  let h: func(i64) -> i64 = dbl
  let op = Op{ f: dbl }
  ctx.io.println(format("{} {} {} {}", inc(4), half(5.0), big(11), shout("hey")))
  ctx.io.println(format("{} {} {}", addk(3), both(1), same(0)))
  ctx.io.println(format("{} {} {} {} {}", apply(dbl, 21), apply(inc, 41), apply(h, 5), apply(pick(), 4), apply(op.f, 3)))
  var n = 1
  let addn = (x: i64) => x + n
  n = 100
  ctx.io.println(format("{} {}", addn(0), n))
  let typed: func(i64) -> i64 = (x) => x * 3
  ctx.io.println(typed(14))
  let base = 100
  if true {
    let f = (v: i64) => v + base
    ctx.io.println(f(1))
  }
  if true {
    let f = (v: i64) => v * 2
    ctx.io.println(f(21))
  }
  for i in 0..<3 {
    let g = (x: i64) => x * 10 + i
    ctx.io.println(g(i))
  }
  let px = (p: P) => p.x * p.y
  let pp = P{ x: 6, y: 7 }
  ctx.io.println(px(pp))
  let mix = (a: i64, b: f64, c: i64) => f64(a + c) * b
  let col = (x: i64) => Color.green
  ctx.io.println(format("{} {}", mix(1, 0.5, 2), col(1) == Color.green))
}
PROG
nf3 "lambdas, captures, function values and func-typed parameters" \
  "5 2.5 true hey!|10 true true|42 42 10 8 6|1 100|42|101|42|0|11|22|42|1.5 true|" $SCRATCH/opo_lam.opo
# a string a lambda makes is handed over and freed, as a function's is
cat > $SCRATCH/opo_lam_arc.opo <<'PROG'
profile app
func work() -> string {
  let greet = (s: string, n: i64) => format("{}#{}", s, n)
  let msg = greet("hi", 3)
  let two = greet(format("{}{}", "a", "b"), 4)
  let id = (s: string) => s
  let kept = id(msg)
  let shout = (s: string) => format("{}!", s)
  var acc = ""
  for i in 0..<3 {
    acc = shout(acc)
  }
  return format("{} {} {} {} {}", msg, two, kept, id("same"), acc)
}
func show() -> i64 {
  let s = work()
  return s.len
}
func main(ctx: Context) {
  ctx.io.println(show())
  ctx.io.println(strLive())
}
PROG
nf3 "a lambda's string results are freed" "23|0|" $SCRATCH/opo_lam_arc.opo
# a lambda or function value has its result's type: a captured bool printed 1
# in C, and a `u8` result added past 255 without a trap (C only; native has
# them from the first)
lam_trap() {  # $1 = label, $2 = line:col, $3 = program
  printf '%s\n' "$3" > $SCRATCH/opo_lamtrap.opo
  for b in run native; do
    set +e
    ./build/opo $b $SCRATCH/opo_lamtrap.opo > $SCRATCH/lamtrap.out 2> $SCRATCH/lamtrap.err
    lrc=$?
    set -e
    if [ "$lrc" != "0" ] && [ ! -s $SCRATCH/lamtrap.out ] && \
       grep -q "^opossum: integer overflow in \`+\` on u8 at $SCRATCH/opo_lamtrap.opo:$2" $SCRATCH/lamtrap.err; then
      printf "  ok    %s: %s traps (u8 overflow at %s)\n" "$b" "$1" "$2"
    else
      printf "  FAIL  %s: %s: rc %s, out %s, err %s\n" "$b" "$1" "$lrc" "$(tr '\n' ' ' < $SCRATCH/lamtrap.out)" "$(tr '\n' ' ' < $SCRATCH/lamtrap.err)"; status=1
    fi
  done
}
lam_trap "a lambda's captured u8, plus 100" 4:16 'func main() {
  let n: u8 = 200
  let f = (x: i64) => n
  println(f(1) + 100)
}'
lam_trap "a lambda's u8 result, plus 100" 4:13 'func main() {
  let f = (x: u8) => x
  let y = f(200)
  println(y + 100)
}'
lam_trap "a func(u8) -> u8 parameter's result, plus 100" 1:46 'func use(k: func(u8) -> u8) { println(k(200) + 100) }
func small(x: u8) -> u8 { return x }
func main() { use(small) }'
# what C cannot hoist is E9001 in both backends: it was a crash (a capturing
# lambda passed as a function value), or invalid C
lam_rejects() {  # $1 = label, $2 = C line:col, $3 = native line:col, $4 = program
  printf '%s\n' "$4" > $SCRATCH/opo_lamrej.opo
  for b in run native; do
    want=$2; [ "$b" = "native" ] && want=$3
    if ./build/opo $b $SCRATCH/opo_lamrej.opo > $SCRATCH/lamrej.txt 2>&1; then
      printf "  FAIL  %s: %s was accepted\n" "$b" "$1"; status=1
    elif grep -q "opo_lamrej.opo:$want: error\[E9001\]" $SCRATCH/lamrej.txt && \
         ! grep -q "error:.*opo_gen\|Undefined symbols" $SCRATCH/lamrej.txt; then
      printf "  ok    %s: %s is E9001 at %s\n" "$b" "$1" "$want"
    else
      printf "  FAIL  %s: %s: %s\n" "$b" "$1" "$(tr '\n' ' ' < $SCRATCH/lamrej.txt | cut -c1-300)"; status=1
    fi
  done
}
lam_rejects "a capturing lambda passed as a function value" 5:17 5:17 'func apply(f: func(i64) -> i64, v: i64) -> i64 { return f(v) }
func main() {
  let k = 3
  let f = (x: i64) => x + k
  println(apply(f, 1))
}'
lam_rejects "a capturing lambda copied into another local" 4:11 4:11 'func main() {
  let k = 3
  let f = (x: i64) => x + k
  let g = f
  println(g(1))
}'
lam_rejects "a lambda capturing an f64" 3:7 3:7 'func main() {
  let r = 2.5
  let f = (x: f64) => x * r
  println(f(2.0))
}'
lam_rejects "a lambda capturing a string" 3:7 3:7 'func main() {
  let s = "hi"
  let f = (x: i64) => s
  println(f(0))
}'
lam_rejects "a lambda capturing an optional" 3:7 3:7 'func main() {
  let o: i64? = 4
  let f = (x: i64) => o
  println(f(1) orelse 0)
}'
lam_rejects "a lambda capturing a pointer" 4:7 4:7 'func main() {
  var x: i64 = 5
  let p = &x
  let f = (k: i64) => *p + k
  println(f(1))
}'
lam_rejects "a lambda with a block body" 2:23 2:11 'func main() {
  let f = (x: i64) => {
    return x + 1
  }
  println(f(1))
}'
lam_rejects "a lambda that reads self" 4:13 4:34 'struct P {
  x: i64
  func m(self) -> i64 {
    let f = (k: i64) => k + self.x
    return f(1)
  }
}
func main() {
  let p = P{ x: 2 }
  println(p.m())
}'
lam_rejects "a lambda that calls another lambda" 3:11 3:23 'func main() {
  let f = (x: i64) => x + 1
  let g = (x: i64) => f(x) * 2
  println(g(1))
}'
lam_rejects "a function assigned to a capturing lambda's local" 6:3 6:3 'func dbl(x: i64) -> i64 { return x * 2 }
func main() {
  let k = 1
  var f = (x: i64) => x + k
  println(f(5))
  f = dbl
  println(f(5))
}'
# a lambda's result travels as a scalar: one that returns a struct, an
# optional or a slice was invalid C (`returning 'P' from a function with
# incompatible result type 'long long'`)
lam_rejects "a lambda returning its struct parameter" 5:11 5:11 'struct P {
  x: i64
}
func main() {
  let f = (p: P) => p
  let q = P{ x: 3 }
  println(f(q).x)
}'
lam_rejects "a lambda returning its optional parameter" 2:11 2:11 'func main() {
  let f = (o: i64?) => o
  println(f(3) orelse 0)
}'
lam_rejects "a lambda returning its slice parameter" 3:11 3:11 'func main() {
  let xs = [1, 2]
  let f = (s: []i64) => s
  println(f(xs).len)
}'
# a lambda local without captures holds a code address, which can change
printf 'profile app\nfunc dbl(x: i64) -> i64 { return x * 2 }\nfunc main(ctx: Context) {\n  var f = (x: i64) => x + 1\n  ctx.io.println(f(5))\n  f = dbl\n  ctx.io.println(f(5))\n}\n' \
  > $SCRATCH/opo_lam_re.opo
nf3 "a lambda local given another function" "6|10|" $SCRATCH/opo_lam_re.opo
# bare metal: a lambda, a capture and a call through a function value (blr)
cat > $SCRATCH/opo_lam_bare.opo <<'PROG'
profile core
func apply(f: func(i64) -> i64, v: i64) -> i64 { return f(v) }
func dbl(x: i64) -> i64 { return x * 2 }
func main() {
  let k = 5
  let addk = (x: i64) => x + k
  let inc = (x: i64) => x + 1
  println(addk(10))
  println(apply(inc, apply(dbl, 20)))
}
PROG
nf_elf "a lambda, a capture and a call through a function value" "15|41|" $SCRATCH/opo_lam_bare.opo

echo
echo "== comp if, folded constants and reflection run natively (C, native, obj) =="
# lib/comptime.opo was E9001 natively: a constant a `comp if` branch declares
# (CACHE_LINE) was never selected, and sizeOf, fieldCount and typeName had no
# lowering. The native backend now keeps the branch C keeps, folds an untyped
# constant with the compile-time interpreter, and lowers the intrinsics with
# C's layout.
nf3 "lib/comptime.opo" "KB=1024 AREA=64 CACHE_LINE=64 SUMSQ=55|Vec3: 12 bytes, 3 fields, name=Vec3|" \
  ../examples/lib/comptime.opo
cat > $SCRATCH/opo_refl.opo <<'PROG'
profile app
struct A {
  b: u8
  x: i64
  c: bool
}
struct B {
  a: A
  f: f32
  s: string
  arr: [3]u16
  p: *A
}
struct E {
  k: u8
  j: u16
}
enum Color { red, green }
const DEBUG = true
const N = comp 3 * 7
comp if target.arch == .aarch64 {
  const WIDE = 8
  const ARM = true
} else {
  const WIDE = 4
  const ARM = false
}
func main(ctx: Context) {
  ctx.io.println(format("{} {} {} {}", sizeOf(A), alignOf(A), sizeOf(B), alignOf(B)))
  ctx.io.println(format("{} {} {} {} {}", sizeOf(E), sizeOf(i8), sizeOf(char), sizeOf(string), alignOf(u16)))
  ctx.io.println(format("{} {} {} {}", fieldCount(A), fieldCount(B), fieldCount(Color), fieldCount(i64)))
  ctx.io.println(format("{} {} {}", typeName(A), typeName(i64), typeName(Color)))
  ctx.io.println(format("{} {} {} {}", DEBUG, N, WIDE, ARM))
  ctx.io.println(ARM)
  ctx.io.println(WIDE * 2)
  let t = typeName(B)
  ctx.io.println(t)
}
PROG
nf3 "sizeOf/alignOf with C's padding, fieldCount, typeName, comp-if constants" \
  "24 8 56 8|4 1 4 8 2|3 5 0 0|A i64 Color|true 21 8 true|true|16|B|" $SCRATCH/opo_refl.opo
# sizeOf of a type whose C layout this backend does not compute is E9001: a
# tagged union, and a struct of more fields than its table holds (256, as
# C's), which is refused where its 257th field is. One of 33 fields, past
# the old table of 32, has C's size: 33 u8s are 33 bytes.
printf 'profile app\nenum Sh { circle(r: f64), sq(s: f64) }\nfunc main(ctx: Context) {\n  ctx.io.println(sizeOf(Sh))\n}\n' > $SCRATCH/opo_refl2.opo
{ echo 'profile app'; echo 'struct W {'; for i in $(seq 1 33); do echo "  f$i: u8"; done; echo '}'
  echo 'func main(ctx: Context) {'; echo '  ctx.io.println(sizeOf(W))'; echo '}'; } > $SCRATCH/opo_refl3.opo
nd_runs "sizeOf of a struct of 33 fields is C's" "33|" $SCRATCH/opo_refl3.opo run native obj
{ echo 'profile app'; echo 'struct W {'; for i in $(seq 1 300); do echo "  f$i: u8"; done; echo '}'
  echo 'func main(ctx: Context) {'; echo '  ctx.io.println(sizeOf(W))'; echo '}'; } > $SCRATCH/opo_refl4.opo
for rf in "opo_refl2:4:25:a tagged union" "opo_refl4:259:3:a struct of 300 fields"; do
  rp=${rf%%:*}; rl=$(echo "$rf" | cut -d: -f2-3); rw=${rf##*:}
  if ./build/opo native $SCRATCH/$rp.opo > $SCRATCH/refl2.txt 2>&1; then
    printf "  FAIL  native: sizeOf of %s was accepted: %s\n" "$rw" "$(tr '\n' ' ' < $SCRATCH/refl2.txt)"; status=1
  elif grep -q "$rp.opo:$rl: error\[E9001\]" $SCRATCH/refl2.txt; then
    printf "  ok    native: sizeOf of %s is E9001 at %s, not a guessed size\n" "$rw" "$rl"
  else
    printf "  FAIL  native: sizeOf of %s: %s\n" "$rw" "$(tr '\n' ' ' < $SCRATCH/refl2.txt)"; status=1
  fi
done
cat > $SCRATCH/opo_refl_bare.opo <<'PROG'
profile core
struct A {
  b: u8
  x: i64
}
comp if target.arch == .aarch64 {
  const WIDE = 8
} else {
  const WIDE = 4
}
func main() {
  println(sizeOf(A))
  println(fieldCount(A))
  println(WIDE)
  println(typeName(A))
}
PROG
nf_elf "sizeOf, fieldCount, typeName and a comp-if constant" "16|2|8|A|" $SCRATCH/opo_refl_bare.opo

echo
echo "== a payload binding that shadows a local has its own type =="
# A switch arm's payload names were never declared, so `sq(r) => …` read an
# outer `r: i64` instead: `let y = r * 1.5` in the arm was a false E0045.
cat > $SCRATCH/opo_shadowpay.opo <<'PROG'
enum Sh { circle(i64), sq(f64) }
func main() {
  let r: i64 = 1
  let s = Sh.sq(3.0)
  switch s {
    circle(q) => println(q)
    sq(r) => {
      let y = r * 1.5
      println(y)
    }
  }
}
PROG
spo=$(./build/opo run $SCRATCH/opo_shadowpay.opo 2>&1 | tr '\n' ' ')
if [ "$spo" = "4.5 " ]; then
  printf "  ok    C: an arm's payload r is the payload's f64, not the outer i64 r (4.5)\n"
else
  printf "  FAIL  C: shadowing payload binding printed: %s\n" "$spo"; status=1
fi

echo
echo "== a length is an i64 (F39) =="
# `.len` was untyped, so it adapted to whatever it was handed: `takes8(a.len)`
# on a `[200]i64` printed -56 in both backends. A length is an `i64`, as Go's
# `len` is an `int`; a struct's own `len` field keeps its declared type.
len_rejects() {  # $1 = label, $2 = code, $3 = line:col, $4 = a line of main
  printf 'profile app\nstruct S { len: i8 }\nfunc takes8(x: i8) -> i8 { return x }\nfunc main(ctx: Context) {\n  var a: [200]i64\n  let sl: []i64 = a[0..<200]\n  var xs = List<i64>{}\n  let s = "hello"\n  var m = Map<string, i64>{}\n  let st = S{ len: 3 }\n  ctx.io.println(takes8(st.len) + i8(sl.len - 199))\n%s\n}\n' "$4" > $SCRATCH/opo_len.opo
  set +e
  ./build/opo check $SCRATCH/opo_len.opo >$SCRATCH/len.txt 2>&1; lc=$?
  ./build/opo run $SCRATCH/opo_len.opo >$SCRATCH/len_r.txt 2>&1; lr=$?
  ./build/opo native $SCRATCH/opo_len.opo >$SCRATCH/len_n.txt 2>&1; ln=$?
  set -e
  if [ "$lc" -eq 0 ] || [ "$lr" -eq 0 ] || [ "$ln" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$lc" "$lr" "$ln"; status=1
  elif grep -q "opo_len.opo:$3: error\[$2\]" $SCRATCH/len.txt && grep -q ': 1 error(s)' $SCRATCH/len.txt &&
       grep -q "opo_len.opo:$3: error\[$2\]" $SCRATCH/len_r.txt &&
       grep -q "opo_len.opo:$3: error\[$2\]" $SCRATCH/len_n.txt; then
    printf "  ok    %s is error[%s] at %s, in both backends\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: expected only error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/len.txt)"; status=1
  fi
}
len_rejects "an array's .len handed to an i8" E0012 12:25 '  ctx.io.println(takes8(a.len))'
len_rejects "a slice's .len handed to an i8" E0012 12:25 '  ctx.io.println(takes8(sl.len))'
len_rejects "a List's .len handed to an i8" E0012 12:25 '  ctx.io.println(takes8(xs.len))'
len_rejects "a string's .len handed to an i8" E0012 12:25 '  ctx.io.println(takes8(s.len))'
len_rejects "a Map's .len handed to an i8" E0012 12:25 '  ctx.io.println(takes8(m.len))'
len_rejects "a sub-slice's .len handed to an i8" E0012 12:25 '  ctx.io.println(takes8(a[1..<3].len))'
len_rejects "a let: usize of a .len" E0012 12:7 '  let n: usize = xs.len'
len_rejects "an i32 index compared with a .len" E0011 13:11 '  var i: i32 = 0
  while i < s.len { i += 1 }'
len_rejects "a .len appended to a List<i32>" E0012 13:13 '  var ys = List<i32>{}
  ys.append(s.len)'

echo
echo "== an enumerate() index is an i64 (F40) =="
# The index of `for (i, v) in a.enumerate()` was untyped, so over a `[200]i64`
# `takes8(i)` printed -57 for 199 (C; native refuses the loop). It counts as a
# length does: an `i64`.
enum_idx_rejects() {  # $1 = label, $2 = code, $3 = line:col, $4 = lines of the loop body
  printf 'profile app\nfunc takes8(x: i8) -> i8 { return x }\nfunc main(ctx: Context) {\n  var a: [200]i64\n  let words: []string = ["a", "b"]\n  for (i, v) in a.enumerate() {\n    if i + 1 == a.len { ctx.io.println(i8(i - 199) + takes8(i8(v)) + i8(words.len)) }\n%s\n  }\n}\n' "$4" > $SCRATCH/opo_eix.opo
  set +e
  ./build/opo check $SCRATCH/opo_eix.opo >$SCRATCH/eix.txt 2>&1; ec=$?
  ./build/opo run $SCRATCH/opo_eix.opo >$SCRATCH/eix_r.txt 2>&1; er=$?
  ./build/opo native $SCRATCH/opo_eix.opo >$SCRATCH/eix_n.txt 2>&1; en=$?
  set -e
  if [ "$ec" -eq 0 ] || [ "$er" -eq 0 ] || [ "$en" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$ec" "$er" "$en"; status=1
  elif grep -q "opo_eix.opo:$3: error\[$2\]" $SCRATCH/eix.txt && grep -q ': 1 error(s)' $SCRATCH/eix.txt &&
       grep -q "opo_eix.opo:$3: error\[$2\]" $SCRATCH/eix_r.txt &&
       grep -q "opo_eix.opo:$3: error\[$2\]" $SCRATCH/eix_n.txt; then
    printf "  ok    %s is error[%s] at %s, in both backends\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: expected only error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/eix.txt)"; status=1
  fi
}
enum_idx_rejects "an array's enumerate index handed to an i8" E0012 8:27 '    ctx.io.println(takes8(i))'
enum_idx_rejects "a let: i32 of an enumerate index" E0012 8:9 '    let k: i32 = i'
enum_idx_rejects "an enumerate index compared with an i32" E0011 9:10 '    let n: i32 = 5
    if i == n { ctx.io.println(n) }'
enum_idx_rejects "a slice's enumerate index handed to an i8" E0012 8:61 '    for (j, w) in words.enumerate() { ctx.io.println(takes8(j)) }'
echo
echo "== an enum value is its enum's type, not a number (F41) =="
# `Color.blue` was untyped, so with `func takes(x: i64) -> i64 { return x * 10 }`
# `takes(Color.blue)` printed 20 in both backends, and `c == 2`, `Color.blue + 1`,
# `i64(Color.blue)` and `switch n { Color.blue => … }` over an `i64` all read the
# backing integer. An enum value is a `Color`: handing it where a number is
# declared is E0012, and comparing or computing with it as one is E0011. §9 gives
# no conversion to the backing integer, so `i64(Color.blue)` is E0012 too.
enum_rejects() {  # $1 = label, $2 = code, $3 = line:col, $4 = lines of main
  printf 'profile app\nenum Color { red, green, blue }\nenum Level { low, high }\nenum Shape { circle(f64), point }\nstruct S { n: i64 }\nfunc takes(x: i64) -> i64 { return x * 10 }\nfunc takesf(x: f64) -> f64 { return x }\nfunc main(ctx: Context) {\n  let c = Color.blue\n  var xs = List<i64>{}\n  if c == Color.blue && xs.len == 0 && Level.low != Level.high { ctx.io.println(format("{} {}", c, Level.high)) }\n%s\n}\n' "$4" > $SCRATCH/opo_enty.opo
  set +e
  ./build/opo check $SCRATCH/opo_enty.opo >$SCRATCH/enty.txt 2>&1; nc=$?
  ./build/opo run $SCRATCH/opo_enty.opo >$SCRATCH/enty_r.txt 2>&1; nr=$?
  ./build/opo native $SCRATCH/opo_enty.opo >$SCRATCH/enty_n.txt 2>&1; nn=$?
  set -e
  if [ "$nc" -eq 0 ] || [ "$nr" -eq 0 ] || [ "$nn" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$nc" "$nr" "$nn"; status=1
  elif grep -q "opo_enty.opo:$3: error\[$2\]" $SCRATCH/enty.txt && grep -q ': 1 error(s)' $SCRATCH/enty.txt &&
       grep -q "opo_enty.opo:$3: error\[$2\]" $SCRATCH/enty_r.txt &&
       grep -q "opo_enty.opo:$3: error\[$2\]" $SCRATCH/enty_n.txt; then
    printf "  ok    %s is error[%s] at %s, in both backends\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: expected only error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/enty.txt)"; status=1
  fi
}
enum_rejects "an enum case handed to an i64 parameter" E0012 12:24 '  ctx.io.println(takes(Color.blue))'
enum_rejects "an enum binding handed to an i64 parameter" E0012 12:24 '  ctx.io.println(takes(c))'
enum_rejects "an enum case appended to a List<i64>" E0012 12:13 '  xs.append(Color.blue)'
enum_rejects "an enum case in an i64 struct field" E0012 12:17 '  let s = S{ n: Color.blue }'
enum_rejects "a let: i64 of an enum value" E0012 12:7 '  let k: i64 = c'
enum_rejects "an enum value assigned to an i64" E0012 13:3 '  var m: i64 = 0
  m = Color.green'
enum_rejects "a tagged case handed to an f64 parameter" E0012 12:25 '  ctx.io.println(takesf(Shape.circle(2.0)))'
enum_rejects "i64(Color.blue), a conversion §9 does not give" E0012 12:22 '  ctx.io.println(i64(Color.blue))'
enum_rejects "an enum value compared with an integer" E0011 12:20 '  ctx.io.println(c == 2)'
enum_rejects "a case of another enum compared with it" E0011 12:20 '  ctx.io.println(c == Level.high)'
enum_rejects "arithmetic on an enum case" E0011 12:29 '  ctx.io.println(Color.blue + 1)'
enum_rejects "an enum case as a pattern of an i64 switch" E0011 13:29 '  let n: i64 = 2
  ctx.io.println(switch n { Color.blue => "b"  else => "x" })'
enum_rejects "an integer pattern of an enum switch" E0011 12:29 '  ctx.io.println(switch c { 2 => "b"  else => "x" })'
enum_rejects "an enum case as an if condition" E0009 12:12 '  if Color.red { ctx.io.println(1) }'

echo
echo "== a string index is an i64? (F39) =="
# `indexOf`/`lastIndexOf` returned a `usize?`, so C trapped on `(s.indexOf("a")
# orelse 0) - 1`, and `let k: i64 = s.lastIndexOf("c") orelse 0` and `orelse -1`
# were errors. An index is an `i64`, as a length is. (Native has neither method.)
printf 'profile app\nfunc main(ctx: Context) {\n  let s = "abcabc"\n  let d = (s.indexOf("a") orelse 0) - 1\n  let k: i64 = s.lastIndexOf("c") orelse 0\n  let m = s.indexOf("z") orelse -1\n  ctx.io.println(format("{} {} {}", d, k, m))\n}\n' > $SCRATCH/opo_sidx.opo
sidx=$(./build/opo run $SCRATCH/opo_sidx.opo 2>&1) || true
if [ "$sidx" = "-1 5 -1" ]; then
  printf "  ok    C: indexOf/lastIndexOf are i64? (an index minus one, -1 for none: -1 5 -1)\n"
else
  printf "  FAIL  C: string indexes gave '%s', want '-1 5 -1'\n" "$(printf '%s' "$sidx" | tr '\n' ' ')"; status=1
fi

echo
echo "== an index is an integer =="
# `xs[Color.blue]` read the element at the enum's backing integer, `xs[true]` the
# one at 1 and `xs[1.0]` the one at 1, with no diagnostic, in both backends (F41's
# hole, and its bool and float cousins). An index, or a bound of a sub-slice, is
# an integer: anything else is E0012, a float literal E0045.
idx_rejects() {  # $1 = label, $2 = code, $3 = line:col, $4 = a line of main
  printf 'profile app\nenum Color { red, green, blue }\nfunc main(ctx: Context) {\n  let xs: []i64 = [10, 20, 30]\n  var ys = List<i64>{}\n  ys.append(5)\n  let s = "abc"\n  let k: u8 = 1\n  ctx.io.println(xs[k] + ys[0] + i64(s[k]) + xs[1..<k].len)\n%s\n}\n' "$4" > $SCRATCH/opo_ixt.opo
  set +e
  ./build/opo check $SCRATCH/opo_ixt.opo >$SCRATCH/ixt.txt 2>&1; xc=$?
  ./build/opo run $SCRATCH/opo_ixt.opo >$SCRATCH/ixt_r.txt 2>&1; xr=$?
  ./build/opo native $SCRATCH/opo_ixt.opo >$SCRATCH/ixt_n.txt 2>&1; xn=$?
  set -e
  if [ "$xc" -eq 0 ] || [ "$xr" -eq 0 ] || [ "$xn" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$xc" "$xr" "$xn"; status=1
  elif grep -q "opo_ixt.opo:$3: error\[$2\]" $SCRATCH/ixt.txt && grep -q ': 1 error(s)' $SCRATCH/ixt.txt &&
       grep -q "opo_ixt.opo:$3: error\[$2\]" $SCRATCH/ixt_r.txt &&
       grep -q "opo_ixt.opo:$3: error\[$2\]" $SCRATCH/ixt_n.txt; then
    printf "  ok    %s is error[%s] at %s, in both backends\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: expected only error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/ixt.txt)"; status=1
  fi
}
idx_rejects "a slice indexed by an enum case" E0012 10:21 '  ctx.io.println(xs[Color.blue])'
idx_rejects "a slice indexed by a bool" E0012 10:21 '  ctx.io.println(xs[true])'
idx_rejects "a List indexed by an enum case" E0012 10:21 '  ctx.io.println(ys[Color.red])'
idx_rejects "a string indexed by an enum case" E0012 10:20 '  ctx.io.println(s[Color.red])'
idx_rejects "a slice indexed by a float literal" E0045 10:21 '  ctx.io.println(xs[1.0])'
idx_rejects "a sub-slice bounded by an enum case" E0012 10:25 '  ctx.io.println(xs[0..<Color.blue].len)'

echo
echo "== a conversion T(x) converts a number =="
# `i64(true)` was 1 and `i64("abc")` the string's address, in both backends; a
# struct or an optional reached clang as invalid C. T(x) converts a number (§6):
# anything else is E0012 at the value.
conv_rejects() {  # $1 = label, $2 = line:col, $3 = a line of main
  printf 'profile app\nstruct P { x: i64 }\nfunc main(ctx: Context) {\n  let s = "abc"\n  let p = P{ x: 1 }\n  let o: i64? = 2\n  let b: u8 = 200\n  ctx.io.println(i64(b) + i64(p.x) + i64(o orelse 0) + i64(s.len))\n%s\n}\n' "$3" > $SCRATCH/opo_cvt.opo
  set +e
  ./build/opo check $SCRATCH/opo_cvt.opo >$SCRATCH/cvt.txt 2>&1; vc=$?
  ./build/opo run $SCRATCH/opo_cvt.opo >$SCRATCH/cvt_r.txt 2>&1; vr=$?
  ./build/opo native $SCRATCH/opo_cvt.opo >$SCRATCH/cvt_n.txt 2>&1; vn=$?
  set -e
  if [ "$vc" -eq 0 ] || [ "$vr" -eq 0 ] || [ "$vn" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$vc" "$vr" "$vn"; status=1
  elif grep -q "opo_cvt.opo:$2: error\[E0012\]" $SCRATCH/cvt.txt && grep -q ': 1 error(s)' $SCRATCH/cvt.txt &&
       grep -q "opo_cvt.opo:$2: error\[E0012\]" $SCRATCH/cvt_r.txt &&
       grep -q "opo_cvt.opo:$2: error\[E0012\]" $SCRATCH/cvt_n.txt; then
    printf "  ok    %s is error[E0012] at %s, in both backends\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected only error[E0012] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/cvt.txt)"; status=1
  fi
}
conv_rejects "i64(true)" 9:22 '  ctx.io.println(i64(true))'
conv_rejects "i64 of a string" 9:22 '  ctx.io.println(i64(s) > 0)'
conv_rejects "f64(true)" 9:22 '  ctx.io.println(f64(true))'
conv_rejects "u8 of a struct" 9:21 '  ctx.io.println(u8(p))'
conv_rejects "i64 of an optional" 9:22 '  ctx.io.println(i64(o))'

echo
echo "== a compound assignment's operands have one type =="
# `t += n` with `t: i32` and `n: i64 = 5000000000` stored 705032706 in both
# backends: `=` was checked against the target's type, and `+=` was not checked
# at all. `t op= v` is `t = t op v`, so its operands have one type (§6), E0011
# otherwise. (A shift's count is a bit count, so `<<=` and `>>=` are not.)
cas_rejects() {  # $1 = label, $2 = line:col, $3 = lines of main
  printf 'profile app\nenum Color { red, green, blue }\nfunc main(ctx: Context) {\n  var t: i32 = 1\n  var f: f32 = 1.0\n  let n: i64 = 5000000000\n  let d: f64 = 2.0\n  t += 1\n  f *= 2.0\n  ctx.io.println(format("{} {}", t, f))\n%s\n  ctx.io.println(format("{} {}", t, f))\n}\n' "$3" > $SCRATCH/opo_cas.opo
  set +e
  ./build/opo check $SCRATCH/opo_cas.opo >$SCRATCH/cas.txt 2>&1; ac=$?
  ./build/opo run $SCRATCH/opo_cas.opo >$SCRATCH/cas_r.txt 2>&1; ar=$?
  ./build/opo native $SCRATCH/opo_cas.opo >$SCRATCH/cas_n.txt 2>&1; an=$?
  set -e
  if [ "$ac" -eq 0 ] || [ "$ar" -eq 0 ] || [ "$an" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$ac" "$ar" "$an"; status=1
  elif grep -q "opo_cas.opo:$2: error\[E0011\]" $SCRATCH/cas.txt && grep -q ': 1 error(s)' $SCRATCH/cas.txt &&
       grep -q "opo_cas.opo:$2: error\[E0011\]" $SCRATCH/cas_r.txt &&
       grep -q "opo_cas.opo:$2: error\[E0011\]" $SCRATCH/cas_n.txt; then
    printf "  ok    %s is error[E0011] at %s, in both backends\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected only error[E0011] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/cas.txt)"; status=1
  fi
}
cas_rejects "i32 += i64" 11:5 '  t += n'
cas_rejects "f32 *= f64" 11:5 '  f *= d'
cas_rejects "i64 += an enum case" 12:5 '  var m: i64 = 0
  m += Color.red'
cas_rejects "u8 |= i32" 12:5 '  var u: u8 = 1
  u |= t'
cas_rejects "u8 += i64" 12:5 '  var b: u8 = 1
  b += n'

echo
echo "== unary - and ~ need a number =="
# `-true` passed sema and printed `true` in C and -1 natively; `-s` of a string,
# `-o` of an optional and `-p` of a struct reached clang as invalid C. The
# operand of `-` or `~` is a number (§6), E0011 otherwise (F41 refused `-c` of
# an enum value already).
neg_rejects() {  # $1 = label, $2 = line:col, $3 = a line of main
  printf 'profile app\nstruct P { x: i64 }\nfunc main(ctx: Context) {\n  let b = true\n  let s = "ab"\n  let o: i64? = 3\n  let p = P{ x: 1 }\n  let n: i64 = 5\n  ctx.io.println(-n + ~n + -(o orelse 0) + -p.x)\n%s\n}\n' "$3" > $SCRATCH/opo_neg.opo
  set +e
  ./build/opo check $SCRATCH/opo_neg.opo >$SCRATCH/neg.txt 2>&1; gc=$?
  ./build/opo run $SCRATCH/opo_neg.opo >$SCRATCH/neg_r.txt 2>&1; gr=$?
  ./build/opo native $SCRATCH/opo_neg.opo >$SCRATCH/neg_n.txt 2>&1; gn=$?
  set -e
  if [ "$gc" -eq 0 ] || [ "$gr" -eq 0 ] || [ "$gn" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$gc" "$gr" "$gn"; status=1
  elif grep -q "opo_neg.opo:$2: error\[E0011\]" $SCRATCH/neg.txt && grep -q ': 1 error(s)' $SCRATCH/neg.txt &&
       grep -q "opo_neg.opo:$2: error\[E0011\]" $SCRATCH/neg_r.txt &&
       grep -q "opo_neg.opo:$2: error\[E0011\]" $SCRATCH/neg_n.txt; then
    printf "  ok    %s is error[E0011] at %s, in both backends\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected only error[E0011] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/neg.txt)"; status=1
  fi
}
neg_rejects "-b of a bool" 10:18 '  ctx.io.println(-b)'
neg_rejects "~s of a string" 10:18 '  ctx.io.println(~s)'
neg_rejects "-o of an optional" 10:18 '  ctx.io.println(-o)'
neg_rejects "-p of a struct" 10:18 '  ctx.io.println(-p)'

echo
echo "== a compound assignment has its operator's rules (F50) =="
# `var s = "a"` then `s += "b"` passed sema, though `s = s + "b"` was E0011: C
# failed in clang and natively `println(s)` printed garbage, exit 0. `b |= false`,
# `o += 1` on an optional, `p += p` on a struct and `s <<= 1` passed too. `t op= v`
# is `t = t op v` (§6), with every rule of `op`: E0011 on anything but numbers.
# `& | ^ ~ %` and the wrapping `+% -% *%` act on an integer's bits or width, so on
# a float they are E0011, binary or compound: `f % 2.0` and `f & g` reached clang
# as invalid C, and natively `~f` printed `f`.
cop_rejects() {  # $1 = label, $2 = line:col, $3 = a line of main
  printf 'profile app\nstruct P { x: i64 }\nfunc main(ctx: Context) {\n  var s = "a"\n  var b = true\n  var o: i64? = 5\n  var f: f64 = 1.5\n  var p = P{ x: 1 }\n  var n: i64 = 7\n  n %%= 4\n  n ^= 1\n  ctx.io.println(format("{} {} {} {} {} {}", s, b, o orelse 0, f, p.x, n))\n%s\n  ctx.io.println(format("{} {} {} {}", s, b, f, n))\n}\n' "$3" > $SCRATCH/opo_cop.opo
  set +e
  ./build/opo check $SCRATCH/opo_cop.opo >$SCRATCH/cop.txt 2>&1; oc=$?
  ./build/opo run $SCRATCH/opo_cop.opo >$SCRATCH/cop_r.txt 2>&1; or=$?
  ./build/opo native $SCRATCH/opo_cop.opo >$SCRATCH/cop_n.txt 2>&1; on=$?
  set -e
  if [ "$oc" -eq 0 ] || [ "$or" -eq 0 ] || [ "$on" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$oc" "$or" "$on"; status=1
  elif grep -q "opo_cop.opo:$2: error\[E0011\]" $SCRATCH/cop.txt && grep -q ': 1 error(s)' $SCRATCH/cop.txt &&
       grep -q "opo_cop.opo:$2: error\[E0011\]" $SCRATCH/cop_r.txt &&
       grep -q "opo_cop.opo:$2: error\[E0011\]" $SCRATCH/cop_n.txt; then
    printf "  ok    %s is error[E0011] at %s, in both backends\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected only error[E0011] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/cop.txt)"; status=1
  fi
}
cop_rejects 's += "b" on a string' 13:5 '  s += "b"'
cop_rejects 's -= "b" on a string' 13:5 '  s -= "b"'
cop_rejects 's *= 2 on a string' 13:5 '  s *= 2'
cop_rejects 's <<= 1 on a string' 13:5 '  s <<= 1'
cop_rejects 'b |= false on a bool' 13:5 '  b |= false'
cop_rejects 'b += true on a bool' 13:5 '  b += true'
cop_rejects 'o += 1 on an optional' 13:5 '  o += 1'
cop_rejects 'p += p on a struct' 13:5 '  p += p'
cop_rejects 'f &= 2.0 on an f64' 13:5 '  f &= 2.0'
cop_rejects 'f %= 2.0 on an f64' 13:5 '  f %= 2.0'
cop_rejects 'f ^= f on an f64' 13:5 '  f ^= f'
cop_rejects 'f <<= 1 on an f64' 13:3 '  f <<= 1'
cop_rejects 'n <<= 2.5, a float count' 13:9 '  n <<= 2.5'
cop_rejects 'f % 2.0 of an f64' 13:20 '  ctx.io.println(f % 2.0)'
cop_rejects 'f | f of an f64' 13:20 '  ctx.io.println(f | f)'
cop_rejects 'f +% 1.0 of an f64' 13:20 '  ctx.io.println(f +% 1.0)'
cop_rejects '~f of an f64' 13:18 '  ctx.io.println(~f)'
cop_rejects 'constants 7.5 % 2.0' 13:22 '  ctx.io.println(7.5 % 2.0)'
# every compound operator still works on integers, and an operator on a type
# variable is judged per instantiation, not in the generic body (`a + b` in
# `add<T>` was E0011 for every T); `add("a", "b")` is E0011 at the call
printf 'profile app\nfunc add<T>(a: T, b: T) -> T { return a + b }\nfunc main(ctx: Context) {\n  let k: u8 = 1\n  var x: i64 = 7\n  x += 1\n  x -= 1\n  x *= 2\n  x /= 2\n  x %%= 4\n  x &= 6\n  x |= 1\n  x ^= 5\n  x <<= 2\n  x >>= k\n  ctx.io.println(format("{} {} {}", x, add(1, 2), add(1.5, 2.0)))\n}\n' > $SCRATCH/opo_copok.opo
copr=$(./build/opo run $SCRATCH/opo_copok.opo 2>&1) || true
copn=$(./build/opo native $SCRATCH/opo_copok.opo 2>&1) || true
if [ "$copr" = "12 3 3.5" ] && [ "$copn" = "12 3 3.5" ]; then
  printf "  ok    every compound operator on an i64, and a generic a + b: 12 3 3.5 in both backends\n"
else
  printf "  FAIL  compound operators gave '%s' (C) and '%s' (native), want '12 3 3.5'\n" "$copr" "$copn"; status=1
fi
printf 'func add<T>(a: T, b: T) -> T { return a + b }\nfunc main() { println(add("a", "b")) }\n' > $SCRATCH/opo_copstr.opo
if ./build/opo check $SCRATCH/opo_copstr.opo 2>&1 | grep -qF 'opo_copstr.opo:2:23: error[E0011]: `add` with `T` = `string` does not type-check'; then
  printf "  ok    a generic a + b with T = string is error[E0011] at the call\n"
else
  printf "  FAIL  a generic a + b with T = string: %s\n" "$(./build/opo check $SCRATCH/opo_copstr.opo 2>&1 | tr '\n' ' ')"; status=1
fi

echo
echo "== an array literal with no declared type has its elements' type (F49) =="
# `let xs = [200, 300]` left xs untyped in sema, so with `func takes8(x: i8)`
# `takes8(xs[0])` printed -56, `ys[Color.blue]` printed 30 and `ys[true]` 20, in
# both backends; `let zs = [1, 2.5]` was an i64 array in C (zs[1] printed 2).
# The elements decide, as Go's defaults do: constants alone make it `[N]i64`, or
# `[N]f64` with a float among them; a typed element gives it its type, and the
# others have to have it (E0012), a constant fit it (E0044, E0045).
lit_rejects() {  # $1 = label, $2 = code, $3 = line:col, $4 = a line of main
  printf 'profile app\nenum Color { red, green, blue }\nfunc takes8(x: i8) -> i8 { return x }\nfunc main(ctx: Context) {\n  let xs = [200, 300]\n  let ys = [10, 20, 30]\n  let n8: i8 = 100\n  let n: i64 = 5\n  let ss = ["a", "bc"]\n  let fs = [1, 2.5]\n  ctx.io.println(format("{} {} {} {} {} {}", xs[0], ys[2], ss[1], fs[0], fs[1], xs.len))\n%s\n}\n' "$4" > $SCRATCH/opo_lit.opo
  set +e
  ./build/opo check $SCRATCH/opo_lit.opo >$SCRATCH/lit.txt 2>&1; lc=$?
  ./build/opo run $SCRATCH/opo_lit.opo >$SCRATCH/lit_r.txt 2>&1; lr=$?
  ./build/opo native $SCRATCH/opo_lit.opo >$SCRATCH/lit_n.txt 2>&1; ln=$?
  set -e
  if [ "$lc" -eq 0 ] || [ "$lr" -eq 0 ] || [ "$ln" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$lc" "$lr" "$ln"; status=1
  elif grep -q "opo_lit.opo:$3: error\[$2\]" $SCRATCH/lit.txt && grep -q ': 1 error(s)' $SCRATCH/lit.txt &&
       grep -q "opo_lit.opo:$3: error\[$2\]" $SCRATCH/lit_r.txt &&
       grep -q "opo_lit.opo:$3: error\[$2\]" $SCRATCH/lit_n.txt; then
    printf "  ok    %s is error[%s] at %s, in both backends\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: expected only error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/lit.txt)"; status=1
  fi
}
lit_rejects "takes8(xs[0]) of [200, 300]" E0012 12:25 '  ctx.io.println(takes8(xs[0]))'
lit_rejects "ys[Color.blue]" E0012 12:21 '  ctx.io.println(ys[Color.blue])'
lit_rejects "ys[true]" E0012 12:21 '  ctx.io.println(ys[true])'
lit_rejects "takes8(xs.len)" E0012 12:25 '  ctx.io.println(takes8(xs.len))'
lit_rejects "takes8 of a sub-slice's element" E0012 12:25 '  ctx.io.println(takes8(xs[0..<1][0]))'
lit_rejects "takes8 of a string array's element" E0012 12:25 '  ctx.io.println(takes8(ss[1]))'
lit_rejects "an f64 array's element at an i32" E0012 12:7 '  let k: i32 = fs[0]'
lit_rejects "[n8, 300]: 300 at the i8 n8 decided" E0044 12:18 '  let bad = [n8, 300]'
lit_rejects "[n, 2.5]: 2.5 at the i64 n decided" E0045 12:17 '  let bad = [n, 2.5]'
lit_rejects "[n8, n]: an i64 among i8s" E0012 12:18 '  let bad = [n8, n]'
lit_rejects '[1, "a"]: an integer among strings' E0012 12:14 '  let bad = [1, "a"]'
lit_rejects "a typed []i8 of [n8, n]" E0012 12:24 '  let bad: []i8 = [n8, n]'
lit_rejects "[1 << 63], past the default i64" E0044 12:14 '  let bad = [1 << 63]'
lit_rejects "for x in [200, 300], takes8(x)" E0012 12:47 '  for x in [200, 300] { ctx.io.println(takes8(x)) }'
lit_rejects "an element of a let array written" E0002 12:3 '  ys[0] = 5'
# ...and what they print: an i8 array overflows as an i8, an f64 one keeps 2.5
printf 'profile app\nfunc main(ctx: Context) {\n  let m: i8 = 100\n  let ws = [20, m]\n  let zs = [1, 2.5]\n  ctx.io.println(format("{} {} {}", zs[0], zs[1], ws[0]))\n  ctx.io.println(ws[1] + 28)\n}\n' > $SCRATCH/opo_litok.opo
litr=$(./build/opo run $SCRATCH/opo_litok.opo 2>$SCRATCH/litok_r.txt) || true
litn=$(./build/opo native $SCRATCH/opo_litok.opo 2>$SCRATCH/litok_n.txt) || true
trap_at='integer overflow in `+` on i8 at '"$SCRATCH"'/opo_litok.opo:7:24'
if [ "$litr" = "1 2.5 20" ] && [ "$litn" = "1 2.5 20" ] &&
   grep -qF "$trap_at" $SCRATCH/litok_r.txt && grep -qF "$trap_at" $SCRATCH/litok_n.txt; then
  printf "  ok    [1, 2.5] holds f64s and [20, m] with m: i8 overflows as an i8, in both backends\n"
else
  printf "  FAIL  untyped array literals gave '%s' (C) and '%s' (native), stderr: %s\n" "$litr" "$litn" "$(cat $SCRATCH/litok_r.txt $SCRATCH/litok_n.txt | tr '\n' ' ')"; status=1
fi
# a literal looped over directly: C types it by its first element, which sema now
# writes as the element type when it is a constant (natively such a loop is E9001)
printf 'profile app\nfunc main(ctx: Context) {\n  let m: i8 = 100\n  for y in [1, 2.5] { ctx.io.println(y) }\n  for w in [20, m] { ctx.io.println(w + 28) }\n}\n' > $SCRATCH/opo_litfor.opo
litf=$(./build/opo run $SCRATCH/opo_litfor.opo 2>$SCRATCH/litfor_r.txt | tr '\n' ' ') || true
if [ "$litf" = "1 2.5 48 " ] &&
   grep -qF 'integer overflow in `+` on i8 at '"$SCRATCH"'/opo_litfor.opo:5:39' $SCRATCH/litfor_r.txt; then
  printf "  ok    C: for y in [1, 2.5] gives 1 and 2.5, and for w in [20, m] overflows as an i8\n"
else
  printf "  FAIL  C: for over untyped literals gave '%s', stderr: %s\n" "$litf" "$(tr '\n' ' ' < $SCRATCH/litfor_r.txt)"; status=1
fi

echo
echo "== a Context has only its own members =="
# `ctx.<anything>` passed sema: C printed `(null)` for `println(ctx.bogus)`, and
# `ctx.bogus.println("hi")` printed `hi` in both backends. A `Context` holds what
# §12 gives it (`io`, `fs`, `net`, `clock`, `rand`, `alloc`) and the program's
# `args` and its `cancel` channel; any other member is E0067.
ctx_rejects() {  # $1 = label, $2 = line:col, $3 = a line of main
  printf 'profile app\nstruct Holder { c: Context }\nfunc main(ctx: Context) {\n  let h = Holder{ c: ctx }\n  let p = ctx.args.get(1) orelse "none"\n  ctx.io.println(p)\n  h.c.io.println("held")\n%s\n}\n' "$3" > $SCRATCH/opo_ctx.opo
  set +e
  ./build/opo check $SCRATCH/opo_ctx.opo >$SCRATCH/ctx.txt 2>&1; xc=$?
  ./build/opo run $SCRATCH/opo_ctx.opo >$SCRATCH/ctx_r.txt 2>&1; xr=$?
  ./build/opo native $SCRATCH/opo_ctx.opo >$SCRATCH/ctx_n.txt 2>&1; xn=$?
  set -e
  if [ "$xc" -eq 0 ] || [ "$xr" -eq 0 ] || [ "$xn" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$xc" "$xr" "$xn"; status=1
  elif grep -q "opo_ctx.opo:$2: error\[E0067\]" $SCRATCH/ctx.txt && grep -q ': 1 error(s)' $SCRATCH/ctx.txt &&
       grep -q "opo_ctx.opo:$2: error\[E0067\]" $SCRATCH/ctx_r.txt &&
       grep -q "opo_ctx.opo:$2: error\[E0067\]" $SCRATCH/ctx_n.txt; then
    printf "  ok    %s is error[E0067] at %s, in both backends\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected only error[E0067] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/ctx.txt)"; status=1
  fi
}
ctx_rejects "println(ctx.bogus)" 8:22 '  ctx.io.println(ctx.bogus)'
ctx_rejects 'ctx.bogus.println("hi")' 8:7 '  ctx.bogus.println("hi")'
ctx_rejects "a member of a Context field" 8:7 '  h.c.zz.println("hi")'
ctxok=$(printf 'profile app\nstruct Holder { c: Context }\nfunc main(ctx: Context) {\n  let h = Holder{ c: ctx }\n  let p = ctx.args.get(1) orelse "none"\n  ctx.io.println(p)\n  h.c.io.println("held")\n}\n' > $SCRATCH/opo_ctxok.opo; ./build/opo run $SCRATCH/opo_ctxok.opo 2>&1 | tr '\n' ' ') || true
if [ "$ctxok" = "none held " ]; then
  printf "  ok    ctx.args, ctx.io and a held Context's io still work\n"
else
  printf "  FAIL  ctx members gave '%s', want 'none held '\n" "$ctxok"; status=1
fi

echo
echo "== a struct value has only its own fields and methods =="
# `p.zz` on a struct `P` with no `zz` passed sema and reached clang as an unknown
# field (natively an E9001). A member of a struct value (or of a pointer to one,
# or through `?.`) is one of its fields or methods, an `extend` block's included;
# anything else is E0040, as a struct literal naming no field is.
mem_rejects() {  # $1 = label, $2 = line:col, $3 = a line of main
  printf 'profile app\nstruct P {\n  x: i64\n  func get(self) -> i64 { return self.x }\n}\nfunc main(ctx: Context) {\n  var p = P{ x: 3 }\n  let o: P? = p\n  ctx.io.println(p.x + p.get() + (o?.x orelse 0))\n%s\n}\n' "$3" > $SCRATCH/opo_mem.opo
  set +e
  ./build/opo check $SCRATCH/opo_mem.opo >$SCRATCH/mem.txt 2>&1; mc=$?
  ./build/opo run $SCRATCH/opo_mem.opo >$SCRATCH/mem_r.txt 2>&1; mr=$?
  ./build/opo native $SCRATCH/opo_mem.opo >$SCRATCH/mem_n.txt 2>&1; mn=$?
  set -e
  if [ "$mc" -eq 0 ] || [ "$mr" -eq 0 ] || [ "$mn" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$mc" "$mr" "$mn"; status=1
  elif grep -q "opo_mem.opo:$2: error\[E0040\]" $SCRATCH/mem.txt && grep -q ': 1 error(s)' $SCRATCH/mem.txt &&
       grep -q "opo_mem.opo:$2: error\[E0040\]" $SCRATCH/mem_r.txt &&
       grep -q "opo_mem.opo:$2: error\[E0040\]" $SCRATCH/mem_n.txt; then
    printf "  ok    %s is error[E0040] at %s, in both backends\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected only error[E0040] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/mem.txt)"; status=1
  fi
}
mem_rejects "println(p.zz)" 10:20 '  ctx.io.println(p.zz)'
mem_rejects "p.zz = 1" 10:5 '  p.zz = 1'
mem_rejects "p.zz(), no such method" 10:5 '  p.zz()'
mem_rejects "o?.zz through an optional" 10:21 '  ctx.io.println(o?.zz orelse 0)'
mem_rejects "p.len on a struct" 10:20 '  ctx.io.println(p.len)'
memok=$(printf 'profile app\nstruct P {\n  x: i64\n  func get(self) -> i64 { return self.x }\n}\nfunc main(ctx: Context) {\n  var p = P{ x: 3 }\n  let o: P? = p\n  ctx.io.println(p.x + p.get() + (o?.x orelse 0))\n}\n' > $SCRATCH/opo_memok.opo; ./build/opo run $SCRATCH/opo_memok.opo 2>&1) || true
if [ "$memok" = "9" ]; then
  printf "  ok    a struct's fields and methods still read: 9\n"
else
  printf "  FAIL  a struct's fields and methods gave '%s', want 9\n" "$memok"; status=1
fi

echo
echo "== orelse takes an optional =="
# `a orelse 3` with `a: i64` passed sema and reached clang as `.has` on an
# integer (natively an E9001); so did a string, a bool, a struct and a call that
# returns no optional. A value that is never null has no default (§10): E0068.
oe_rejects() {  # $1 = label, $2 = line:col, $3 = a line of main
  printf 'profile app\nstruct P { x: i64 }\nfunc one() -> i64 { return 1 }\nfunc none() -> i64? { return null }\nfunc main(ctx: Context) {\n  let a: i64 = 5\n  let s = "x"\n  let p = P{ x: 1 }\n  let o: i64? = null\n  ctx.io.println(format("{} {} {} {} {}", a, s, p.x, o orelse 3, none() orelse 4))\n%s\n}\n' "$3" > $SCRATCH/opo_oe.opo
  set +e
  ./build/opo check $SCRATCH/opo_oe.opo >$SCRATCH/oe.txt 2>&1; ec=$?
  ./build/opo run $SCRATCH/opo_oe.opo >$SCRATCH/oe_r.txt 2>&1; er=$?
  ./build/opo native $SCRATCH/opo_oe.opo >$SCRATCH/oe_n.txt 2>&1; en=$?
  set -e
  if [ "$ec" -eq 0 ] || [ "$er" -eq 0 ] || [ "$en" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$ec" "$er" "$en"; status=1
  elif grep -q "opo_oe.opo:$2: error\[E0068\]" $SCRATCH/oe.txt && grep -q ': 1 error(s)' $SCRATCH/oe.txt &&
       grep -q "opo_oe.opo:$2: error\[E0068\]" $SCRATCH/oe_r.txt &&
       grep -q "opo_oe.opo:$2: error\[E0068\]" $SCRATCH/oe_n.txt; then
    printf "  ok    %s is error[E0068] at %s, in both backends\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected only error[E0068] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/oe.txt)"; status=1
  fi
}
oe_rejects "an i64 orelse 3" 11:20 '  ctx.io.println(a orelse 3)'
oe_rejects "a string orelse" 11:20 '  ctx.io.println(s orelse "y")'
oe_rejects "a struct orelse" 11:21 '  ctx.io.println((p orelse P{ x: 2 }).x)'
oe_rejects "a call returning an i64, orelse" 11:24 '  ctx.io.println(one() orelse 3)'
oeok=$(printf 'profile app\nstruct P { x: i64 }\nfunc one() -> i64 { return 1 }\nfunc none() -> i64? { return null }\nfunc main(ctx: Context) {\n  let a: i64 = 5\n  let s = "x"\n  let p = P{ x: 1 }\n  let o: i64? = null\n  ctx.io.println(format("{} {} {} {} {}", a, s, p.x, o orelse 3, none() orelse 4))\n}\n' > $SCRATCH/opo_oeok.opo; ./build/opo run $SCRATCH/opo_oeok.opo 2>&1) || true
if [ "$oeok" = "5 x 1 3 4" ]; then
  printf "  ok    orelse on optionals still defaults: 5 x 1 3 4\n"
else
  printf "  FAIL  orelse on optionals gave '%s', want '5 x 1 3 4'\n" "$oeok"; status=1
fi

echo
echo "== an attribute is one of §15's =="
# `@bogus func f()` passed sema and was dropped without a word (on a method the
# parser dropped every attribute). §15's attributes are @naked @interrupt @export
# @align @inline @noreturn @extern @section; any other is E0069.
attr_rejects() {  # $1 = label, $2 = line:col, $3 = top-level lines
  printf 'profile app\nstruct S {\n  n: i64\n  @inline func get(self) -> i64 { return self.n }\n}\n@inline\nfunc two() -> i64 { return 2 }\n%s\nfunc main(ctx: Context) {\n  let s = S{ n: 4 }\n  ctx.io.println(s.get() + two())\n}\n' "$3" > $SCRATCH/opo_attr.opo
  set +e
  ./build/opo check $SCRATCH/opo_attr.opo >$SCRATCH/attr.txt 2>&1; ac=$?
  ./build/opo run $SCRATCH/opo_attr.opo >$SCRATCH/attr_r.txt 2>&1; ar=$?
  ./build/opo native $SCRATCH/opo_attr.opo >$SCRATCH/attr_n.txt 2>&1; an=$?
  set -e
  if [ "$ac" -eq 0 ] || [ "$ar" -eq 0 ] || [ "$an" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$ac" "$ar" "$an"; status=1
  elif grep -q "opo_attr.opo:$2: error\[E0069\]" $SCRATCH/attr.txt && grep -q ': 1 error(s)' $SCRATCH/attr.txt &&
       grep -q "opo_attr.opo:$2: error\[E0069\]" $SCRATCH/attr_r.txt &&
       grep -q "opo_attr.opo:$2: error\[E0069\]" $SCRATCH/attr_n.txt; then
    printf "  ok    %s is error[E0069] at %s, in both backends\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected only error[E0069] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/attr.txt)"; status=1
  fi
}
attr_rejects "@bogus on a function" 8:2 '@bogus
func f() {}'
attr_rejects "@bogus on a struct" 8:2 '@bogus struct T { n: i64 }'
attr_rejects "@bogus on a method" 10:4 'struct T {
  n: i64
  @bogus func f(self) {}
}'
attr_rejects "@bogus on a top-level binding" 8:2 '@bogus var g: i64 = 1'
attrok=$(printf 'profile app\nstruct S {\n  n: i64\n  @inline func get(self) -> i64 { return self.n }\n}\n@inline\nfunc two() -> i64 { return 2 }\nfunc main(ctx: Context) {\n  let s = S{ n: 4 }\n  ctx.io.println(s.get() + two())\n}\n' > $SCRATCH/opo_attrok.opo; ./build/opo run $SCRATCH/opo_attrok.opo 2>&1) || true
if [ "$attrok" = "6" ]; then
  printf "  ok    @inline on a function and on a method still compiles: 6\n"
else
  printf "  FAIL  @inline gave '%s', want 6\n" "$attrok"; status=1
fi
# a method's attributes reached no backend: the parser dropped them, so
# `@export("k")` on a method was ignored everywhere. Kept now, an unknown one is
# E0069 as above, and one no backend lowers on a method is E9001 in both.
printf 'profile app\nstruct S {\n  n: i64\n  @export("k") func m(self) -> i64 { return self.n }\n}\nfunc main(ctx: Context) {\n  let s = S{ n: 4 }\n  ctx.io.println(s.m())\n}\n' > $SCRATCH/opo_mattr.opo
mattr_ok=1
for drv in run native; do
  set +e; ./build/opo $drv $SCRATCH/opo_mattr.opo > $SCRATCH/mattr.txt 2>&1; mrc=$?; set -e
  if [ "$mrc" -eq 0 ] || ! grep -q 'opo_mattr.opo:4:4: error\[E9001\]: .* the `@export` attribute on a method' $SCRATCH/mattr.txt; then
    printf "  FAIL  opo %s of @export on a method: rc %s: %s\n" "$drv" "$mrc" "$(tr '\n' ' ' < $SCRATCH/mattr.txt)"; status=1; mattr_ok=0
  fi
done
[ "$mattr_ok" = 1 ] && printf "  ok    @export on a method is E9001 at 4:4, in both backends, not ignored\n"

echo
echo "== §17: a refinement type is built only by its own module =="
# With `value` not `pub`, another module could still make the zero that
# `NonZero.from` refuses: `var z: NonZero` zero-filled it, and so did `NonZero{}`,
# a `[2]NonZero`, and a struct of this module holding one (`var h: H`, `H{}`).
# Each is E0047 now. (A private field with a default is the module's own choice,
# so leaving that one out is fine.) The `if let` hole F12 also lists, reading
# and writing `value` through `if let z = NonZero.from(5)`, is E0047 already:
# the binding has the payload's type since 76c5134; checked here too.
cat > $SCRATCH/opo_zp_mod.opo <<'PROG'
profile app
pub struct NonZero {
  value: i64
  pub func from(v: i64) -> NonZero? {
    if v == 0 { return null }
    var z: NonZero
    z.value = v
    return z
  }
  pub func get(self) -> i64 { return self.value }
}
pub struct Pair {
  pub a: i64
  b: i64 = 7
  pub func sum(self) -> i64 { return self.a + self.b }
}
PROG
zp_rejects() {  # $1 = label, $2 = line:col, $3 = lines of main
  printf 'profile app\nimport { NonZero, Pair } from opo_zp_mod\nstruct H { n: NonZero }\nfunc main(ctx: Context) {\n  let p = Pair{ a: 1 }\n  if let d = NonZero.from(4) { ctx.io.println(d.get() + p.sum()) }\n%s\n}\n' "$3" > $SCRATCH/opo_zp.opo
  set +e
  ./build/opo check $SCRATCH/opo_zp.opo >$SCRATCH/zp.txt 2>&1; zc=$?
  ./build/opo run $SCRATCH/opo_zp.opo >$SCRATCH/zp_r.txt 2>&1; zr=$?
  ./build/opo native $SCRATCH/opo_zp.opo >$SCRATCH/zp_n.txt 2>&1; zn=$?
  set -e
  if [ "$zc" -eq 0 ] || [ "$zr" -eq 0 ] || [ "$zn" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$zc" "$zr" "$zn"; status=1
  elif grep -q "opo_zp.opo:$2: error\[E0047\]: .NonZero.value. is private" $SCRATCH/zp.txt &&
       grep -q ': 1 error(s)' $SCRATCH/zp.txt &&
       grep -q "opo_zp.opo:$2: error\[E0047\]" $SCRATCH/zp_r.txt &&
       grep -q "opo_zp.opo:$2: error\[E0047\]" $SCRATCH/zp_n.txt; then
    printf "  ok    %s is error[E0047] at %s, in both backends\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected only error[E0047] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/zp.txt)"; status=1
  fi
}
zp_rejects "var z: NonZero" 7:7 '  var z: NonZero
  ctx.io.println(z.get())'
zp_rejects "NonZero{}" 7:11 '  let z = NonZero{}
  ctx.io.println(z.get())'
zp_rejects "var a: [2]NonZero" 7:7 '  var a: [2]NonZero
  ctx.io.println(a[0].get())'
zp_rejects "var h: H, H holding a NonZero" 7:7 '  var h: H
  ctx.io.println(h.n.get())'
zp_rejects "H{}, leaving its NonZero out" 7:11 '  let h = H{}
  ctx.io.println(h.n.get())'
zp_rejects "reading value through an if let" 7:49 '  if let z = NonZero.from(5) { ctx.io.println(z.value) }'
zp_rejects "writing value through an if let's copy" 9:7 '  if let z = NonZero.from(5) {
    var w = z
    w.value = 0
    ctx.io.println(w.get())
  }'
# the module itself may zero-fill it, and a private field with a default may be
# left out: Pair{ a: 1 }.sum() is 1 + 7
zpok=$(printf 'profile app\nimport { NonZero, Pair } from opo_zp_mod\nfunc main(ctx: Context) {\n  let p = Pair{ a: 1 }\n  if let d = NonZero.from(4) { ctx.io.println(d.get() + p.sum()) }\n}\n' > $SCRATCH/opo_zpok.opo; ./build/opo run $SCRATCH/opo_zpok.opo 2>&1) || true
if [ "$zpok" = "12" ]; then
  printf "  ok    NonZero.from zero-fills inside its module, and Pair{ a: 1 } takes b's default: 12\n"
else
  printf "  FAIL  NonZero.from / Pair default gave '%s', want 12\n" "$zpok"; status=1
fi

echo
echo "== a call names something declared =="
# `let x = foo123(1)`, a call to a name nothing declares, passed sema: clang then
# reported it with no location, and natively it was a link error. It is E0070.
printf 'profile app\nfunc main(ctx: Context) {\n  let x = foo123(1)\n  ctx.io.println(x)\n}\n' > $SCRATCH/opo_ufn.opo
ufn_ok=1
for drv in check run native; do
  set +e; ./build/opo $drv $SCRATCH/opo_ufn.opo > $SCRATCH/ufn.txt 2>&1; urc=$?; set -e
  if [ "$urc" -eq 0 ] || ! grep -q 'opo_ufn.opo:3:11: error\[E0070\]: .foo123. is not declared' $SCRATCH/ufn.txt ||
     ! grep -q ': 1 error(s)' $SCRATCH/ufn.txt; then
    printf "  FAIL  opo %s of a call to foo123: rc %s: %s\n" "$drv" "$urc" "$(tr '\n' ' ' < $SCRATCH/ufn.txt)"; status=1; ufn_ok=0
  fi
done
[ "$ufn_ok" = 1 ] && printf "  ok    a call to an undeclared foo123 is error[E0070] at 3:11, in check, run and native\n"

echo
echo "== a comparison's operands have an order, or an equality =="
# `xs < ys` and `xs == ys` on arrays, `p < q` on structs, `l == m` on Lists and
# `s == Shape.dot` on an enum whose cases carry payloads all passed sema: C
# refused each in clang, and natively `xs < ys` printed true, `xs == ys` false
# and `p < p` false. Ordering one is E0011, and `==` on one with no equality
# E0014, as `==` on a struct with such a field already was.
cmp_rejects() {  # $1 = label, $2 = code, $3 = line:col, $4 = a line of main
  printf 'profile app\nenum Shape { circle(f64), dot }\nstruct P { x: i64 }\nfunc main(ctx: Context) {\n  let xs = [1, 2]\n  let ys = [1, 3]\n  var l = List<i64>{}\n  l.append(1)\n  let s = Shape.dot\n  let p = P{ x: 1 }\n  ctx.io.println(xs[0] < ys[1] && p == p && l.len == 1)\n%s\n}\n' "$4" > $SCRATCH/opo_cmp.opo
  set +e
  ./build/opo check $SCRATCH/opo_cmp.opo >$SCRATCH/cmp.txt 2>&1; cc=$?
  ./build/opo run $SCRATCH/opo_cmp.opo >$SCRATCH/cmp_r.txt 2>&1; cr=$?
  ./build/opo native $SCRATCH/opo_cmp.opo >$SCRATCH/cmp_n.txt 2>&1; cn=$?
  set -e
  if [ "$cc" -eq 0 ] || [ "$cr" -eq 0 ] || [ "$cn" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$cc" "$cr" "$cn"; status=1
  elif grep -q "opo_cmp.opo:$3: error\[$2\]" $SCRATCH/cmp.txt && grep -q ': 1 error(s)' $SCRATCH/cmp.txt &&
       grep -q "opo_cmp.opo:$3: error\[$2\]" $SCRATCH/cmp_r.txt &&
       grep -q "opo_cmp.opo:$3: error\[$2\]" $SCRATCH/cmp_n.txt; then
    printf "  ok    %s is error[%s] at %s, in both backends\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: expected only error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/cmp.txt)"; status=1
  fi
}
cmp_rejects "xs < ys on arrays" E0011 12:21 '  ctx.io.println(xs < ys)'
cmp_rejects "xs == ys on arrays" E0014 12:21 '  ctx.io.println(xs == ys)'
cmp_rejects "l == l on a List" E0014 12:20 '  ctx.io.println(l == l)'
cmp_rejects "s == Shape.dot, a payload enum" E0014 12:20 '  ctx.io.println(s == Shape.dot)'
cmp_rejects "p < p on structs" E0011 12:20 '  ctx.io.println(p < p)'
cmpok=$(printf 'profile app\nenum Shape { circle(f64), dot }\nstruct P { x: i64 }\nfunc main(ctx: Context) {\n  let xs = [1, 2]\n  let ys = [1, 3]\n  var l = List<i64>{}\n  l.append(1)\n  let s = Shape.dot\n  let p = P{ x: 1 }\n  ctx.io.println(xs[0] < ys[1] && p == p && l.len == 1)\n}\n' > $SCRATCH/opo_cmpok.opo; ./build/opo run $SCRATCH/opo_cmpok.opo 2>&1) || true
if [ "$cmpok" = "true" ]; then
  printf "  ok    elements, a struct's == and a .len still compare: true\n"
else
  printf "  FAIL  comparisons gave '%s', want true\n" "$cmpok"; status=1
fi

echo
echo "== a name read as a value is declared =="
# `println(undefinedVar)` and `Foo{ x: 1 }` with no `Foo` passed sema: clang then
# reported them with no location, and natively they were E9001s. As a call to
# nothing declared is, they are E0070.
und_rejects() {  # $1 = label, $2 = line:col, $3 = a line of main
  printf 'profile app\nstruct P { x: i64 }\nconst K = 2\nfunc main(ctx: Context) {\n  let p = P{ x: K }\n  ctx.io.println(p.x + sizeOf(i64))\n%s\n}\n' "$3" > $SCRATCH/opo_und.opo
  set +e
  ./build/opo check $SCRATCH/opo_und.opo >$SCRATCH/und.txt 2>&1; dc=$?
  ./build/opo run $SCRATCH/opo_und.opo >$SCRATCH/und_r.txt 2>&1; dr=$?
  ./build/opo native $SCRATCH/opo_und.opo >$SCRATCH/und_n.txt 2>&1; dn=$?
  set -e
  if [ "$dc" -eq 0 ] || [ "$dr" -eq 0 ] || [ "$dn" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$dc" "$dr" "$dn"; status=1
  elif grep -q "opo_und.opo:$2: error\[E0070\]" $SCRATCH/und.txt && grep -q ': 1 error(s)' $SCRATCH/und.txt &&
       grep -q "opo_und.opo:$2: error\[E0070\]" $SCRATCH/und_r.txt &&
       grep -q "opo_und.opo:$2: error\[E0070\]" $SCRATCH/und_n.txt; then
    printf "  ok    %s is error[E0070] at %s, in both backends\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected only error[E0070] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/und.txt)"; status=1
  fi
}
und_rejects "println(undefinedVar)" 7:18 '  ctx.io.println(undefinedVar)'
und_rejects "undefinedVar + 1 assigned" 8:7 '  var n = 1
  n = undefinedVar + 1
  ctx.io.println(n)'
und_rejects "Foo{ x: 1 } with no Foo" 7:11 '  let f = Foo{ x: 1 }'

echo
echo "== an array type's length is a constant =="
# `var w = 3` then `var a: [w]i64` passed sema: C trapped on `a[2]` (length 0)
# and natively it was E9001; a field `cells: [width]i64` with a top-level
# `var width` was an empty array in C, and `g.cells[0]` printed 0. The length
# of a `[N]T` is known at compile time (§5): a `let` or `var` there is E0071.
# (The array-field checks above used an undeclared `[n]i64` for this.) A
# constant length is written back as its value: `[M * 2]i64` with a local
# `const M` was an empty array in C (it trapped) and E9001 natively.
alen_rejects() {  # $1 = label, $2 = line:col, $3 = top-level lines, $4 = lines of main
  printf 'profile app\n%s\nfunc main(ctx: Context) {\n%s\n}\n' "$3" "$4" > $SCRATCH/opo_alen.opo
  set +e
  ./build/opo check $SCRATCH/opo_alen.opo >$SCRATCH/alen.txt 2>&1; lc=$?
  ./build/opo run $SCRATCH/opo_alen.opo >$SCRATCH/alen_r.txt 2>&1; lr=$?
  ./build/opo native $SCRATCH/opo_alen.opo >$SCRATCH/alen_n.txt 2>&1; ln=$?
  set -e
  if [ "$lc" -eq 0 ] || [ "$lr" -eq 0 ] || [ "$ln" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$lc" "$lr" "$ln"; status=1
  elif grep -q "opo_alen.opo:$2: error\[E0071\]" $SCRATCH/alen.txt && grep -q ': 1 error(s)' $SCRATCH/alen.txt &&
       grep -q "opo_alen.opo:$2: error\[E0071\]" $SCRATCH/alen_r.txt &&
       grep -q "opo_alen.opo:$2: error\[E0071\]" $SCRATCH/alen_n.txt; then
    printf "  ok    %s is error[E0071] at %s, in both backends\n" "$1" "$2"
  else
    printf "  FAIL  %s: expected only error[E0071] at %s, got: %s\n" "$1" "$2" "$(tr '\n' ' ' < $SCRATCH/alen.txt)"; status=1
  fi
}
alen_rejects "var a: [w]i64 with var w" 5:11 'const N = 3' '  var w = 3
  var a: [w]i64
  a[2] = 5
  ctx.io.println(a[2] + w + N)'
alen_rejects "a field [width]i64 with a top-level var width" 4:11 'var width: i64 = 3
struct Grid {
  cells: [width]i64
  tag: i64 = 1
}' '  let g = Grid{}
  ctx.io.println(format("{} {}", g.tag, g.cells[0]))'
printf 'profile app\nconst N = 3\nfunc main(ctx: Context) {\n  const M = 2\n  var a: [N]i64\n  var b: [M * 2]i64\n  a[2] = 5\n  b[3] = 1\n  ctx.io.println(a[2] + a.len + b.len + b[3])\n}\n' > $SCRATCH/opo_alenok.opo
alenr=$(./build/opo run $SCRATCH/opo_alenok.opo 2>&1) || true
alenn=$(./build/opo native $SCRATCH/opo_alenok.opo 2>&1) || true
if [ "$alenr" = "13" ] && [ "$alenn" = "13" ]; then
  printf "  ok    constant lengths (a const, a local const times 2) still size arrays: 13 in both backends\n"
else
  printf "  FAIL  constant lengths gave '%s' (C) and '%s' (native), want 13\n" "$alenr" "$alenn"; status=1
fi

echo
echo "== a type name is declared =="
# `let x: Foo = 3` with no `Foo` passed sema; natively it printed 3 (the binding
# was an integer), and C refused it as an unsupported variable type. A type name
# is a built-in one, a declared or imported one, an integer of any width, or a
# type variable; what a pointer points at may stay opaque. Anything else is E0070.
printf 'profile app\nstruct P { x: i64 }\nfunc main(ctx: Context) {\n  let x: Foo = 3\n  ctx.io.println(x)\n}\n' > $SCRATCH/opo_utype.opo
ut_ok=1
for drv in check run native; do
  set +e; ./build/opo $drv $SCRATCH/opo_utype.opo > $SCRATCH/utype.txt 2>&1; trc=$?; set -e
  if [ "$trc" -eq 0 ] || ! grep -q 'opo_utype.opo:4:10: error\[E0070\]: .Foo. is not declared' $SCRATCH/utype.txt ||
     ! grep -q ': 1 error(s)' $SCRATCH/utype.txt; then
    printf "  FAIL  opo %s of let x: Foo: rc %s: %s\n" "$drv" "$trc" "$(tr '\n' ' ' < $SCRATCH/utype.txt)"; status=1; ut_ok=0
  fi
done
[ "$ut_ok" = 1 ] && printf "  ok    let x: Foo = 3 with no Foo is error[E0070] at 4:10, in check, run and native\n"

echo
echo "== opo fmt keeps every attribute =="
# fmt printed a function's attributes and no others: `@align(16) var g` lost
# its `@align`, `@bogus struct S {…}` came back with a field named `bogus`, and
# `@align(4096) var page: [4]i64` (no value) came back as `var page: [4]i64 =
# align(4096)`. Every attribute is printed where it was, and the tree is unchanged.
cat > $SCRATCH/opo_fmtattr.opo <<'PROG'
@align(16) var g: i64 = 3
@align(4096) var page: [4]i64
@bogus struct S {
  n: i64
  @inline func get(self) -> i64 { return self.n }
}
@x enum E { a, b }
@section(".boot") func early() {}
@export("k") @inline func two() -> i64 { return 2 }
@extern func labs(n: i64) -> i64
PROG
./build/opo fmt $SCRATCH/opo_fmtattr.opo > $SCRATCH/opo_fmtattr1.opo 2>&1 || true
./build/opo fmt $SCRATCH/opo_fmtattr1.opo > $SCRATCH/opo_fmtattr2.opo 2>&1 || true
./build/opo ast $SCRATCH/opo_fmtattr.opo > $SCRATCH/fmtattr.ast0 2>&1 || true
./build/opo ast $SCRATCH/opo_fmtattr1.opo > $SCRATCH/fmtattr.ast1 2>&1 || true
fa_ok=1
for want in '@align(16)' '@align(4096)' '@bogus' '  @inline' '@x' '@section(".boot")' '@export("k")' '@extern'; do
  grep -qxF -- "$want" $SCRATCH/opo_fmtattr1.opo || { printf "  FAIL  opo fmt lost the attribute line '%s'\n" "$want"; status=1; fa_ok=0; }
done
if grep -q '= align\|^  bogus$' $SCRATCH/opo_fmtattr1.opo; then
  printf "  FAIL  opo fmt printed an attribute as a value or a field: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_fmtattr1.opo)"; status=1; fa_ok=0
fi
if ! diff -q $SCRATCH/opo_fmtattr1.opo $SCRATCH/opo_fmtattr2.opo >/dev/null; then
  printf "  FAIL  opo fmt is not idempotent on attributes\n"; status=1; fa_ok=0
fi
if ! diff -q $SCRATCH/fmtattr.ast0 $SCRATCH/fmtattr.ast1 >/dev/null; then
  printf "  FAIL  opo fmt changed the tree of attributed declarations: %s\n" "$(diff $SCRATCH/fmtattr.ast0 $SCRATCH/fmtattr.ast1 | tr '\n' ' ')"; status=1; fa_ok=0
fi
[ "$fa_ok" = 1 ] && printf "  ok    opo fmt keeps attributes on functions, methods, bindings, structs and enums, idempotent, same tree\n"

echo
echo "== a field's or a member binding's attribute is kept, and judged =="
# The parser dropped every attribute on a struct field or a member `let`/`var`/
# `const` without a word: `struct S { @align(8) x: i64 }` was laid out as if
# it had none, and `@bogus x` passed. They are kept now: an unknown one is
# E0069, and one no backend lowers there is E9001 in C and natively. opo fmt
# prints them where they were.
fattr_rejects() {  # $1 = label, $2 = code, $3 = line:col, $4 = drivers that refuse, $5 = members
  printf 'profile app\nstruct S {\n%s\n  y: i64 = 2\n}\nfunc main(ctx: Context) {\n  let s = S{ x: 1 }\n  ctx.io.println(s.x + s.y)\n}\n' "$5" > $SCRATCH/opo_fattr.opo
  fa_ok=1
  for drv in $4; do
    set +e; ./build/opo $drv $SCRATCH/opo_fattr.opo > $SCRATCH/fattr.txt 2>&1; frc=$?; set -e
    if [ "$frc" -eq 0 ] || ! grep -q "opo_fattr.opo:$3: error\[$2\]" $SCRATCH/fattr.txt ||
       ! grep -q ': 1 error(s)' $SCRATCH/fattr.txt; then
      printf "  FAIL  opo %s of %s: rc %s: %s\n" "$drv" "$1" "$frc" "$(tr '\n' ' ' < $SCRATCH/fattr.txt)"; status=1; fa_ok=0
    fi
  done
  [ "$fa_ok" = 1 ] && printf "  ok    %s is error[%s] at %s (%s)\n" "$1" "$2" "$3" "$4"
}
fattr_rejects "@bogus on a field" E0069 3:4 "check run native" '  @bogus x: i64'
fattr_rejects "@bogus on a member const" E0069 4:4 "check run native" '  x: i64
  @bogus const K = 3'
fattr_rejects "@align(8) on a field" E9001 3:4 "run native" '  @align(8) x: i64'
fattr_rejects "@inline on a member const" E9001 4:4 "run native" '  x: i64
  @inline const K = 3'
if ./build/opo check $SCRATCH/opo_fattr.opo >/dev/null 2>&1; then
  printf "  ok    a known attribute on a member passes opo check (its default stays its default)\n"
else
  printf "  FAIL  a known attribute on a member was refused by opo check\n"; status=1
fi
cat > $SCRATCH/opo_fmtfattr.opo <<'PROG'
struct S {
  @align(8) x: i64
  @align(16) y: i64 = 2
  @inline const K = 3
  @export("m") pub func get(self) -> i64 { return self.x }
}
PROG
./build/opo fmt $SCRATCH/opo_fmtfattr.opo > $SCRATCH/opo_fmtfattr1.opo 2>&1 || true
./build/opo ast $SCRATCH/opo_fmtfattr.opo > $SCRATCH/fmtfattr.ast0 2>&1 || true
./build/opo ast $SCRATCH/opo_fmtfattr1.opo > $SCRATCH/fmtfattr.ast1 2>&1 || true
if [ "$(grep -c '^  @' $SCRATCH/opo_fmtfattr1.opo || true)" = "4" ] && diff -q $SCRATCH/fmtfattr.ast0 $SCRATCH/fmtfattr.ast1 >/dev/null &&
   grep -qx '  y: i64 = 2' $SCRATCH/opo_fmtfattr1.opo; then
  printf "  ok    opo fmt keeps the attributes of fields, a member const and a method, same tree\n"
else
  printf "  FAIL  opo fmt on member attributes gave: %s\n" "$(tr '\n' ' ' < $SCRATCH/opo_fmtfattr1.opo)"; status=1
fi

echo
echo "== an enum's member is one of its cases, and a path starts at a name =="
# `Color.purple` on an enum with no `purple` passed sema (both backends then
# refused it as an expression they did not support); it is E0080. A member
# path through a module alias nothing declares, `q.Box.make(5)` after `import
# opo_al_mod` (no `as q`), passed too; its head is E0070, as any undeclared
# name is. `std` of `std.math.absI` and `error` of `error.X` stay heads.
cat > $SCRATCH/opo_al_mod.opo <<'PROG'
profile app
pub struct Box {
  pub v: i64
  pub func make(v: i64) -> Box { return Box{ v: v } }
}
PROG
ecase_rejects() {  # $1 = label, $2 = code, $3 = line:col, $4 = a line of main
  printf 'profile app\nimport opo_al_mod\nenum Color { red, blue }\nfunc main(ctx: Context) {\n  let c = Color.blue\n  ctx.io.println(c == Color.red)\n%s\n}\n' "$4" > $SCRATCH/opo_ecase.opo
  set +e
  ./build/opo check $SCRATCH/opo_ecase.opo >$SCRATCH/ecase.txt 2>&1; ec=$?
  ./build/opo run $SCRATCH/opo_ecase.opo >$SCRATCH/ecase_r.txt 2>&1; er=$?
  ./build/opo native $SCRATCH/opo_ecase.opo >$SCRATCH/ecase_n.txt 2>&1; en=$?
  set -e
  if [ "$ec" -eq 0 ] || [ "$er" -eq 0 ] || [ "$en" -eq 0 ]; then
    printf "  FAIL  %s was accepted (check %s, run %s, native %s)\n" "$1" "$ec" "$er" "$en"; status=1
  elif grep -q "opo_ecase.opo:$3: error\[$2\]" $SCRATCH/ecase.txt && grep -q ': 1 error(s)' $SCRATCH/ecase.txt &&
       grep -q "opo_ecase.opo:$3: error\[$2\]" $SCRATCH/ecase_r.txt &&
       grep -q "opo_ecase.opo:$3: error\[$2\]" $SCRATCH/ecase_n.txt; then
    printf "  ok    %s is error[%s] at %s, in both backends\n" "$1" "$2" "$3"
  else
    printf "  FAIL  %s: expected only error[%s] at %s, got: %s\n" "$1" "$2" "$3" "$(tr '\n' ' ' < $SCRATCH/ecase.txt)"; status=1
  fi
}
ecase_rejects "Color.purple" E0080 7:24 '  ctx.io.println(Color.purple)'
ecase_rejects "q.Box.make(5) with no alias q" E0070 7:11 '  let b = q.Box.make(5)'
ecok=$(printf 'profile app\nimport opo_al_mod\nenum Color { red, blue }\nfunc main(ctx: Context) {\n  let c = Color.blue\n  ctx.io.println(c == Color.red)\n  ctx.io.println(opo_al_mod.Box.make(5).v)\n}\n' > $SCRATCH/opo_ecok.opo; ./build/opo check $SCRATCH/opo_ecok.opo 2>&1) || true
if printf '%s' "$ecok" | grep -q 'ok (no problems found)'; then
  printf "  ok    a real case, and a path through the module's own name, still check\n"
else
  printf "  FAIL  a real case or a module path was refused: %s\n" "$(printf '%s' "$ecok" | tr '\n' ' ')"; status=1
fi

echo
echo "== sema types every field, method, struct and function, not the first 48 / 256 / 128 / 256 =="
# Sema's signature tables were fixed arrays: a struct's first 48 fields, 256
# methods, 128 structs and 256 functions. Past them a field or a call had no
# type, so `s.last + b` with a 49th field `last: i32` and `b: i64` passed and
# both backends computed it at i32 (it trapped on an i32 overflow at 2^31 - 1,
# where an i64 sum is fine). The same cap hid two i32/i64 mixes in
# selfhost/codegen_arm.opo itself (its `Arm` has 75 fields).
{
  printf 'profile app\nstruct Big {\n'
  i=0; while [ $i -lt 48 ]; do printf '  f%d: i64\n' $i; i=$((i + 1)); done
  printf '  last: i32\n}\nfunc main() {\n  let s = Big{ '
  i=0; while [ $i -lt 48 ]; do printf 'f%d: 0, ' $i; i=$((i + 1)); done
  printf 'last: 2147483647 }\n  let b: i64 = 1\n  println(s.last + b)\n}\n'
} > $SCRATCH/opo_wide.opo
{
  printf 'profile app\n'
  i=0; while [ $i -lt 300 ]; do printf 'func fn%d() -> i64 { return %d }\n' $i $i; i=$((i + 1)); done
  printf 'func main() {\n  let k: i32 = 1\n  println(k + fn299())\n}\n'
} > $SCRATCH/opo_manyfn.opo
widechk() {  # $1 = label, $2 = file, $3 = line:col
  set +e
  ./build/opo check $SCRATCH/$2 > $SCRATCH/wide.txt 2>&1; wc=$?
  ./build/opo run $SCRATCH/$2 > $SCRATCH/wide_r.txt 2>&1; wr=$?
  set -e
  if [ "$wc" -ne 0 ] && [ "$wr" -ne 0 ] && grep -q ': 1 error(s)' $SCRATCH/wide.txt &&
     grep -qF "$2:$3: error[E0011]: mixing \`i32\` and \`i64\`" $SCRATCH/wide.txt &&
     grep -qF "$2:$3: error[E0011]" $SCRATCH/wide_r.txt; then
    printf "  ok    %s is E0011 at %s\n" "$1" "$3"
  else
    printf "  FAIL  %s (check %s, run %s): %s\n" "$1" "$wc" "$wr" "$(tr '\n' ' ' < $SCRATCH/wide.txt)"; status=1
  fi
}
widechk "an i32 49th field plus an i64" opo_wide.opo 56:18
widechk "an i32 plus the i64 result of a program's 300th function" opo_manyfn.opo 304:13
if ./build/opo check selfhost/codegen_arm.opo 2>&1 | grep -q 'ok (no problems found)'; then
  printf "  ok    selfhost/codegen_arm.opo checks clean with every Arm field typed\n"
else
  printf "  FAIL  selfhost/codegen_arm.opo: %s\n" "$(./build/opo check selfhost/codegen_arm.opo 2>&1 | head -3 | tr '\n' ' ')"; status=1
fi

echo
echo "== a range loop ends at its type's maximum, in its type (run, native, obj, self-hosted) =="
# `for i in (hi - 1)..=hi` with hi the i64 maximum never ended in any backend:
# each lowered `..=` to `i <= hi; i++`, and i + 1 wrapped to the minimum. The
# loop variable was also an i64 (a C long long, a plain native slot) whatever
# the range's type, so over u8 bounds `i + 1` gave 256 where §8 makes `i` a u8
# (a trap), and a u64 past 2^63 printed negative; C re-read `hi` every turn.
# Now `lo..=hi` tests lo <= hi once and stops at hi before stepping past it,
# `lo..<hi` steps only below hi, each bound is read once, and the comparison
# and the variable have the range's type and signedness.
cat > $SCRATCH/opo_rng.opo <<'PROG'
profile app
func bound(h: i64) -> i64 {
  println("bound")
  return h
}
func main() {
  let i8m: i8 = 127
  let i16m: i16 = 32767
  let i32m: i32 = 2147483647
  let i64m: i64 = 9223372036854775807
  let u8m: u8 = 255
  let u16m: u16 = 65535
  let u32m: u32 = 4294967295
  let u64m: u64 = 18446744073709551615
  var guard = 0                      // a wrapping loop ends, wrong
  for a in (i8m - 1)..=i8m { println(a)  guard += 1  if guard > 40 { break } }
  for b in (i16m - 1)..=i16m { println(b)  guard += 1  if guard > 40 { break } }
  for c in (i32m - 1)..=i32m { println(c)  guard += 1  if guard > 40 { break } }
  for d in (i64m - 1)..=i64m { println(d)  guard += 1  if guard > 40 { break } }
  for e in (u8m - 1)..=u8m { println(e)  guard += 1  if guard > 40 { break } }
  for f in (u16m - 1)..=u16m { println(f)  guard += 1  if guard > 40 { break } }
  for g in (u32m - 1)..=u32m { println(g)  guard += 1  if guard > 40 { break } }
  for h in (u64m - 1)..=u64m { println(h)  guard += 1  if guard > 40 { break } }
  let half: u64 = 9223372036854775807
  for k in half..<(half + 2) { println(k) }
  for m in 5..<3 { println(m) }
  for m in 3..<3 { println(m) }
  for m in 3..=3 { println(m) }
  for m in 4..=3 { println(m) }
  let m3: i64 = -3
  for m in m3..<(m3 + 2) { println(m) }
  let i8n: i8 = -128
  for q in i8n..<(i8n + 2) { println(q) }
  for q in i8n..=(i8n + 1) { println(q) }
  let u8z: u8 = 0
  for r in u8z..<u8z { println(r) }
  for r in u8z..=u8z { println(r) }
  for s in 0..<bound(2) { println(s) }
  for s in 0..=bound(1) { println(s) }
  var n = 0
  for t in (u8m - 3)..=u8m {
    if t == 253 { continue }
    n += 1
  }
  println(n)
  for v in (i64m - 3)..=i64m {
    if v == i64m - 1 { break }
    n += 1
  }
  println(n)
  for e in (u8m - 1)..=u8m { println(e + 1) }
}
PROG
cat > $SCRATCH/opo_rng.exp <<'PROG'
126
127
32766
32767
2147483646
2147483647
9223372036854775806
9223372036854775807
254
255
65534
65535
4294967294
4294967295
18446744073709551614
18446744073709551615
9223372036854775807
9223372036854775808
3
-3
-2
-128
-127
-128
-127
0
bound
0
1
bound
0
1
3
5
255
PROG
rngtrap="opossum: integer overflow in \`+\` on u8 at $SCRATCH/opo_rng.opo:51:40"
rngchk() {  # $1 = label, $2 = stdout file, $3 = stderr file
  if diff $SCRATCH/opo_rng.exp $2 >/dev/null && [ "$(cat $3)" = "$rngtrap" ]; then
    printf "  ok    %s: every width's ..= stops at its maximum, ..< keeps below, hi is read once, u8 + 1 traps\n" "$1"
  else
    printf "  FAIL  %s range loops: %s | %s\n" "$1" "$(tr '\n' ' ' < $2 | head -c 300)" "$(cat $3)"; status=1
  fi
}
for b in run native obj; do
  ./build/opo $b $SCRATCH/opo_rng.opo > $SCRATCH/rng_$b.out 2> $SCRATCH/rng_$b.err || true
  rngchk "$b" $SCRATCH/rng_$b.out $SCRATCH/rng_$b.err
done
if command -v clang >/dev/null 2>&1; then
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_rng.opo > $SCRATCH/opo_rng.s 2>/dev/null || true
  clang $SCRATCH/opo_rng.s -o $SCRATCH/opo_rng_sh 2>/dev/null || true
  $SCRATCH/opo_rng_sh > $SCRATCH/rng_sh.out 2> $SCRATCH/rng_sh.err || true
  rngchk "self-hosted" $SCRATCH/rng_sh.out $SCRATCH/rng_sh.err
fi

echo
echo "== an error value prints its name; eprint/eprintln print any value (F27) =="
# In a `catch (e)`, println(e) printed the error's code (2) in C, natively and
# self-hosted, though format("{}", e) gives its name; eprintln(e) was invalid C
# (an undeclared opo_eprintln_int), as was any eprint/eprintln of a number, a
# float or a bool under either profile (F27): the C print family picked its
# numeric variant by testing the wrong character of its name, and the stderr
# variants did not exist. Each now prints what println would, on its stream.
cat > $SCRATCH/opo_errp.opo <<'PROG'
profile app
error E { bad, worse }
func f(x: i32) throws -> i32 {
  if x > 0 { throw error.worse }
  return x
}
func main(ctx: Context) {
  let r = f(1) catch (e) {
    println(e)
    print(e)
    println("")
    println(format("[{}]", e))
    eprintln(e)
    eprint(e)
    eprintln("")
    ctx.io.println(e)
    ctx.io.eprintln(e)
    return
  }
  println(r)
}
PROG
errpchk() {  # $1 = label, $2 = stdout file, $3 = stderr file
  if [ "$(tr '\n' '|' < $2)" = "worse|worse|[worse]|worse|" ] &&
     [ "$(tr '\n' '|' < $3)" = "worse|worse|worse|" ]; then
    printf "  ok    %s: println, print, eprintln, eprint and a Console print an error as its name\n" "$1"
  else
    printf "  FAIL  %s printed an error as: %s / %s\n" "$1" "$(tr '\n' '|' < $2)" "$(tr '\n' '|' < $3)"; status=1
  fi
}
for b in run native obj; do
  ./build/opo $b $SCRATCH/opo_errp.opo > $SCRATCH/errp_$b.out 2> $SCRATCH/errp_$b.err || true
  errpchk "$b" $SCRATCH/errp_$b.out $SCRATCH/errp_$b.err
done
if command -v clang >/dev/null 2>&1; then
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_errp.opo > $SCRATCH/opo_errp.s 2>/dev/null || true
  clang $SCRATCH/opo_errp.s -o $SCRATCH/opo_errp_sh 2>/dev/null || true
  $SCRATCH/opo_errp_sh > $SCRATCH/errp_sh.out 2> $SCRATCH/errp_sh.err || true
  errpchk "self-hosted" $SCRATCH/errp_sh.out $SCRATCH/errp_sh.err
fi
cat > $SCRATCH/opo_eprn.opo <<'PROG'
profile app
func main() {
  eprint(3)
  eprintln(42)
  eprintln(2.5)
  eprintln(true)
  eprint(false)
  let u: u64 = 18446744073709551615
  eprintln(u)
  let k: i8 = -7
  eprintln(k)
  println("out")
}
PROG
sed 's/^profile app$/profile core/' $SCRATCH/opo_eprn.opo > $SCRATCH/opo_eprnc.opo
for f in opo_eprn opo_eprnc; do
  for b in run native obj; do
    ./build/opo $b $SCRATCH/$f.opo > $SCRATCH/$f.$b.out 2> $SCRATCH/$f.$b.err || true
    if [ "$(cat $SCRATCH/$f.$b.out)" = "out" ] &&
       [ "$(tr '\n' '|' < $SCRATCH/$f.$b.err)" = "342|2.5|true|false18446744073709551615|-7|" ]; then
      printf "  ok    %s %s: eprint/eprintln of an int, f64, bool, u64 and i8 go to stderr\n" "$f" "$b"
    else
      printf "  FAIL  %s %s: %s / %s\n" "$f" "$b" "$(tr '\n' '|' < $SCRATCH/$f.$b.out)" \
        "$(head -c 300 $SCRATCH/$f.$b.err | tr '\n' '|')"; status=1
    fi
  done
done

echo
echo "== a string with a 0 byte: format, ==, <, the methods, Map keys, switch (run, native, obj) =="
# `.len`, indexing and C's printing read a string's length from its header
# (F51), but format("{}", s) went through printf's %s, `==`, `<`, a Map key
# and a string switch through strcmp, and every string method through strlen
# and strstr: each stopped at a 0 byte inside the string (one read from a
# file). So "a\0b" == "a\0c" was true, "a\0b\0c".contains("c") false, its
# trim() one byte long, and "1\02".toInt() was 1. Natively the same, and
# println printed up to the 0 byte. Each now measures and compares by length.
printf 'a\000b\000c' > $SCRATCH/nul_s.bin
printf 'a\000c' > $SCRATCH/nul_t.bin
printf 'a\000b' > $SCRATCH/nul_u.bin
printf '\000' > $SCRATCH/nul_z.bin
printf '\000c' > $SCRATCH/nul_zc.bin
printf 'x\000y\nz' > $SCRATCH/nul_xy.bin
printf '1\0002' > $SCRATCH/nul_num.bin
cat > $SCRATCH/opo_nulall.opo <<PROG
profile app
struct P { name: string  n: i64 }
func rd(ctx: Context, p: string) -> string {
  let t = ctx.fs.readAll(p) catch { return "" }
  return t
}
func ti(s: string) throws -> i64 {
  let v = try s.toInt()
  return v
}
func tf(s: string) throws -> f64 {
  let v = try s.toFloat()
  return v
}
func main(ctx: Context) {
  let s = rd(ctx, "$SCRATCH/nul_s.bin")
  let t = rd(ctx, "$SCRATCH/nul_t.bin")
  let u = rd(ctx, "$SCRATCH/nul_u.bin")
  let z = rd(ctx, "$SCRATCH/nul_z.bin")
  let zc = rd(ctx, "$SCRATCH/nul_zc.bin")
  let xy = rd(ctx, "$SCRATCH/nul_xy.bin")
  let num = rd(ctx, "$SCRATCH/nul_num.bin")
  println(format("{} {} {}", s.len, format("{}|", s).len, format("<{}>", u).len))
  println(format("{} {} {} {} {}", u == t, u != t, u < t, t > u, u == "a"))
  println(format("{} {} {}", s.contains("c"), s.indexOf("c") orelse -1, s.lastIndexOf(z) orelse -1))
  println(format("{} {} {}", s.startsWith(u), s.endsWith(zc), u.startsWith("ab")))
  println(format("{} {} {}", s.trim().len, s.trimStart().len, s.trimEnd().len))
  println(format("{} {} {}", s.toUpper().len, s.toLower().len, s.repeat(2).len))
  println(format("{} {}", s.replace("b", "XY").len, s.dropPrefix("a").len))
  let parts = s.split(z)
  let ls = xy.splitLines()
  var xs: [2]string = [s, t]
  println(format("{} {} {} {}", parts.len, ls.len, ls[0].len, xs[0..<2].join("-").len))
  let a = ti(num) catch -7
  let b = tf(num) catch -7.5
  println(format("{} {}", a, b))
  var m = Map<string, string>{}
  m.put(u, "U")
  m.put(t, "T")
  println(format("{} {}", m.len, m.get(u) orelse "none"))
  let k = switch u {
    "a" => 1
    else => 2
  }
  let p1 = P{ name: u, n: 1 }
  let p2 = P{ name: t, n: 1 }
  println(format("{} {}", k, p1 == p2))
  println(u)
}
PROG
cat > $SCRATCH/opo_nulall.exp <<'PROG'
5 6 5
false true true true false
true 4 3
true true false
5 5 5
5 5 10
6 4
3 2 3 9
-7 -7.5
2 U
2 false
a@b
PROG
for b in run native obj; do
  ./build/opo $b $SCRATCH/opo_nulall.opo 2>&1 | tr '\000' '@' > $SCRATCH/nulall_$b.out || true
  if diff $SCRATCH/opo_nulall.exp $SCRATCH/nulall_$b.out >/dev/null; then
    printf "  ok    %s: a string with 0 bytes formats, compares, searches, splits, parses and keys a Map whole\n" "$b"
  else
    printf "  FAIL  %s, a string with 0 bytes: %s\n" "$b" "$(tr '\n' '|' < $SCRATCH/nulall_$b.out | head -c 400)"; status=1
  fi
done
# …and natively prints whole and is walked whole by `for b in s`, as in C
# since F51 (natively the loop stopped at the first 0 byte)
cat > $SCRATCH/opo_nulpr.opo <<PROG
profile app
func main(ctx: Context) {
  let f = ctx.fs.readAll("$SCRATCH/nul_s.bin") catch { return }
  var n = 0
  var sum: i64 = 0
  for b in f {
    n += 1
    sum += i64(b)
  }
  println(format("{} {}", n, sum))
  println(f)
  print(f)
  println("|")
  eprintln(f)
  eprint(f)
  eprintln("|")
  ctx.io.println(f)
}
PROG
for b in run native obj; do
  ./build/opo $b $SCRATCH/opo_nulpr.opo > $SCRATCH/nulpr_$b.out 2> $SCRATCH/nulpr_$b.err || true
  if [ "$(tr '\000' '@' < $SCRATCH/nulpr_$b.out | tr '\n' '|')" = "5 294|a@b@c|a@b@c||a@b@c|" ] &&
     [ "$(tr '\000' '@' < $SCRATCH/nulpr_$b.err | tr '\n' '|')" = "a@b@c|a@b@c||" ]; then
    printf "  ok    %s: for-in walks, and println, print, eprintln, eprint and a Console print, a string's 0 bytes too\n" "$b"
  else
    printf "  FAIL  %s printed a string with 0 bytes as: %s / %s\n" "$b" \
      "$(tr '\000' '@' < $SCRATCH/nulpr_$b.out | tr '\n' '|')" "$(tr '\000' '@' < $SCRATCH/nulpr_$b.err | tr '\n' '|')"; status=1
  fi
done

echo
echo "== an unannotated let holding an f32 is an f32 (run, native, obj, self-hosted) =="
# Sema types `let q = one / three` (one, three: f32) as an f32, but both
# backends declared it from the value's class alone, a double: `q * three`
# then multiplied in double precision and `q * three == one` was false where
# f32 arithmetic gives true. The same for a `var`, and for the f32 a call
# returns. Sema now writes `f32` in as the binding's annotation.
cat > $SCRATCH/opo_f32let.opo <<'PROG'
profile app
func third(x: f32, d: f32) -> f32 { return x / d }
func main() {
  let one: f32 = 1.0
  let three: f32 = 3.0
  let q = one / three
  var w = one / three
  w = w * three
  let f = third(one, three)
  let g = f * three
  let h: f32 = f * three
  println(q * three == one)
  println(w == one)
  println(g == h)
  println(q + q + q == one)
  println(q)
}
PROG
f32lchk() {  # $1 = label, $2 = output
  if [ "$2" = "true|true|true|true|0.333333|" ]; then
    printf "  ok    %s: an unannotated let or var of an f32 value computes in f32\n" "$1"
  else
    printf "  FAIL  %s: an unannotated f32 let printed %s\n" "$1" "$2"; status=1
  fi
}
for b in run native obj; do
  f32lchk "$b" "$(./build/opo $b $SCRATCH/opo_f32let.opo 2>&1 | tr '\n' '|')"
done
if command -v clang >/dev/null 2>&1; then
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_f32let.opo > $SCRATCH/opo_f32let.s 2>/dev/null || true
  clang $SCRATCH/opo_f32let.s -o $SCRATCH/opo_f32let_sh 2>/dev/null || true
  f32lchk "self-hosted" "$($SCRATCH/opo_f32let_sh 2>&1 | tr '\n' '|')"
fi

echo
echo "== an expression-bodied lambda's body is type-checked =="
# Sema checked such a body quietly: `(x: u8) => x == 300` passed, and so did
# `(x: i32) => x + base` with base an i64 (examples/lib/language.opo had two).
# The body is now checked as any expression is.
cat > $SCRATCH/opo_lambody.opo <<'PROG'
profile app
func main() {
  let base: i64 = 100
  let f = (x: u8) => x == 300
  let g = (x: i32) => x + base
  println(f(3))
  println(g(5))
}
PROG
set +e
./build/opo check $SCRATCH/opo_lambody.opo > $SCRATCH/lambody.txt 2>&1; lbc=$?
./build/opo run $SCRATCH/opo_lambody.opo > $SCRATCH/lambody_r.txt 2>&1; lbr=$?
./build/opo native $SCRATCH/opo_lambody.opo > $SCRATCH/lambody_n.txt 2>&1; lbn=$?
set -e
if [ "$lbc" -ne 0 ] && [ "$lbr" -ne 0 ] && [ "$lbn" -ne 0 ] && grep -q ': 2 error(s)' $SCRATCH/lambody.txt &&
   grep -qF 'opo_lambody.opo:4:27: error[E0044]: 300 does not fit in `u8`' $SCRATCH/lambody.txt &&
   grep -qF 'opo_lambody.opo:5:25: error[E0011]: mixing `i32` and `i64`' $SCRATCH/lambody.txt &&
   grep -qF 'opo_lambody.opo:5:25: error[E0011]' $SCRATCH/lambody_r.txt &&
   grep -qF 'opo_lambody.opo:5:25: error[E0011]' $SCRATCH/lambody_n.txt; then
  printf "  ok    a lambda body's out-of-range constant is E0044 and its i32/i64 mix E0011, in check, run and native\n"
else
  printf "  FAIL  lambda body (check %s, run %s, native %s): %s\n" "$lbc" "$lbr" "$lbn" "$(tr '\n' ' ' < $SCRATCH/lambody.txt)"; status=1
fi

echo
echo "== a returned slice of the function's own frame is E0076 (§11d) =="
# `func vals(k: i64) -> []i64 { return [k, k + 1] }` handed back a view of
# the frame's array literal: C printed 8475408512 for vals(1)[0], natively
# only that literal form was refused (E9001) and a local array, a range of
# one, an array parameter or a local slice bound to one printed garbage in
# both. A slice is ptr + len (§11d); the storage dies with the call. It is now
# E0076 at the returned value; a slice of a parameter's, a global's or a
# pointee's storage, and an array returned as `[N]T`, are fine.
fvrej() {  # $1 = label, $2 = line:col, $3 = the declarations
  printf 'profile app\nstruct W { a: [2]i64 }\n%s\nfunc main() {\n  let v = vals(5)\n  println(v[0])\n}\n' "$3" > $SCRATCH/opo_fv.opo
  set +e
  ./build/opo check $SCRATCH/opo_fv.opo > $SCRATCH/fv.txt 2>&1; fc=$?
  ./build/opo run $SCRATCH/opo_fv.opo > $SCRATCH/fv_r.txt 2>&1; fr=$?
  ./build/opo native $SCRATCH/opo_fv.opo > $SCRATCH/fv_n.txt 2>&1; fn=$?
  set -e
  if [ "$fc" -ne 0 ] && [ "$fr" -ne 0 ] && [ "$fn" -ne 0 ] && grep -q ': 1 error(s)' $SCRATCH/fv.txt &&
     grep -qF "opo_fv.opo:$2: error[E0076]: this returns a slice of \`vals\`'s own storage" $SCRATCH/fv.txt &&
     grep -qF "opo_fv.opo:$2: error[E0076]" $SCRATCH/fv_r.txt && grep -qF "opo_fv.opo:$2: error[E0076]" $SCRATCH/fv_n.txt; then
    printf "  ok    returning %s as a []i64 is E0076 at %s (check, run, native)\n" "$1" "$2"
  else
    printf "  FAIL  returning %s (check %s, run %s, native %s): %s\n" "$1" "$fc" "$fr" "$fn" "$(tr '\n' ' ' < $SCRATCH/fv.txt)"; status=1
  fi
}
fvrej "an array literal" 3:37 'func vals(k: i64) -> []i64 { return [k, k + 1] }'
fvrej "a local array" 3:58 'func vals(k: i64) -> []i64 { let xs = [k, k + 1]  return xs }'
fvrej "a range of a local array" 3:65 'func vals(k: i64) -> []i64 { var a: [2]i64 = [k, k + 1]  return a[0..<2] }'
fvrej "a local slice bound to a literal" 3:65 'func vals(k: i64) -> []i64 { let xs: []i64 = [k, k + 1]  return xs }'
fvrej "a local slice of a local array" 3:78 'func vals(k: i64) -> []i64 { let a = [k, k]  let b: []i64 = a[0..<1]  return b }'
fvrej "an array field of a local struct" 3:61 'func vals(k: i64) -> []i64 { let w = W{ a: [k, k] }  return w.a[0..<2] }'
cat > $SCRATCH/opo_fvok.opo <<'PROG'
profile app
const G: [2]i64 = [5, 6]
var H: [2]i64 = [7, 8]
struct W {
  a: [2]i64
  func view(self: *W) -> []i64 { return self.a[0..<2] }
}
func g1() -> []i64 { return G[0..<2] }
func h1() -> []i64 { return H }
func pass(s: []i64) -> []i64 { return s[1..<2] }
func pass2(s: []i64) -> []i64 {
  let t = s[0..<1]
  return t
}
func fixed(k: i64) -> [2]i64 { return [k, k] }
func main() {
  var w = W{ a: [3, 4] }
  let v = w.view()
  println(g1()[0] + h1()[1] + pass(G[0..<2])[0] + pass2(G[0..<2])[0] + fixed(1)[0] + v[1])
}
PROG
for b in run native obj; do
  fvo=$(./build/opo $b $SCRATCH/opo_fvok.opo 2>&1) || true
  if [ "$fvo" = "29" ]; then
    printf "  ok    %s: slices of a global, a parameter and a pointee, and a returned [N]T, still run\n" "$b"
  else
    printf "  FAIL  %s: returning a slice that outlives the call printed: %s\n" "$b" "$fvo"; status=1
  fi
done

echo
echo "== C: an array literal indexed directly =="
# `println([10, 20, 30][1])` passed sema and failed in clang: the literal's
# compound literal went unparenthesised into the OPO_AT macro, whose commas
# split it into five arguments. Parenthesised, it reads the element, and an
# index past the end traps as any other does. (Natively it is still E9001.)
printf 'func main() {\n  println([10, 20, 30][1])\n  println([1.5, 2.5][1])\n  println(["a", "bc"][1])\n  println([10, 20, 30].len)\n  println([10, 20, 30][5])\n}\n' > $SCRATCH/opo_litidx.opo
lio=$(./build/opo run $SCRATCH/opo_litidx.opo 2>$SCRATCH/litidx_err.txt | tr '\n' ' ') || true
if [ "$lio" = "20 2.5 bc 3 " ] && grep -q 'index 5 out of bounds for length 3 at .*opo_litidx.opo:6:23' $SCRATCH/litidx_err.txt; then
  printf "  ok    C: [10, 20, 30][1] is 20, f64 and string literals too, and [10, 20, 30][5] traps\n"
else
  printf "  FAIL  C: an indexed literal gave '%s', stderr: %s\n" "$lio" "$(tr '\n' ' ' < $SCRATCH/litidx_err.txt)"; status=1
fi

# natively an indexed literal was E9001: it is built in frame slots of its own
for b in native obj; do
  lio=$(./build/opo $b $SCRATCH/opo_litidx.opo 2>$SCRATCH/litidx_err.txt | tr '\n' ' ') || true
  if [ "$lio" = "20 2.5 bc 3 " ] && grep -q 'index 5 out of bounds for length 3 at .*opo_litidx.opo:6:23' $SCRATCH/litidx_err.txt; then
    printf "  ok    %s: [10, 20, 30][1] is 20, f64 and string literals too, and [10, 20, 30][5] traps\n" "$b"
  else
    printf "  FAIL  %s: an indexed literal gave '%s', stderr: %s\n" "$b" "$lio" "$(tr '\n' ' ' < $SCRATCH/litidx_err.txt)"; status=1
  fi
done

echo
echo "== native: arrays of structs, array fields, and array literals as values =="
# Natively these were E9001: a struct's `[N]T` field (its elements inline, a
# view of its words when read), an array or slice of structs (an element is
# the struct's words; a slice strides by them), returning an array literal
# (built in the caller's storage) and an array literal used as a value
# (indexed, iterated, passed: built in frame slots of its own, in the
# parameter's element type). Copying an array of structs retains the
# strings the copy holds; an array value of structs owns them, and gives
# them up on return or when written again.
cat > $SCRATCH/opo_nd_afield.opo <<'PROG'
profile app
struct Rect {
  width: f64 = 1.0
  name: string = "r"
}
struct Grid {
  cells: [3]i64 = [11, 22, 33]
  ratios: [2]f64 = [0.5, 1.5]
  rects: [2]Rect
  part: [3]i64 = [7]
  tag: i64 = 4
  view: []i64
}
func makeGrid() -> Grid { return Grid{ tag: 9 } }
func sumOf(xs: []i64) -> i64 { return xs[0] + xs[1] + xs[2] }
func totalOf(g: Grid) -> i64 {
  var t = 0
  for c in g.cells {
    t = t + c
  }
  return t
}
func main(ctx: Context) {
  var a = makeGrid()
  var b = a
  b.cells[0] = 99
  ctx.io.println(format("copy {} {} {}", a.cells[0], b.cells[0], a.tag))
  ctx.io.println(format("read {} {} {} {}", a.cells[2], a.ratios[1], a.ratios.len, a.part[1]))
  ctx.io.println(format("pass {} {}", sumOf(a.cells), totalOf(a)))
  a.rects[1] = Rect{ width: 2.5, name: format("w{}", 2) }
  a.rects[0].width += 1.0
  ctx.io.println(format("rects {} {} {} {}", a.rects[0].width, a.rects[1].width, a.rects[1].name, b.rects[1].name))
  b.cells = [1, 2, 3]
  b.part = a.cells
  ctx.io.println(format("assign {} {} {}", b.cells[2], b.part[0], b.part[2]))
  let src = [5, 6, 7, 8]
  a.view = src[1..<4]
  ctx.io.println(format("view {} {} {}", a.view.len, a.view[0], sumOf(a.view)))
  var tot = 0.0
  for r in a.rects {
    tot += r.width
  }
  ctx.io.println(tot)
  let g2 = Grid{ cells: make3(5), view: src }
  ctx.io.println(format("{} {} {}", g2.cells[1], g2.view[3], g2.rects[0].name))
}
func make3(k: i64) -> [3]i64 {
  return [k, k * 2, k * 3]
}
PROG
nd_runs "array fields: read, write, copy, pass, assign, iterate, a []T field" "copy 11 99 9|read 33 1.5 2 0|pass 66 66|rects 2 2.5 w2 r|assign 3 11 33|view 3 6 21|4.5|10 8 r|" $SCRATCH/opo_nd_afield.opo run native obj
cat > $SCRATCH/opo_nd_astruct.opo <<'PROG'
profile app
struct Item {
  name: string
  qty: i64
  w: f32 = 0.5
  func label(self) -> string { return format("{}x{}", self.name, self.qty) }
  func add(self: *Item, k: i64) { self.qty += k }
}
func total(xs: []Item) -> i64 {
  var t = 0
  for it in xs { t += it.qty }
  return t
}
func firstName(xs: [3]Item) -> string { return xs[0].name }
func mkItems(k: i64) -> [3]Item {
  return [Item{ name: format("a{}", k), qty: k }, Item{ name: "b", qty: k * 2 }, Item{ name: "c", qty: 1 }]
}
func body(ctx: Context) {
  var items = [Item{ name: format("n{}", 1), qty: 3 }, Item{ name: "two", qty: 4 }]
  ctx.io.println(format("{} {} {} {}", items.len, items[0].name, items[1].qty, items[1].w))
  items[0].qty += 10
  items[1] = Item{ name: format("re{}", 2), qty: 5 }
  items[1].add(2)
  ctx.io.println(format("{} {} {}", items[0].label(), items[1].label(), total(items)))
  let copy = items
  items[0].name = "changed"
  ctx.io.println(format("{} {}", copy[0].name, items[0].name))
  var bag: [3]Item
  bag[2].qty = 9
  ctx.io.println(format("[{}] {} {}", bag[0].name, bag[2].qty, total(bag[1..<3])))
  let m = mkItems(7)
  ctx.io.println(format("{} {} {}", m[0].name, m[2].qty, firstName(m)))
  ctx.io.println(mkItems(2)[1].label())
  var acc = 0
  for i in 0..<3 {
    for it in mkItems(i) { acc += it.qty }
  }
  ctx.io.println(acc)
  for k in [3, 4] {
    ctx.io.println(total([Item{ name: "x", qty: k }, Item{ name: format("y{}", k), qty: 2 }]))
  }
  let one = items[1]
  ctx.io.println(one.label())
}
func main(ctx: Context) {
  let s0 = strLive()
  body(ctx)
  ctx.io.println(strLive() - s0)
}
PROG
ndas="2 n1 4 0.5|n1x13 re2x7 20|n1 changed|[] 9 9|a7 1 a7|bx4|12|5|6|re2x7|"
nd_runs "arrays and slices of structs, returned, iterated, copied; no string outlives them" "${ndas}0|" $SCRATCH/opo_nd_astruct.opo native obj
# C prints the same, but leaks nine of the strings those arrays held
ndasc=$(./build/opo run $SCRATCH/opo_nd_astruct.opo 2>&1 | sed '$d' | tr '\n' '|') || true
if [ "$ndasc" = "$ndas" ]; then
  printf "  ok    run: arrays and slices of structs\n"
else
  printf "  FAIL  run: arrays of structs printed %s (want %s)\n" "$ndasc" "$ndas"; status=1
fi
cat > $SCRATCH/opo_nd_abig.opo <<'PROG'
profile app
struct P {
  a: i64
  s: string = "p"
  f: f64
}
struct Huge {
  pad: [5000]i64
  tail: P
  arr: [3]P
}
func sumA(xs: []P) -> i64 {
  var t = 0
  for p in xs { t += p.a }
  return t
}
func mkHuge(k: i64) -> Huge {
  var h = Huge{ tail: P{ a: k, f: 1.5 } }
  h.pad[4999] = k * 2
  h.arr[2].a = k * 3
  return h
}
func main(ctx: Context) {
  var big: [2000]P
  big[1999] = P{ a: 7, s: format("x{}", 1), f: 2.0 }
  big[0].a = 3
  ctx.io.println(format("{} {} {} {}", sumA(big), big[1999].s, big[5].s, big.len))
  let h = mkHuge(4)
  ctx.io.println(format("{} {} {} {} {}", h.pad[4999], h.tail.a, h.tail.s, h.arr[2].a, h.pad.len))
  var h2 = h
  h2.tail.a = 100
  ctx.io.println(format("{} {}", h.tail.a, h2.tail.a))
}
PROG
nd_runs "2000 structs in a frame, a 5000-element array field" "10 x1 p 2000|8 4 p 12 5000|4 100|" $SCRATCH/opo_nd_abig.opo run native obj
cat > $SCRATCH/opo_nd_abare.opo <<'PROG'
profile core
struct P {
  x: i64
  y: i64
}
struct Poly {
  pts: [3]P
  n: i64
}
const CORNERS = [P{ x: 0, y: 0 }, P{ x: 4, y: 0 }, P{ x: 4, y: 3 }]
func trio(k: i64) -> [3]i64 {
  return [k, k * 2, k * 3]
}
func perim(ps: []P) -> i64 {
  var t = 0
  for i in 0..<ps.len {
    let a = ps[i]
    let b = ps[(i + 1) % ps.len]
    t += (b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y)
  }
  return t
}
func main() {
  println(trio(5)[2])
  println([10, 20, 30][1])
  println(perim(CORNERS))
  var poly = Poly{ pts: [P{ x: 1, y: 1 }, P{ x: 2, y: 5 }], n: 2 }
  poly.pts[2] = P{ x: 9, y: 9 }
  println(poly.pts[2].x + poly.pts[1].y)
  println(perim(poly.pts[0..<2]))
}
PROG
nd_runs "arrays of structs and array literals on a core profile" "15|20|50|14|34|" $SCRATCH/opo_nd_abare.opo run native obj
nd_elf "arrays of structs, a returned array literal, a top-level array of structs" "15|20|50|14|34|" $SCRATCH/opo_nd_abare.opo
# a `[]T` result is a view, and the literal's storage is the callee's frame:
# C returned that dangling view (`vals(1)[0]` printed 8475408512) and native
# refused it (E9001); sema now refuses it for both, E0076 at the literal
printf 'func vals(k: i64) -> []i64 {\n  return [k, k + 1]\n}\nfunc main(ctx: Context) {\n  ctx.io.println(vals(1)[0])\n}\n' > $SCRATCH/opo_nd_bad.opo
if ./build/opo native $SCRATCH/opo_nd_bad.opo > $SCRATCH/nd_bad.txt 2>&1; then
  printf "  FAIL  native: returning an array literal as a []T was accepted\n"; status=1
elif grep -qF "opo_nd_bad.opo:2:10: error[E0076]: this returns a slice of \`vals\`'s own storage" $SCRATCH/nd_bad.txt; then
  printf "  ok    native: returning an array literal as a []T is E0076 at 2:10\n"
else
  printf "  FAIL  native: returning an array literal as a []T: %s\n" "$(head -2 $SCRATCH/nd_bad.txt | tr '\n' ' ')"; status=1
fi

echo
echo "== native: List and Map fields in a struct (run, native, obj) =="
# A List or Map field is its header {p, len, cap} inline in the struct, as an
# OpoList member is in C: three words. A copy of the struct copies the header,
# so the copies share the elements (an append through one shows in its own
# length only); nothing frees a field's storage when its struct goes, in C or
# natively, so collLive() and strLive() agree. Natively every List or Map
# field was E9001 (matrix.opo, lib/ini.opo's Config).
cat > $SCRATCH/opo_nlf1.opo <<'PROG'
profile app
struct Bag {
  name: string
  xs: List<i64>
  tags: List<string>
}
func mk(n: i64) -> Bag {
  var b = Bag{ name: "bag", xs: List<i64>{}, tags: List<string>{} }
  for i in 0..<n {
    b.xs.append(i * 10)
    b.tags.append(format("t{}", i))
  }
  return b
}
func sum(b: Bag) -> i64 {
  var t: i64 = 0
  for x in b.xs { t += x }
  return t
}
func main(ctx: Context) {
  let b = mk(3)
  ctx.io.println(format("{} {} {} {}", b.name, b.xs.len, b.xs[1], b.tags[2]))
  var c = b
  c.xs.append(99)
  ctx.io.println(format("b {} c {}", b.xs.len, c.xs.len))
  c.xs[0] = 7
  c.xs[1] += 5
  ctx.io.println(format("b0 {} c0 {} b1 {}", b.xs[0], c.xs[0], b.xs[1]))
  ctx.io.println(format("sum {} {}", sum(b), sum(c)))
  var ys = List<i64>{}
  ys.append(1)
  c.xs = ys
  let r: List<i64> = c.xs
  ctx.io.println(format("{} {} {} {}", c.xs.len, r[0], b.tags.join("+"), c.tags.len))
  ctx.io.println(format("live {} {}", collLive(), strLive()))
}
PROG
nd_runs "a List field: built, appended, indexed, copied (sharing), passed, returned" \
  "bag 3 10 t2|b 3 c 4|b0 7 c0 7 b1 15|sum 42 141|1 1 t0+t1+t2 3|live 3 3|" \
  $SCRATCH/opo_nlf1.opo run native obj
cat > $SCRATCH/opo_nlf2.opo <<'PROG'
profile app
struct Config {
  values: Map<string, string>
  names: List<string>
  func get(self, key: string) -> string? { return self.values.get(key) }
  func set(self: *Config, k: string, v: string) {
    self.values.put(k, v)
    self.names.append(k)
  }
  func count(self) -> i64 { return self.values.len + self.names.len }
}
struct Outer {
  tag: string
  cfg: Config
}
error E { Bad }
func mkConfig(k: i64) throws -> Config {
  if k < 0 { throw error.Bad }
  var values = Map<string, string>{}
  values.put("a", format("v{}", k))
  var names = List<string>{}
  names.append(format("n{}", k))
  return Config{ values: values, names: names }
}
func show(c: Config) -> string {
  let v = c.get("a") orelse "none"
  return format("{}/{}/{}", v, c.names.len, c.count())
}
func run(ctx: Context) throws {
  var c = try mkConfig(1)
  let d: Config = mkConfig(-1) catch Config{ values: Map<string, string>{}, names: List<string>{} }
  ctx.io.println(format("{} {}", show(c), show(d)))
  c.set("b", format("w{}", 2))
  ctx.io.println(format("{} {} {}", c.get("b") orelse "?", c.names[1], c.count()))
  var o = Outer{ tag: "t", cfg: c }
  o.cfg.set("c", "x")
  ctx.io.println(format("{} {} {}", o.cfg.count(), c.count(), o.cfg.names.join(",")))
  for nm in o.cfg.names { ctx.io.println(nm) }
  ctx.io.println(format("live {} {}", collLive(), strLive()))
}
func main(ctx: Context) {
  run(ctx) catch { ctx.io.println("threw") }
}
PROG
nd_runs "Map and List fields through methods, *self, a nested struct and a throwing result" \
  "v1/1/2 none/0/0|w2 b 4|6 4 n1,b,c|n1|b|c|live 2 3|" $SCRATCH/opo_nlf2.opo run native obj
cat > $SCRATCH/opo_nlf3.opo <<'PROG'
profile app
struct Item { name: string  n: i64 }
struct Bag {
  xs: List<i64>
  items: List<Item>
  func total(self) -> i64 {
    var t = 0
    for x in self.xs { t += x }
    for it in self.items { t += it.n }
    return t + self.xs.len
  }
}
func mk(k: i64) -> Bag {
  var b = Bag{}
  for i in 0..<k { b.xs.append(i) }
  b.items.append(Item{ name: format("i{}", k), n: k * 10 })
  return b
}
func main(ctx: Context) {
  var b = mk(3)
  let p = &b.xs[2]
  *p = 40
  ctx.io.println(format("{} {} {}", b.xs[2], b.items[0].name, b.total()))
  b.items[0].n = 1
  var arr: [2]Bag
  arr[1].xs.append(9)
  arr[1].xs.append(8)
  ctx.io.println(format("{} {} {} {}", b.total(), arr[0].xs.len, arr[1].xs.len, arr[1].xs[1]))
  ctx.io.println(format("live {} {}", collLive(), strLive()))
}
PROG
nd_runs "an omitted List field is empty; List<S> fields, &xs[i] and an array of such structs" \
  "40 i3 74|45 0 2 8|live 3 1|" $SCRATCH/opo_nlf3.opo run native obj
printf 'profile core\nstruct Acc {\n  vals: List<i64>\n  names: Map<string, string>\n  func push(self: *Acc, v: i64) { self.vals.append(v) }\n  func put(self: *Acc, k: string, v: string) { self.names.put(k, v) }\n  func sum(self) -> i64 {\n    var t = 0\n    for v in self.vals { t += v }\n    return t\n  }\n}\nfunc main() {\n  var a = Acc{ vals: List<i64>{}, names: Map<string, string>{} }\n  a.push(4)\n  a.push(5)\n  a.put("x", "y")\n  println(a.sum())\n  println(a.names.get("x") orelse "-")\n}\n' \
  > $SCRATCH/opo_nlf4.opo
nd_runs "List and Map fields under profile core" "9|y|" $SCRATCH/opo_nlf4.opo run native obj
mxex2="rows 3, cols 3, m[2][1] = 7|trace 12, total 36, halved 18|"
nd_runs "examples/matrix.opo (Matrix.rows: List<List<i64>>)" "$mxex2" ../examples/matrix.opo native obj
# C appends to its copy of a by-value `self` (b.add(1) leaves b.xs.len 0);
# natively `self` is the caller's address, so the change would reach it
ndrefuse "an append to a List field of a by-value self" "4:36" \
  "appending to a List field of a by-value \`self\` (C appends only to its copy; a \`self: *T\` receiver appends to the caller's)" \
  "$(printf 'profile app\nstruct Bag {\n  xs: List<i64>\n  func add(self, v: i64) { self.xs.append(v) }\n}\nfunc main(ctx: Context) {\n  var b = Bag{ xs: List<i64>{} }\n  b.add(1)\n  ctx.io.println(b.xs.len)\n}')"
ndrefuse "a put into a Map field of a by-value self" "4:38" \
  "putting into a Map field of a by-value \`self\` (C puts only into its copy; a \`self: *T\` receiver puts into the caller's)" \
  "$(printf 'profile app\nstruct Cfg {\n  m: Map<string, string>\n  func set(self, k: string) { self.m.put(k, k) }\n}\nfunc main(ctx: Context) {\n  var c = Cfg{ m: Map<string, string>{} }\n  c.set("a")\n  ctx.io.println(c.m.len)\n}')"
# C refuses the untyped copy too ("this variable type")
ndrefuse "an untyped copy of a List field" "5:7" \
  "an untyped copy of a List or Map field (\`let r = s.xs\`; write its type)" \
  "$(printf 'profile app\nstruct Bag { xs: List<i64> }\nfunc main(ctx: Context) {\n  let b = Bag{ xs: List<i64>{} }\n  let r = b.xs\n  ctx.io.println(r.len)\n}')"
if [ -f /usr/lib/libgmalloc.dylib ]; then
  gmok=0
  for f in opo_nlf1 opo_nlf2 opo_nlf3; do
    want=$(./build/opo native $SCRATCH/$f.opo 2>&1 || true)
    if OPO_TMP_PREFIX=$SCRATCH/gm_$f ./build/opo native $SCRATCH/$f.opo >/dev/null 2>&1 &&
       clang -o $SCRATCH/gm_$f.bin $SCRATCH/gm_$f.s >/dev/null 2>&1; then
      got=$(DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib $SCRATCH/gm_$f.bin 2>&1 \
            | grep -v '^GuardMalloc\[' || true)
      if [ "$got" = "$want" ]; then gmok=$((gmok + 1)); else
        printf "  FAIL  native %s under Guard Malloc printed: %s\n" "$f" "$(echo "$got" | tr '\n' ' ')"; status=1; fi
    else
      printf "  FAIL  native %s did not build for Guard Malloc\n" "$f"; status=1
    fi
  done
  if [ "$gmok" = "3" ]; then
    printf "  ok    native: the List and Map field programs run clean under Guard Malloc\n"
  fi
else
  printf "  --    skipped Guard Malloc (no /usr/lib/libgmalloc.dylib)\n"
fi

echo
echo "== native: && and || short-circuit (run, native, obj) =="
# Both sides of `&&` and `||` were evaluated natively and and-ed: a call on
# the right ran whatever the left said, and `xs.len > 3 && xs[3] == 1`
# trapped on a short xs. The right side runs only when it decides.
cat > $SCRATCH/opo_nsc.opo <<'PROG'
profile app
func side(n: i64, r: bool) -> bool {
  println(format("side {}", n))
  return r
}
func main(ctx: Context) {
  let xs: []i64 = [1]
  let a = false && side(1, true)
  let b = true || side(2, false)
  let c = true && side(3, false)
  let d = false || side(4, true)
  if xs.len > 3 && xs[3] == 1 { println("no") }
  if xs.len == 1 || xs[5] == 0 { println("short") }
  var k = 0
  while k < 3 && side(10 + k, true) { k += 1 }
  let e = (false && side(5, true)) || (true && side(6, true))
  println(format("{} {} {} {} {} {}", a, b, c, d, e, k))
}
PROG
nd_runs "the right side of && / || runs only when it decides" \
  "side 3|side 4|short|side 10|side 11|side 12|side 6|false true false true true 3|" \
  $SCRATCH/opo_nsc.opo run native obj

echo
echo "== native: optional struct results, locals and orelse (run, native, obj) =="
# `-> S?` goes the way a struct result does: the caller's slots, their address
# in x8; x0 says whether the callee wrote the struct there (1) or returned null
# (0, nothing written). An `S?` local is {has, S's words}. `if let`, `orelse`,
# `== null` and assignment take either. Natively `return S{…}` in an `S?`
# function was E9001 (lib/refined.opo:13:19, so lib/modules.opo).
cat > $SCRATCH/opo_nos1.opo <<'PROG'
profile app

struct V { x: i64  y: f64 }

struct Grid {
  w: i64
  func at(self, i: i64) -> V? {
    if i < 0 || i >= self.w { return null }
    return V{ x: i * self.w, y: f64(i) / 2.0 }
  }
  func first(self) -> V? { return self.at(0) }
  func pick(self: *Grid, i: i64) -> V? {
    let v = self.at(i)
    if v == null { self.w += 1 }
    return v
  }
}

func find(n: i64) -> V? {
  if n % 2 == 1 { return null }
  let v = V{ x: n, y: 0.5 }
  return v
}

func sum(n: i64) -> i64 {
  var t: i64 = 0
  for i in 0..<n {
    if let v = find(i) { t += v.x } else { t += 100 }
  }
  return t
}

func main(ctx: Context) {
  let g = Grid{ w: 3 }
  if let v = g.at(2) { ctx.io.println(format("{} {}", v.x, v.y)) }
  if let v = g.at(5) { ctx.io.println("no") } else { ctx.io.println("absent") }
  let f = g.first() orelse V{ x: -1, y: -1.0 }
  ctx.io.println(format("{} {}", f.x, f.y))
  let h = g.at(9) orelse V{ x: -1, y: -1.0 }
  ctx.io.println(format("{} {}", h.x, h.y))
  let k = find(4) orelse unreachable
  ctx.io.println(format("{} {}", k.x, k.y))
  ctx.io.println(format("{} {} {}", sum(5), find(3) == null, g.at(1) != null))
  var o: V? = null
  ctx.io.println(o == null)
  o = V{ x: 7, y: 7.5 }
  ctx.io.println(o != null)
  if let w = o { ctx.io.println(w.x) }
  o = find(1)
  ctx.io.println(o == null)
  o = g.at(1)
  let w2 = o orelse V{ x: 0, y: 0.0 }
  ctx.io.println(format("{} {}", w2.x, w2.y))
  var gg = Grid{ w: 2 }
  let p = gg.pick(5)
  ctx.io.println(format("{} {}", p == null, gg.w))
  for i in 0..<3 {
    var q: V? = find(i)
    if let z = q { ctx.io.println(z.x) }
  }
  let same = (find(2) orelse V{ x: 0, y: 0.0 }) == V{ x: 2, y: 0.5 }
  ctx.io.println(same)
}
PROG
nd_runs "S? from functions and methods: if let, orelse, == null, an S? local, in a loop" \
  "6 1|absent|0 0|-1 -1|4 0.5|206 true true|true|true|7|true|3 0.5|true 3|0|2|true|" \
  $SCRATCH/opo_nos1.opo run native obj
# The payload's strings: the call site's slots own the callee's, an S? local
# and an `if let` binding retain their own, and all of them go when the
# function returns. C prints the same lines, but leaks ten of those strings
# (the `if let` binding borrows a result nothing releases; `o = null` keeps
# the old payload's): the native count is the right one.
cat > $SCRATCH/opo_nos2.opo <<'PROG'
profile app

struct P {
  name: string
  n: i64
  func mk(n: i64) -> P? {
    if n == 0 { return null }
    return P{ name: format("p{}", n), n: n }
  }
}

func find(n: i64) -> P? {
  if n < 0 { return null }
  let p = P{ name: format("f{}", n), n: n }
  return p
}

func pass(n: i64) -> P? { return find(n) }

func body(ctx: Context) {
  for i in 0..<3 {
    if let d = P.mk(i) { ctx.io.println(format("{} {}", d.name, d.n)) }
    let e = find(i - 1) orelse P{ name: "none", n: 0 }
    ctx.io.println(e.name)
    var o: P? = pass(i)
    if let q = o { ctx.io.println(q.name) }
    o = null
    o = P{ name: format("o{}", i), n: i }
    o = o
    if let q = o { ctx.io.println(q.name) }
  }
  ctx.io.println(format("{}", P.mk(0) == null))
}

func main(ctx: Context) {
  let s0 = strLive()
  body(ctx)
  ctx.io.println(strLive() - s0)
}
PROG
nos2="none|f0|o0|p1 1|f0|f1|o1|p2 2|f1|f2|o2|true|"
nd_runs "S? payloads that own strings: no string outlives them" "${nos2}0|" $SCRATCH/opo_nos2.opo native obj
nos2c=$(./build/opo run $SCRATCH/opo_nos2.opo 2>&1 | sed '$d' | tr '\n' '|') || true
if [ "$nos2c" = "$nos2" ]; then
  printf "  ok    run: S? payloads that own strings\n"
else
  printf "  FAIL  run: S? payloads printed %s (want %s)\n" "$nos2c" "$nos2"; status=1
fi
# an `orelse` default that leaves: `throw` (after the defers) or `unreachable`
cat > $SCRATCH/opo_nos3.opo <<'PROG'
profile app
error E { Missing }
struct V { x: i64 }
func find(n: i64) -> V? {
  if n < 0 { return null }
  return V{ x: n }
}
func pos(s: string) throws -> i64 {
  let i = s.indexOf("=") orelse throw error.Missing
  return i
}
func vx(n: i64) throws -> i64 {
  defer println("vx done")
  let v = find(n) orelse throw error.Missing
  return v.x
}
func main(ctx: Context) {
  ctx.io.println(pos("ab=c") catch -1)
  ctx.io.println(pos("abc") catch -1)
  ctx.io.println(vx(4) catch -1)
  ctx.io.println(vx(-4) catch -1)
  let k = find(7) orelse unreachable
  ctx.io.println(k.x)
  let j = "x=y".indexOf("=") orelse unreachable
  ctx.io.println(j)
  let z = find(-1) orelse unreachable
  ctx.io.println(z.x)
}
PROG
for be in run native obj; do
  set +e
  ./build/opo $be $SCRATCH/opo_nos3.opo >$SCRATCH/nos3.out 2>$SCRATCH/nos3.err
  nos3rc=$?
  set -e
  if [ "$nos3rc" != "0" ] && [ "$(tr '\n' '|' < $SCRATCH/nos3.out)" = "2|-1|vx done|4|vx done|-1|7|1|" ] &&
     grep -qxF "opossum: reached unreachable code at $SCRATCH/opo_nos3.opo:26:27" $SCRATCH/nos3.err; then
    printf "  ok    %s: orelse throw / orelse unreachable on an i64? and an S?\n" "$be"
  else
    printf "  FAIL  %s orelse throw/unreachable: rc %s '%s' '%s'\n" "$be" "$nos3rc" \
      "$(tr '\n' '|' < $SCRATCH/nos3.out)" "$(tr '\n' ' ' < $SCRATCH/nos3.err)"; status=1
  fi
done
modex="abs = 3|max = 2|min = 4|20/4 = 5|double = 8|"
nd_runs "examples/lib/modules.opo (NonZero.from -> NonZero?)" "$modex" ../examples/lib/modules.opo native obj
ndrefuse "a throwing function returning S?" "3:6" "a throwing function returning an optional struct" \
  "$(printf 'profile app\nstruct V { x: i64 }\nfunc f(n: i64) throws -> V? {\n  return V{ x: n }\n}\nfunc main(ctx: Context) {\n  let v = f(1) catch null\n}')"
ndrefuse "ensures on a function returning S?" "3:6" "\`ensures\` on a function returning an optional struct" \
  "$(printf 'profile app\nstruct V { x: i64 }\nfunc f(n: i64) -> V?\n  ensures result != null\n{\n  return V{ x: n }\n}\nfunc main(ctx: Context) {\n  if let v = f(1) { ctx.io.println(v.x) }\n}')"
if [ -f /usr/lib/libgmalloc.dylib ]; then
  gmok=0
  for f in opo_nos1 opo_nos2; do
    want=$(./build/opo native $SCRATCH/$f.opo 2>&1 || true)
    if OPO_TMP_PREFIX=$SCRATCH/gm_$f ./build/opo native $SCRATCH/$f.opo >/dev/null 2>&1 &&
       clang -o $SCRATCH/gm_$f.bin $SCRATCH/gm_$f.s >/dev/null 2>&1; then
      got=$(DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib $SCRATCH/gm_$f.bin 2>&1 \
            | grep -v '^GuardMalloc\[' || true)
      if [ "$got" = "$want" ]; then gmok=$((gmok + 1)); else
        printf "  FAIL  native %s under Guard Malloc printed: %s\n" "$f" "$(echo "$got" | tr '\n' ' ')"; status=1; fi
    else
      printf "  FAIL  native %s did not build for Guard Malloc\n" "$f"; status=1
    fi
  done
  if [ "$gmok" = "2" ]; then
    printf "  ok    native: the S? programs run clean under Guard Malloc\n"
  fi
else
  printf "  --    skipped Guard Malloc (no /usr/lib/libgmalloc.dylib)\n"
fi

echo
echo "== native: a T? call's result printed is E9001, not its presence flag =="
# An optional is {has, val}; format() and println read a call's result as one
# word, its flag: `format("{}", f(3))` printed 1 for f's 21 (and 0 for null),
# exit 0. (An optional local was refused already.) C hands the struct to %s:
# it crashes, or clang refuses the program.
ndrefuse "format() of a call returning i64?" "4:32" "an optional read as a plain value (unwrap it with \`orelse\` or \`if let\`)" \
  "$(printf 'profile app\nfunc f(n: i64) -> i64? { return n * 7 }\nfunc main(ctx: Context) {\n  ctx.io.println(format("{}", f(3)))\n}')"
ndrefuse "println of a method's string? result" "6:23" "an optional read as a plain value (unwrap it with \`orelse\` or \`if let\`)" \
  "$(printf 'profile app\nstruct S {\n  func m(self) -> string? { return "x" }\n}\nfunc main(ctx: Context) {\n  ctx.io.println(S{}.m())\n}')"

echo
echo "== opo test --native / --obj: the test runner, natively (§18) =="
# `opo test` ran a file's tests only through the C backend. `opo test --native`
# builds the same runner with our aarch64 code generator (`--obj`: through our
# own Mach-O emitter too): each test in a child process of its own, "ok
# <name>" / "FAIL <name>", "all N tests passed" or "N test(s) failed", "no
# tests to run", a crash named, and each fuzz target run on C's 16 fixed
# inputs. The three must print the same bytes, on the same streams, with the
# same exit code.
cat > $SCRATCH/opo_ntr1.opo <<'PROG'
profile app
error E { Bad }
func half(n: i64) throws -> i64 {
  if n % 2 == 1 { throw error.Bad }
  return n / 2
}
func sumb(xs: []byte) -> i64 {
  var t: i64 = 0
  for b in xs { t += i64(b) }
  return t
}
test "passes" {
  assert(1 + 1 == 2)
  println("inside a test")
}
test "throws" {
  let h = try half(3)
  println(h)
}
test "traps" {
  let xs = [1, 2]
  var k = 5
  println(xs[k])
}
test "%s %d name with format" {
  assert(true)
}
fuzz "sum stays small" (input: []byte) {
  let t = sumb(input)
  assert(t < 64 * 256)
  if input.len > 3 && input[0] == 255 { println("big first") }
}
fuzz "fails on minus" (input: []byte) {
  if input.len == 2 && input[0] == 45 { assert(false) }
}
test "after the fuzz" { assert((half(4) catch 0) == 2) }
PROG
cat > $SCRATCH/opo_ntr2.opo <<'PROG'
profile app
fuzz "show the inputs" (input: []byte) {
  var t: i64 = 0
  var h: u64 = 1469598103934665603
  for b in input {
    t += i64(b)
    h = (h ^ u64(b)) *% 1099511628211
  }
  println(format("{} {} {}", input.len, t, h))
}
fuzz "a crash names the input" (input: []byte) {
  if input.len > 20 {
    let xs = [1]
    var i = input.len
    println(xs[i])
  }
}
PROG
cat > $SCRATCH/opo_ntr3.opo <<'PROG'
profile app
func down(n: i64) -> i64 {
  var buf: [512]i64
  buf[n % 512] = n
  return down(n + 1) + buf[(n * 7) % 512]
}
test "recursion crashes" {
  println(down(0))
}
test "fine" { assert(true) }
PROG
printf 'profile app\nfunc main(ctx: Context) {\n  ctx.io.println(1)\n}\n' > $SCRATCH/opo_ntr4.opo
ntr1o="inside a test|ok   passes|ok   %s %d name with format|ok   sum stays small (fuzz: 16 inputs)|ok   after the fuzz|"
ntr1e="FAIL throws|opossum: index 5 out of bounds for length 2 at $SCRATCH/opo_ntr1.opo:23:13|FAIL traps|opossum: assertion failed at $SCRATCH/opo_ntr1.opo:34:41|opossum: fuzz input 5 of 16 failed: \"-1\" (2 bytes)|FAIL fails on minus|3 test(s) failed|"
ntr2o="0 0 1469598103934665603|1 0 4953163356653287321|1 255 4953155660071889844|1 48 4953216133211441449|2 94 11167561485755139937|1 10 4953169953723056587|6 330 470451906093850831|12 1160 5303239775921854435|5 892 14308645000354149061|1 195 4953089689374197184|11 1220 6128207155115768649|30 3564 50344056072650335|4 636 16178323246272337497|64 8169 7883832087308089128|63 8453 12591418597872019550|6 551 6087233191642733630|ok   show the inputs (fuzz: 16 inputs)|"
ntr2e="opossum: index 30 out of bounds for length 1 at $SCRATCH/opo_ntr2.opo:15:15|"'opossum: fuzz input 12 of 16 failed: "\xa1m\xf0\xc4\x0ed\xeav*`\x1dKCAx\xf6TMFx\x9d\xf6\xe5>V\x16\x1a\xb5.\xf6" (30 bytes)|FAIL a crash names the input|1 test(s) failed|'
ntr3o="ok   fine|"
ntr3e="opossum: the test crashed: Segmentation fault: 11|FAIL recursion crashes|1 test(s) failed|"
ntr_check() {  # $1 = program, $2 = label, $3 = stdout, $4 = stderr, $5 = exit code
  for flag in "" --native --obj; do
    set +e
    ./build/opo test $flag "$SCRATCH/$1.opo" >$SCRATCH/ntr.out 2>$SCRATCH/ntr.err
    ntrrc=$?
    set -e
    ntro=$(tr '\n' '|' < $SCRATCH/ntr.out)
    ntre=$(tr '\n' '|' < $SCRATCH/ntr.err)
    if [ "$ntrrc" = "$5" ] && [ "$ntro" = "$3" ] && [ "$ntre" = "$4" ]; then
      printf "  ok    opo test %s: %s\n" "${flag:-(C)}" "$2"
    else
      printf "  FAIL  opo test %s: %s: rc %s, stdout '%s', stderr '%s'\n" "${flag:-(C)}" "$2" \
        "$ntrrc" "$ntro" "$ntre"; status=1
    fi
  done
}
ntr_check opo_ntr1 "a pass, a throw, a trap, a %s name, two fuzz targets, in source order" "$ntr1o" "$ntr1e" 1
ntr_check opo_ntr2 "C's 16 fuzz inputs, byte for byte, and a failing one named with its escapes" "$ntr2o" "$ntr2e" 1
ntr_check opo_ntr3 "a test that crashes (not a trap) is named, and the next one runs" "$ntr3o" "$ntr3e" 1
ntr_check opo_ntr4 "a file with no tests" "no tests to run|" "" 0
# a file with tests and no main of its own runs them under `opo native` and
# `opo obj` too, as `opo run` does
smex="ok   divide cannot be handed a zero|ok   wrapping operators wrap at the type's width|ok   wrapTruncate keeps the low bits a checked conversion would refuse|ok   clamp honors its contract|ok   parsePort separates bad input from bugs|all 5 tests passed|"
nd_runs "examples/lib/safe_math.opo, which has no main, runs its tests" "$smex" ../examples/lib/safe_math.opo run native obj
# the examples whose tests the native backend runs: exactly what `opo test` prints
for ex in lib/safe_math lib/modules lib/stdlib lib/arena lib/comptime lib/typesvalues; do
  set +e
  ./build/opo test "../examples/$ex.opo" >$SCRATCH/ntrw.txt 2>&1; ntrwrc=$?
  ./build/opo test --native "../examples/$ex.opo" >$SCRATCH/ntrn.txt 2>&1; ntrnrc=$?
  ./build/opo test --obj "../examples/$ex.opo" >$SCRATCH/ntro.txt 2>&1; ntrorc=$?
  set -e
  if [ "$ntrwrc" = "0" ] && [ "$ntrnrc" = "0" ] && [ "$ntrorc" = "0" ] &&
     grep -q '^all [0-9]* tests passed$' $SCRATCH/ntrw.txt &&
     cmp -s $SCRATCH/ntrw.txt $SCRATCH/ntrn.txt && cmp -s $SCRATCH/ntrw.txt $SCRATCH/ntro.txt; then
    printf "  ok    examples/%s.opo: opo test --native and --obj print what opo test prints\n" "$ex"
  else
    printf "  FAIL  examples/%s.opo tests: C rc %s '%s' / native rc %s '%s' / obj rc %s\n" "$ex" \
      "$ntrwrc" "$(tr '\n' ' ' < $SCRATCH/ntrw.txt)" "$ntrnrc" "$(tr '\n' ' ' < $SCRATCH/ntrn.txt)" "$ntrorc"; status=1
  fi
done
# what C refuses, natively refused in its words
printf 'profile app\ntest "prop" forall (a: i64) {\n  assert(a == a)\n}\nfuzz "bad" (x: i64) {\n  assert(x == x)\n}\n' > $SCRATCH/opo_ntr5.opo
if ./build/opo test --native $SCRATCH/opo_ntr5.opo > $SCRATCH/ntr5.txt 2>&1; then
  printf "  FAIL  opo test --native accepted a forall test and a fuzz target of an i64\n"; status=1
elif grep -qF "opo_ntr5.opo:2:6: error[E9001]: native backend does not support a property-based \`forall\` test yet" $SCRATCH/ntr5.txt &&
     grep -qF "opo_ntr5.opo:5:6: error[E9001]: native backend does not support a fuzz target that does not take one \`[]byte\` input yet" $SCRATCH/ntr5.txt; then
  printf "  ok    opo test --native: a forall test and a fuzz target of an i64 are E9001, as in C\n"
else
  printf "  FAIL  opo test --native forall/fuzz refusals: %s\n" "$(tr '\n' ' ' < $SCRATCH/ntr5.txt)"; status=1
fi
# bare metal has no fork and no stdout: a test-only file is refused at its test
printf 'profile core\ntest "t" { assert(true) }\n' > $SCRATCH/opo_ntr6.opo
if ./build/opo elf $SCRATCH/opo_ntr6.opo -o $SCRATCH/ntr6.elf > $SCRATCH/ntr6.txt 2>&1; then
  printf "  FAIL  opo elf built a test-only file\n"; status=1
elif grep -qF "opo_ntr6.opo:2:6: error[E9001]: native backend does not support tests in a freestanding program yet" $SCRATCH/ntr6.txt; then
  printf "  ok    opo elf: a file of tests is E9001 at its first test\n"
else
  printf "  FAIL  opo elf of a test-only file: %s\n" "$(tr '\n' ' ' < $SCRATCH/ntr6.txt)"; status=1
fi

echo
echo "== native: \`_ = v\` discards a value (run, native, obj) =="
# `_ = v` (§3) was "assignment to unknown variable" natively. The value runs
# for its effects and goes nowhere; `_ = f() catch { … }` runs the handler on
# an error, a struct result's included.
cat > $SCRATCH/opo_ndis.opo <<'PROG'
profile app
error E { Bad }
struct P { name: string  n: i64 }
func mk(n: i64) throws -> P {
  if n < 0 { throw error.Bad }
  return P{ name: format("p{}", n), n: n }
}
func noisy(n: i64) -> i64 {
  println(format("noisy {}", n))
  return n
}
func word(n: i64) -> string { return format("w{}", n) }
func xs() -> List<i64> {
  var l = List<i64>{}
  l.append(noisy(1))
  return l
}
func opt(n: i64) -> P? {
  println("opt")
  if n < 0 { return null }
  return P{ name: "o", n: n }
}
func main(ctx: Context) {
  _ = 1 + 2
  _ = noisy(3)
  _ = word(4)
  _ = mk(5) catch {}
  _ = mk(-1) catch { println("caught") }
  _ = mk(-2) catch (e) { println(format("caught {}", e)) }
  _ = xs()
  _ = opt(1)
  let p = P{ name: "x", n: 1 }
  _ = p
  _ = "lit".trim()
  println(format("live {}", strLive()))
}
PROG
nd_runs "_ = a value, a call, a string, a List, an S?, a struct, a throwing struct call caught" \
  "noisy 3|caught|caught Bad|noisy 1|opt|live 1|" $SCRATCH/opo_ndis.opo run native obj

echo
echo "== native: \`f() catch null\` is an optional (run, native, obj) =="
# `return raw.toInt() catch null` (lib/ini.opo's getInt) was E9001 natively.
# A throwing call of one integer word caught with `null` is an optional:
# present with the value, absent when it threw.
cat > $SCRATCH/opo_ncn1.opo <<'PROG'
profile app
error E { Odd }
func half(n: i64) throws -> i64 {
  if n % 2 == 1 { throw error.Odd }
  return n / 2
}
func flag(n: i64) throws -> bool {
  if n < 0 { throw error.Odd }
  return n > 10
}
func parse(s: string) -> i64? {
  return s.toInt() catch null
}
func halfOf(n: i64) -> i64? { return half(n) catch null }
func main(ctx: Context) {
  ctx.io.println(format("{} {} {}", parse("42") orelse -1, parse("x") orelse -1, parse("7") == 7))
  if let h = halfOf(10) { ctx.io.println(h) }
  ctx.io.println(halfOf(3) == null)
}
PROG
nd_runs "return s.toInt() catch null, half(n) catch null, then orelse, if let, == null" \
  "42 -1 true|5|true|" $SCRATCH/opo_ncn1.opo run native obj
# C lowers it only as a returned value; natively it is an optional wherever
# one goes (a `let`, an `if let`, an `orelse`), a bool's included
cat > $SCRATCH/opo_ncn2.opo <<'PROG'
profile app
error E { Odd }
func half(n: i64) throws -> i64 {
  if n % 2 == 1 { throw error.Odd }
  return n / 2
}
func flag(n: i64) throws -> bool {
  if n < 0 { throw error.Odd }
  return n > 10
}
func parse(s: string) -> i64? {
  return s.toInt() catch null
}
func main(ctx: Context) {
  let a = half(8) catch null
  let b: i64? = half(7) catch null
  ctx.io.println(format("{} {}", a orelse -1, b orelse -1))
  if let c = half(10) catch null { ctx.io.println(c) }
  ctx.io.println(format("{} {} {}", parse("42") orelse -1, parse("x") orelse -1, parse("7") == 7))
  ctx.io.println(format("{} {}", (flag(20) catch null) orelse false, (flag(-1) catch null) == null))
  var u: u8? = null
  u = u8(250)
  ctx.io.println(u orelse 0)
}
PROG
nd_runs "catch null bound by let, if let and orelse; a bool payload" \
  "4 -1|5|42 -1 true|true true|250|" $SCRATCH/opo_ncn2.opo native obj

echo
echo "== native: a string? compared with a string (run, native, obj) =="
# `cfg.get("name") == "opossum"` (lib/ini.opo's test) was E9001 natively:
# equal when present and the same bytes, `!=` when absent or different. A
# string? one of our functions hands over is released once compared; C keeps
# it (four live strings), so the last line differs there.
cat > $SCRATCH/opo_noseq.opo <<'PROG'
profile app
func name(n: i64) -> string? {
  if n == 0 { return null }
  return format("n{}", n)
}
func main(ctx: Context) {
  let s0 = strLive()
  ctx.io.println(format("{} {} {}", name(1) == "n1", name(2) == "n1", name(0) == "n1"))
  ctx.io.println(format("{} {} {}", name(1) != "n1", name(2) != "n1", name(0) != "n1"))
  let o = name(3)
  ctx.io.println(format("{} {}", o == "n3", "n3" == o))
  var m = Map<string, string>{}
  m.put("k", "v")
  ctx.io.println(format("{} {}", m.get("k") == "v", m.get("z") == "v"))
  ctx.io.println(strLive() - s0)
}
PROG
noseq="true false false|false true true|true true|true false|"
nd_runs "string? == and != a string, a Map's get, either side" "${noseq}1|" $SCRATCH/opo_noseq.opo native obj
noseqc=$(./build/opo run $SCRATCH/opo_noseq.opo 2>&1 | sed '$d' | tr '\n' '|') || true
if [ "$noseqc" = "$noseq" ]; then
  printf "  ok    run: string? == and != a string\n"
else
  printf "  FAIL  run: string? compared printed %s (want %s)\n" "$noseqc" "$noseq"; status=1
fi

echo
echo "== native: string.fromBytesLossy, and lib/ini.opo's tests natively (run, native, obj) =="
# string.fromBytesLossy(bytes) was "this call" natively: a fresh string of
# the bytes, as C's opo_str_from_bytes copies them (a NUL included, in the
# byte count). With it, Config's Map field, `catch null`, a string? compared
# and `_ = parse(text) catch {}`, lib/ini.opo's test and its fuzz target run.
cat > $SCRATCH/opo_nfb.opo <<'PROG'
profile app
func text(xs: []byte) -> string { return string.fromBytesLossy(xs) }
func main(ctx: Context) {
  let b: []byte = [104, 105, 0, 33]
  let s = text(b)
  ctx.io.println(format("{} {}", s.len, s[0..<2]))
  let t = string.fromBytesLossy(b[0..<2])
  ctx.io.println(format("{} {}", t, t == "hi"))
  let e: []byte = []
  ctx.io.println(string.fromBytesLossy(e).len)
  ctx.io.println(strLive())
}
PROG
nd_runs "string.fromBytesLossy of a []byte, a sub-slice, an empty one" "4 hi|hi true|0|2|" \
  $SCRATCH/opo_nfb.opo run native obj
ninix="ok   parse reads key/value pairs and ignores comments|ok   ini parser survives arbitrary bytes (fuzz: 16 inputs)|all 2 tests passed|"
for flag in "" --native --obj; do
  set +e
  ./build/opo test $flag ../examples/lib/ini.opo >$SCRATCH/nini.txt 2>&1
  ninirc=$?
  set -e
  if [ "$ninirc" = "0" ] && [ "$(tr '\n' '|' < $SCRATCH/nini.txt)" = "$ninix" ]; then
    printf "  ok    examples/lib/ini.opo: opo test %s passes its test and its fuzz target\n" "${flag:-(C)}"
  else
    printf "  FAIL  examples/lib/ini.opo: opo test %s: rc %s '%s'\n" "${flag:-(C)}" "$ninirc" \
      "$(tr '\n' ' ' < $SCRATCH/nini.txt)"; status=1
  fi
done

echo
echo "== native: an S? parameter, and o?.f (run, native, obj) =="
# An `S?` parameter was one word natively and only a present value could
# be passed (lib/language.opo's portOr). It now arrives as {has, the
# caller's S's address} in two integer registers and is copied in on entry
# into {has, S}; an argument may be an `S?` local, a call returning one,
# null, or an S (present). `o?.f` is an optional of the field, for a field of
# one word: present when o is.
cat > $SCRATCH/opo_nop1.opo <<'PROG'
profile app
struct Cfg { port: i32  name: string  rate: f64 }
func portOr(c: Cfg?, dflt: i32) -> i32 {
  return c?.port orelse dflt
}
func nameOf(c: Cfg?) -> string {
  return c?.name orelse "none"
}
func rateOf(c: Cfg?) -> f64 {
  if let r = c?.rate { return r }
  return -1.0
}
func describe(c: Cfg?) -> string {
  if c == null { return "null" }
  if let v = c { return format("{}:{}", v.name, v.port) }
  return "?"
}
func mk(p: i32) -> Cfg { return Cfg{ port: p, name: format("c{}", p), rate: 0.5 } }
func find(p: i32) -> Cfg? {
  if p < 0 { return null }
  return mk(p)
}
struct Box {
  func show(self, c: Cfg?, tag: string) -> string { return format("{} {}", tag, describe(c)) }
}
func main(ctx: Context) {
  var c: Cfg? = Cfg{ port: 8080, name: "opo", rate: 2.5 }
  var none: Cfg? = null
  ctx.io.println(format("{} {} {}", portOr(c, 0), portOr(none, -1), portOr(mk(443), 0)))
  ctx.io.println(format("{} {} {}", nameOf(c), nameOf(none), nameOf(find(7))))
  ctx.io.println(format("{} {} {}", rateOf(c), rateOf(none), rateOf(find(-1))))
  ctx.io.println(format("{} {} {}", describe(c), describe(none), describe(Cfg{ port: 1, name: "lit", rate: 0.0 })))
  let b = Box{}
  ctx.io.println(b.show(find(3), "t"))
  ctx.io.println(b.show(none, "u"))
  ctx.io.println(c?.port == 8080)
  ctx.io.println(none?.port == null)
}
PROG
nd_runs "S? parameters of functions and methods, o?.f orelse, if let o?.f, == null" \
  "8080 -1 443|opo none c7|2.5 -1 -1|opo:8080 null lit:1|t c3:3|u null|true|true|" \
  $SCRATCH/opo_nop1.opo run native obj
# a bare `null` argument (C refuses it: "a bare null here"), and no string
# outlives the calls natively (C keeps three)
cat > $SCRATCH/opo_nop2.opo <<'PROG'
profile app
struct Cfg { port: i32  name: string  rate: f64 }
func portOr(c: Cfg?, dflt: i32) -> i32 {
  return c?.port orelse dflt
}
func nameOf(c: Cfg?) -> string {
  return c?.name orelse "none"
}
func rateOf(c: Cfg?) -> f64 {
  if let r = c?.rate { return r }
  return -1.0
}
func describe(c: Cfg?) -> string {
  if c == null { return "null" }
  if let v = c { return format("{}:{}", v.name, v.port) }
  return "?"
}
func mk(p: i32) -> Cfg { return Cfg{ port: p, name: format("c{}", p), rate: 0.5 } }
func find(p: i32) -> Cfg? {
  if p < 0 { return null }
  return mk(p)
}
struct Box {
  func show(self, c: Cfg?, tag: string) -> string { return format("{} {}", tag, describe(c)) }
}
func body(ctx: Context) {
  var c: Cfg? = Cfg{ port: 8080, name: "opo", rate: 2.5 }
  var none: Cfg? = null
  ctx.io.println(format("{} {} {}", portOr(c, 0), portOr(none, -1), portOr(mk(443), 0)))
  ctx.io.println(format("{} {} {}", nameOf(c), nameOf(none), nameOf(find(7))))
  ctx.io.println(format("{} {} {}", rateOf(c), rateOf(null), rateOf(find(-1))))
  ctx.io.println(format("{} {} {}", describe(c), describe(none), describe(Cfg{ port: 1, name: "lit", rate: 0.0 })))
  let b = Box{}
  ctx.io.println(b.show(find(3), "t"))
  ctx.io.println(b.show(null, "u"))
  ctx.io.println(c?.port == 8080)
  ctx.io.println(none?.port == null)
}
func main(ctx: Context) {
  let s0 = strLive()
  body(ctx)
  ctx.io.println(strLive() - s0)
}
PROG
nd_runs "a null S? argument; no string outlives an S? parameter" \
  "8080 -1 443|opo none c7|2.5 -1 -1|opo:8080 null lit:1|t c3:3|u null|true|true|0|" \
  $SCRATCH/opo_nop2.opo native obj
for flag in "" --native --obj; do
  set +e
  ./build/opo test $flag ../examples/lib/language.opo >$SCRATCH/nlang.txt 2>&1
  nlangrc=$?
  set -e
  if [ "$nlangrc" = "0" ] && [ "$(tr '\n' '|' < $SCRATCH/nlang.txt)" = "ok   language surface: discard, multi-line, optional chaining, compound assign|all 1 tests passed|" ]; then
    printf "  ok    examples/lib/language.opo: opo test %s passes\n" "${flag:-(C)}"
  else
    printf "  FAIL  examples/lib/language.opo: opo test %s: rc %s '%s'\n" "${flag:-(C)}" "$nlangrc" \
      "$(tr '\n' ' ' < $SCRATCH/nlang.txt)"; status=1
  fi
done
# through a function value and a lambda, an S? goes the same way (C refuses
# both: "this optional chain", and an Opt_Cfg parameter given a Cfg)
cat > $SCRATCH/opo_nop3.opo <<'PROG'
profile app
struct Cfg { port: i32  name: string }
func portOr(c: Cfg?, dflt: i32) -> i32 { return c?.port orelse dflt }
func main(ctx: Context) {
  let f: func(Cfg?, i32) -> i32 = portOr
  let c: Cfg? = Cfg{ port: 7, name: "x" }
  let none: Cfg? = null
  ctx.io.println(f(c, 0))
  ctx.io.println(f(none, -1))
  ctx.io.println(f(Cfg{ port: 9, name: "y" }, 0))
  let g = (o: Cfg?, d: i32) => o?.port orelse d
  ctx.io.println(g(c, 1))
  ctx.io.println(g(none, 2))
}
PROG
nd_runs "S? arguments through a function value and a lambda" "7|-1|9|7|2|" $SCRATCH/opo_nop3.opo native obj
# ...and to a method an `extend` adds (C passes a Cfg to its Opt_Cfg: clang refuses)
cat > $SCRATCH/opo_nop4.opo <<'PROG'
profile app
struct Cfg { port: i32 }
struct K { n: i64 }
extend K {
  func pick(self, c: Cfg?, d: i32) -> i32 { return c?.port orelse d }
}
func main(ctx: Context) {
  let k = K{ n: 1 }
  ctx.io.println(k.pick(Cfg{ port: 5 }, 0))
  let none: Cfg? = null
  ctx.io.println(k.pick(none, 3))
}
PROG
nd_runs "S? arguments to an extend method" "5|3|" $SCRATCH/opo_nop4.opo native obj

echo
echo "== F28: the self-hosted backend answers right or refuses, never wrong =="
# Each probe below used to compile under selfhost/codegen_arm.opo into a
# program that exited 0 with the wrong answer. It must now print the right
# answer (asserted literally, and against the C backend where that runs), trap
# with the C backend's message, or be refused with a located E9001.
# sh_runs <probe> <want>: compile $SCRATCH/f28_<probe>.opo, run it, and compare
# its stdout (newlines as |) with <want>, exit 0
sh_runs() {
  set +e
  ./build/opo run selfhost/codegen_arm.opo "$SCRATCH/f28_$1.opo" > "$SCRATCH/f28_$1.s" 2> "$SCRATCH/f28_$1.err"
  clang "$SCRATCH/f28_$1.s" -o "$SCRATCH/f28_$1.bin" 2>/dev/null
  "$SCRATCH/f28_$1.bin" > "$SCRATCH/f28_$1.out" 2>&1
  shrc=$?
  set -e
  shgot=$(tr '\n' '|' < "$SCRATCH/f28_$1.out")
  if [ "$shrc" = "0" ] && [ "$shgot" = "$2" ]; then
    printf "  ok    self-hosted %s prints %s\n" "$1" "$2"
  else
    printf "  FAIL  self-hosted %s printed '%s' (rc %s), want '%s' (%s)\n" "$1" "$shgot" "$shrc" "$2" \
           "$(head -2 "$SCRATCH/f28_$1.err" | tr '\n' ' ')"; status=1
  fi
}
# sh_same <probe>: the C backend prints the same thing
sh_same() {
  set +e
  ./build/opo run "$SCRATCH/f28_$1.opo" > "$SCRATCH/f28_$1.cout" 2>&1
  set -e
  if diff -q "$SCRATCH/f28_$1.out" "$SCRATCH/f28_$1.cout" >/dev/null 2>&1; then
    printf "  ok    …and %s matches the C backend\n" "$1"
  else
    printf "  FAIL  %s: the C backend printed '%s'\n" "$1" "$(tr '\n' '|' < "$SCRATCH/f28_$1.cout")"; status=1
  fi
}

# strings: < <= > >= order by content (they compared the two pointers), and
# arithmetic on a string is refused (`a + b` crashed with SIGBUS, `s += "b"`
# added the pointers). A Map's value type is its second type argument: a
# Map<string, i64> read its values as strings and crashed printing one.
cat > $SCRATCH/f28_strord.opo <<'PROG'
profile app
func main(ctx: Context) {
  let a = "pear"
  let b = "apple"
  println(a < b)
  println(b < a)
  println(a >= "pear")
  println(b > a)
}
PROG
sh_runs strord 'false|true|true|false|'
sh_same strord
printf 'profile app\nfunc main(ctx: Context) {\n  let s = "x"\n  let t = "y"\n  println(s + t)\n}\n' > $SCRATCH/f28_strplus.opo
f28_rejects strplus 'the `+` operator on a string'
if grep -q 'f28_strplus.opo:5:13: error' $SCRATCH/f28_strplus.err; then
  printf "  ok    …located at the operator, 5:13, as the C backend locates its E0011\n"
else
  printf "  FAIL  the string + refusal is not at 5:13: %s\n" "$(cat $SCRATCH/f28_strplus.err)"; status=1
fi
printf 'profile app\nfunc main(ctx: Context) {\n  var s = "x"\n  s += "y"\n  println(s)\n}\n' > $SCRATCH/f28_strpluseq.opo
f28_rejects strpluseq 'the `+=` operator on a string'
cat > $SCRATCH/f28_mapval.opo <<'PROG'
profile app
func main(ctx: Context) {
  var m = Map<string, i64>{}
  m.set("a", 5)
  let v = m.get("a") orelse 0
  println(v)
  println(format("{} {}", m.get("a") orelse 1, m.get("zz") orelse 7))
}
PROG
sh_runs mapval '5|5 7|'
printf 'profile app\nfunc main(ctx: Context) {\n  var m = Map<i64, string>{}\n  m.set(1, "a")\n  println(m.len)\n}\n' > $SCRATCH/f28_mapkey.opo
f28_rejects mapkey 'a Map whose keys are not strings'

# an unnamed payload, `circle(f64)`, has the type it names (it was read as a
# field called f64 of no type, and a float payload came back as integer bits);
# a payload-free case of such an enum is a value a switch can read; a char
# literal is its scalar value ('\u{1F600}' was the letter u, 117)
cat > $SCRATCH/f28_enumf.opo <<'PROG'
profile app
enum Shape { circle(f64), rect(w: f64, h: f64), dot }
func area(s: Shape) -> f64 {
  return switch s {
    Shape.circle(r) => 3.0 * r * r
    Shape.rect(w, h) => w * h
    Shape.dot => 0.0
  }
}
func main(ctx: Context) {
  println(area(Shape.circle(2.0)))
  println(area(Shape.rect(w: 2.0, h: 3.5)))
  println(area(Shape.dot))
}
PROG
sh_runs enumf '12|7|0|'
sh_same enumf
cat > $SCRATCH/f28_char.opo <<'PROG'
profile app
func main(ctx: Context) {
  println('\u{1F600}')
  println('é')
  let c = 'a'
  println(c + 1)
  println('\n')
}
PROG
sh_runs char '128512|233|98|10|'
sh_same char
printf 'profile app\nenum Shape { circle(f64), dot }\nfunc main(ctx: Context) {\n  let s = Shape.dot\n  println(s == Shape.dot)\n}\n' > $SCRATCH/f28_enumeq.opo
f28_rejects enumeq 'an enum with payloads'

# integers compute at their own type: + - * trap on overflow at its width,
# / and % on zero (and / on MIN / -1), a shift count at or past the width
# traps, -x of a signed minimum or a nonzero unsigned traps, and a u64 prints,
# compares, divides and shifts unsigned. All of it computed in plain 64-bit
# arithmetic: a u8 at 255 + 1 was 256, 10 / 0 was 0 and 1 << 64 was 1.
# sh_traps <probe> <message>: the program aborts (134, as the C backend's
# abort() does) with exactly the C backend's message on stderr
sh_traps() {
  set +e
  ./build/opo run selfhost/codegen_arm.opo "$SCRATCH/f28_$1.opo" > "$SCRATCH/f28_$1.s" 2> "$SCRATCH/f28_$1.err"
  clang "$SCRATCH/f28_$1.s" -o "$SCRATCH/f28_$1.bin" 2>/dev/null
  # in a shell of its own, so the abort's "Abort trap: 6" stays out of the log
  sh -c '"$0" > "$1" 2> "$2"' "$SCRATCH/f28_$1.bin" "$SCRATCH/f28_$1.out" "$SCRATCH/f28_$1.eout" 2>/dev/null
  shrc=$?
  ./build/opo run "$SCRATCH/f28_$1.opo" > /dev/null 2> "$SCRATCH/f28_$1.ceout"
  set -e
  # $3 = nocmp: the C backend's location is its generated file (Tier 3)
  if [ "$shrc" = "134" ] && [ "$(cat "$SCRATCH/f28_$1.eout")" = "opossum: $2" ] && \
     { [ "${3:-}" = "nocmp" ] || cmp -s "$SCRATCH/f28_$1.eout" "$SCRATCH/f28_$1.ceout"; }; then
    if [ "${3:-}" = "nocmp" ]; then printf "  ok    self-hosted %s traps: %s\n" "$1" "$2"
    else printf "  ok    self-hosted %s traps like the C backend: %s\n" "$1" "$2"; fi
  else
    printf "  FAIL  self-hosted %s: rc %s, stderr '%s' (C: '%s'), want 'opossum: %s' %s\n" "$1" "$shrc" \
      "$(cat "$SCRATCH/f28_$1.eout")" "$(cat "$SCRATCH/f28_$1.ceout")" "$2" "$(head -1 "$SCRATCH/f28_$1.err")"; status=1
  fi
}
sh_trapprog() {   # $1 = probe, $2 = main's body
  printf 'profile app\nfunc main(ctx: Context) {\n%s\n}\n' "$2" > "$SCRATCH/f28_$1.opo"
}
sh_trapprog ovu8 '  var a: u8 = 255
  a = a + 1
  println(a)'
sh_traps ovu8 "integer overflow in \`+\` on u8 at $SCRATCH/f28_ovu8.opo:4:9"
sh_trapprog ovi32 '  var a: i32 = 2147483647
  a = a + 1
  println(a)'
sh_traps ovi32 "integer overflow in \`+\` on i32 at $SCRATCH/f28_ovi32.opo:4:9"
sh_trapprog ovmul '  var x: i64 = 3037000500
  println(x * x)'
sh_traps ovmul "integer overflow in \`*\` on i64 at $SCRATCH/f28_ovmul.opo:4:13"
sh_trapprog ovaug '  var a: u8 = 250
  a += 6
  println(a)'
sh_traps ovaug "integer overflow in \`+\` on u8 at $SCRATCH/f28_ovaug.opo:4:5"
sh_trapprog ovsub '  var x: u64 = 3
  var y: u64 = 5
  println(x - y)'
sh_traps ovsub "integer overflow in \`-\` on u64 at $SCRATCH/f28_ovsub.opo:5:13"
sh_trapprog div0 '  var z = 0
  println(10 / z)'
sh_traps div0 "divide by zero in \`/\` on i64 at $SCRATCH/f28_div0.opo:4:14"
sh_trapprog mod0 '  var z: u8 = 0
  var t: u8 = 10
  println(t % z)'
sh_traps mod0 "divide by zero in \`%\` on u8 at $SCRATCH/f28_mod0.opo:5:13"
sh_trapprog divmin '  var x: i8 = -128
  var y: i8 = -1
  println(x / y)'
sh_traps divmin "integer overflow in \`/\` on i8 at $SCRATCH/f28_divmin.opo:5:13"
sh_trapprog shl64 '  var s = 64
  println(1 << s)'
sh_traps shl64 "shift count 64 out of range for i64 (width 64) at $SCRATCH/f28_shl64.opo:4:13"
sh_trapprog shlneg '  var a: i32 = 5
  var s: i32 = -1
  println(a << s)'
sh_traps shlneg "shift count -1 out of range for i32 (width 32) at $SCRATCH/f28_shlneg.opo:5:13"
sh_trapprog negmin '  var a: i8 = -128
  println(-a)'
sh_traps negmin "integer overflow in \`-\` on i8 at $SCRATCH/f28_negmin.opo:4:11"
cat > $SCRATCH/f28_u64.opo <<'PROG'
profile app
func main(ctx: Context) {
  var a: u64 = 9223372036854775807
  a = a * 2 + 1
  var b: u64 = 1
  println(a)
  println(a > b)
  println(a / 2)
  println(a >> 60)
  println(format("{} {}", a, b < a))
}
PROG
sh_runs u64 '18446744073709551615|true|9223372036854775807|15|18446744073709551615 true|'
sh_same u64
cat > $SCRATCH/f28_ints.opo <<'PROG'
profile app
func main(ctx: Context) {
  var a: u8 = 200
  println(a << 1)
  var b: u8 = 5
  println(~b)
  var f = 1.5
  f += 2
  f *= 2.0
  println(f)
  var g: f64 = 1.0
  g = 2
  println(g)
  let xs = [2147483647, 5]
  println(xs[0] + 1)
  var i = 2147483647
  i += 1
  println(i)
  for k in 2147483646..<2147483648 { println(k + 1) }
}
PROG
sh_runs ints '144|250|7|2|2147483648|2147483648|2147483647|2147483648|'
sh_same ints

# an index or slice out of range traps with the C backend's wording, the
# index and the length, on stderr, then aborts (it printed a bare "opossum:
# index out of bounds" on stdout and exited 101). The C backend still names
# its generated file and line, so only the wording is compared with it.
cat > $SCRATCH/f28_bounds.opo <<'PROG'
profile app
func main(ctx: Context) {
  var xs = List<i64>{}
  xs.append(1)
  xs.append(2)
  var k = 5
  println(xs[k])
}
PROG
sh_traps bounds "index 5 out of bounds for length 2 at $SCRATCH/f28_bounds.opo:7:13"
if grep -q "^opossum: index 5 out of bounds for length 2 at " "$SCRATCH/f28_bounds.ceout"; then
  printf "  ok    …in the C backend's words\n"
else
  printf "  FAIL  the C backend's bounds trap reads '%s'\n" "$(cat "$SCRATCH/f28_bounds.ceout")"; status=1
fi
sh_trapprog boundw '  var xs = [1, 2, 3]
  var k = -1
  xs[k] = 4'
sh_traps boundw "index -1 out of bounds for length 3 at $SCRATCH/f28_boundw.opo:5:5"
sh_trapprog bslice '  let xs = [1, 2, 3]
  var k = 5
  let s = xs[1..<k]
  println(s.len)'
sh_traps bslice "slice [1..5] out of bounds for length 3 at $SCRATCH/f28_bslice.opo:5:13"

# a constant handed to an integer type must fit it (E0044, as the bootstrap's
# sema says it, at the constant): `let d: u8 = 256` compiled and printed 256.
# A literal of 2^63 or more is fine where a u64 is wanted, and only there.
sh_e0044() {   # $1 = probe, $2 = line:col, $3 = message, $4 = main's body
  printf 'profile app\nfunc f(x: u8) -> u8 { return x }\nstruct S { x: u8 }\nfunc main(ctx: Context) {\n%s\n}\n' "$4" > "$SCRATCH/f28_$1.opo"
  set +e
  ./build/opo run selfhost/codegen_arm.opo "$SCRATCH/f28_$1.opo" > "$SCRATCH/f28_$1.s" 2> "$SCRATCH/f28_$1.err"
  e44rc=$?
  ./build/opo check "$SCRATCH/f28_$1.opo" > "$SCRATCH/f28_$1.cerr" 2>&1
  set -e
  if [ "$e44rc" != "0" ] && [ ! -s "$SCRATCH/f28_$1.s" ] && \
     grep -qF "f28_$1.opo:$2: error[E0044]: $3" "$SCRATCH/f28_$1.err" && \
     grep -qF "f28_$1.opo:$2: error[E0044]: $3" "$SCRATCH/f28_$1.cerr"; then
    printf "  ok    self-hosted %s: E0044 at %s, as the bootstrap says it\n" "$1" "$2"
  else
    printf "  FAIL  self-hosted %s: rc %s, '%s' (C: '%s')\n" "$1" "$e44rc" "$(tr '\n' ' ' < "$SCRATCH/f28_$1.err")" \
      "$(tr '\n' ' ' < "$SCRATCH/f28_$1.cerr")"; status=1
  fi
}
sh_e0044 litlet 5:15 '256 does not fit in `u8` (range 0 to 255)' '  let d: u8 = 256
  println(d)'
sh_e0044 litneg 5:15 '-129 does not fit in `i8` (range -128 to 127)' '  var a: i8 = -129
  println(a)'
sh_e0044 litarg 5:13 '300 does not fit in `u8` (range 0 to 255)' '  println(f(300))'
sh_e0044 litfield 5:17 '256 does not fit in `u8` (range 0 to 255)' '  let s = S{ x: 256 }
  println(s.x)'
sh_e0044 litset 6:7 '256 does not fit in `u8` (range 0 to 255)' '  var a: u8 = 5
  a = 256
  println(a)'
sh_e0044 litcmp 6:15 '300 does not fit in `u8` (range 0 to 255)' '  var a: u8 = 5
  println(a < 300)'
cat > $SCRATCH/f28_bigu64.opo <<'PROG'
profile app
func main(ctx: Context) {
  let a: u64 = 18446744073709551615
  println(a)
  println(a == 18446744073709551615)
  println(u64(18446744073709551614))
}
PROG
sh_runs bigu64 '18446744073709551615|true|18446744073709551614|'
sh_same bigu64

# a struct is a value (§5): binding, assigning, returning, storing it in a
# field, a list, a Map or a payload copies it, nested struct values too. A
# struct was one shared heap block: `var b = a; b.x = 99` changed a, and so did
# writing to a copy returned from a method, a parameter copied into a var, or a
# list element read into a var.
cat > $SCRATCH/f28_structval.opo <<'PROG'
profile app
struct P { x: i64, y: i64 }
struct Line { a: P, b: P, name: string }
struct Holder {
  p: P
  xs: List<i64>
  func get(self: *Holder) -> P { return self.p }
  func bump(self: *Holder) { self.p.x = self.p.x + 1 }
}
func twice(p: P) -> P {
  var q = p
  q.x = q.x * 2
  return q
}
func main(ctx: Context) {
  var a = P{ x: 1, y: 2 }
  var b = a
  b.x = 99
  let t = twice(a)
  println(format("{} {} {}", a.x, b.x, t.x))
  let k = a
  a.y = 3
  println(k.y)
  var h = Holder{ p: a, xs: List<i64>{} }
  a.x = 7
  var g = h.get()
  g.x = 50
  h.bump()
  println(format("{} {}", h.p.x, g.x))
  var h2 = h
  h2.p.x = 40
  h2.xs.append(5)
  println(format("{} {}", h.p.x, h.xs.len))
  var ps = List<P>{}
  ps.append(a)
  var e = ps[0]
  e.x = 1000
  ps[0] = P{ x: 5, y: 6 }
  println(format("{} {} {}", ps[0].x, ps[0].y, e.x))
  for q in ps {
    ps[0].x = 11
    println(q.x)
  }
  var l1 = Line{ a: a, b: P{ x: 3, y: 4 }, name: "l" }
  var l2 = l1
  l2.a.x = 100
  println(format("{} {}", l1.a.x, l1 == l2))
  l2.a.x = l1.a.x
  println(l1 == l2)
}
PROG
sh_runs structval '1 99 2|2|2 50|2 0|5 6 1000|5|7 false|true|'
sh_same structval
cat > $SCRATCH/f28_structarr.opo <<'PROG'
profile app
struct Grid { cells: [4]i64 }
func main(ctx: Context) {
  let g = Grid{ cells: [1, 2, 3, 4] }
  var h = g
  println(h.cells[0])
}
PROG
f28_rejects structarr 'which holds the array field `cells`'

# a sub-slice is a view of the same elements (§11d): a write through it
# reaches the array or List it was cut from (it was a copy, and the write was
# lost). Appending to a view gives it a buffer of its own first.
cat > $SCRATCH/f28_sliceview.opo <<'PROG'
profile app
func fill(s: []i64) {
  s[0] = 70
}
func main(ctx: Context) {
  var xs = [1, 2, 3, 4]
  var s = xs[1..<3]
  s[0] = 9
  println(xs[1])
  fill(xs[2..=3])
  println(xs[2])
  var l = List<i64>{}
  l.append(1)
  l.append(2)
  l.append(3)
  var t = l[1..<3]
  t[1] = 30
  println(format("{} {}", l[2], t.len))
}
PROG
sh_runs sliceview '9|70|30 2|'
sh_same sliceview
printf 'profile app\nfunc main(ctx: Context) {\n  var l = List<i64>{}\n  l.append(1)\n  l.append(2)\n  l.append(3)\n  var t = l[1..<3]\n  t.append(9)\n  t[0] = 5\n  println(format("{} {} {} {}", t.len, l.len, l[1], t[2]))\n}\n' > $SCRATCH/f28_sliceapp.opo
sh_runs sliceapp '3 3 2 9|'

# no box is ever released here, so examples/lib/arc.opo printed `live boxes =
# 2` (C: 0) and exited 0: arcLive() and rcOf() are refused instead
set +e
./build/opo run selfhost/codegen_arm.opo ../examples/lib/arc.opo > $SCRATCH/f28_arc.s 2> $SCRATCH/f28_arc.err
arcexrc=$?
set -e
if [ "$arcexrc" != "0" ] && [ ! -s $SCRATCH/f28_arc.s ] && \
   grep -q "arc.opo:[0-9]*:[0-9]*: error\[E9001\]: self-hosted backend does not support \`arcLive()\`" $SCRATCH/f28_arc.err; then
  printf "  ok    examples/lib/arc.opo is E9001 (arcLive), not a wrong count\n"
else
  printf "  FAIL  examples/lib/arc.opo self-hosted: rc %s %s\n" "$arcexrc" "$(head -2 $SCRATCH/f28_arc.err | tr '\n' ' ')"; status=1
fi

# `ensures` is checked on every value-returning exit, with `result` bound to
# the value; a failed one traps as a failed `requires` does (it was dropped:
# a clamp that returned 50 for hi = 10 exited 0)
cat > $SCRATCH/f28_ensures.opo <<'PROG'
profile app
func clampTo(x: i64, lo: i64, hi: i64) -> i64
  requires lo <= hi
  ensures result >= lo && result <= hi
{
  if x < lo { return lo }
  if x > hi { return x }
  return x
}
func main(ctx: Context) {
  println(clampTo(5, 0, 10))
  println(clampTo(-5, 0, 10))
  println(clampTo(50, 0, 10))
}
PROG
sh_traps ensures "ensures failed at $SCRATCH/f28_ensures.opo:4:3" nocmp
sed 's/if x > hi { return x }/if x > hi { return hi }/' $SCRATCH/f28_ensures.opo > $SCRATCH/f28_ensok.opo
sh_runs ensok '5|0|10|'

# a fuzz target is never skipped in silence: in a test run (--test, or a file
# with tests and no main) it is E9001; its body used to be read as top-level
# declarations. A file with a main still compiles: there a fuzz target, like a
# test, is not part of the program.
cat > $SCRATCH/f28_fuzz.opo <<'PROG'
profile app
func parse(s: string) -> i64 { return s.len }
test "parses" {
  assert(parse("ab") == 2)
}
fuzz "never traps" (input: []byte) {
  let n = parse("x")
}
PROG
set +e
./build/opo run selfhost/codegen_arm.opo --test $SCRATCH/f28_fuzz.opo > $SCRATCH/f28_fuzz.s 2> $SCRATCH/f28_fuzz.err
fzrc=$?
set -e
printf 'func main(ctx: Context) {\n  println(parse("abc"))\n}\n' | cat $SCRATCH/f28_fuzz.opo - > $SCRATCH/f28_fuzzmain.opo
if [ "$fzrc" != "0" ] && [ ! -s $SCRATCH/f28_fuzz.s ] && \
   grep -q "f28_fuzz.opo:6:1: error\[E9001\]: self-hosted backend does not support a \`fuzz\` target in a test run" $SCRATCH/f28_fuzz.err; then
  printf "  ok    a fuzz target in a self-hosted test run is E9001 at 6:1, not skipped\n"
else
  printf "  FAIL  self-hosted fuzz target: rc %s %s\n" "$fzrc" "$(tr '\n' ' ' < $SCRATCH/f28_fuzz.err)"; status=1
fi
sh_runs fuzzmain '3|'

# a `let`, a parameter and a loop variable are immutable (§4): an assignment
# to or through one, a `self: *T` method called on one, and a mutable pointer
# taken to one are the bootstrap's E0002 / E0016 / E0017, said the same way at
# the same place. They compiled: `let p` then `p.bump()` mutated p.
sh_sema() {   # $1 = probe, $2 = code, $3 = line:col, $4 = message, $5 = program
  printf 'profile app\n%s\n' "$5" > "$SCRATCH/f28_$1.opo"
  set +e
  ./build/opo run selfhost/codegen_arm.opo "$SCRATCH/f28_$1.opo" > "$SCRATCH/f28_$1.s" 2> "$SCRATCH/f28_$1.err"
  smrc=$?
  ./build/opo check "$SCRATCH/f28_$1.opo" > "$SCRATCH/f28_$1.cerr" 2>&1
  set -e
  if [ "$smrc" != "0" ] && [ ! -s "$SCRATCH/f28_$1.s" ] && \
     grep -qF "f28_$1.opo:$3: error[$2]: $4" "$SCRATCH/f28_$1.err" && \
     grep -qF "f28_$1.opo:$3: error[$2]: $4" "$SCRATCH/f28_$1.cerr"; then
    printf "  ok    self-hosted %s: %s at %s, as the bootstrap says it\n" "$1" "$2" "$3"
  else
    printf "  FAIL  self-hosted %s: rc %s, '%s' (C: '%s')\n" "$1" "$smrc" "$(tr '\n' ' ' < "$SCRATCH/f28_$1.err")" \
      "$(tr '\n' ' ' < "$SCRATCH/f28_$1.cerr")"; status=1
  fi
}
sh_sema letset E0002 4:3 'cannot assign to immutable binding `x` (declare it with `var`)' 'func main(ctx: Context) {
  let x = 1
  x = 2
  println(x)
}'
sh_sema letmeth E0016 8:3 'cannot call mutating method `bump` on immutable binding `p` (declare it with `var`)' 'struct P {
  x: i64
  func bump(self: *P) { self.x = self.x + 1 }
}
func main(ctx: Context) {
  let p = P{ x: 1 }
  p.bump()
  println(p.x)
}'
sh_sema parset E0002 3:23 'cannot assign through parameter `p` (parameters are immutable — take a `*T` to mutate the caller'"'"'s value)' 'struct P { x: i64 }
func f(p: P) -> i64 { p.x = 5
  return p.x }
func main(ctx: Context) { println(f(P{ x: 1 })) }'
sh_sema letptr E0017 5:6 'cannot take a mutable pointer to immutable binding `p` (declare it with `var`, or take `*const T`)' 'struct P { x: i64 }
func f(p: *P) { p.x = 5 }
func main(ctx: Context) { let p = P{ x: 1 }
  f(&p)
  println(p.x) }'
sh_sema forset E0002 3:20 'cannot assign to immutable binding `i` (declare it with `var`)' 'func main(ctx: Context) {
  for i in 0..<3 { i = 5 }
}'
sh_sema letarr E0002 4:3 'cannot assign through immutable binding `xs` (declare it with `var`)' 'func main(ctx: Context) {
  let xs = [1, 2]
  xs[0] = 5
  println(xs[0])
}'
cat > $SCRATCH/f28_mutok.opo <<'PROG'
profile app
struct P {
  x: i64
  func set(self: *P) { self.x = 2 }
}
struct H { p: P }
func main(ctx: Context) {
  var h = H{ p: P{ x: 1 } }
  h.p.set()
  var xs = [1, 2]
  xs[0] = 5
  var o = 1
  if true {
    let o2 = 3
    o = o2
  }
  println(format("{} {} {}", h.p.x, xs[0], o))
}
PROG
sh_runs mutok '2 5 3|'
sh_same mutok

# only `pub` crosses a module boundary (§14): importing or calling another
# module's non-pub function, and naming its non-pub field or method, are the
# bootstrap's E0046 / E0047, at the same place in the same words. Everything
# was visible: the modules are merged into one program here.
mkdir -p $SCRATCH/f28vis
printf 'profile app\npub func helper(x: i32) -> i32 { return x * 10 }\nfunc secret(x: i32) -> i32 { return x + 1 }\npub func viaSecret(x: i32) -> i32 { return secret(x) }\n' > $SCRATCH/f28vis/vmod.opo
printf 'profile app\npub struct Counter {\n  n: i32\n  pub func make(v: i32) -> Counter { return Counter{ n: v } }\n  pub func get(self) -> i32 { return self.n }\n  func bump(self) -> i32 { return self.n + 1 }\n}\n' > $SCRATCH/f28vis/vstr.opo
sh_vis() {   # $1 = probe, $2 = code, $3 = line:col, $4 = message, $5 = program
  printf 'profile app\n%s\n' "$5" > "$SCRATCH/f28vis/$1.opo"
  set +e
  (cd $SCRATCH/f28vis && "$OLDPWD/build/opo" run "$OLDPWD/selfhost/codegen_arm.opo" "$1.opo" > "$1.s" 2> "$1.err")
  vsrc=$?
  (cd $SCRATCH/f28vis && "$OLDPWD/build/opo" check "$1.opo" > "$1.cerr" 2>&1)
  set -e
  if [ "$vsrc" != "0" ] && [ ! -s "$SCRATCH/f28vis/$1.s" ] && \
     grep -qF "$1.opo:$3: error[$2]: $4" "$SCRATCH/f28vis/$1.err" && \
     grep -qF "$1.opo:$3: error[$2]: $4" "$SCRATCH/f28vis/$1.cerr"; then
    printf "  ok    self-hosted %s: %s at %s, as the bootstrap says it\n" "$1" "$2" "$3"
  else
    printf "  FAIL  self-hosted %s: rc %s, '%s' (C: '%s')\n" "$1" "$vsrc" "$(tr '\n' ' ' < "$SCRATCH/f28vis/$1.err")" \
      "$(tr '\n' ' ' < "$SCRATCH/f28vis/$1.cerr")"; status=1
  fi
}
sh_vis visimp E0046 2:10 '`secret` is private to module `./vmod.opo`; mark the declaration `pub` to import it' 'import { secret } from vmod
func main(ctx: Context) {
  println(secret(4))
}'
sh_vis viscall E0046 4:11 '`secret` is private to module `./vmod.opo`; mark the function `pub` to use it from another module' 'import { helper } from vmod
func main(ctx: Context) {
  println(secret(4) + helper(1))
}'
sh_vis vislit E0047 4:20 '`Counter.n` is private to module `./vstr.opo`; mark the field `pub` to use it from another module' 'import { Counter } from vstr
func main(ctx: Context) {
  let c = Counter{ n: 3 }
  println(c.get())
}'
sh_vis visfield E0047 3:41 '`Counter.n` is private to module `./vstr.opo`; mark the field `pub` to use it from another module' 'import { Counter } from vstr
func peek(c: Counter) -> i32 { return c.n }
func main(ctx: Context) {
  println(peek(Counter.make(3)))
}'
sh_vis vismeth E0047 3:41 '`Counter.bump` is private to module `./vstr.opo`; mark the method `pub` to use it from another module' 'import { Counter } from vstr
func peek(c: Counter) -> i32 { return c.bump() }
func main(ctx: Context) {
  println(peek(Counter.make(3)))
}'
printf 'profile app\nimport { viaSecret } from vmod\nimport { Counter } from vstr\nfunc main(ctx: Context) {\n  println(format("{} {}", viaSecret(1), Counter.make(5).get()))\n}\n' > $SCRATCH/f28vis/visok.opo
set +e
(cd $SCRATCH/f28vis && "$OLDPWD/build/opo" run "$OLDPWD/selfhost/codegen_arm.opo" visok.opo > visok.s 2> visok.err)
set -e
visok=$( clang $SCRATCH/f28vis/visok.s -o $SCRATCH/f28vis/visok.bin 2>/dev/null && $SCRATCH/f28vis/visok.bin || true)
if [ "$visok" = "2 5" ]; then
  printf "  ok    a pub function (calling its module's private helper) and pub methods cross the boundary\n"
else
  printf "  FAIL  pub across modules printed '%s' (%s)\n" "$visok" "$(tr '\n' ' ' < $SCRATCH/f28vis/visok.err)"; status=1
fi

# a struct literal sets every field (§9): the literal's value, the field's
# default, or the zero value of its type (0, false, "", an empty List, a
# nested struct with its own defaults). A default was read as more fields,
# and a field left out held whatever malloc left there.
cat > $SCRATCH/f28_fielddef.opo <<'PROG'
profile app
struct Style {
  name: string = "plain"
  weight: i64 = 4 * 2
  ratio: f64 = 1.5
  visible: bool = true
}
struct Panel {
  style: Style
  title: string
  rows: i64 = 3
  items: List<i64>
}
func main(ctx: Context) {
  let bold = Style{ weight: 12, name: "bold" }
  println(format("{} {} {} {}", bold.name, bold.weight, bold.ratio, bold.visible))
  let p = Panel{ title: "main" }
  println(format("{} {} {} {} {}", p.title, p.rows, p.style.name, p.style.weight, p.items.len))
  let bare = Panel{ rows: 1 }
  println(format("[{}] {} {}", bare.title, bare.title.len, bare.style.ratio))
}
PROG
sh_runs fielddef 'bold 12 1.5 true|main 3 plain 8 0|[] 0 1.5|'
sh_same fielddef
printf 'profile app\nstruct G {\n  cells: [4]i64\n  n: i64\n}\nfunc main(ctx: Context) {\n  let g = G{ n: 1 }\n  println(g.cells.len)\n}\n' > $SCRATCH/f28_fieldarr.opo
f28_rejects fieldarr 'leaving out the array field `cells`'

# an E9001 names the real cause: `0 => break :rows` in a switch arm is read as
# a statement (as an expression, its label threw the parser off, and
# loops.opo got 27 errors naming tokens such as `(` and `format`), and a
# lambda that reads an enclosing local says it captures it (it said "the name
# `k`")
set +e
./build/opo run selfhost/codegen_arm.opo ../examples/loops.opo > $SCRATCH/f28_loops.s 2> $SCRATCH/f28_loops.err
set -e
lpn=$(grep -c 'error\[E9001\]' $SCRATCH/f28_loops.err || true)
lpl=$(grep -c "error\[E9001\]: self-hosted backend does not support \`a labeled loop\` here\|error\[E9001\]: self-hosted backend does not support \`loop\` as a value yet" $SCRATCH/f28_loops.err || true)
if [ "$lpn" = "6" ] && [ "$lpl" = "6" ] && [ ! -s $SCRATCH/f28_loops.s ]; then
  printf "  ok    loops.opo: 6 E9001s, each a labeled loop or a loop value\n"
else
  printf "  FAIL  loops.opo: %s E9001s (%s about loops): %s\n" "$lpn" "$lpl" "$(head -3 $SCRATCH/f28_loops.err | tr '\n' ' ')"; status=1
fi
printf 'profile app\nfunc main(ctx: Context) {\n  let k = 3\n  let add = (x: i64) => x + k\n  println(add(1))\n}\n' > $SCRATCH/f28_capture.opo
f28_rejects capture 'a lambda that captures `k` from the enclosing function'

# a string's index and slice are bounds-checked too, as the C backend now
# checks them (F20): an index past the end read the bytes after the string
sh_trapprog sidx '  let s = "abc"
  var k = 5
  println(s[k])'
sh_traps sidx "index 5 out of bounds for length 3 at $SCRATCH/f28_sidx.opo:5:12"
sh_trapprog sslice '  let s = "abc"
  var k = 5
  println(s[1..<k])'
sh_traps sslice "slice [1..5] out of bounds for length 3 at $SCRATCH/f28_sslice.opo:5:12"
# an inclusive end at the u64 maximum wrapped to 0 here too (an empty slice,
# exit 0); at the i64 maximum it wraps to the i64 minimum. Both trap.
sh_trapprog uincl '  var a: [3]i64 = [10, 20, 30]
  let hi: u64 = 18446744073709551615
  println(a[0..=hi].len)'
sh_traps uincl "slice [0..-9223372036854775808] out of bounds for length 3 at $SCRATCH/f28_uincl.opo:5:12"
sh_trapprog suincl '  let s = "abc"
  let hi: u64 = 18446744073709551615
  println(s[0..=hi].len)'
sh_traps suincl "slice [0..-9223372036854775808] out of bounds for length 3 at $SCRATCH/f28_suincl.opo:5:12"
sh_trapprog iincl '  let s = "abc"
  let hi: i64 = 9223372036854775807
  println(s[1..=hi])'
sh_traps iincl "slice [1..-9223372036854775808] out of bounds for length 3 at $SCRATCH/f28_iincl.opo:5:12"
printf 'profile app\nfunc main(ctx: Context) {\n  var a: [4]i64 = [1, 2, 3, 4]\n  let hi: u64 = 2\n  let s = "abcd"\n  println(format("{} {}", a[0..=hi].len, s[1..=hi]))\n}\n' > $SCRATCH/f28_uinclok.opo
sh_runs uinclok '3 bc|'
sh_same uinclok

# F54: on bare metal (--free) a string index was not checked: "abc"[5] read
# the byte after the string and printed 102. It traps now, as hosted builds
# and `opo elf` do, with the hosted text over the UART, then halts; `.len`
# has a measure of its own there (there is no strlen to link), and a string
# slice, a copy with no heap to put it in, is E9001 at its `[`.
cat > $SCRATCH/f54_bidx.opo <<'PROG'
profile core
func at(s: string, k: i64) -> u8 { return s[k] }
func main() {
  let s = "abc"
  println(s.len)
  println(at(s, 2))
  var k = 5
  println(s[k])
  println("after the trap")
}
PROG
rm -f $SCRATCH/f54_bidx.elf
./build/opo run selfhost/codegen_arm.opo --free $SCRATCH/f54_bidx.opo > $SCRATCH/f54_bidx.s 2>/dev/null || true
./build/opo run selfhost/elf.opo $SCRATCH/f54_bidx.s $SCRATCH/f54_bidx.elf >/dev/null 2>&1 || true
if [ ! -s $SCRATCH/f54_bidx.elf ]; then
  printf "  FAIL  the bare-metal string-index program did not build\n"; status=1
elif command -v qemu-system-aarch64 >/dev/null 2>&1; then
  qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/f54_bidx.elf >$SCRATCH/f54_bidx_q.txt 2>&1 &
  f54pid=$!
  sleep 3
  kill "$f54pid" >/dev/null 2>&1; wait "$f54pid" 2>/dev/null
  grep -v '^qemu-system-aarch64: ' $SCRATCH/f54_bidx_q.txt > $SCRATCH/f54_bidx_got.txt || true
  printf '3\n99\nopossum: index 5 out of bounds for length 3 at %s:8:12\n' "$SCRATCH/f54_bidx.opo" > $SCRATCH/f54_bidx_want.txt
  if cmp -s $SCRATCH/f54_bidx_want.txt $SCRATCH/f54_bidx_got.txt; then
    printf "  ok    self-hosted --free: s[5] on \"abc\" traps over the UART with the hosted text, and halts\n"
  else
    printf "  FAIL  self-hosted --free string index printed: %s\n" "$(tr '\n' '|' < $SCRATCH/f54_bidx_got.txt)"; status=1
  fi
else
  printf "  skip  QEMU not installed — self-hosted bare-metal string index not booted\n"
fi
printf 'profile core\nfunc main() {\n  let s = "abc"\n  var k = 3\n  println(s[1..<k])\n}\n' > $SCRATCH/f54_bslice.opo
set +e
./build/opo run selfhost/codegen_arm.opo --free $SCRATCH/f54_bslice.opo > $SCRATCH/f54_bslice.s 2> $SCRATCH/f54_bslice.err
f54rc=$?
set -e
if [ "$f54rc" != 0 ] && [ ! -s $SCRATCH/f54_bslice.s ] && \
   grep -qF "f54_bslice.opo:5:12: error[E9001]: self-hosted backend does not support a string slice under \`--free\` (a substring is a copy, and there is no heap)" $SCRATCH/f54_bslice.err; then
  printf "  ok    self-hosted --free: a string slice is E9001 at its [ and emits nothing\n"
else
  printf "  FAIL  self-hosted --free string slice: rc %s, %s\n" "$f54rc" "$(tr '\n' ' ' < $SCRATCH/f54_bslice.err)"; status=1
fi
printf 'profile app\nfunc main(ctx: Context) {\n  let s = "hello"\n  var n: i64 = 0\n  var i = 0\n  while i < s.len {\n    if s[i] == 108 { n = n + 1 }\n    i = i + 1\n  }\n  println(format("{} {} {}", n, s[1..<4], s[4]))\n}\n' > $SCRATCH/f28_sok.opo
sh_runs sok '2 ell 111|'
sh_same sok

# bare metal (--free): a %g whose scaled value lies within 2^-20 of a
# rounding tie is decided exactly, as the bootstrap's Lopo_gx decides it
# (84ed857): the self-hosted copy of the old routine printed these three
# computed values with their sixth digit one off
cat > $SCRATCH/f28_gx.opo <<'PROG'
profile core
func scale(m: f64, e: i64) -> f64 {
  var v = m
  var k: i64 = 0
  if e >= 0 {
    while k < e {
      v = v * 10.0
      k = k + 1
    }
  } else {
    while k < 0 - e {
      v = v / 10.0
      k = k + 1
    }
  }
  return v
}
func main() {
  println(scale(2.044345, -105))
  println(scale(2.440905, -153))
  println(scale(5.687865, 243))
  println(scale(9.999995, 299))
}
PROG
./build/opo run selfhost/codegen_arm.opo --free $SCRATCH/f28_gx.opo > $SCRATCH/f28_gx.s 2>/dev/null || true
./build/opo run selfhost/elf.opo $SCRATCH/f28_gx.s $SCRATCH/f28_gx.elf >/dev/null 2>&1 || true
if [ ! -s $SCRATCH/f28_gx.elf ]; then
  printf "  FAIL  the self-hosted near-tie program did not build for bare metal\n"; status=1
elif command -v qemu-system-aarch64 >/dev/null 2>&1; then
  qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/f28_gx.elf >$SCRATCH/f28_gx_q.txt 2>&1 &
  gxpid=$!
  sleep 3
  kill "$gxpid" >/dev/null 2>&1; wait "$gxpid" 2>/dev/null
  gxgot=$(grep -v '^qemu-system-aarch64: ' $SCRATCH/f28_gx_q.txt | tr -d '\r' | tr '\n' '|')
  gxwant=$(./build/opo run $SCRATCH/f28_gx.opo 2>&1 | tr '\n' '|')
  if [ "$gxgot" = "2.04434e-105|2.4409e-153|5.68786e+243|9.99999e+299|" ] && [ "$gxgot" = "$gxwant" ]; then
    printf "  ok    self-hosted bare metal rounds %%g near-ties exactly: %s\n" "$gxgot"
  else
    printf "  FAIL  self-hosted bare-metal near-ties printed '%s' (opo run '%s')\n" "$gxgot" "$gxwant"; status=1
  fi
else
  printf "  skip  QEMU not installed — self-hosted bare-metal near-ties not booted\n"
fi

# the contract and assertion traps say what failed and where, as the C and
# native backends now do: `requires failed` / `ensures failed` at the clause's
# keyword, `assertion failed` at the call, with a column; `ensures` is checked
# after the defers have run. A test run with no tests says so.
cat > $SCRATCH/f28_contract.opo <<'PROG'
profile app
func half(a: i64) -> i64
  requires a >= 0
  ensures result * 2 == a
{
  defer eprintln("deferred")
  return a / 2
}
func main(ctx: Context) {
  println(half(8))
  println(half(7))
}
PROG
set +e
./build/opo run selfhost/codegen_arm.opo $SCRATCH/f28_contract.opo > $SCRATCH/f28_contract.s 2>/dev/null
clang $SCRATCH/f28_contract.s -o $SCRATCH/f28_contract.bin 2>/dev/null
sh -c '"$0" > "$1" 2> "$2"' $SCRATCH/f28_contract.bin $SCRATCH/f28_contract.out $SCRATCH/f28_contract.eout 2>/dev/null
ctrc=$?
set -e
if [ "$ctrc" = "134" ] && [ "$(tr '\n' '|' < $SCRATCH/f28_contract.eout)" = "deferred|deferred|opossum: ensures failed at $SCRATCH/f28_contract.opo:4:3|" ]; then
  printf "  ok    a failed ensures traps after the defers: ensures failed at 4:3\n"
else
  printf "  FAIL  ensures after defers: rc %s, stderr '%s'\n" "$ctrc" "$(tr '\n' '|' < $SCRATCH/f28_contract.eout)"; status=1
fi
sed -e 's/println(half(7))/println(half(0 - 2))/' -e '/println(half(8))/d' $SCRATCH/f28_contract.opo > $SCRATCH/f28_requires.opo
sh_traps requires "requires failed at $SCRATCH/f28_requires.opo:3:3" nocmp
sh_trapprog assertcol '  var k = 3
  assert(k == 4)'
sh_traps assertcol "assertion failed at $SCRATCH/f28_assertcol.opo:4:3" nocmp
printf 'profile app\nfunc helper() -> i64 { return 1 }\n' > $SCRATCH/f28_notests.opo
set +e
./build/opo run selfhost/codegen_arm.opo --test $SCRATCH/f28_notests.opo > $SCRATCH/f28_notests.s 2>/dev/null
clang $SCRATCH/f28_notests.s -o $SCRATCH/f28_notests.bin 2>/dev/null
ntout=$($SCRATCH/f28_notests.bin 2>&1)
ntrc=$?
set -e
if [ "$ntrc" = "0" ] && [ "$ntout" = "no tests to run" ]; then
  printf "  ok    a self-hosted test run with no tests says 'no tests to run' and exits 0\n"
else
  printf "  FAIL  no-test run: rc %s '%s'\n" "$ntrc" "$ntout"; status=1
fi

# each test runs in a child process of its own (as `opo test` runs it): a
# trap fails that test, with its message, and the later tests still run. A
# trap used to abort the whole run, the failing test never named.
cat > $SCRATCH/f28_tfork.opo <<'PROG'
profile app
error E { Bad }
func boom() throws -> i64 { throw error.Bad }
test "first passes" {
  println("in first")
  assert(1 == 1)
}
test "second traps" {
  var xs = [1, 2]
  var k = 5
  println(xs[k])
}
test "third throws" {
  let v = try boom()
}
test "fourth passes" {
  assert(2 == 2)
}
PROG
set +e
./build/opo run selfhost/codegen_arm.opo --test $SCRATCH/f28_tfork.opo > $SCRATCH/f28_tfork.s 2>/dev/null
clang $SCRATCH/f28_tfork.s -o $SCRATCH/f28_tfork.bin 2>/dev/null
$SCRATCH/f28_tfork.bin > $SCRATCH/f28_tfork.out 2> $SCRATCH/f28_tfork.eout
tfrc=$?
set -e
tfo=$(tr '\n' '|' < $SCRATCH/f28_tfork.out)
tfe=$(tr '\n' '|' < $SCRATCH/f28_tfork.eout)
if [ "$tfrc" = "1" ] && [ "$tfo" = "in first|ok   first passes|ok   fourth passes|" ] && \
   [ "$tfe" = "opossum: index 5 out of bounds for length 2 at $SCRATCH/f28_tfork.opo:11:13|FAIL second traps|FAIL third throws|2 test(s) failed|" ]; then
  printf "  ok    a self-hosted test that traps fails alone, named, and the rest still run\n"
else
  printf "  FAIL  forked tests: rc %s out '%s' err '%s'\n" "$tfrc" "$tfo" "$tfe"; status=1
fi

# a declared integer handed to another integer type is the bootstrap's E0012,
# in its words and at its place: `var b: u8 = a` with a: i64 kept the i64's
# value (300). Only declared types are judged (a parameter, a typed let, a
# field, a result, a conversion); an inferred one is left to the bootstrap.
sh_sema mixlet E0012 4:7 'cannot initialize `b` with a value of a different type' 'func main(ctx: Context) {
  var a: i64 = 300
  var b: u8 = a
  println(b)
}'
sh_sema mixarg E0012 4:12 'parameter `x` of `f` is `u8`, but this value is `i64` (§6: no implicit numeric conversion; convert it explicitly with `u8(…)`)' 'func f(x: u8) -> u8 { return x }
func main(ctx: Context) { var b: i64 = 3
 println(f(b)) }'
sh_sema mixret E0012 2:31 'the return type of `f` is `u8`, but this value is `i64` (§6: no implicit numeric conversion; convert it explicitly with `u8(…)`)' 'func f(x: i64) -> u8 { return x }
func main(ctx: Context) { println(f(3)) }'
sh_sema mixset E0012 4:2 'cannot assign a value of a different type to `b`' 'func main(ctx: Context) { var a: i64 = 1
 var b: u8 = 2
 b = a
 println(b) }'

# F53: two numbers of different types under one operator are the bootstrap's
# E0011 (E0045 for a float constant against an integer), in its words and at
# the operator: `var a: u8 = 5`, `var b: i64 = 3`, `println(a + b)` printed 8,
# and `c * d` of an i32 and an i64 printed 35. A type the self-hosted backend
# cannot be sure of is not judged, as the bootstrap judges nothing it cannot
# type. E0012 now covers inferred types too: with `let a = 300`, `var b: u8 =
# a` and `take(a)` for `func take(x: u8)` both printed 300.
sh_sema mixadd E0011 5:13 'mixing `u8` and `i64` needs an explicit conversion (e.g. `i64(x)`)' 'func main(ctx: Context) {
  var a: u8 = 5
  var b: i64 = 3
  println(a + b)
}'
sh_sema mixmul E0011 5:13 'mixing `i32` and `i64` needs an explicit conversion (e.g. `i64(x)`)' 'func main(ctx: Context) {
  var c: i32 = 5
  var d: i64 = 7
  println(c * d)
}'
sh_sema mixcmp E0011 5:15 'mixing `i32` and `i64` needs an explicit conversion (e.g. `i64(x)`)' 'func f() -> i32 { return 3 }
func main(ctx: Context) {
  let x: i64 = 5
  println(f() == x)
}'
sh_sema mixlen E0011 5:13 'mixing `i32` and `i64` needs an explicit conversion (e.g. `i64(x)`)' 'func main(ctx: Context) {
  let s = "abc"
  var a: i32 = 1
  println(a + s.len)
}'
sh_sema mixbyte E0011 5:16 'mixing `u8` and `i32` needs an explicit conversion (e.g. `i32(x)`)' 'func main(ctx: Context) {
  let s = "abc"
  var a: i32 = 1
  println(s[0] | a)
}'
sh_sema mixfield E0011 6:15 'mixing `u16` and `i64` needs an explicit conversion (e.g. `i64(x)`)' 'struct P { x: u16 }
func main(ctx: Context) {
  let p = P{ x: 4 }
  let y: i64 = 5
  println(p.x * y)
}'
sh_sema mixflt E0011 5:13 'mixing `f32` and `f64` needs an explicit conversion (e.g. `f64(x)`)' 'func main(ctx: Context) {
  let a: f32 = 1.5
  let b: f64 = 2.5
  println(a + b)
}'
sh_sema mixflit E0045 4:13 'a float literal cannot be used where `i64` is required (§6: no silent narrowing — write an integer, or convert explicitly)' 'func main(ctx: Context) {
  let a: i64 = 3
  println(a + 1.5)
}'
sh_sema mixaug E0011 5:5 'mixing `i32` and `i64` needs an explicit conversion (e.g. `i64(x)`)' 'func main(ctx: Context) {
  var t: i32 = 0
  let b: i64 = 2
  t += b
  println(t)
}'
sh_sema mixfor E0011 5:34 'mixing `i64` and `i32` needs an explicit conversion (e.g. `i32(x)`)' 'func main(ctx: Context) {
  let s = "abc"
  let k: i32 = 1
  for i in 0..<s.len { println(i + k) }
}'
sh_sema mixchar E0011 5:13 'mixing `char` and `i64` needs an explicit conversion (e.g. `i64(x)`)' 'func main(ctx: Context) {
  let x: i64 = 5
  let c: char = '"'"'b'"'"'
  println(c == x)
}'
sh_sema infinit E0012 4:7 'cannot initialize `b` with a value of a different type' 'func main(ctx: Context) {
  let a = 300
  var b: u8 = a
  println(b)
}'
sh_sema infarg E0012 5:16 'parameter `x` of `take` is `u8`, but this value is `i64` (§6: no implicit numeric conversion; convert it explicitly with `u8(…)`)' 'func take(x: u8) -> u8 { return x }
func main(ctx: Context) {
  let a = 300
  println(take(a))
}'
sh_sema infset E0012 6:3 'cannot assign a value of a different type to `b`' 'func main(ctx: Context) {
  let s = "abc"
  let n = s.len
  var b: u8 = 1
  b = n
  println(b)
}'
# …while what the bootstrap accepts still compiles: constants adapt to either
# side (a char literal too), an i64 counter meets .len, a u8 meets a byte
cat > $SCRATCH/f28_mixok.opo <<'PROG'
profile app
struct P { x: u16 }
func half(v: f32) -> f32 { return v / 2 }
func main(ctx: Context) {
  let s = "hello"
  let b: u8 = 104
  let f: f32 = 3.0
  let p = P{ x: 7 }
  var i = 0
  var n: i64 = 0
  while i < s.len {
    if s[i] == b || s[i] == 'l' { n = n + 1 }
    i = i + 1
  }
  let w: u16 = p.x * 2 + 1
  println(format("{} {} {} {} {}", n, half(f) + 1, w, s[0] - b, b + 'a' - 'a'))
}
PROG
sh_runs mixok '3 2.5 15 0 104|'
sh_same mixok

# F55: a `let`/`var` with a type and no value took the next token for its `=`
# (selfhost/parser.opo): `var n: i64` then println("one") lost "one", and n
# held what the second println returned. With no `=` there is no value, and
# the binding is zeroed, as the C backend zeroes it; a type this backend
# cannot zero is E9001 at the name.
printf 'profile app\nfunc main(ctx: Context) {\n  var n: i64\n  println("one")\n  println("two")\n  println(n)\n}\n' > $SCRATCH/f28_novalue.opo
sh_runs novalue 'one|two|0|'
sh_same novalue
cat > $SCRATCH/f28_zeroed.opo <<'PROG'
profile app
func main(ctx: Context) {
  var n: i64
  var f: f64
  var b: bool
  var c: char
  var u: u8
  var o: i64?
  var s: string
  var xs: List<i64>
  println(format("{} {} {} {} {} {}", n, f, b, c, u, o == null))
  println(format("{} {}", s.len, xs.len))
  xs.append(4)
  n += 2
  u = u + 7
  println(format("{} {} {} {}", xs.len, n, u, s == ""))
}
PROG
sh_runs zeroed '0 0 false 0 0 true|0 0|1 2 7 true|'
sh_same zeroed
sh_e9001() {   # $1 = probe, $2 = line:col, $3 = message, $4 = program
  printf 'profile app\n%s\n' "$4" > "$SCRATCH/f28_$1.opo"
  set +e
  ./build/opo run selfhost/codegen_arm.opo "$SCRATCH/f28_$1.opo" > "$SCRATCH/f28_$1.s" 2> "$SCRATCH/f28_$1.err"
  e9rc=$?
  set -e
  if [ "$e9rc" != 0 ] && [ ! -s "$SCRATCH/f28_$1.s" ] && \
     grep -qF "f28_$1.opo:$2: error[E9001]: self-hosted backend does not support $3" "$SCRATCH/f28_$1.err"; then
    printf "  ok    self-hosted %s: E9001 at %s, emits nothing\n" "$1" "$2"
  else
    printf "  FAIL  self-hosted %s: rc %s, '%s'\n" "$1" "$e9rc" "$(tr '\n' ' ' < "$SCRATCH/f28_$1.err")"; status=1
  fi
}
sh_e9001 noarr 3:7 '`a` with no value (an array or a slice: only a number, a bool, a string, a List or an optional is zeroed here)' 'func main(ctx: Context) {
  var a: [3]i64
  println(a.len)
}'
sh_e9001 nostruct 4:7 '`p` with no value (P: only a number, a bool, a string, a List or an optional is zeroed here)' 'struct P { x: i64 }
func main(ctx: Context) {
  var p: P
  println(p.x)
}'

# F52: an integer of any other width (`i3`, `u10` — §15's packed fields) was
# a 64-bit word with no range check: natively `let y: i3 = 100` printed 100
# and `show(4000)` with `x: u10` printed 4000; the C backend refused the let
# with a generic E9001 and the parameter only as invalid C. Every backend now
# refuses each one, located at its type, as i128/u128/f16 already were; the
# self-hosted backend at the declaration, and i128/u128/f16 there too.
cat > $SCRATCH/opo_oddw.opo <<'OWEOF'
profile app
func show(x: u10) { println(x) }
func main(ctx: Context) {
  let y: i3 = 100
  println(y)
  show(4000)
}
OWEOF
owwant="$SCRATCH/opo_oddw.opo:2:14: error[E9001]: the 10-bit integer \`u10\` is not supported yet: every backend holds it in 64 bits with no range check, which would answer wrongly without saying so
$SCRATCH/opo_oddw.opo:4:10: error[E9001]: the 3-bit integer \`i3\` is not supported yet: every backend holds it in 64 bits with no range check, which would answer wrongly without saying so
$SCRATCH/opo_oddw.opo: 2 error(s)"
for owb in run native obj; do
  set +e
  owgot=$(./build/opo $owb $SCRATCH/opo_oddw.opo 2>&1)
  owrc=$?
  set -e
  if [ "$owrc" != 0 ] && [ "$owgot" = "$owwant" ]; then
    printf "  ok    opo %s refuses i3 and u10 at their types, and runs nothing\n" "$owb"
  else
    printf "  FAIL  opo %s on i3/u10 (rc %s): %s\n" "$owb" "$owrc" "$(printf '%s' "$owgot" | tr '\n' ' ')"; status=1
  fi
done
printf 'profile core\nfunc main() {\n  let k: u7 = 3\n  println(k)\n}\n' > $SCRATCH/opo_oddw_elf.opo
set +e
owe=$(./build/opo elf $SCRATCH/opo_oddw_elf.opo -o $SCRATCH/opo_oddw.elf 2>&1)
set -e
if printf '%s' "$owe" | grep -qF "opo_oddw_elf.opo:3:10: error[E9001]: the 7-bit integer \`u7\` is not supported yet" && \
   [ ! -e $SCRATCH/opo_oddw.elf ]; then
  printf "  ok    opo elf refuses u7 too, and writes no image\n"
else
  printf "  FAIL  opo elf on u7: %s\n" "$(printf '%s' "$owe" | tr '\n' ' ')"; status=1
fi
# the usual widths, and a type of the program's own that is spelled like one,
# are not refused
printf 'profile app\nstruct u10 { v: i64 }\nfunc main(ctx: Context) {\n  let a: u16 = 7\n  let b: i8 = -3\n  let c = u10{ v: 5 }\n  println(format("{} {} {}", a, b, c.v))\n}\n' > $SCRATCH/opo_oddw_ok.opo
for owb in run native; do
  owok=$(./build/opo $owb $SCRATCH/opo_oddw_ok.opo 2>&1)
  if [ "$owok" = "7 -3 5" ]; then
    printf "  ok    opo %s: u16, i8 and a struct named u10 are not refused\n" "$owb"
  else
    printf "  FAIL  opo %s on usual widths printed: %s\n" "$owb" "$owok"; status=1
  fi
done
printf 'profile app\nfunc show(x: u10) { println(x) }\nfunc main(ctx: Context) {\n  let y: i3 = 100\n  let z: u128 = 5\n  println(y)\n  show(4000)\n}\n' > $SCRATCH/f28_oddw.opo
set +e
./build/opo run selfhost/codegen_arm.opo $SCRATCH/f28_oddw.opo > $SCRATCH/f28_oddw.s 2> $SCRATCH/f28_oddw.err
owsrc=$?
set -e
if [ "$owsrc" != 0 ] && [ ! -s $SCRATCH/f28_oddw.s ] && \
   grep -qF "f28_oddw.opo:2:11: error[E9001]: self-hosted backend does not support the numeric type \`u10\` (a value here is a 64-bit word, with no range check for it)" $SCRATCH/f28_oddw.err && \
   grep -qF "f28_oddw.opo:4:7: error[E9001]: self-hosted backend does not support the numeric type \`i3\`" $SCRATCH/f28_oddw.err && \
   grep -qF "f28_oddw.opo:5:7: error[E9001]: self-hosted backend does not support the numeric type \`u128\`" $SCRATCH/f28_oddw.err; then
  printf "  ok    self-hosted: u10, i3 and u128 are E9001 at their declarations, and nothing is emitted\n"
else
  printf "  FAIL  self-hosted odd widths: rc %s, %s\n" "$owsrc" "$(tr '\n' ' ' < $SCRATCH/f28_oddw.err)"; status=1
fi

# an integer constant meeting a float type becomes that float, wherever it
# meets one: a binding, an assignment, an argument, a return, a field, an
# element (an array literal's, an append's, `xs[i] +=`), an optional, an
# if/switch value and `t op= v`. A typed `let` never converted, and stored
# the integer's bits: this printed 9.88131e-324|1.4822e-323|9|3.5|2|8|
# 9.88131e-324|1|4612811918334230529|2.96439e-323|3.95253e-323|1.4822e-323|3|2|
cat > $SCRATCH/f28_intflt.opo <<'PROG'
profile app
struct P { x: f64, y: f64 }
enum Sh { circle(r: f64) }
func half(v: f64) -> f64 { return v / 2.0 }
func two() -> f64 { return 2 }
func sum(xs: []f64) -> f64 {
  var s = 0.0
  for x in xs { s += x }
  return s
}
func main(ctx: Context) {
  let a: f32 = 2
  var b: f64 = 3
  println(a)
  println(b)
  b = 4
  b += 5
  println(b)
  println(half(7))
  println(two())
  var p = P{ x: 1, y: 0.5 }
  p.y = 6
  p.x += 1
  println(p.x + p.y)
  let xs: [3]f64 = [1, 2, 3]
  println(xs[1])
  var ys = List<f64>{}
  ys.append(4)
  ys[0] += 1
  println(ys[0])
  let zs = [1, 2.5]
  println(zs[0] + zs[1])
  println(sum([1, 2, 3]))
  let c = true
  let y: f64 = if c { 1 } else { 2.5 }
  let k: i64 = 3
  let w = switch k { 2 => 0.5  else => 7 }
  println(y + w)
  let e: f64 = 7 / 2
  println(e)
  let o: f64? = 3
  println(o orelse 1)
  let s: Sh = Sh.circle(r: 2)
  switch s { circle(r) => println(r) }
}
PROG
sh_runs intflt '2|3|9|3.5|2|8|2|5|3.5|6|8|3|3|2|'
sh_same intflt
# a float constant is exact until it has a type (§6), as sema folds it for
# the C backend: `0.1 + 0.2` is the f64 nearest 0.3. Added here as two
# doubles it was 0.30000000000000004, so every `== 0.3` below was false and
# `1e300 * 1e10 / 1e10` overflowed to inf; `-0.5` and `-h` were E9001.
cat > $SCRATCH/f28_fconst.opo <<'PROG'
profile app
func main(ctx: Context) {
  let x: f64 = 0.1 + 0.2
  println(x == 0.3)
  let y = 0.1 + 0.2
  println(y == 0.3)
  var d: f64 = 0.3
  println(d == 0.1 + 0.2)
  println(0.1 + 0.2 == 0.3)
  let z = 1.0e300 * 1.0e10 / 1.0e10
  println(z)
  println(1.0 / 3.0 * 3.0 == 1.0)
  let e: f64 = 7 / 2 * 1.5
  println(e)
  let h = -0.5
  println(h)
  println(-h)
  let m = -(0.1 + 0.2)
  println(m == -0.3)
  println(0.1 * 3.0 == 0.3)
  println(d * (1.0 / 3.0))
  println(-0.0)
  println(2.5e-1 - 0.25 == 0.0)
  println(0.0 * -1.0)
  println(-1e-1300 * 2.0)
  println(1e-1200 * 1e1200)
}
PROG
sh_runs fconst 'true|true|true|true|1e+300|true|4.5|-0.5|0.5|true|true|0.1|-0|true|0|0|1|'
sh_same fconst
# each one is folded exactly, so one this cannot hold (an exponent past
# ±5000) is refused where it is, not computed in steps
printf 'profile app\nfunc main(ctx: Context) {\n  println(1e-6000 * 2.0)\n}\n' > $SCRATCH/f28_fcbig.opo
set +e
./build/opo run selfhost/codegen_arm.opo $SCRATCH/f28_fcbig.opo > $SCRATCH/f28_fcbig.s 2> $SCRATCH/f28_fcbig.err
fcbrc=$?
set -e
if [ "$fcbrc" != 0 ] && [ ! -s $SCRATCH/f28_fcbig.s ] && \
   grep -qF "f28_fcbig.opo:3:19: error[E9001]: self-hosted backend does not support a float constant with an exponent past ±5000 (each one is folded exactly here) yet" $SCRATCH/f28_fcbig.err; then
  printf "  ok    self-hosted: a float constant it cannot fold is E9001 at the constant\n"
else
  printf "  FAIL  self-hosted 1e-6000 * 2.0: rc %s, %s\n" "$fcbrc" "$(tr '\n' ' ' < $SCRATCH/f28_fcbig.err)"; status=1
fi
# format(): a `%` in the text is itself. It was copied into snprintf's format
# as is, so `format("{}% done", n)` printed 7-2138062416one and "%d %s" read
# arguments that were never passed (the compiler's own "shift count %lld"
# message, made with format(), crashed a self-compiled compiler)
cat > $SCRATCH/f28_pct.opo <<'PROG'
profile app
func main(ctx: Context) {
  let n = 7
  println(format("{}% done, 100%", n))
  println(format("%d %s %lld {}", n))
  let s = "x"
  println(format("50% of {}", s))
}
PROG
sh_runs pct '7% done, 100%|%d %s %lld 7|50% of x|'
sh_same pct

echo
echo "== §10: a defer or errdefer in a loop is E0074 (run, native, obj, check, self-hosted) =="
# A defer is registered once and runs at function exit, so in a loop it ran
# once, after the last turn, however many turns there were. For now that is a
# compile error at any depth of a loop's body (in an if, a switch arm, under
# `loop`); a lambda written in the loop is a body of its own, and a function
# the loop calls may defer as it likes.
cat > $SCRATCH/opo_dloop.opo <<'PROG'
profile app
func main(ctx: Context) throws {
  var i = 0
  while i < 3 {
    defer println("w")
    i += 1
  }
  for j in 0..<2 {
    if j > 0 { errdefer { println("e") } }
  }
  loop {
    switch i {
      3 => { defer println("s") }
      else => {}
    }
    break
  }
}
PROG
dlmsg='inside a loop runs once, at function exit, not once per iteration; move the loop body into a function (§10)'
for b in run native obj check; do
  dlrc=0; ./build/opo $b $SCRATCH/opo_dloop.opo > $SCRATCH/dloop_$b.txt 2>&1 || dlrc=$?
  if [ "$dlrc" -ne 0 ] && \
     grep -qF "opo_dloop.opo:5:5: error[E0074]: \`defer\` $dlmsg" $SCRATCH/dloop_$b.txt && \
     grep -qF "opo_dloop.opo:9:16: error[E0074]: \`errdefer\` $dlmsg" $SCRATCH/dloop_$b.txt && \
     grep -qF "opo_dloop.opo:13:14: error[E0074]: \`defer\` $dlmsg" $SCRATCH/dloop_$b.txt && \
     [ "$(grep -c 'error\[' $SCRATCH/dloop_$b.txt)" = "3" ]; then
    printf "  ok    opo %s: a defer in a while, an errdefer in an if in a for, a defer in a switch arm in a loop are E0074\n" "$b"
  else
    printf "  FAIL  opo %s on a defer in a loop: rc %s, %s\n" "$b" "$dlrc" "$(tr '\n' ' ' < $SCRATCH/dloop_$b.txt)"; status=1
  fi
done
cat > $SCRATCH/opo_dloopok.opo <<'PROG'
profile app
func turn(k: i64) {
  defer println(format("turn {} done", k))
  println(format("turn {}", k))
}
func main(ctx: Context) {
  defer println("end")
  for k in 0..<2 { turn(k) }
  defer { var i = 0
    while i < 2 { println(i)  i += 1 } }
}
PROG
printf 'profile app\nfunc main(ctx: Context) {\n  for k in 0..<2 {\n    let f = () => { defer println(k) }\n  }\n}\n' > $SCRATCH/opo_dlooplam.opo
dlok=1
for b in run native obj; do
  dlo=$(./build/opo $b $SCRATCH/opo_dloopok.opo 2>&1 | tr '\n' '|') || true
  [ "$dlo" = "turn 0|turn 0 done|turn 1|turn 1 done|0|1|end|" ] || { dlok=0; printf "  FAIL  opo %s, a defer in a called function: %s\n" "$b" "$dlo"; }
done
if ! ./build/opo check $SCRATCH/opo_dlooplam.opo > $SCRATCH/dlooplam.txt 2>&1; then
  dlok=0; printf "  FAIL  a defer in a lambda in a loop: %s\n" "$(tr '\n' ' ' < $SCRATCH/dlooplam.txt)"
fi
if [ "$dlok" = "1" ]; then
  printf "  ok    a defer in a function a loop calls runs each turn, a loop in a defer is fine, a lambda's defer is its own\n"
else
  status=1
fi
sh_sema dlwhile E0074 6:5 '`defer` inside a loop runs once, at function exit, not once per iteration; move the loop body into a function (§10)' 'func main(ctx: Context) {
  var i = 0
  while i < 3 {
    i += 1
    defer println("w")
  }
}'
sh_sema dlfor E0074 4:16 '`errdefer` inside a loop runs once, at function exit, not once per iteration; move the loop body into a function (§10)' 'func main(ctx: Context) throws {
  for j in 0..<2 {
    if j > 0 { errdefer { println("e") } }
  }
}'
sh_sema dlloop E0074 4:5 '`defer` inside a loop runs once, at function exit, not once per iteration; move the loop body into a function (§10)' 'func main(ctx: Context) {
  loop {
    defer println("l")
    break
  }
}'

echo
echo "== §6: a float constant that meets an f32 is an f32 (run, native, obj, elf, check, self-hosted) =="
# With `let f: f32 = 0.1`, `f == 0.1` was false and `f > 0.1` true in every
# backend: the literal was compared as an f64 and `f` widened to meet it, as C
# does (clang warned "comparison is always false"). §6 now gives an untyped
# float constant the f32 type it meets, rounded to nearest, as Go does and as
# an integer constant takes a sized integer's: in a comparison, an arithmetic
# operation, a compound assignment, a switch pattern, an argument and a
# return. Before, this program printed
# false|true|true|true|false|0.01|false|other|other|true|0.1|false|false|true|true|
# f64 is untouched (the last two lines), and `f * 0.1` is an f32 product.
cat > $SCRATCH/opo_f32c.opo <<'PROG'
profile app
func takesF32(x: f32) -> f32 { return x }
func tenth() -> f32 { return 0.1 }
func main(ctx: Context) {
  let f: f32 = 0.1
  println(f == 0.1)
  println(f > 0.1)
  println(0.1 < f)
  println(f != 0.1)
  println(f * 0.1 == 0.010000001)
  println(f * 0.1)
  var g: f32 = 1.0
  g += 0.1
  println(g == 1.1)
  println(switch f { 0.1 => "tenth"  else => "other" })
  switch g {
    1.1 => println("one point one")
    else => println("other")
  }
  println(takesF32(0.1) == f)
  println(takesF32(0.1))
  println(tenth() == 0.1)
  let a: f32 = 0.1
  let b: f32 = 0.2
  println(a + b == 0.3)
  let d: f64 = 0.1
  println(d == 0.1)
  println(f64(f) > 0.1)
}
PROG
f32cwant="true|false|false|false|true|0.01|true|tenth|one point one|true|0.1|true|true|true|true|"
for b in run native obj; do
  f32cgot=$(./build/opo $b $SCRATCH/opo_f32c.opo 2>&1 | tr '\n' '|') || true
  if [ "$f32cgot" = "$f32cwant" ]; then
    printf "  ok    opo %s: f32 == 0.1 holds, > 0.1 does not; * 0.1, += 0.1, switch patterns, an argument and a return are f32\n" "$b"
  else
    printf "  FAIL  opo %s on f32 constants: got '%s'\n" "$b" "$f32cgot"; status=1
  fi
done
# in a generic body instantiated at f32, and in a generic struct's method:
# sema checks those per binding on a copy and cannot rewrite them, so each
# backend converts a bare literal that meets an f32 itself (a switch pattern
# too). Before, the f32 lines printed false and `classify` 3, 3.
cat > $SCRATCH/opo_f32g.opo <<'PROG'
profile app
func tenthOf<T>(a: T) -> bool { return a == 0.1 }
func bump<T>(a: T) -> T {
  var b = a
  b += 0.1
  return b
}
func scale<T>(a: T) -> T { return 0.1 * a }
func classify<T>(x: T) -> i64 { return switch x { 0.1 => 1  0.2..=0.3 => 2  else => 3 } }
struct Box<T> {
  v: T
  func isTenth(self) -> bool { return self.v == -0.1 }
}
func main(ctx: Context) {
  let f: f32 = 0.1
  println(tenthOf(f))
  println(bump(f) == 0.2)
  println(scale(f) == f * 0.1)
  println(classify(f))
  println(classify(f + 0.2))
  let b = Box<f32>{ v: -0.1 }
  println(b.isTenth())
  let d: f64 = 0.1
  println(tenthOf(d))
  println(bump(d) == 0.2)
}
PROG
for b in run native obj; do
  f32ggot=$(./build/opo $b $SCRATCH/opo_f32g.opo 2>&1 | tr '\n' '|') || true
  if [ "$f32ggot" = "true|true|true|1|2|true|true|true|" ]; then
    printf "  ok    opo %s: a float literal meets an f32 in a generic instance and a generic struct's method\n" "$b"
  else
    printf "  FAIL  opo %s, f32 constants in generics: got '%s'\n" "$b" "$f32ggot"; status=1
  fi
done
# an expression-bodied lambda and an optional f32 (C; natively both are E9001)
printf 'profile app\nfunc main(ctx: Context) {\n  let f: f32 = 0.1\n  let near = (x: f32) => x == 0.1\n  println(near(f))\n  let o: f32? = 0.1\n  println(o == 0.1)\n}\n' > $SCRATCH/opo_f32l.opo
f32lgot=$(./build/opo run $SCRATCH/opo_f32l.opo 2>&1 | tr '\n' '|') || true
if [ "$f32lgot" = "true|true|" ]; then
  printf "  ok    opo run: (x: f32) => x == 0.1 and an f32? == 0.1 compare as f32s\n"
else
  printf "  FAIL  f32 constants in a lambda / optional: got '%s'\n" "$f32lgot"; status=1
fi
# the same rule on bare metal: opo elf, booted under QEMU
cat > $SCRATCH/opo_f32e.opo <<'PROG'
profile core
func main() {
  let f: f32 = 0.1
  println(f == 0.1)
  println(f > 0.1)
  println(f * 0.1 == 0.010000001)
  var g: f32 = 1.0
  g += 0.1
  println(g == 1.1)
  println(switch f { 0.1 => 1  else => 2 })
}
PROG
if ./build/opo elf $SCRATCH/opo_f32e.opo -o $SCRATCH/opo_f32e.elf >/dev/null 2>&1; then
  if command -v qemu-system-aarch64 >/dev/null 2>&1; then
    qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel $SCRATCH/opo_f32e.elf >$SCRATCH/opo_f32e_q.txt 2>&1 &
    f32epid=$!
    sleep 3
    kill "$f32epid" >/dev/null 2>&1; wait "$f32epid" 2>/dev/null
    f32egot=$(grep -v '^qemu-system-aarch64: ' $SCRATCH/opo_f32e_q.txt | tr '\n' '|') || true
    if [ "$f32egot" = "true|false|true|true|1|" ]; then
      printf "  ok    opo elf on QEMU: an f32 meets 0.1 as an f32 (==, >, *, +=, a switch pattern)\n"
    else
      printf "  FAIL  opo elf f32 constants on QEMU printed: %s\n" "$f32egot"; status=1
    fi
  else
    printf "  skip  QEMU not installed — bare-metal f32 constants not booted\n"
  fi
else
  printf "  FAIL  opo elf rejected the f32 constant program\n"; status=1
fi
# a constant past the largest f32 is E0044 wherever it meets one
printf 'profile app\nfunc main(ctx: Context) {\n  let f: f32 = 0.1\n  var g: f32 = 1.0\n  g += 1e40\n  println(f == 1e40)\n  println(switch f { 1e40 => 1  else => 2 })\n}\n' > $SCRATCH/opo_f32big.opo
f32bm='error[E0044]: this constant does not fit in `f32` (its largest finite value is 3.40282347e+38)'
./build/opo check $SCRATCH/opo_f32big.opo > $SCRATCH/f32big.txt 2>&1 || true
if grep -qF "opo_f32big.opo:5:8: $f32bm" $SCRATCH/f32big.txt && grep -qF "opo_f32big.opo:6:16: $f32bm" $SCRATCH/f32big.txt &&
   grep -qF "opo_f32big.opo:7:22: $f32bm" $SCRATCH/f32big.txt; then
  printf "  ok    1e40 meeting an f32 in +=, == and a switch pattern is E0044\n"
else
  printf "  FAIL  f32 overflow: %s\n" "$(tr '\n' ' ' < $SCRATCH/f32big.txt)"; status=1
fi
# The self-hosted backend holds an f32 as the f64 of the same value and rounds
# each f32 result to single precision, and a float constant that meets an f32
# is folded exactly and rounded once, to the nearest f32: the program above
# answers there as in C, its switches' float patterns too. It was E9001 at
# each constant, and before that `a + b == 0.3` printed false.
# examples/geometry.opo runs again.
cp $SCRATCH/opo_f32c.opo $SCRATCH/opo_f32c_sh.opo
set +e
./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_f32c_sh.opo > $SCRATCH/opo_f32c_sh.s 2> $SCRATCH/opo_f32c_sh.err
shf32rc=$?
set -e
clang $SCRATCH/opo_f32c_sh.s -o $SCRATCH/opo_f32c_sh 2>/dev/null || true
shf32got=$($SCRATCH/opo_f32c_sh 2>&1 | tr '\n' '|') || true
if [ "$shf32rc" = "0" ] && [ "$shf32got" = "$f32cwant" ]; then
  printf "  ok    self-hosted: f32 == 0.1 holds, > 0.1 does not; * 0.1, += 0.1, switch patterns, an argument, a return and a + b == 0.3 are f32\n"
else
  printf "  FAIL  self-hosted f32 constants: rc %s, got '%s' (%s)\n" "$shf32rc" "$shf32got" \
    "$(head -3 $SCRATCH/opo_f32c_sh.err | tr '\n' ' ')"; status=1
fi
if command -v clang >/dev/null 2>&1; then
  printf 'profile app\nfunc takesF32(x: f32) -> f32 { return x }\nfunc main(ctx: Context) {\n  let f: f32 = 0.1\n  println(takesF32(0.1))\n  println(takesF32(0.1) == f)\n  println(takesF32(f))\n}\n' > $SCRATCH/opo_f32rt.opo
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_f32rt.opo > $SCRATCH/opo_f32rt.s 2>/dev/null || true
  clang $SCRATCH/opo_f32rt.s -o $SCRATCH/opo_f32rt_bin 2>/dev/null || true
  f32rtsh=$($SCRATCH/opo_f32rt_bin 2>&1 | tr '\n' '|') || true
  f32rtc=$(./build/opo run $SCRATCH/opo_f32rt.opo 2>&1 | tr '\n' '|') || true
  if [ "$f32rtsh" = "0.1|true|0.1|" ] && [ "$f32rtc" = "$f32rtsh" ]; then
    printf "  ok    self-hosted: takesF32(0.1) round-trips and equals an f32 0.1, as in C\n"
  else
    printf "  FAIL  self-hosted takesF32(0.1): got '%s', C '%s'\n" "$f32rtsh" "$f32rtc"; status=1
  fi
fi
# f32 is single precision in the self-hosted backend: every f32 value is
# held as the f64 of the same value, each + - * / on f32s is rounded to an
# f32 (fcvt s, d then d, s), an integer converts with one rounding (scvtf s)
# and f32(x) of an f64 rounds. It computed in double precision: 1.0e20 * 1.0e20
# printed 1e+40, f64(one / three) * 3.0 was 1.0, and 16777216 + 1 16777217.
cat > $SCRATCH/f28_f32.opo <<'PROG'
profile app
func main(ctx: Context) {
  let t: f32 = 1.0e20
  println(t * t)
  let one: f32 = 1.0
  let three: f32 = 3.0
  let q: f32 = one / three
  println(q * three == one)
  println(f64(q) * 3.0 == 1.0)
  var g: f32 = 16777216
  g += 1
  println(g == 16777216)
  let big: i64 = 16777217
  println(f32(big) == 16777216)
  let d: f64 = 0.1
  println(f32(d) == 0.1)
  println(f64(f32(d)) == d)
  let h: f32 = -0.1
  println(-h == 0.1)
  let xs: [3]f32 = [0.1, 0.2, 0.3]
  println(xs[0] + xs[1] == xs[2])
  let s: f32 = 0.1 + 0.2
  println(s == 0.3)
  println(q)
}
PROG
sh_runs f32 'inf|true|false|true|true|true|false|true|true|true|0.333333|'
sh_same f32
# `let q = one / three` over two f32s is an f32 too, so (1/3) * 3 rounds to
# 1 as an f32 product. (The C backend, and opo native and obj, declare that
# q a double — `double q = (one / three);` — and answer false: reported.)
printf 'profile app\nfunc main(ctx: Context) {\n  let one: f32 = 1.0\n  let three: f32 = 3.0\n  let q = one / three\n  println(q * three == one)\n  println(f64(q) * 3.0 == 1.0)\n}\n' > $SCRATCH/f28_f32q.opo
sh_runs f32q 'true|false|'
# a switch over a float compares as floats, each pattern a constant of the
# subject's type: an integer pattern (`1 =>`) and an integer range compared
# the float's bits with the integer, and missed; a float pattern was E9001.
# A NaN is in no range.
cat > $SCRATCH/f28_fsw.opo <<'PROG'
profile app
func classify(x: f64) -> i64 { return switch x { 0.1 => 1  0.2..=0.3 => 2  1..<2 => 5  else => 3 } }
func main(ctx: Context) {
  let f: f64 = 1.0
  switch f {
    1 => println("one")
    else => println("other")
  }
  let g: f32 = 2.0
  println(switch g { 0..=3 => "small"  else => "big" })
  println(classify(0.1))
  println(classify(0.25))
  println(classify(0.3))
  println(classify(0.30000000000000004))
  println(classify(1.5))
  println(classify(2.0))
  let z = 0.0
  println(classify(z / z))
  let h: f32 = 0.1
  println(switch h { 0.1 => "tenth"  else => "other" })
  println(switch h + 0.2 { 0.3 => "f32 0.3"  else => "other" })
}
PROG
sh_runs fsw 'one|small|1|2|2|3|5|3|3|tenth|f32 0.3|'
sh_same fsw
# a call through a lambda local has the lambda's float result type, and its
# arguments take the lambda's parameter types. Neither was typed: `sq(1.5)`
# printed 4612248968380809216 (2.25's bits, as an integer), `sq(2.0) + 1.0`
# 4.61619e+18, and `sq(3)` passed 3's integer bits.
cat > $SCRATCH/f28_lam.opo <<'PROG'
profile app
func main(ctx: Context) {
  let sq = (x: f64) => x * x
  let y: f64 = sq(3.0)
  println(y)
  println(sq(1.5))
  println(sq(2.0) + 1.0)
  println(sq(3))
  let w = sq(2.0) * 2.0
  println(w)
  println(format("{}", sq(0.5)))
  let g = (x: f32) => x * 0.1
  let a: f32 = 3.0
  println(g(a) == a * 0.1)
  println(g(a))
  let n = (k: i64) => k + 1
  println(n(41))
}
PROG
sh_runs lam '9|2.25|5|9|8|0.25|true|0.3|42|'
sh_same lam
# a sweep against C's float: + - * / on 480 pairs of f32s (a third of them
# ties, which round to even), i64 to f32 conversions that an f64 on the way
# would round twice, and f64 to f32 at midpoints and a hair either side. A
# C program writes the opossum one, with C's answers in it.
cat > $SCRATCH/f28_f32gen.c <<'CGEN'
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
static uint64_t s = 88172645463325252ull;
static uint32_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (uint32_t)(s >> 11); }
static float mk(uint32_t sign, int e, uint32_t m) {   /* m: 23 fraction bits */
  uint32_t b = (sign << 31) | ((uint32_t)(e + 127) << 23) | (m & 0x7fffff);
  float f; memcpy(&f, &b, 4); return f;
}
static float rf(void) { return mk(rnd() & 1, (int)(rnd() % 41) - 20, rnd()); }
int main(void) {
  int n = 0;
  printf("profile app\nfunc check(k: i64, ok: bool) { if !ok { println(k) } }\n");
  printf("func main(ctx: Context) {\n  var a: f32 = 0\n  var b: f32 = 0\n  var n: i64 = 0\n  var d: f64 = 0\n");
  for (int i = 0; i < 480; i++) {
    int op = i % 4, kind = (i / 4) % 3;
    float a = rf(), b = rf();
    if (kind == 1 && op < 2) {          /* a +- half an ulp (or 3 halves): a tie */
      int e = (int)(rnd() % 41) - 20;
      a = mk(rnd() & 1, e, rnd());
      b = mk(rnd() & 1, e - 24, 0);
      if (rnd() & 1) b = b * 3.0f;
    } else if (kind == 1 && op == 2) {  /* m * 1.5 with 3m of 25 bits: a tie */
      uint32_t m = (1u << 23) + rnd() % ((1u << 24) * 2 / 3 - (1u << 23));
      m |= 1;
      a = mk(rnd() & 1, (int)(rnd() % 21) - 10, m);
      b = mk(rnd() & 1, (int)(rnd() % 21) - 10, 1u << 22);
    }
    float r = op == 0 ? a + b : op == 1 ? a - b : op == 2 ? a * b : a / b;
    printf("  a = %.9g\n  b = %.9g\n  check(%d, a %c b == %.9g)\n", a, b, n, "+-*/"[op], r);
    n++;
  }
  int64_t ints[] = { 16777217, 9007199791611905LL, -9007199791611905LL, 9007199254740993LL,
                     4611686293305294849LL, 123456789, -2147483647, 9223372036854775807LL };
  for (int i = 0; i < 8; i++) {
    printf("  n = %lld\n  check(%d, f32(n) == %.9g)\n", (long long)ints[i], n, (float)ints[i]);
    n++;
  }
  for (int i = 0; i < 40; i++) {
    float lo = mk(rnd() & 1, (int)(rnd() % 41) - 20, rnd());
    float hi = nextafterf(lo, lo > 0 ? 1e30f : -1e30f);
    double mid = ((double)lo + (double)hi) / 2;
    double d = i % 3 == 0 ? mid : i % 3 == 1 ? nextafter(mid, 1e300) : nextafter(mid, -1e300);
    printf("  d = %.17g\n  check(%d, f32(d) == %.9g)\n", d, n, (float)d);
    n++;
  }
  printf("  println(%d)\n}\n", n);
  return 0;
}
CGEN
if command -v clang >/dev/null 2>&1 && clang $SCRATCH/f28_f32gen.c -o $SCRATCH/f28_f32gen -lm 2>/dev/null; then
  $SCRATCH/f28_f32gen > $SCRATCH/f28_f32sw.opo
  sh_runs f32sw '528|'
  sh_same f32sw
else
  printf "  --    skipped the f32 sweep (no clang)\n"
fi
# the instructions f32 adds (fcvt both ways, scvtf/ucvtf to an S register)
# assemble to clang's words in a whole program, which then answers right
cat > $SCRATCH/opo_shf32.opo <<'SHF32EOF'
profile core
func half(x: f32) -> f32 { return x / 2.0 }
func main() {
  let n: i64 = 16777217
  let u: u64 = 4000000001
  let d: f64 = 0.1
  if half(f32(n)) * 2.0 == 16777216 { println("i64 to f32 ok") }
  if f32(u) == 4000000000 { println("u64 to f32 ok") }
  if f32(d) == 0.1 { println("f64 to f32 ok") }
}
SHF32EOF
if command -v clang >/dev/null 2>&1 && command -v otool >/dev/null 2>&1; then
  rm -f $SCRATCH/opo_shf32.bin
  ./build/opo run selfhost/codegen_arm.opo $SCRATCH/opo_shf32.opo > $SCRATCH/opo_shf32.s 2>/dev/null || true
  ./build/opo run selfhost/assembler.opo $SCRATCH/opo_shf32.s $SCRATCH/opo_shf32.bin >/dev/null 2>&1 || true
  clang -c $SCRATCH/opo_shf32.s -o $SCRATCH/opo_shf32.o 2>/dev/null || true
  od -An -tx4 -v $SCRATCH/opo_shf32.bin 2>/dev/null | tr -s ' ' '\n' | grep -v '^$' > $SCRATCH/opo_shf32_ours.txt || true
  otool -s __TEXT __text $SCRATCH/opo_shf32.o 2>/dev/null | tail -n +3 | awk '{for(i=2;i<=NF;i++) print $i}' > $SCRATCH/opo_shf32_clang.txt
  clang $SCRATCH/opo_shf32.s -o $SCRATCH/opo_shf32_run 2>/dev/null || true
  shf32out=$($SCRATCH/opo_shf32_run 2>&1 | tr '\n' '|') || true
  if grep -q 'fcvt	s0, d0' $SCRATCH/opo_shf32.s && grep -q 'fcvt	d0, s0' $SCRATCH/opo_shf32.s && \
     grep -q 'scvtf	s0, x0' $SCRATCH/opo_shf32.s && grep -q 'ucvtf	s0, x0' $SCRATCH/opo_shf32.s && \
     [ -s $SCRATCH/opo_shf32_ours.txt ] && diff -q $SCRATCH/opo_shf32_ours.txt $SCRATCH/opo_shf32_clang.txt >/dev/null 2>&1 && \
     [ "$shf32out" = "i64 to f32 ok|u64 to f32 ok|f64 to f32 ok|" ]; then
    printf "  ok    our assembler matches clang on fcvt s/d and scvtf/ucvtf s in a whole f32 program (%s words), which answers right\n" \
           "$(wc -l < $SCRATCH/opo_shf32_ours.txt | tr -d ' ')"
  else
    printf "  FAIL  f32 program: assembler.opo %s, output '%s'\n" \
           "$([ -s $SCRATCH/opo_shf32.bin ] && echo 'differs from clang' || echo 'refused it')" "$shf32out"; status=1
  fi
else
  printf "  --    skipped the f32 byte comparison (no clang/otool)\n"
fi

echo
if [ "$status" -eq 0 ]; then
  echo "all good ✅"
else
  echo "some examples failed ❌"
fi
exit $status
