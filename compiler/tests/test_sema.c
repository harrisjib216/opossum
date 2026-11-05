/* Unit tests for semantic analysis. Built and run by tests/run.sh. */
#include <stdio.h>
#include <string.h>

#include "../src/diag.h"
#include "../src/parser.h"
#include "../src/sema.h"

static int failures = 0;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      printf("  FAIL: %s\n", msg);                                             \
      failures++;                                                              \
    }                                                                          \
  } while (0)

/* Analyze `src`; assert it produces error `code` (or none if code == 0). */
static void expect(const char *label, const char *src, int code) {
  ParseResult r = parse("t", src);
  Diagnostics d;
  diag_init(&d, "t");
  sema_analyze("t", r.root, &d);

  if (code == 0) {
    if (d.error_count != 0) {
      printf("  FAIL: %s — expected clean, got %d error(s)\n", label,
             d.error_count);
      failures++;
    }
  } else {
    if (!diag_has_code(&d, code)) {
      printf("  FAIL: %s — expected error code %d, not found\n", label, code);
      failures++;
    }
  }
  diag_free(&d);
  node_free(r.root);
}

/* `n` copies of printf(fmt, i) appended to `buf` (at most `cap` bytes) */
static void gen_n(char *buf, size_t cap, int n, const char *fmt) {
  size_t len = strlen(buf);
  for (int i = 0; i < n && len < cap; i++)
    len += (size_t)snprintf(buf + len, cap - len, fmt, i, i);
}

/* Sema's tables were fixed: a struct's first 48 fields, 256 methods, 128
 * structs, 256 functions; whatever came after had no type, so its mixes
 * passed (and a struct literal of more than 256 fields went unchecked). */
static void wide_tables(void) {
  static char src[200000];
  src[0] = 0;
  strcat(src, "struct S {\n");
  gen_n(src, sizeof src, 60, " f%d: i64\n");
  strcat(src, " last: i32\n}\nfunc f(s: S, b: i64) -> i64 { return s.last + b }\n");
  expect("a 61st field is typed", src, SEMA_E_NUM_MIX);

  src[0] = 0;
  strcat(src, "struct M {\n x: i64\n");
  gen_n(src, sizeof src, 300, " func m%d(self) -> i64 { return %d }\n");
  strcat(src, " func last(self) -> i32 { return 1 }\n}\n"
              "func f(m: M, b: i64) -> i64 { return m.last() + b }\n");
  expect("a 301st method is typed", src, SEMA_E_NUM_MIX);

  src[0] = 0;
  gen_n(src, sizeof src, 200, "struct T%d { v%d: i64 }\n");
  strcat(src, "struct Last { v: i32 }\nfunc f(l: Last, b: i64) -> i64 { return l.v + b }\n");
  expect("a 201st struct is typed", src, SEMA_E_NUM_MIX);

  src[0] = 0;
  gen_n(src, sizeof src, 300, "func fn%d() -> i64 { return %d }\n");
  strcat(src, "func last() -> i32 { return 1 }\nfunc f(b: i64) -> i64 { return last() + b }\n");
  expect("a 301st function is typed", src, SEMA_E_NUM_MIX);

  src[0] = 0;
  strcat(src, "struct L {\n");
  gen_n(src, sizeof src, 300, " f%d: i64\n");
  strcat(src, "}\nfunc f() -> L { return L{ f0: 1, nope: 2 } }\n");
  expect("a 300-field struct's literal is checked", src, SEMA_E_NO_FIELD);
}

