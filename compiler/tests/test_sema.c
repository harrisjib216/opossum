/* Unit tests for semantic analysis. Built and run by tests/run.sh. */
#include <stdio.h>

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

int main(void) {
  /* immutable assignment */
  expect("assign to let", "func f() { let x = 1\n x = 2 }", SEMA_E_IMMUTABLE);
  expect("assign to var ok", "func f() { var x = 1\n x = 2 }", 0);
  expect("assign to param", "func f(x: i32) { x = 2 }", SEMA_E_IMMUTABLE);

  /* loop control placement */
  expect("break outside loop", "func f() { break }", SEMA_E_LOOPCTL);
  expect("break inside loop ok", "func f() { loop { break } }", 0);
  expect("continue in for ok", "func f() { for i in xs { continue } }", 0);

  /* throws / try effects */
  expect("throw without throws", "func f() { throw error.X }", SEMA_E_THROW);
  expect("throw with throws ok", "func f() throws { throw error.X }", 0);
  expect("try without throws", "func f() { let x = try g() }", SEMA_E_TRY);
  expect("try with throws ok", "func f() throws { let x = try g() }", 0);
  expect("try inside test ok", "test \"t\" { let x = try g() }", 0);

  /* return-value correctness */
  expect("value from void", "func f() { return 1 }", SEMA_E_RET_VALUE);
  expect("missing return value", "func f() -> i32 { return }", SEMA_E_RET_MISSING);
  expect("return value ok", "func f() -> i32 { return 1 }", 0);

  /* duplicate definitions */
  expect("dup top-level", "func a() {}\nfunc a() {}", SEMA_E_DUP);
  expect("dup param", "func f(x: i32, x: i32) {}", SEMA_E_DUP_PARAM);
  expect("shadowing ok", "func f() { let x = 1\n { let x = 2 } }", 0);

  /* a fuller valid program stays clean */
  expect("valid program",
         "pub struct Counter {\n"
         "  value: i32\n"
         "  pub func bump(self: *Counter, by: i32) { self.value += by }\n"
         "}\n"
         "func main() throws {\n"
         "  var c = Counter{ value: 0 }\n"
         "  for i in items { c.bump(i) }\n"
         "}\n",
         0);

  if (failures == 0) {
    printf("  all sema unit tests passed\n");
    return 0;
  }
  printf("  %d check(s) failed\n", failures);
  return 1;
}
