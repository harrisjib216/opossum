#include "ast.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const kNames[] = {
#define X(name) #name,
    OPO_NODES(X)
#undef X
};

const char *node_kind_name(NodeKind kind) {
  if (kind < 0 || kind >= ND__COUNT) return "??";
  return kNames[kind];
}

static const char *g_file; /* the file currently being parsed */

void node_set_file(const char *path) { g_file = path; }

Node *node_new(NodeKind kind, Token tok) {
  Node *n = calloc(1, sizeof(Node));
  n->kind = kind;
  n->tok = tok;
  n->file = g_file;
  return n;
}

void node_add(Node *parent, Node *kid) {
  if (!kid) return;
  if (parent->nkids == parent->kid_cap) {
    parent->kid_cap = parent->kid_cap ? parent->kid_cap * 2 : 4;
    parent->kids = realloc(parent->kids, (size_t)parent->kid_cap * sizeof(Node *));
  }
  parent->kids[parent->nkids++] = kid;
}

void node_free(Node *node) {
  if (!node) return;
  for (int i = 0; i < node->nkids; i++) node_free(node->kids[i]);
  free(node->kids);
  free(node);
}

/* ------------------------------------------------------------------ */
/* Pretty printer                                                      */
/* ------------------------------------------------------------------ */

static void print_flags(int flags) {
  struct {
    int bit;
    const char *name;
  } table[] = {
      {F_PUB, "pub"},         {F_PACKED, "packed"}, {F_THROWS, "throws"},
      {F_VAR, "var"},         {F_CONST, "const"},   {F_LET, "let"},
      {F_COMP, "comp"},       {F_WEAK, "weak"},     {F_VOLATILE, "volatile"},
      {F_PTRCONST, "const"},  {F_SLICECONST, "const"}, {F_FORALL, "forall"},
      {F_ELSE, "else"},       {F_NAMED, "named"},
  };
  int first = 1;
  for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
    if (flags & table[i].bit) {
      fputs(first ? " [" : ",", stdout);
      fputs(table[i].name, stdout);
      first = 0;
    }
  }
  if (!first) fputs("]", stdout);
}

/* Tokens whose text is worth showing inline. */
static int show_text(NodeKind k) {
  switch (k) {
    case ND_IDENT: case ND_GENERIC: case ND_INT: case ND_FLOAT:
    case ND_STRING: case ND_RAWSTRING: case ND_CHAR: case ND_BOOL:
    case ND_MEMBER: case ND_OPTMEMBER: case ND_BINARY: case ND_UNARY:
    case ND_RANGE: case ND_ASSIGN: case ND_FUNC: case ND_PARAM:
    case ND_GENERIC_PARAM: case ND_FIELD: case ND_VARDECL: case ND_STRUCT:
    case ND_ENUM: case ND_VARIANT: case ND_UNION: case ND_PROTOCOL:
    case ND_EXTEND: case ND_ERRORSET: case ND_ERRVARIANT: case ND_TYPE_NAME:
    case ND_PROFILE: case ND_ATTR: case ND_TEST: case ND_FUZZ:
    case ND_IMPORT_NAME: case ND_ALIAS: case ND_IFLET: case ND_BREAK:
    case ND_ARG: case ND_FIELDINIT: case ND_RAW: case ND_CONFORMS:
      return 1;
    default:
      return 0;
  }
}

static void print_node(const Node *n, int depth) {
  for (int i = 0; i < depth; i++) fputs("  ", stdout);
  fputs(node_kind_name(n->kind), stdout);
  if (show_text(n->kind) && n->tok.len > 0) {
    printf(" `%.*s`", n->tok.len, n->tok.start);
  }
  if (n->label.len > 0) printf(" :%.*s", n->label.len, n->label.start);
  print_flags(n->flags);
  putchar('\n');
  for (int i = 0; i < n->nkids; i++) print_node(n->kids[i], depth + 1);
}

void ast_print(const Node *node) { print_node(node, 0); }

/* ---- loop labels and `loop` as a value (§8) ---------------------------- */

