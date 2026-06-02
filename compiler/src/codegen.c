#include "codegen.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Output buffer                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
  char *s;
  size_t n, cap;
} Buf;

static void buf_reserve(Buf *b, size_t extra) {
  if (b->n + extra + 1 > b->cap) {
    while (b->n + extra + 1 > b->cap) b->cap = b->cap ? b->cap * 2 : 256;
    b->s = realloc(b->s, b->cap);
  }
}
static void emit(Buf *b, const char *s) {
  size_t l = strlen(s);
  buf_reserve(b, l);
  memcpy(b->s + b->n, s, l);
  b->n += l;
  b->s[b->n] = '\0';
}
static void emit_tok(Buf *b, Token t) {
  buf_reserve(b, (size_t)t.len);
  memcpy(b->s + b->n, t.start, (size_t)t.len);
  b->n += (size_t)t.len;
  b->s[b->n] = '\0';
}
static void emitf(Buf *b, const char *fmt, ...) {
  char tmp[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(tmp, sizeof(tmp), fmt, ap);
  va_end(ap);
  emit(b, tmp);
}

/* ------------------------------------------------------------------ */
/* Generator state                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
  Buf out;
  Diagnostics *d;
} Gen;

static void unsupported(Gen *g, Token at, const char *what) {
  diag_add(g->d, DIAG_ERROR, CODEGEN_E_UNSUPPORTED, at,
           "code generation does not support %s yet", what);
}

/* map an opossum type name to a C type (slice-1 primitives) */
static const char *c_type_of(Node *type) {
  if (!type || type->kind != ND_TYPE_NAME) return NULL;
  Token t = type->tok;
  struct {
    const char *opo;
    const char *c;
  } map[] = {
      {"i8", "int8_t"},   {"i16", "int16_t"},  {"i32", "int32_t"},
      {"i64", "int64_t"}, {"u8", "uint8_t"},   {"u16", "uint16_t"},
      {"u32", "uint32_t"},{"u64", "uint64_t"}, {"byte", "uint8_t"},
      {"usize", "size_t"},{"isize", "ptrdiff_t"}, {"f32", "float"},
      {"f64", "double"},  {"bool", "bool"},    {"string", "const char*"},
      {"void", "void"},
  };
  for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
    size_t l = strlen(map[i].opo);
    if ((size_t)t.len == l && memcmp(t.start, map[i].opo, l) == 0)
      return map[i].c;
  }
  return NULL;
}

static const char *binop_c(TokenKind k) {
  switch (k) {
    case TOK_PLUS: case TOK_PLUSPCT: return "+";
    case TOK_MINUS: case TOK_MINUSPCT: return "-";
    case TOK_STAR: case TOK_STARPCT: return "*";
    case TOK_SLASH: return "/";
    case TOK_PERCENT: return "%";
    case TOK_EQEQ: return "==";
    case TOK_BANGEQ: return "!=";
    case TOK_LT: return "<";
    case TOK_LE: return "<=";
    case TOK_GT: return ">";
    case TOK_GE: return ">=";
    case TOK_AMPAMP: return "&&";
    case TOK_PIPEPIPE: return "||";
    case TOK_AMP: return "&";
    case TOK_PIPE: return "|";
    case TOK_CARET: return "^";
    case TOK_SHL: return "<<";
    case TOK_SHR: return ">>";
    default: return NULL;
  }
}

static const char *unop_c(TokenKind k) {
  switch (k) {
    case TOK_BANG: return "!";
    case TOK_MINUS: return "-";
    case TOK_TILDE: return "~";
    case TOK_AMP: return "&";
    case TOK_STAR: return "*";
    default: return NULL;
  }
}