int main(void) {
  wide_tables();
  /* immutable assignment */
  expect("assign to let", "func f() { let x = 1\n x = 2 }", SEMA_E_IMMUTABLE);
  expect("assign to var ok", "func f() { var x = 1\n x = 2 }", 0);
  expect("assign to param", "func f(x: i32) { x = 2 }", SEMA_E_IMMUTABLE);

  /* mutation rules (§3 let, §7 params, §9 `self: *T` needs a `var`) */
#define MUT_C                                                                  \
  "struct C {\n"                                                               \
  "  n: i64\n"                                                                 \
  "  func inc(self: *C) { self.n = self.n + 1 }\n"                             \
  "  func get(self) -> i64 { return self.n }\n"                                \
  "}\n"                                                                        \
  "struct G { c: C }\n"
  expect("mutating method on a let", MUT_C "func f() { let c = C{ n: 1 }\n c.inc() }",
         SEMA_E_MUT_RECV);
  expect("mutating method on a var ok", MUT_C "func f() { var c = C{ n: 1 }\n c.inc() }", 0);
  expect("mutating method on a field path rooted at a let",
         MUT_C "func f() { let g = G{ c: C{ n: 1 } }\n g.c.inc() }", SEMA_E_MUT_RECV);
  expect("mutating method on a value parameter", MUT_C "func f(c: C) { c.inc() }",
         SEMA_E_MUT_RECV);
  expect("mutating method through a *T parameter ok", MUT_C "func f(p: *C) { p.inc() }", 0);
  expect("mutating method through a *const parameter",
         MUT_C "func f(p: *const C) { p.inc() }", SEMA_E_MUT_RECV);
  expect("read-only method on a let ok",
         MUT_C "func f() { let c = C{ n: 1 }\n println(c.get()) }", 0);
  expect("self: *T may call another mutating method on self",
         "struct C {\n"
         "  n: i64\n"
         "  func inc(self: *C) { self.n = self.n + 1 }\n"
         "  func twice(self: *C) { self.inc()\n self.inc() }\n"
         "}\n",
         0);
  expect("a value receiver may not call a mutating method",
         "struct C {\n"
         "  n: i64\n"
         "  func inc(self: *C) { self.n = self.n + 1 }\n"
         "  func twice(self) { self.inc() }\n"
         "}\n",
         SEMA_E_MUT_RECV);
  expect("a value receiver may not write a field",
         "struct C { n: i64\n func zero(self) { self.n = 0 } }\n", SEMA_E_IMMUTABLE);
  expect("assign to a field of a let", MUT_C "func f() { let c = C{ n: 1 }\n c.n = 2 }",
         SEMA_E_IMMUTABLE);
  expect("compound-assign to a field of a let",
         MUT_C "func f() { let c = C{ n: 1 }\n c.n += 2 }", SEMA_E_IMMUTABLE);
  expect("assign to a field of a var ok", MUT_C "func f() { var c = C{ n: 1 }\n c.n = 2 }", 0);
  expect("assign to a field of a value parameter", MUT_C "func f(c: C) { c.n = 2 }",
         SEMA_E_IMMUTABLE);
  expect("assign through a *T parameter ok", MUT_C "func f(p: *C) { p.n = 2 }", 0);
  expect("assign through a *const parameter", MUT_C "func f(p: *const C) { p.n = 2 }",
         SEMA_E_IMMUTABLE);
  expect("assign to an element of a let array",
         "func f() { let a: [3]i64 = [1, 2, 3]\n a[0] = 9 }", SEMA_E_IMMUTABLE);
  expect("assign to an element of a var array ok",
         "func f() { var a: [3]i64 = [1, 2, 3]\n a[0] = 9 }", 0);
  expect("assign through a []const parameter", "func f(s: []const i64) { s[0] = 9 }",
         SEMA_E_IMMUTABLE);
  expect("assign through a []T parameter ok", "func f(s: []i64) { s[0] = 9 }", 0);
  expect("&let handed to a *T parameter",
         MUT_C "func bump(p: *C) { p.n = p.n + 1 }\n"
               "func f() { let c = C{ n: 1 }\n bump(&c) }",
         SEMA_E_MUT_BORROW);
  expect("&var handed to a *T parameter ok",
         MUT_C "func bump(p: *C) { p.n = p.n + 1 }\n"
               "func f() { var c = C{ n: 1 }\n bump(&c) }",
         0);
  expect("&let handed to a *const T parameter ok",
         MUT_C "func peek(p: *const C) -> i64 { return p.n }\n"
               "func f() { let c = C{ n: 1 }\n println(peek(&c)) }",
         0);
  expect("&let bound to a *T binding",
         MUT_C "func f() { let c = C{ n: 1 }\n let p: *C = &c\n println(p.n) }",
         SEMA_E_MUT_BORROW);
  expect("an unresolved receiver stays quiet",
         "func f(io: Console) { io.println(1) }", 0);
#undef MUT_C

  /* loop control placement */
  expect("break outside loop", "func f() { break }", SEMA_E_LOOPCTL);
  expect("break inside loop ok", "func f() { loop { break } }", 0);
  expect("continue in for ok", "func f(xs: []i64) { for i in xs { continue } }", 0);

  /* a defer in a loop runs once, at function exit: an error for now (§10) */
  expect("defer in a while", "func f() { var i = 0\n while i < 3 { defer println(i)\n i += 1 } }",
         SEMA_E_DEFER_LOOP);
  expect("errdefer in a for", "func f() throws { for i in 0..<3 { errdefer println(i) } }",
         SEMA_E_DEFER_LOOP);
  expect("defer in an if in a loop", "func f(n: i64) { loop { if n > 0 { defer { println(n) } }\n break } }",
         SEMA_E_DEFER_LOOP);
  expect("defer outside the loop, and in a lambda in one, ok",
         "func f() { defer println(0)\n for i in 0..<3 { let g = () => { defer println(1) }\n"
         " g() } }",
         0);

  /* throws / try effects */
  expect("throw without throws", "func f() { throw error.X }", SEMA_E_THROW);
  expect("throw with throws ok", "func f() throws { throw error.X }", 0);
  expect("try without throws", "func f() { let x = try g() }", SEMA_E_TRY);
  expect("try with throws ok",
         "func g() throws -> i64 { return 1 }\nfunc f() throws { let x = try g() }", 0);
  expect("try inside test ok",
         "func g() throws -> i64 { return 1 }\ntest \"t\" { let x = try g() }", 0);

  /* return-value correctness */
  expect("value from void", "func f() { return 1 }", SEMA_E_RET_VALUE);
  expect("missing return value", "func f() -> i32 { return }", SEMA_E_RET_MISSING);
  expect("return value ok", "func f() -> i32 { return 1 }", 0);

  /* duplicate definitions */
  expect("dup top-level", "func a() {}\nfunc a() {}", SEMA_E_DUP);
  expect("dup param", "func f(x: i32, x: i32) {}", SEMA_E_DUP_PARAM);
  expect("shadowing ok", "func f() { let x = 1\n { let x = 2 } }", 0);

  /* slice 2: strict bool conditions (no truthiness) */
  expect("if non-bool", "func f(n: i32) { if n { } }", SEMA_E_NONBOOL_COND);
  expect("if bool ok", "func f(n: i32) { if n > 0 { } }", 0);
  expect("while non-bool", "func f(n: i32) { while n { } }", SEMA_E_NONBOOL_COND);
  expect("if bool param ok", "func f(ok: bool) { if ok { } }", 0);
  expect("logical operand non-bool",
         "func f(a: i32, b: bool) { if a && b { } }", SEMA_E_NONBOOL_OP);
  expect("bang non-bool", "func f(n: i32) { if !n { } }", SEMA_E_NONBOOL_OP);
  /* §17: assert and contract conditions are bools too; `result` is the value
   * an `ensures` clause's function returns, of its return type */
  expect("assert non-bool", "func f(n: i32) { assert(n) }", SEMA_E_NONBOOL_COND);
  expect("assert bool ok", "func f(n: i32) { assert(n > 0) }", 0);
  expect("requires non-bool", "func f(n: i32) -> i32\n requires n\n{ return n }",
         SEMA_E_NONBOOL_COND);
  expect("ensures non-bool", "func f(n: i32) -> i32\n ensures result + 1\n{ return n }",
         SEMA_E_NONBOOL_COND);
  expect("ensures result is the return type",
         "func f(n: i32) -> i32\n ensures result == n\n{ return n }", 0);
  expect("ensures result of another type",
         "func f(n: i32) -> i32\n ensures result == true\n{ return n }", SEMA_E_NUM_MIX);
  expect("result in a requires", "func f(n: i32) -> i32\n requires result > 0\n{ return n }",
         SEMA_E_RESULT);
  expect("result in a void function's ensures", "func f(n: i32)\n ensures result > 0\n{ }",
         SEMA_E_RESULT);
  expect("result outside an ensures is an ordinary name",
         "func f(n: i32) -> i32 { return result }", SEMA_E_UNKNOWN_FN);
  expect("ensures without result in a void function ok", "func f(n: i32)\n ensures n > 0\n{ }",
         0);
  expect("requires on an @extern function", "@extern func labs(n: i64) -> i64\n requires n > 0",
         SEMA_E_CONTRACT_NO_BODY);
  expect("ensures on a protocol requirement",
         "protocol P {\n func area(self) -> f64\n  ensures result >= 0.0\n}",
         SEMA_E_CONTRACT_NO_BODY);

  /* slice 2: no implicit numeric coercion */
  expect("mix i32 i64",
         "func f(a: i32, b: i64) { let c = a + b }", SEMA_E_NUM_MIX);
  expect("same type ok", "func f(a: i32, b: i32) { let c = a + b }", 0);
  expect("literal adapts", "func f(a: i32) { let c = a + 1 }", 0);
  expect("explicit conversion ok",
         "func f(a: i32, b: i64) { let c = i64(a) + b }", 0);

  /* slice 2: typed initializer / assignment mismatch */
  expect("init type mismatch", "func f() { let x: i32 = \"hi\" }", SEMA_E_ASSIGN_TYPE);
  expect("bool from int", "func f() { let x: bool = 1 }", SEMA_E_ASSIGN_TYPE);
  expect("init type ok", "func f() { let x: i32 = 5 }", 0);
  expect("float from int literal ok", "func f() { let x: f32 = 0 }", 0);
  expect("assign mismatch",
         "func f(s: string) { var x: i32 = 0\n x = s }", SEMA_E_ASSIGN_TYPE);

  /* slice 3: call arity checking against collected signatures */
  expect("too few args",
         "func add(a: i32, b: i32) -> i32 { return a + b }\n"
         "func f() { let r = add(1) }", SEMA_E_ARITY);
  expect("too many args",
         "func one(a: i32) -> i32 { return a }\n"
         "func f() { let r = one(1, 2) }", SEMA_E_ARITY);
  expect("exact args ok",
         "func add(a: i32, b: i32) -> i32 { return a + b }\n"
         "func f() { let r = add(1, 2) }", 0);
  expect("default param fewer args ok",
         "func add(a: i32, b: i32 = 5) -> i32 { return a + b }\n"
         "func f() { let r = add(1) }", 0);
  expect("forward call ok (signatures collected first)",
         "func f() { let r = g(1) }\n"
         "func g(a: i32) -> i32 { return a }", 0);

  /* slice 3: return types flow into later type checks */
  expect("return type into numeric mix",
         "func half(a: i32) -> i32 { return a / 2 }\n"
         "func f(b: i64) { let c = half(4) + b }", SEMA_E_NUM_MIX);
  expect("return type into typed init",
         "func mk() -> i32 { return 1 }\n"
         "func f() { let x: bool = mk() }", SEMA_E_ASSIGN_TYPE);
  expect("return type ok",
         "func mk() -> i32 { return 1 }\n"
         "func f() { let x: i32 = mk() }", 0);

  /* slice 3: struct field-access types flow through */
  expect("field type into numeric mix",
         "struct P { x: i32\n y: i64 }\n"
         "func f(p: P) { let c = p.x + p.y }", SEMA_E_NUM_MIX);
  expect("field type ok",
         "struct P { x: i32\n y: i32 }\n"
         "func f(p: P) { let c = p.x + p.y }", 0);

  /* F26: switch exhaustiveness */
  expect("enum switch expr missing a variant",
         "enum Color { red, green, blue }\n"
         "func f(c: Color) -> i32 { return switch c { Color.red => 1  Color.green => 2 } }",
         SEMA_E_NONEXHAUSTIVE);
  expect("enum switch bare patterns missing a variant",
         "enum Color { red, green, blue }\n"
         "func f(c: Color) -> i32 { return switch c { red => 1  green => 2 } }",
         SEMA_E_NONEXHAUSTIVE);
  expect("enum switch statement missing variants",
         "enum Color { red, green, blue }\n"
         "func f(c: Color) { switch c { Color.red => g() } }",
         SEMA_E_NONEXHAUSTIVE);
  expect("tagged switch payload arms missing a variant",
         "enum Shape { circle(f64)\n rect(f64, f64)\n point }\n"
         "func f(s: Shape) -> f64 { return switch s { circle(r) => r  rect(w, h) => w } }",
         SEMA_E_NONEXHAUSTIVE);
  expect("enum switch on a field missing a variant",
         "enum Kind { num, add }\nstruct N { kind: Kind }\n"
         "func f(n: N) -> i32 { return switch n.kind { Kind.num => 1 } }",
         SEMA_E_NONEXHAUSTIVE);
  expect("enum switch on self missing a variant",
         "enum Kind { num, add }\n"
         "extend Kind { func name(self) -> i32 { return switch self { num => 1 } } }",
         SEMA_E_NONEXHAUSTIVE);
  expect("unknown subject, qualified patterns name the enum",
         "enum Color { red, green, blue }\n"
         "func f() -> i32 { let c = Color.blue\n return switch c { Color.red => 1 } }",
         SEMA_E_NONEXHAUSTIVE);
  expect("enum switch multi-pattern arms cover all ok",
         "enum Color { red, green, blue }\n"
         "func f(c: Color) -> i32 { return switch c { Color.red => 1  Color.green, blue => 2 } }",
         0);
  expect("tagged switch covering every variant ok",
         "enum Shape { circle(f64)\n rect(f64, f64)\n point }\n"
         "func f(s: Shape) -> f64 { return switch s { circle(r) => r  Shape.rect(w, h) => w  point => 0.0 } }",
         0);
  expect("enum switch with else ok",
         "enum Color { red, green, blue }\n"
         "func f(c: Color) -> i32 { return switch c { Color.red => 1  else => 2 } }",
         0);
  expect("int switch expression without else",
         "func f(n: i64) -> i32 { return switch n { 1 => 1  2 => 2 } }",
         SEMA_E_NONEXHAUSTIVE);
  expect("string switch expression without else",
         "func f(s: string) -> i32 { return switch s { \"a\" => 1 } }",
         SEMA_E_NONEXHAUSTIVE);
  expect("int switch statement without else ok",
         "func g() {}\nfunc h() {}\nfunc f(n: i64) { switch n { 1 => g()  2 => h() } }", 0);
  expect("int switch expression with else ok",
         "func f(n: i64) -> i32 { return switch n { 1 => 1  else => 2 } }", 0);
  expect("bool switch expression with true and false ok",
         "func f(b: bool) -> i32 { return switch b { true => 1  false => 0 } }", 0);
  expect("enum sema cannot see stays quiet (backend traps instead)",
         "comp if true { enum Arch { arm, x86 } }\n"
         "func f(a: Arch) -> i32 { return switch a { Arch.arm => 1 } }", 0);
  expect("bare names no enum declares stay quiet",
         "func f(g: func() -> Thing) -> i32 { return switch g() { alpha => 1  beta => 2 } }", 0);
  expect("error-value switch expression without else",
         "func f() -> i32 { return switch g() { error.A => 1 } }",
         SEMA_E_NONEXHAUSTIVE);
  expect("bool switch expression missing false",
         "func f(b: bool) -> i32 { return switch b { true => 1 } }",
         SEMA_E_NONEXHAUSTIVE);

  /* a fuller valid program stays clean */
  expect("valid program",
         "pub struct Counter {\n"
         "  value: i32\n"
         "  pub func bump(self: *Counter, by: i32) { self.value += by }\n"
         "}\n"
         "func run(items: []i32) throws {\n"
         "  var c = Counter{ value: 0 }\n"
         "  for i in items { c.bump(i) }\n"
         "}\n",
         0);

  /* F26: struct literals name real fields, once; defaults are constant */
  expect("literal omits a defaulted field ok",
         "struct R { w: f64\n h: f64 = 2.0 }\n"
         "func f() { let r = R{ w: 3.0 } }", 0);
  expect("literal names an unknown field",
         "struct R { w: f64\n h: f64 = 2.0 }\n"
         "func f() { let r = R{ w: 3.0, hh: 1.0 } }", SEMA_E_NO_FIELD);
  expect("literal sets a field twice",
         "struct R { w: f64\n h: f64 = 2.0 }\n"
         "func f() { let r = R{ w: 3.0, w: 1.0 } }", SEMA_E_DUP_FIELD);
  expect("unknown field in a nested literal",
         "struct R { w: f64 }\nstruct F { r: R }\n"
         "func f() { let x = F{ r: R{ q: 1.0 } } }", SEMA_E_NO_FIELD);
  expect("too many positional values",
         "struct R { w: f64 }\nfunc f() { let r = R{ 1.0, 2.0 } }", SEMA_E_NO_FIELD);
  expect("positional after named",
         "struct R { w: f64\n h: f64 }\nfunc f() { let r = R{ h: 1.0, 2.0 } }",
         SEMA_E_FIELD_ORDER);
  expect("positional then named ok",
         "struct R { w: f64\n h: f64 }\nfunc f() { let r = R{ 1.0, h: 2.0 } }", 0);
  expect("constant defaults ok",
         "enum C { red, blue }\nconst K: i64 = 4\n"
         "struct P { x: i64 = 1 }\n"
         "struct R { a: i64 = K * 2 + 1\n b: C = C.blue\n c: f32 = f32(1)\n"
         " d: string = \"s\"\n e: bool = !false\n p: P = P{ x: 2 }\n"
         " l: List<i64> = List<i64>{}\n o: i64? = null }", 0);
  expect("call as a default",
         "func g() -> i64 { return 1 }\nstruct R { a: i64 = g() }", SEMA_E_FIELD_DEFAULT);
  expect("non-const top-level let as a default",
         "let k = 1\nstruct R { a: i64 = k }", SEMA_E_FIELD_DEFAULT);
  expect("default of the wrong type",
         "struct R { a: i64 = 2.5 }", SEMA_E_ASSIGN_TYPE);

  /* F29: §6's "no implicit numeric coercion" across call boundaries */
  expect("i64 argument to an i32 parameter",
         "func t(x: i32) {}\nfunc f(n: i64) { t(n) }", SEMA_E_ASSIGN_TYPE);
  expect("i32 argument to an i32 parameter ok",
         "func t(x: i32) {}\nfunc f(n: i32) { t(n)\n t(i32(1)) }", 0);
  expect("u8 argument to a byte parameter ok", "func t(x: byte) {}\nfunc f(n: u8) { t(n) }", 0);
  expect("i64 returned from -> i32", "func f(n: i64) -> i32 { return n }",
         SEMA_E_ASSIGN_TYPE);
  expect("i64 in a u8 field", "struct S { b: u8 }\nfunc f(n: i64) { let s = S{ b: n } }",
         SEMA_E_ASSIGN_TYPE);
  expect("i64 to a u8? parameter", "func t(x: u8?) {}\nfunc f(n: i64) { t(n) }",
         SEMA_E_ASSIGN_TYPE);
  expect("u8 or null to a u8? parameter ok",
         "func t(x: u8?) {}\nfunc f(n: u8) { t(n)\n t(null)\n t(5) }", 0);
  expect("struct of another name", "struct A { x: i64 }\nstruct B { x: i64 }\n"
         "func t(a: A) {}\nfunc f(b: B) { t(b) }", SEMA_E_ASSIGN_TYPE);
  expect("two types for one type variable",
         "func p<T>(a: T, b: T) {}\nfunc f(n: i64, k: i32) { p(n, k) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a literal adapts to the type variable ok",
         "func p<T>(a: T, b: T) {}\nfunc f(k: i32) { p(k, 1)\n p(1, k) }", 0);
  /* a type variable no argument decides is written by the caller (§13) */
  expect("a type variable only in the result, unbound",
         "func zero<T>() -> T { return 0 }\nfunc f() { let v: i64 = zero()\n println(v) }",
         SEMA_E_GENERIC_UNBOUND);
  expect("a type variable only in the result, written ok",
         "func zero<T>() -> T { return 0 }\nfunc f() { let v: i64 = zero<i64>()\n println(v) }", 0);
  expect("a type variable bound by a slice argument ok",
         "func second<T>(xs: []T) -> T { return xs[1] }\nfunc f(xs: []i64) { println(second(xs)) }",
         0);
  expect("a type variable unbound in a generic body is left to its specialization",
         "func zero<T>() -> T { return 0 }\nfunc g<T>(x: T) -> T { return zero() }", 0);
  expect("a generic body wrong for its instance",
         "func h<T>(x: T) -> i32 { return x }\nfunc f(n: i64) { h(n) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a generic body right for its instance ok",
         "func h<T>(x: T) -> i32 { return x }\nfunc f(n: i32) { h(n) }", 0);

  /* F34: every path of a function with a result returns one */
  expect("falls off the end", "func f(n: i64) -> i64 { if n > 0 { return 1 } }",
         SEMA_E_RET_MISSING);
  expect("if and else both return ok",
         "func f(n: i64) -> i64 { if n > 0 { return 1 } else { return 2 } }", 0);
  expect("a loop that never breaks ok", "func f(n: i64) -> i64 { loop { } }", 0);
  expect("a loop that breaks", "func f(n: i64) -> i64 { loop { break } }",
         SEMA_E_RET_MISSING);
  expect("a call to a never function ok",
         "func d() -> never { loop { } }\nfunc f(n: i64) -> i64 { d() }", 0);
  expect("a switch without else", "func f(n: i64) -> i64 { switch n { 1 => { return 1 } } }",
         SEMA_E_RET_MISSING);
  expect("an enum switch covering every case ok",
         "enum C { a, b }\nfunc f(c: C) -> i64 { switch c { C.a => { return 1 }\n"
         " C.b => { return 2 } } }", 0);
  expect("no body", "func f(n: i64) -> i64", SEMA_E_NO_BODY);
  expect("an @extern without a body ok", "@extern func f(n: i64) -> i64", 0);
  expect("a never function that returns", "func d() -> never { return }",
         SEMA_E_NEVER_RETURNS);
  expect("a never function that ends", "func d() -> never { }", SEMA_E_NEVER_RETURNS);

  /* F37: a top-level name a built-in type already has */
  expect("a function named byte", "func byte(b: i64) -> i64 { return b * 2 }",
         SEMA_E_BUILTIN_NAME);
  expect("a struct named i32", "struct i32 { x: i64 }", SEMA_E_BUILTIN_NAME);
  expect("a const named u8", "const u8 = 5", SEMA_E_BUILTIN_NAME);
  expect("a function named bytes ok", "func bytes(b: i64) -> i64 { return b }", 0);

  /* F31: an enum case's payload binds by its labels */
#define F31_SHAPE "enum Shape { rect(w: f64, h: f64), tri(f64, f64) }\n"
  expect("payload labels out of order ok",
         F31_SHAPE "func f() { let s = Shape.rect(h: 4.0, w: 3.0) }", 0);
  expect("a name that is no label", F31_SHAPE "func f() { let s = Shape.rect(w: 1.0, x: 2.0) }",
         SEMA_E_NO_PARAM);
  expect("a label given twice", F31_SHAPE "func f() { let s = Shape.rect(w: 1.0, w: 2.0) }",
         SEMA_E_DUP_ARG);
  expect("a payload left out", F31_SHAPE "func f() { let s = Shape.rect(w: 1.0) }",
         SEMA_E_ARITY);
  expect("a label on an unlabelled payload",
         F31_SHAPE "func f() { let s = Shape.tri(a: 1.0, b: 2.0) }", SEMA_E_NO_PARAM);

  /* a `let`/`var` holding an untyped constant takes the default type (§3) */
  expect("a literal-inferred let is an i64",
         "func t(x: i32) {}\nfunc f() { let n = 5000000000\n t(n) }", SEMA_E_ASSIGN_TYPE);
  expect("a literal-inferred let into an i32 binding",
         "func f() { let n = 5\n let y: i32 = n }", SEMA_E_ASSIGN_TYPE);
  expect("a literal-inferred var is an f64",
         "func f() { var x = 1.5\n let y: f32 = x }", SEMA_E_ASSIGN_TYPE);
  expect("an i32 assigned to a literal-inferred var",
         "func f(k: i32) { var x = 0\n x = k }", SEMA_E_ASSIGN_TYPE);
  expect("a literal-inferred var with an i64 ok",
         "func f(k: i64) { var x = 0\n x = k\n let y: i64 = x + 1 }", 0);
  expect("a local const adapts ok", "func t(x: i32) {}\nfunc f() { const K = 7\n t(K) }", 0);
  expect("a local const that does not fit",
         "func t(x: i32) {}\nfunc f() { const K = 5000000000\n t(K) }", SEMA_E_INT_RANGE);

  /* a top-level binding has its declared (or inferred) type where it is used */
  expect("a typed top-level var to an i32 parameter",
         "var g: i64 = 5\nfunc t(x: i32) {}\nfunc f() { t(g) }", SEMA_E_ASSIGN_TYPE);
  expect("a literal-inferred top-level let to an i32 parameter",
         "let g = 5\nfunc t(x: i32) {}\nfunc f() { t(g) }", SEMA_E_ASSIGN_TYPE);
  expect("a top-level initializer of another type", "var g: i32 = \"s\"",
         SEMA_E_ASSIGN_TYPE);
  expect("a top-level constant that does not fit", "var g: u8 = 300", SEMA_E_INT_RANGE);
  expect("a typed top-level var used at its type ok",
         "var g: i32 = 0\nfunc t(x: i32) {}\nfunc f(k: i32) { g = g + k\n t(g) }", 0);
  expect("a top-level const adapts ok", "const K = 7\nfunc t(x: i32) {}\nfunc f() { t(K) }", 0);

  /* `self` is typed, and a generic struct's methods are checked per instance */
#define BOX_T "struct Box<T> {\n v: T\n func get(self) -> i32 { return self.v }\n}\n"
  expect("a self field returned at a narrower type",
         "struct P {\n v: i64\n func get(self) -> i32 { return self.v }\n}", SEMA_E_ASSIGN_TYPE);
  expect("a self field through *self",
         "struct P {\n v: i64\n func get(self: *P) -> i32 { return self.v }\n}",
         SEMA_E_ASSIGN_TYPE);
  expect("a generic method wrong for its instance",
         BOX_T "func f(b: Box<i64>) { let x = b.get() }", SEMA_E_ASSIGN_TYPE);
  expect("a generic method right for its instance ok",
         BOX_T "func f(b: Box<i32>) { let x = b.get() }", 0);
  expect("a generic field read through its type arguments",
         BOX_T "func t(x: i32) {}\nfunc f(b: Box<i64>) { t(b.v) }", SEMA_E_ASSIGN_TYPE);
  expect("arithmetic on a generic field ok",
         BOX_T "func f(b: Box<i64>) -> i64 { return b.v + 1 }", 0);

  /* a lambda against the function type it is held as */
  expect("a lambda returning i64 held as func(i64) -> i32",
         "func f() { let g: func(i64) -> i32 = (x: i64) => x }", SEMA_E_ASSIGN_TYPE);
  expect("a lambda returning i32 held as func(i64) -> i32 ok",
         "func f() { let g: func(i64) -> i32 = (x: i64) => i32(x) }", 0);
  expect("a block lambda's return",
         "func f() { let g: func(i64) -> i32 = (x: i64) => { return x } }",
         SEMA_E_ASSIGN_TYPE);
  expect("a block lambda's return in a void function ok",
         "func f() { let g = (x: i64) => { return x } }", 0);
  expect("a block lambda that falls off its end",
         "func f() { let g: func(i64) -> i32 = (x: i64) => { let y = x } }",
         SEMA_E_RET_MISSING);
  expect("an untyped lambda parameter has the declared type",
         "func t(x: i32) {}\nfunc f() { let g: func(i64) -> i64 = (x) => { t(x)\n return x } }",
         SEMA_E_ASSIGN_TYPE);
  expect("a lambda argument", "func a(g: func(i64) -> i32) {}\nfunc f() { a((x: i64) => x) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a named function of another result type",
         "func id(x: i64) -> i64 { return x }\nfunc a(g: func(i64) -> i32) {}\nfunc f() { a(id) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a call through a function type has its result",
         "func t(x: i32) {}\nfunc f(g: func(i64) -> i64) { t(g(1)) }", SEMA_E_ASSIGN_TYPE);

  /* an element, a loop variable, an unwrap and other values that were untyped */
#define T32 "func t(x: i32) {}\n"
  expect("a range loop variable has its bounds' type",
         T32 "func f(a: i64, b: i64) { for i in a..<b { t(i) } }", SEMA_E_ASSIGN_TYPE);
  expect("a range of constants makes an i64 loop variable",
         T32 "func f() { for i in 0..<10 { t(i) } }", SEMA_E_ASSIGN_TYPE);
  expect("a range of i32 bounds makes an i32 loop variable ok",
         T32 "func f(n: i32) { for i in 0..<n { t(i) } }", 0);
  expect("a range whose constant does not fit the other bound",
         "func f(b: u8) { for i in b..<300 { } }", SEMA_E_INT_RANGE);
  expect("a u8 range may end one past 255 ok", "func f(b: u8) { for i in b..<256 { } }", 0);
  expect("opt orelse 0 is the payload type",
         T32 "func f(o: i64?) { t(o orelse 0) }", SEMA_E_ASSIGN_TYPE);
  expect("the default of orelse has the payload type",
         "func f(o: i32?, n: i64) { let x = o orelse n }", SEMA_E_ASSIGN_TYPE);
  expect("a constant default of orelse must fit",
         "func f(o: u8?) { let x = o orelse 300 }", SEMA_E_INT_RANGE);
  expect("an array element", T32 "func f(a: [2]i64) { t(a[0]) }", SEMA_E_ASSIGN_TYPE);
  expect("a slice element in a for loop",
         T32 "func f(s: []i64) { for v in s { t(v) } }", SEMA_E_ASSIGN_TYPE);
  expect("a List element", T32 "func f(l: List<i64>) { t(l[0]) }", SEMA_E_ASSIGN_TYPE);
  expect("a sub-slice keeps its element type",
         T32 "func f(a: [4]i64) { let s = a[1..<3]\n t(s[0]) }", SEMA_E_ASSIGN_TYPE);
  expect("a string's byte is a u8",
         "func t(x: i8) {}\nfunc f(s: string) { t(s[0]) }", SEMA_E_ASSIGN_TYPE);
  expect("a string's byte to a u8 ok",
         "func t(x: u8) {}\nfunc f(s: string) { t(s[0]) }", 0);
  expect("a pointee", T32 "func f(p: *i64) { t(*p) }", SEMA_E_ASSIGN_TYPE);
  expect("an if-let binding is the payload",
         T32 "func f(o: i64?) { if let v = o { t(v) } }", SEMA_E_ASSIGN_TYPE);
  expect("a payload binding of a switch arm",
         T32 "enum S { a(i64), b(i32) }\nfunc f(s: S) { switch s { a(v) => t(v)  b(w) => t(w) } }",
         SEMA_E_ASSIGN_TYPE);
  expect("a payload binding of the right type ok",
         T32 "enum S { a(i64), b(i32) }\nfunc f(s: S) { switch s { a(v) => t(i32(v))  b(w) => t(w) } }",
         0);
  expect("a generic function's result",
         T32 "func id<T>(x: T) -> T { return x }\nfunc f(n: i64) { t(id(n)) }",
         SEMA_E_ASSIGN_TYPE);
  expect("try f() is f's result",
         T32 "func g() throws -> i64 { return 1 }\nfunc f() throws { t(try g()) }",
         SEMA_E_ASSIGN_TYPE);
  expect("f() catch 0 is f's result",
         T32 "func g() throws -> i64 { return 1 }\nfunc f() { t(g() catch 0) }",
         SEMA_E_ASSIGN_TYPE);
  expect("an if expression", T32 "func f(c: bool, n: i64) { t(if c { n } else { n }) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a switch expression's arm",
         T32 "func f(k: i32, n: i64) { t(switch k { 1 => k  else => n }) }", SEMA_E_ASSIGN_TYPE);
  expect("a binding of arms of two types",
         "func f(k: i32, n: i64) { let x = switch k { 1 => k  else => n } }", SEMA_E_ASSIGN_TYPE);
  expect("a protocol method's result",
         T32 "protocol P { func v(self) -> i64 }\nfunc f(p: P) { t(p.v()) }", SEMA_E_ASSIGN_TYPE);
  expect("a static method's result",
         T32 "struct S { x: i64\n func mk() -> i64 { return 1 } }\nfunc f() { t(S.mk()) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a lambda's result", T32 "func f(n: i64) { let g = (x: i64) => x\n t(g(n)) }",
         SEMA_E_ASSIGN_TYPE);
  expect("an optional compared with a constant that does not fit",
         "func f(o: u8?) -> bool { return o == 300 }", SEMA_E_INT_RANGE);
  expect("an optional compared with its payload ok",
         "func f(o: i64?, n: i64) -> bool { return o == n }", 0);

  /* an error value is `error.bad`, not `E.bad` (§10) */
  expect("a case named through its error set",
         "error E { bad }\nfunc f() throws { throw E.bad }", SEMA_E_ERRSET_CASE);
  expect("error.bad ok", "error E { bad }\nfunc f() throws { throw error.bad }", 0);

  /* what a container holds and where a pointer points are one type */
  expect("an i64? for an i32?", "func t(x: i32?) {}\nfunc f(o: i64?) { t(o) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a []i64 for a []i32", "func t(x: []i32) {}\nfunc f(s: []i64) { t(s) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a [2]i64 for a []i32", "func t(x: []i32) {}\nfunc f(a: [2]i64) { t(a) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a [2]i64 for a []i64 ok", "func t(x: []i64) {}\nfunc f(a: [2]i64) { t(a) }", 0);
  expect("a *i64 for a *i32", "func t(x: *i32) {}\nfunc f() { var n: i64 = 1\n t(&n) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a pointer for an i32", "func t(x: i32) {}\nfunc f() { var n: i32 = 1\n t(&n) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a List<i64> for a List<i32>",
         "func t(x: List<i32>) {}\nfunc f(l: List<i64>) { t(l) }", SEMA_E_ASSIGN_TYPE);
  expect("a [2]i64 binding for a [2]i32",
         "func f(a: [2]i64) { let b: [2]i32 = a }", SEMA_E_ASSIGN_TYPE);
  expect("an i64? assigned to an i32?",
         "func f(o: i64?) { var p: i32? = null\n p = o }", SEMA_E_ASSIGN_TYPE);

  /* what goes into a collection has its element type */
  expect("an i64 appended to a List<i32>",
         "func f(n: i64) { var l = List<i32>{}\n l.append(n) }", SEMA_E_ASSIGN_TYPE);
  expect("an i64 sent on a Channel<i32>",
         "func f(n: i64) { let ch = Channel<i32>(buffer: 1)\n ch <- n }", SEMA_E_ASSIGN_TYPE);
  expect("an i32 appended to a List<i32> ok",
         "func f(n: i32) { var l = List<i32>{}\n l.append(n) }", 0);

  expect("s.toInt() is an i64",
         T32 "func f(s: string) { t(s.toInt() catch 0) }", SEMA_E_ASSIGN_TYPE);
  expect("s.indexOf() is an i64?",
         "func f(s: string) -> i64 { return s.indexOf(\"a\") orelse -1 }", 0);

  /* an untyped constant is exact until it gets a type (§6, F33) */
  expect("a let of a constant past i64", "func f() { let big = 18446744073709551615 }",
         SEMA_E_INT_RANGE);
  expect("u64(1 << 63) is exact ok", "func f() { let a = u64(1 << 63)\n let y: u64 = 4611686018427387904 * 2 }", 0);
  expect("a wide intermediate folds away ok", "func f() { let x: u8 = (1 << 100) >> 98 }", 0);
  expect("a constant division by zero", "func f() { let x = 10 / (5 - 5) }",
         SEMA_E_CONST_DIVZERO);
  expect("an f32 constant past its range", "func f() { let x: f32 = 1e39 }", SEMA_E_INT_RANGE);
  /* a float constant meeting an f32 is one (§6), in a pattern and `op=` too */
  expect("an f32 switch pattern past its range",
         "func f(x: f32) -> i64 { return switch x { 1e39 => 1  else => 2 } }", SEMA_E_INT_RANGE);
  expect("an f32 += past its range", "func f() { var x: f32 = 1\n x += 1e39 }", SEMA_E_INT_RANGE);
  expect("f32 constants in ==, *, +=, a pattern ok",
         "func f(x: f32) -> bool { var y = x * 0.1\n y += 0.2\n"
         " let k = switch y { 0.5 => 1  else => 2 }\n return x == 0.1 && k > 0 }", 0);
  expect("a typed float const divides as a float ok",
         "const S: f64 = 2\nfunc f() { let x: f64 = S / 4 }", 0);

  /* a shift count may have any integer type; the result is the left's (§6) */
  expect("a u8 shifted by an i64 count ok",
         "func f(a: u8, n: i64) -> u8 { return a << n }", 0);
  expect("a shift has the left's type", "func f(a: u8, n: i64) -> i64 { return a << n }",
         SEMA_E_ASSIGN_TYPE);
  expect("a float shifted", "func f(x: f64, n: i64) { let y = x << n }", SEMA_E_NUM_MIX);
  expect("a negative constant count", "func f(a: u8) { let y = a << -1 }", SEMA_E_INT_RANGE);

  /* a comp block's value is a constant, checked where it lands (F42) */
  expect("a comp block's 300 at a u8", "func f() { let x: u8 = comp { return 300 } }",
         SEMA_E_INT_RANGE);
  expect("a comp block's 200 at a u8 ok", "func f() { let x: u8 = comp { return 200 } }", 0);

  /* a length is an i64 (F39) */
  expect("an array's .len handed to an i8",
         "func t(x: i8) {}\nfunc f(a: [4]i64) { t(a.len) }", SEMA_E_ASSIGN_TYPE);
  expect("a string's .len handed to an i32", T32 "func f(s: string) { t(s.len) }",
         SEMA_E_ASSIGN_TYPE);
  expect("an i32 compared with a List's .len",
         "func f(l: List<i64>, i: i32) -> bool { return i < l.len }", SEMA_E_NUM_MIX);
  expect("a .len with an i64 and with a constant ok",
         "func f(s: []i64, i: i64) -> bool { return i < s.len && s.len > 0 }", 0);
  expect("a struct's own len field ok",
         "struct S { len: i8 }\nfunc t(x: i8) {}\nfunc f(s: S) { t(s.len) }", 0);

  /* an enumerate() index is an i64 (F40) */
  expect("an enumerate index handed to an i8",
         "func t(x: i8) {}\nfunc f(a: [4]i64) { for (i, v) in a.enumerate() { t(i) } }",
         SEMA_E_ASSIGN_TYPE);
  /* an enum value is its enum's type, not a number (F41) */
#define COLOR "enum Color { red, green, blue }\nenum Level { low, high }\n"
  expect("an enum case handed to an i64",
         COLOR "func t(x: i64) {}\nfunc f() { t(Color.blue) }", SEMA_E_ASSIGN_TYPE);
  expect("an enum case returned from -> i64",
         COLOR "func f() -> i64 { return Color.blue }", SEMA_E_ASSIGN_TYPE);
  expect("i64() of an enum case", COLOR "func f() { let n = i64(Color.blue) }",
         SEMA_E_ASSIGN_TYPE);
  expect("an enum value compared with an integer",
         COLOR "func f(c: Color) -> bool { return c == 1 }", SEMA_E_NUM_MIX);
  expect("cases of two enums compared",
         COLOR "func f(c: Color) -> bool { return c == Level.low }", SEMA_E_NUM_MIX);
  expect("an integer pattern of an enum switch",
         COLOR "func f(c: Color) -> i64 { return switch c { 1 => 1  else => 0 } }",
         SEMA_E_NUM_MIX);
  expect("an enum value within its own enum ok",
         COLOR "func t(x: Color) {}\n"
         "func f(c: Color) -> bool { t(Color.red)\n var l = List<Color>{}\n l.append(c)\n"
         " return c == Color.red && c != l[0] && Color.red < c }",
         0);
  expect("a slice indexed by an enum case",
         COLOR "func f(s: []i64) -> i64 { return s[Color.blue] }", SEMA_E_ASSIGN_TYPE);
  expect("a slice indexed by a bool", "func f(s: []i64) -> i64 { return s[true] }",
         SEMA_E_ASSIGN_TYPE);
  expect("a slice indexed by a u8 ok", "func f(s: []i64, k: u8) -> i64 { return s[k] }", 0);
  expect("i64(true)", "func f() -> i64 { return i64(true) }", SEMA_E_ASSIGN_TYPE);
  expect("i64 of a string", "func f(s: string) -> i64 { return i64(s) }", SEMA_E_ASSIGN_TYPE);
  expect("i64 of a u8 ok", "func f(b: u8) -> i64 { return i64(b) }", 0);
  expect("i32 += i64", "func f(n: i64) { var t: i32 = 0\n t += n }", SEMA_E_NUM_MIX);
  expect("i32 += a constant, and <<= by an i64, ok",
         "func f(n: i64) { var t: i32 = 0\n t += 1\n t <<= n }", 0);
  expect("-b of a bool", "func f(b: bool) { let c = -b }", SEMA_E_NUM_MIX);
  expect("-n and ~n of an i64 ok", "func f(n: i64) -> i64 { return -n + ~n }", 0);
#undef COLOR

  expect("an enumerate index against a .len ok",
         "func f(a: []i64) -> i64 { var n = 0\n"
         " for (i, v) in a.enumerate() { if i + 1 < a.len { n = n + i } }\n return n }",
         0);

  /* a compound assignment has every rule of its operator (F50) */
  expect("string += string", "func f() { var s = \"a\"\n s += \"b\" }", SEMA_E_NUM_MIX);
  expect("string -= string", "func f() { var s = \"a\"\n s -= \"b\" }", SEMA_E_NUM_MIX);
  expect("bool |= bool", "func f() { var b = true\n b |= false }", SEMA_E_NUM_MIX);
  expect("an optional += 1", "func f() { var o: i64? = 5\n o += 1 }", SEMA_E_NUM_MIX);
  expect("a string <<= 1", "func f() { var s = \"a\"\n s <<= 1 }", SEMA_E_NUM_MIX);
  expect("f64 &= f64", "func f(g: f64) { var x: f64 = 1.5\n x &= g }", SEMA_E_NUM_MIX);
  expect("f64 %= a constant", "func f() { var x: f64 = 1.5\n x %= 2.0 }", SEMA_E_NUM_MIX);
  expect("f64 <<= 1", "func f() { var x: f64 = 1.5\n x <<= 1 }", SEMA_E_NUM_MIX);
  expect("u8 <<= 2.5", "func f() { var u: u8 = 1\n u <<= 2.5 }", SEMA_E_NUM_MIX);
  expect("every compound operator on an i64 and an f64 ok",
         "func f(k: u8) { var x: i64 = 7\n x += 1\n x -= 1\n x *= 2\n x /= 2\n x %= 3\n"
         " x &= 6\n x |= 1\n x ^= 2\n x <<= 2\n x >>= k\n var g = 1.5\n g += 2\n g -= 0.5\n"
         " g *= 2\n g /= 2 }",
         0);
  /* ...and the binary operators take integers where they act on bits or width */
  expect("f64 & f64", "func f(x: f64) -> f64 { return x & 2.0 }", SEMA_E_NUM_MIX);
  expect("f64 % f64", "func f(x: f64) -> f64 { return x % 2.0 }", SEMA_E_NUM_MIX);
  expect("f64 +% f64", "func f(x: f64) -> f64 { return x +% 2.0 }", SEMA_E_NUM_MIX);
  expect("~ of an f64", "func f(x: f64) -> f64 { return ~x }", SEMA_E_NUM_MIX);
  expect("constants 7.5 % 2.0", "func f() { println(7.5 % 2.0) }", SEMA_E_NUM_MIX);
  /* an operator on a type variable is judged per instantiation, not in the
   * generic body */
  expect("a + b on a T ok", "func add<T>(a: T, b: T) -> T { return a + b }", 0);
  expect("s += z on a T ok", "func add<T>(z: T) -> T { var s: T = z\n s += z\n return s }",
         0);
  expect("a + b with T = string",
         "func add<T>(a: T, b: T) -> T { return a + b }\nfunc f() { let s = add(\"a\", \"b\") }",
         SEMA_E_NUM_MIX);

  /* an array literal with no declared type has its elements' type (F49) */
#define T8 "enum Color { red, blue }\nfunc t8(x: i8) -> i8 { return x }\n"
  expect("[200, 300] is i64s", T8 "func f() { let xs = [200, 300]\n t8(xs[0]) }",
         SEMA_E_ASSIGN_TYPE);
  expect("indexed by an enum case", T8 "func f() -> i64 { let ys = [1, 2]\n return ys[Color.blue] }",
         SEMA_E_ASSIGN_TYPE);
  expect("indexed by a bool", T8 "func f() -> i64 { let ys = [1, 2]\n return ys[true] }",
         SEMA_E_ASSIGN_TYPE);
  expect("its .len is an i64", T8 "func f() { let xs = [1, 2]\n t8(xs.len) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a sub-slice's element", T8 "func f() { let xs = [1, 2]\n t8(xs[0..<1][0]) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a string array's element", T8 "func f() { let xs = [\"a\"]\n t8(xs[0]) }",
         SEMA_E_ASSIGN_TYPE);
  expect("a float among constants makes f64s",
         "func f() { let xs = [1, 2.5]\n let k: i64 = xs[0] }", SEMA_E_ASSIGN_TYPE);
  expect("a typed element decides; a constant must fit it",
         "func f(n: i8) { let xs = [n, 300] }", SEMA_E_INT_RANGE);
  expect("a float at the i64 an element decided", "func f(n: i64) { let xs = [n, 2.5] }",
         SEMA_E_FLOAT_AT_INT);
  expect("an i64 among i8s", "func f(n: i8, m: i64) { let xs = [n, m] }", SEMA_E_ASSIGN_TYPE);
  expect("an i64 in a typed []i8", "func f(n: i8, m: i64) { let xs: []i8 = [n, m] }",
         SEMA_E_ASSIGN_TYPE);
  expect("a loop over [200, 300]", T8 "func f() { for x in [200, 300] { t8(x) } }",
         SEMA_E_ASSIGN_TYPE);
  expect("a literal indexed directly", T8 "func f() { t8([200, 300][0]) }", SEMA_E_ASSIGN_TYPE);
  expect("an element of a let array written", "func f() { let xs = [1, 2]\n xs[0] = 5 }",
         SEMA_E_IMMUTABLE);
  expect("an i8 array at an []i64 parameter",
         "func g(xs: []i64) {}\nfunc f(n: i8) { let xs = [n, 2]\n g(xs) }", SEMA_E_ASSIGN_TYPE);
  expect("untyped and typed literals used right ok",
         T8 "func g(xs: []i64) {}\nfunc h(xs: []i8) {}\n"
         "func f(n: i8) -> i8 { var xs = [1, 2]\n xs[0] = 5\n g(xs)\n g([1, 2])\n h([n, 2])\n"
         " let ys: []i8 = [1, 2]\n let fs = [1, 2.5]\n let z: f64 = fs[0] + xs.len\n"
         " let ws = [n, 20]\n return t8(ws[1]) }",
         SEMA_E_NUM_MIX); /* f64 + i64: the only error */
  expect("untyped and typed literals used right ok, really",
         T8 "func g(xs: []i64) {}\nfunc h(xs: []i8) {}\n"
         "func f(n: i8) -> i8 { var xs = [1, 2]\n xs[0] = 5\n g(xs)\n g([1, 2])\n h([n, 2])\n"
         " let ys: []i8 = [1, 2]\n let fs = [1, 2.5]\n let z: f64 = fs[0] + 1.0\n"
         " let ws = [n, 20]\n return t8(ws[1]) }",
         0);
#undef T8

  /* a `Context` has the members §12 gives it, and `args` and `cancel` */
  expect("ctx.bogus", "func main(ctx: Context) { println(ctx.bogus) }", SEMA_E_CTX_MEMBER);
  expect("ctx.bogus.println", "func main(ctx: Context) { ctx.bogus.println(\"hi\") }",
         SEMA_E_CTX_MEMBER);
  expect("a Context field's member",
         "struct H { c: Context }\nfunc f(h: H) { h.c.zz.println(\"hi\") }", SEMA_E_CTX_MEMBER);
  expect("ctx's members ok",
         "func main(ctx: Context) { ctx.io.println(\"a\")\n let p = ctx.args.get(1) orelse \"\"\n"
         " let f = ctx.fs\n let n = ctx.net\n let k = ctx.cancel }",
         0);
  expect("a Context the program declares is its own struct",
         "struct Context { n: i64 }\nfunc f(ctx: Context) -> i64 { return ctx.n }", 0);

  /* `p.zz` names a field or a method of `p`'s struct */
#define PS "struct P {\n x: i64\n func get(self) -> i64 { return self.x }\n}\n" \
           "extend P { func twice(self) -> i64 { return self.x * 2 } }\n"
  expect("an unknown field", PS "func f(p: P) -> i64 { return p.zz }", SEMA_E_NO_FIELD);
  expect("an unknown field through a pointer", PS "func f(p: *P) -> i64 { return p.zz }",
         SEMA_E_NO_FIELD);
  expect("an unknown method", PS "func f(p: P) { p.zz() }", SEMA_E_NO_FIELD);
  expect("an unknown field written", PS "func f(p: *P) { p.zz = 1 }", SEMA_E_NO_FIELD);
  expect("an unknown field of self", "struct B<T> { v: T\n func f(self) -> T { return self.w } }",
         SEMA_E_NO_FIELD);
  expect("fields, methods and extend methods ok",
         PS "func f(p: P, q: *P, o: P?) -> i64 { return p.x + q.x + p.get() + p.twice() + "
            "(o?.x orelse 0) }",
         0);
#undef PS

  /* `orelse` takes an optional (§10) */
  expect("an i64 orelse 3", "func f(a: i64) -> i64 { return a orelse 3 }", SEMA_E_ORELSE);
  expect("a string orelse", "func f(s: string) -> string { return s orelse \"y\" }",
         SEMA_E_ORELSE);
  expect("a struct orelse", "struct P { x: i64 }\nfunc f(p: P) -> P { return p orelse p }",
         SEMA_E_ORELSE);
  expect("a call's i64 orelse", "func g() -> i64 { return 1 }\nfunc f() -> i64 { return g() orelse 3 }",
         SEMA_E_ORELSE);
  expect("optionals orelse ok",
         "struct Q { v: i64? }\nfunc g() -> i64? { return null }\n"
         "func f(o: i64?, q: Q, s: string) -> i64 { return (o orelse 1) + (g() orelse 2) + "
         "(q.v orelse 3) + (s.indexOf(\"c\") orelse 0) }",
         0);

  /* an attribute is one §15 gives */
  expect("@bogus on a function", "@bogus\nfunc f() {}", SEMA_E_ATTR);
  expect("@bogus on a struct", "@bogus struct S { n: i64 }", SEMA_E_ATTR);
  expect("@bogus on a method", "struct S {\n n: i64\n @bogus func f(self) {}\n}", SEMA_E_ATTR);
  expect("@bogus on a binding", "@bogus var g: i64 = 1", SEMA_E_ATTR);
  expect("the attributes of §15 ok",
         "@inline\nfunc f() {}\n@noreturn func g() -> never { while true {} }\n"
         "@extern func h(n: i64) -> i64\n@section(\".boot\") func e() {}\n"
         "struct S {\n n: i64\n @inline func get(self) -> i64 { return self.n }\n}",
         0);

  /* zero-filling a struct is fine inside its module (§17's rule is across one) */
  expect("zero-filling a struct of this module ok",
         "struct S { v: i64 }\nstruct H { s: S }\nfunc f() { var s: S\n let t = S{}\n var h: H\n"
         " let k = H{}\n var a: [2]S }",
         0);

  /* a call names something declared */
  expect("a call to nothing declared", "func f() { let x = foo123(1) }", SEMA_E_UNKNOWN_FN);
  expect("functions, lambdas, parameters, builtins and payload patterns ok",
         "enum Shape { circle(f64), dot }\nfunc g(x: i64) -> i64 { return x }\n"
         "func f(h: func(i64) -> i64, s: Shape) -> f64 { let l = (x: i64) => x\n"
         " println(g(1) + h(2) + l(3) + i64(4.0) + sizeOf(i64))\n assert(true)\n"
         " return switch s { circle(r) => r  dot => 0.0 } }",
         0);

  /* a comparison's operands have an order, or an equality */
#define CMPS "enum Shape { circle(f64), dot }\nstruct P { x: i64 }\n"
  expect("arrays ordered", CMPS "func f(a: []i64, b: []i64) -> bool { return a < b }",
         SEMA_E_NUM_MIX);
  expect("arrays compared", CMPS "func f(a: [2]i64, b: [2]i64) -> bool { return a == b }",
         SEMA_E_STRUCT_EQ);
  expect("Lists compared", CMPS "func f(a: List<i64>, b: List<i64>) -> bool { return a == b }",
         SEMA_E_STRUCT_EQ);
  expect("tagged enum values compared",
         CMPS "func f(s: Shape) -> bool { return s == Shape.dot }", SEMA_E_STRUCT_EQ);
  expect("structs ordered", CMPS "func f(p: P, q: P) -> bool { return p < q }", SEMA_E_NUM_MIX);
  expect("what compares, ok",
         CMPS "enum Color { red, blue }\n"
         "func f(p: P, q: P, a: []i64, c: Color, o: i64?, s: string) -> bool {\n"
         " return p == q && a[0] < a[1] && c < Color.blue && o == null && s < \"b\" && a.len > 0 }",
         0);
#undef CMPS

  /* a name read as a value is declared */
  expect("an undeclared variable", "func f() { println(undefinedVar) }", SEMA_E_UNKNOWN_FN);
  expect("an undeclared struct literal", "func f() { let p = Foo{ x: 1 } }", SEMA_E_UNKNOWN_FN);
  expect("names that are declared, built in, patterns or `result` ok",
         "enum Color { red, blue }\nstruct P { x: i64 }\nconst K = 2\n"
         "func f(c: Color, a: i64) -> i64\n  ensures result > 0\n{ var fs = FakeFileSystem{}\n"
         " let l = List<i64>{}\n let p = P{ x: K }\n let n = sizeOf(i64) + sizeOf(P)\n"
         " let m = switch c { red => 1  blue => 2 }\n return a + m + p.x + n }",
         0);

  /* an array type's length is a constant */
  expect("a var as an array length", "func f() { var w = 3\n var a: [w]i64 }", SEMA_E_ARRAY_LEN);
  expect("a top-level var as a field's array length",
         "var width: i64 = 3\nstruct G { cells: [width]i64 }", SEMA_E_ARRAY_LEN);
  expect("constant lengths ok",
         "const N = 4\nfunc f() { const M = 2\n var a: [N]i64\n var b: [M * 2]i64\n var c: [3]i64 }",
         0);

  /* a type name is declared */
  expect("an undeclared type", "func f() { let x: Foo = 3 }", SEMA_E_UNKNOWN_FN);
  expect("an undeclared result type", "func f() -> Bar { return 1 }", SEMA_E_UNKNOWN_FN);
  expect("an undeclared element type", "func f() { var l = List<Baz>{} }", SEMA_E_UNKNOWN_FN);
  expect("built-in, declared, any-width, generic and opaque-pointee types ok",
         "struct P { x: i64 }\nfunc g<T>(x: T, xs: []T) -> T { return x }\n"
         "func f(c: Context, fs: FileSystem, p: *Opaque, q: [*]u8) -> P { let y: u3 = 1\n"
         " var l = List<P>{}\n var m = Map<string, []i64>{}\n let o: P? = null\n return P{ x: 1 } }",
         0);

  /* a field's and a member binding's attributes are kept, and judged */
  expect("@bogus on a field", "struct S {\n @bogus x: i64\n}", SEMA_E_ATTR);
  expect("@bogus on a member binding", "struct S {\n n: i64\n @bogus const K = 1\n}", SEMA_E_ATTR);
  expect("a known attribute on a field is no default",
         "struct S {\n @align(8) x: i64\n @align(8) y: i64 = 2\n}\n"
         "func f() -> i64 { let s = S{ x: 1 }\n return s.x + s.y }",
         0);

  /* an enum's member is one of its cases; a path starts at a declared name */
  expect("an unknown enum case", "enum Color { red, blue }\nfunc f() { let c = Color.purple }",
         SEMA_E_NO_CASE);
  expect("an undeclared path head", "func f() { let x = q.NonZero.from(5) }", SEMA_E_UNKNOWN_FN);
  expect("cases, error values and a payload case ok",
         "enum Color { red, blue }\nenum Shape { circle(f64), dot }\n"
         "func f() throws -> Color { let s = Shape.circle(1.0)\n if Color.red == Color.blue "
         "{ throw error.bad }\n return Color.blue }",
         0);

  /* an expression-bodied lambda is checked as any expression is: its
   * constants and type mixes were never reported */
  expect("a lambda body's constant past its type",
         "func f() { let g = (x: u8) => x == 300 }", SEMA_E_INT_RANGE);
  expect("a lambda body mixing i32 and a captured i64",
         "func f() { let base: i64 = 100\n let g = (x: i32) => x + base }", SEMA_E_NUM_MIX);
  expect("a lambda body with the conversion ok",
         "func f() -> i64 { let base: i64 = 100\n let g = (x: i32) => i64(x) + base\n"
         " return g(5) }",
         0);

  /* a returned slice may not view the function's own frame (§11d) */
  expect("return an array literal as a slice",
         "func f(k: i64) -> []i64 { return [k, k + 1] }", SEMA_E_FRAME_VIEW);
  expect("return a local array as a slice",
         "func f(k: i64) -> []i64 { var a: [2]i64 = [k, k]\n return a }", SEMA_E_FRAME_VIEW);
  expect("return a range of a local array",
         "func f(k: i64) -> []i64 { let a = [k, k]\n return a[0..<1] }", SEMA_E_FRAME_VIEW);
  expect("return a local slice bound to a literal",
         "func f(k: i64) -> []i64? { let s: []i64 = [k, k]\n return s }", SEMA_E_FRAME_VIEW);
  expect("return a range of an array parameter (a value, §5)",
         "func f(a: [2]i64) -> []i64 { return a[0..<1] }", SEMA_E_FRAME_VIEW);
  expect("return an array field of a local struct value",
         "struct W { a: [2]i64 }\nfunc f(k: i64) -> []i64 { let w = W{ a: [k, k] }\n"
         " return w.a[0..<2] }",
         SEMA_E_FRAME_VIEW);
  expect("return an if whose branch is a local array",
         "func f(k: i64, s: []i64) -> []i64 { let a = [k, k]\n return if k > 0 { a } else { s } }",
         SEMA_E_FRAME_VIEW);
  expect("return a slice of storage that outlives the call ok",
         "const G: [2]i64 = [5, 6]\nstruct W { a: [2]i64\n"
         " func view(self: *W) -> []i64 { return self.a[0..<2] } }\n"
         "func f(s: []i64) -> []i64 { let t = s[0..<1]\n return t }\n"
         "func g() -> []i64 { return G[0..<2] }\n"
         "func h(k: i64) -> [2]i64 { return [k, k] }",
         0);

  if (failures == 0) {
    printf("  all sema unit tests passed\n");
    return 0;
  }
  printf("  %d check(s) failed\n", failures);
  return 1;
}