Node *ast_loop_body(Node *loop) {
  if (!loop) return NULL;
  switch (loop->kind) {
    case ND_LOOP: return loop->nkids > 0 ? loop->kids[0] : NULL;
    case ND_WHILE: return loop->nkids > 1 ? loop->kids[1] : NULL;
    case ND_FOR: return loop->nkids > 2 ? loop->kids[2] : NULL;
    default: return NULL;
  }
}

/* two labels naming the same loop (a zero-length label matches nothing) */
static int label_eq(Token a, Token b) {
  return a.len > 0 && a.len == b.len &&
         memcmp(a.start, b.start, (size_t)a.len) == 0;
}

/* A lambda body is a separate function: its `break`s belong to loops inside it,
 * never to a loop it is written within. Both walks below stop there. */
static int scan_labeled(const Node *n, NodeKind want, Token label) {
  if (!n || n->kind == ND_LAMBDA) return 0;
  if (n->kind == want && label_eq(n->label, label)) return 1;
  for (int i = 0; i < n->nkids; i++)
    if (scan_labeled(n->kids[i], want, label)) return 1;
  return 0;
}

int ast_loop_has_labeled_jump(Node *loop, NodeKind want) {
  if (!loop || loop->label.len == 0) return 0;
  return scan_labeled(ast_loop_body(loop), want, loop->label);
}

/* `nested`: we are inside a loop written within the loop being asked about, so
 * only an explicitly labeled `break` can still be leaving the outer one. */
static Node *scan_break_value(Node *n, Token label, int nested) {
  if (!n || n->kind == ND_LAMBDA) return NULL;
  if (n->kind == ND_BREAK) {
    int mine = n->label.len > 0 ? label_eq(n->label, label) : !nested;
    return (mine && n->nkids > 0) ? n->kids[0] : NULL;
  }
  int sub = nested || n->kind == ND_WHILE || n->kind == ND_FOR ||
            n->kind == ND_LOOP;
  for (int i = 0; i < n->nkids; i++) {
    Node *r = scan_break_value(n->kids[i], label, sub);
    if (r) return r;
  }
  return NULL;
}

Node *ast_loop_break_value(Node *loop) {
  if (!loop) return NULL;
  return scan_break_value(ast_loop_body(loop), loop->label, 0);
}

static void scan_break_values(Node *n, Token label, int nested, Node **out,
                              int max, int *count) {
  if (!n || n->kind == ND_LAMBDA) return;
  if (n->kind == ND_BREAK) {
    int mine = n->label.len > 0 ? label_eq(n->label, label) : !nested;
    if (mine && n->nkids > 0 && *count < max) out[(*count)++] = n->kids[0];
    return;
  }
  int sub = nested || n->kind == ND_WHILE || n->kind == ND_FOR ||
            n->kind == ND_LOOP;
  for (int i = 0; i < n->nkids; i++)
    scan_break_values(n->kids[i], label, sub, out, max, count);
}

int ast_loop_break_values(Node *loop, Node **out, int max) {
  int count = 0;
  if (loop) scan_break_values(ast_loop_body(loop), loop->label, 0, out, max, &count);
  return count;
}

/* ---- the names in scope at a node -------------------------------------- */

/* is `t` `n` or under it? A lambda body is another function's: not searched */
static int node_holds(const Node *n, const Node *t) {
  if (!n) return 0;
  if (n == t) return 1;
  if (n->kind == ND_LAMBDA) return 0;
  for (int i = 0; i < n->nkids; i++)
    if (node_holds(n->kids[i], t)) return 1;
  return 0;
}