/* the runtime print methods, recognized by the trailing member name */
static const char *print_runtime(Token name) {
  struct { const char *opo, *c; } m[] = {
      {"println", "opo_println"}, {"print", "opo_print"},
      {"eprintln", "opo_eprintln"}, {"eprint", "opo_eprint"},
  };
  for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
    size_t l = strlen(m[i].opo);
    if ((size_t)name.len == l && memcmp(name.start, m[i].opo, l) == 0)
      return m[i].c;
  }
  return NULL;
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static void gen_expr(Gen *g, Node *n);

static void gen_args(Gen *g, Node *call, int first_arg) {
  int printed = 0;
  for (int i = first_arg; i < call->nkids; i++) {
    Node *a = call->kids[i];
    if (a->kind != ND_ARG) continue;
    if (printed++) emit(&g->out, ", ");
    gen_expr(g, a->kids[a->nkids - 1]); /* arg value (skip a named label) */
  }
}

static void gen_call(Gen *g, Node *n) {
  Node *callee = n->kids[0];
  /* println/print family: `something.println(x)` or `println(x)` */
  Token method = (Token){0};
  int is_print = 0;
  if (callee->kind == ND_MEMBER) { method = callee->tok; is_print = 1; }
  else if (callee->kind == ND_IDENT) { method = callee->tok; is_print = 1; }
  if (is_print) {
    const char *rt = print_runtime(method);
    if (rt) {
      emitf(&g->out, "%s(", rt);
      gen_args(g, n, 1);
      emit(&g->out, ")");
      return;
    }
  }
  /* generic call to a named function */
  if (callee->kind == ND_IDENT) {
    emit_tok(&g->out, callee->tok);
    emit(&g->out, "(");
    gen_args(g, n, 1);
    emit(&g->out, ")");
    return;
  }
  unsupported(g, n->tok, "this call form");
}

