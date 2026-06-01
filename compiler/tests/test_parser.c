/* Unit tests for the parser. Built and run by tests/run.sh. */
#include <stdio.h>

#include "../src/ast.h"
#include "../src/parser.h"

static int failures = 0;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      printf("  FAIL: %s\n", msg);                                             \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static int count_kind(const Node *n, NodeKind k) {
  int c = (n->kind == k) ? 1 : 0;
  for (int i = 0; i < n->nkids; i++) c += count_kind(n->kids[i], k);
  return c;
}

static const Node *find_first(const Node *n, NodeKind k) {
  if (n->kind == k) return n;
  for (int i = 0; i < n->nkids; i++) {
    const Node *r = find_first(n->kids[i], k);
    if (r) return r;
  }
  return NULL;
}

static int has_flag(const Node *n, int flag) { return (n->flags & flag) != 0; }

static void test_function(void) {
  ParseResult r = parse("t", "func readAll(fs: FileSystem, path: string) throws -> string {\n"
                             "  return path\n}\n");
  CHECK(r.error_count == 0, "func: no errors");
  const Node *fn = find_first(r.root, ND_FUNC);
  CHECK(fn != NULL, "func: found");
  CHECK(fn && has_flag(fn, F_THROWS), "func: throws flag");
  CHECK(count_kind(r.root, ND_PARAM) == 2, "func: two params");
  CHECK(find_first(r.root, ND_RET) != NULL, "func: has return type");
  CHECK(find_first(r.root, ND_RETURN) != NULL, "func: has return stmt");
  node_free(r.root);
}

static void test_struct_and_methods(void) {
  ParseResult r = parse("t",
      "pub struct Rect {\n"
      "  width: f32\n"
      "  height: f32 = 0\n"
      "  pub func area(self) -> f32 { return self.width * self.height }\n"
      "}\n");
  CHECK(r.error_count == 0, "struct: no errors");
  const Node *st = find_first(r.root, ND_STRUCT);
  CHECK(st && has_flag(st, F_PUB), "struct: pub");
  CHECK(count_kind(r.root, ND_FIELD) == 2, "struct: two fields");
  CHECK(count_kind(r.root, ND_FUNC) == 1, "struct: one method");
  node_free(r.root);
}

static void test_switch_and_optionals(void) {
  ParseResult r = parse("t",
      "func f(x: i32?) -> i32 {\n"
      "  let n = x orelse 0\n"
      "  return switch n {\n"
      "    0 => 1\n"
      "    1..<10 => 2\n"
      "    else => 3\n"
      "  }\n"
      "}\n");
  CHECK(r.error_count == 0, "switch: no errors");
  CHECK(find_first(r.root, ND_TYPE_OPTIONAL) != NULL, "switch: optional param type");
  CHECK(find_first(r.root, ND_ORELSE) != NULL, "switch: orelse");
  CHECK(find_first(r.root, ND_SWITCH) != NULL, "switch: switch expr");
  CHECK(count_kind(r.root, ND_ARM) == 3, "switch: three arms");
  CHECK(find_first(r.root, ND_RANGE) != NULL, "switch: range pattern");
  node_free(r.root);
}

static void test_pointer_optional_precedence(void) {
  /* *Node? must parse as (*Node)? — optional outermost */
  ParseResult r = parse("t", "struct N { next: *Node? }\n");
  CHECK(r.error_count == 0, "ptr-opt: no errors");
  const Node *opt = find_first(r.root, ND_TYPE_OPTIONAL);
  CHECK(opt != NULL, "ptr-opt: optional present");
  CHECK(opt && opt->nkids == 1 && opt->kids[0]->kind == ND_TYPE_PTR,
        "ptr-opt: optional wraps pointer");
  node_free(r.root);
}

static void test_error_recovery(void) {
  /* malformed input must report errors and terminate (no hang/crash) */
  ParseResult r = parse("t", "func {{{ )) garbage @@@ struct\n");
  CHECK(r.error_count > 0, "recovery: reports errors");
  node_free(r.root);
}

int main(void) {
  test_function();
  test_struct_and_methods();
  test_switch_and_optionals();
  test_pointer_optional_precedence();
  test_error_recovery();

  if (failures == 0) {
    printf("  all parser unit tests passed\n");
    return 0;
  }
  printf("  %d check(s) failed\n", failures);
  return 1;
}