int ast_scope_path(Node *root, Node *target, Node **out, int max) {
  if (!node_holds(root, target)) return -1;
  int count = 0;
  for (Node *n = root; n != target;) {
    Node *next = NULL;
    for (int i = 0; i < n->nkids && !next; i++) {
      Node *k = n->kids[i];
      if (!node_holds(k, target)) {
        /* a `let` before the statement that holds `target` */
        if (n->kind == ND_BLOCK && k->kind == ND_VARDECL && count < max) out[count++] = k;
        continue;
      }
      /* a construct whose scoped part holds `target` binds its name there */
      int binds = (n->kind == ND_IFLET && i == 1) ||
                  (n->kind == ND_CATCH && n->nkids == 3 && i == 2) ||
                  (n->kind == ND_FOR && i == 2) ||
                  (n->kind == ND_ARM && i == n->nkids - 1) ||
                  (n->kind == ND_SWITCH && k->kind == ND_ARM);
      if (binds && count < max) out[count++] = n;
      next = k;
    }
    n = next;
  }
  return count;
}

/* does `n` mention the name `name` (as an identifier) anywhere? */
static int mentions(Node *n, Token name) {
  if (!n) return 0;
  if (n->kind == ND_IDENT && label_eq(n->tok, name)) return 1;
  for (int i = 0; i < n->nkids; i++)
    if (mentions(n->kids[i], name)) return 1;
  return 0;
}

/* A tagged-switch arm of several patterns (`square(s), tri(s) => …`) binds
 * no payload names in either backend; the payload binding that its body
 * mentions anyway, or NULL. */
Node *ast_multi_arm_binding_used(Node *arm) {
  if (!arm || arm->kind != ND_ARM || arm->nkids - 1 < 2) return NULL;
  Node *body = arm->kids[arm->nkids - 1];
  for (int p = 0; p + 1 < arm->nkids; p++) {
    Node *pat = arm->kids[p];
    if (pat->kind != ND_CALL) continue;
    for (int j = 1; j < pat->nkids; j++) {
      Node *a = pat->kids[j];
      if (a->kind != ND_ARG || a->nkids == 0) continue;
      Node *b = a->kids[a->nkids - 1];
      if (b->kind == ND_IDENT && !(b->tok.len == 1 && b->tok.start[0] == '_') &&
          mentions(body, b->tok))
        return b;
    }
  }
  return NULL;
}

/* find the statement `c` belongs to; 1 once found, with *read set */
static int catch_context(Node *n, Node *c, int *read) {
  if (!n) return 0;
  if (n->kind == ND_BLOCK)
    for (int i = 0; i < n->nkids; i++) {
      Node *k = n->kids[i];
      if (k->kind == ND_EXPRSTMT && k->nkids > 0 && k->kids[0] == c) {
        *read = 0;
        return 1;
      }
      if (k->kind == ND_VARDECL)
        for (int j = 0; j < k->nkids; j++)
          if (k->kids[j] == c) {
            *read = 0;
            for (int s = i + 1; s < n->nkids && !*read; s++)
              *read = mentions(n->kids[s], k->tok);
            return 1;
          }
    }
  for (int i = 0; i < n->nkids; i++)
    if (catch_context(n->kids[i], c, read)) return 1;
  return 0;
}

int ast_catch_value_read(Node *root, Node *c) {
  int read = 1;
  catch_context(root, c, &read);
  return read;
}

void ast_f32_literal(Node *lit, char *text) {
  Node *f = lit->kind == ND_UNARY && lit->nkids == 1 ? lit->kids[0] : lit;
  f->tok.start = text;
  f->tok.len = (int)strlen(text);
  Node *k = node_new(lit->kind, lit->tok); /* the literal, moved under the call */
  k->flags = lit->flags;
  k->label = lit->label;
  k->file = lit->file;
  for (int j = 0; j < lit->nkids; j++) node_add(k, lit->kids[j]);
  Token name = lit->tok;
  name.kind = TOK_IDENT;
  name.start = "f32";
  name.len = 3;
  Node *callee = node_new(ND_IDENT, name), *arg = node_new(ND_ARG, lit->tok);
  callee->file = arg->file = lit->file;
  node_add(arg, k);
  lit->nkids = 0;
  lit->kind = ND_CALL;
  lit->flags = F_ARGSFILLED; /* a conversion: nothing to bind */
  node_add(lit, callee);
  node_add(lit, arg);
}