static void gen_expr(Gen *g, Node *n) {
  switch (n->kind) {
    case ND_INT: case ND_FLOAT: emit_tok(&g->out, n->tok); return;
    case ND_BOOL: emit_tok(&g->out, n->tok); return;
    case ND_STRING:
      if (n->tok.len >= 3 && n->tok.start[0] == '"' && n->tok.start[1] == '"') {
        unsupported(g, n->tok, "multi-line strings");
        return;
      }
      emit_tok(&g->out, n->tok); /* normal "..." is C-compatible */
      return;
    case ND_IDENT: emit_tok(&g->out, n->tok); return;
    case ND_BINARY: {
      const char *op = binop_c(n->tok.kind);
      if (!op) { unsupported(g, n->tok, "this operator"); return; }
      emit(&g->out, "(");
      gen_expr(g, n->kids[0]);
      emitf(&g->out, " %s ", op);
      gen_expr(g, n->kids[1]);
      emit(&g->out, ")");
      return;
    }
    case ND_UNARY: {
      const char *op = unop_c(n->tok.kind);
      if (!op) { unsupported(g, n->tok, "this operator"); return; }
      emitf(&g->out, "%s", op);
      gen_expr(g, n->kids[0]);
      return;
    }
    case ND_MEMBER:
      gen_expr(g, n->kids[0]);
      emit(&g->out, ".");
      emit_tok(&g->out, n->tok);
      return;
    case ND_CALL: gen_call(g, n); return;
    default: unsupported(g, n->tok, "this expression"); return;
  }
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

static void gen_stmt(Gen *g, Node *n) {
  switch (n->kind) {
    case ND_BLOCK:
      emit(&g->out, "  {\n");
      for (int i = 0; i < n->nkids; i++) gen_stmt(g, n->kids[i]);
      emit(&g->out, "  }\n");
      return;
    case ND_VARDECL: {
      const char *ct = NULL;
      Node *init = NULL;
      for (int i = 0; i < n->nkids; i++) {
        if (n->kids[i]->kind == ND_TYPE_NAME) ct = c_type_of(n->kids[i]);
        else init = n->kids[i];
      }
      if (!ct) {
        /* infer from a literal initializer */
        if (init && init->kind == ND_INT) ct = "long";
        else if (init && init->kind == ND_FLOAT) ct = "double";
        else if (init && init->kind == ND_STRING) ct = "const char*";
        else if (init && init->kind == ND_BOOL) ct = "bool";
      }
      if (!ct) { unsupported(g, n->tok, "this variable type"); return; }
      emitf(&g->out, "  %s ", ct);
      emit_tok(&g->out, n->tok);
      if (init) { emit(&g->out, " = "); gen_expr(g, init); }
      emit(&g->out, ";\n");
      return;
    }
    case ND_RETURN:
      emit(&g->out, "  return");
      if (n->nkids > 0) { emit(&g->out, " "); gen_expr(g, n->kids[0]); }
      emit(&g->out, ";\n");
      return;
    case ND_EXPRSTMT:
      emit(&g->out, "  ");
      gen_expr(g, n->kids[0]);
      emit(&g->out, ";\n");
      return;
    default:
      unsupported(g, n->tok, "this statement");
      return;
  }
}

/* ------------------------------------------------------------------ */
/* Functions & top level                                               */
/* ------------------------------------------------------------------ */

static int tok_is(Token t, const char *w) {
  size_t l = strlen(w);
  return (size_t)t.len == l && memcmp(t.start, w, l) == 0;
}

static Node *find_kid(Node *n, NodeKind k) {
  for (int i = 0; i < n->nkids; i++)
    if (n->kids[i]->kind == k) return n->kids[i];
  return NULL;
}

static void gen_func(Gen *g, Node *fn) {
  Node *body = find_kid(fn, ND_BLOCK);
  int is_main = tok_is(fn->tok, "main");

  if (is_main) {
    /* opossum main → C int main(); we ignore the Context param for now */
    emit(&g->out, "int main(void) {\n");
    if (body)
      for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
    emit(&g->out, "  return 0;\n}\n\n");
    return;
  }

  Node *ret = find_kid(fn, ND_RET);
  const char *rt = ret ? c_type_of(ret->kids[0]) : "void";
  if (!rt) rt = "void";
  emitf(&g->out, "%s ", rt);
  emit_tok(&g->out, fn->tok);
  emit(&g->out, "(");
  Node *params = find_kid(fn, ND_PARAMS);
  int printed = 0;
  if (params)
    for (int i = 0; i < params->nkids; i++) {
      Node *p = params->kids[i];
      Node *pt = find_kid(p, ND_TYPE_NAME);
      const char *ct = pt ? c_type_of(pt) : NULL;
      if (!ct) ct = "long"; /* best-effort for slice 1 */
      if (printed++) emit(&g->out, ", ");
      emitf(&g->out, "%s ", ct);
      emit_tok(&g->out, p->tok);
    }
  if (!printed) emit(&g->out, "void");
  emit(&g->out, ") {\n");
  if (body)
    for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
  emit(&g->out, "}\n\n");
}

static const char *RUNTIME =
    "/* generated by the opossum compiler */\n"
    "#include <stdio.h>\n"
    "#include <stdint.h>\n"
    "#include <stddef.h>\n"
    "#include <stdbool.h>\n\n"
    "static void opo_println(const char *s){ printf(\"%s\\n\", s); }\n"
    "static void opo_print(const char *s){ fputs(s, stdout); }\n"
    "static void opo_eprintln(const char *s){ fprintf(stderr, \"%s\\n\", s); }\n"
    "static void opo_eprint(const char *s){ fputs(s, stderr); }\n\n";

char *codegen_c(Node *root, Diagnostics *out) {
  Gen g = {0};
  g.d = out;
  emit(&g.out, RUNTIME);

  /* forward-declare non-main functions so order doesn't matter */
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && !tok_is(root->kids[i]->tok, "main"))
      gen_func(&g, root->kids[i]);

  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && tok_is(root->kids[i]->tok, "main"))
      gen_func(&g, root->kids[i]);

  if (out->error_count > 0) {
    free(g.out.s);
    return NULL;
  }
  return g.out.s;
}
