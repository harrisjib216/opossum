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
/* Coarse value types (backend-local inference, just enough to pick the */
/* right print runtime and variable C types)                           */
/* ------------------------------------------------------------------ */

typedef enum { TY_UNK, TY_INT, TY_FLOAT, TY_STR, TY_BOOL } Ty;

typedef struct {
  Token name;
  Ty ty;
} Binding;

typedef struct {
  Buf out;
  Diagnostics *d;
  /* function return types, for inferring call results */
  Binding *funcs;
  int nfuncs, funcs_cap;
  /* locals in the current function */
  Binding *vars;
  int nvars, vars_cap;
} Gen;

static int name_is(Token t, const char *w) {
  size_t l = strlen(w);
  return (size_t)t.len == l && memcmp(t.start, w, l) == 0;
}

static void bind_add(Binding **arr, int *n, int *cap, Token name, Ty ty) {
  if (*n == *cap) {
    *cap = *cap ? *cap * 2 : 8;
    *arr = realloc(*arr, (size_t)*cap * sizeof(Binding));
  }
  (*arr)[*n].name = name;
  (*arr)[(*n)++].ty = ty;
}
static Ty bind_get(Binding *arr, int n, Token name) {
  for (int i = n - 1; i >= 0; i--) /* last definition wins (shadowing) */
    if (arr[i].name.len == name.len &&
        memcmp(arr[i].name.start, name.start, (size_t)name.len) == 0)
      return arr[i].ty;
  return TY_UNK;
}

static void var_set(Gen *g, Token name, Ty ty) {
  bind_add(&g->vars, &g->nvars, &g->vars_cap, name, ty);
}
static Ty var_get(Gen *g, Token name) { return bind_get(g->vars, g->nvars, name); }
static Ty func_ret(Gen *g, Token name) { return bind_get(g->funcs, g->nfuncs, name); }

static Ty ty_from_typename(Node *type) {
  if (!type || type->kind != ND_TYPE_NAME) return TY_UNK;
  Token t = type->tok;
  const char *ints[] = {"i8",   "i16", "i32",  "i64",   "u8",  "u16",
                        "u32",  "u64", "usize","isize", "byte","char"};
  for (size_t i = 0; i < sizeof(ints) / sizeof(ints[0]); i++)
    if (name_is(t, ints[i])) return TY_INT;
  if (name_is(t, "f32") || name_is(t, "f64")) return TY_FLOAT;
  if (name_is(t, "bool")) return TY_BOOL;
  if (name_is(t, "string")) return TY_STR;
  return TY_UNK;
}

static const char *c_type_of(Node *type) {
  if (!type || type->kind != ND_TYPE_NAME) return NULL;
  Token t = type->tok;
  struct { const char *opo, *c; } map[] = {
      {"i8", "int8_t"},   {"i16", "int16_t"},  {"i32", "int32_t"},
      {"i64", "int64_t"}, {"u8", "uint8_t"},   {"u16", "uint16_t"},
      {"u32", "uint32_t"},{"u64", "uint64_t"}, {"byte", "uint8_t"},
      {"usize", "size_t"},{"isize", "ptrdiff_t"}, {"f32", "float"},
      {"f64", "double"},  {"bool", "bool"},    {"string", "const char*"},
      {"void", "void"},   {"char", "uint32_t"},
  };
  for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
    if (name_is(t, map[i].opo)) return map[i].c;
  return NULL;
}

static const char *c_type_from_ty(Ty t) {
  switch (t) {
    case TY_INT: return "long long";
    case TY_FLOAT: return "double";
    case TY_STR: return "const char*";
    case TY_BOOL: return "bool";
    default: return NULL;
  }
}

/* ------------------------------------------------------------------ */
/* Operators                                                           */
/* ------------------------------------------------------------------ */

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
static int is_cmp_or_logical(TokenKind k) {
  switch (k) {
    case TOK_EQEQ: case TOK_BANGEQ: case TOK_LT: case TOK_LE:
    case TOK_GT: case TOK_GE: case TOK_AMPAMP: case TOK_PIPEPIPE: return 1;
    default: return 0;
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

static void unsupported(Gen *g, Token at, const char *what) {
  diag_add(g->d, DIAG_ERROR, CODEGEN_E_UNSUPPORTED, at,
           "code generation does not support %s yet", what);
}

/* ------------------------------------------------------------------ */
/* Inference                                                           */
/* ------------------------------------------------------------------ */

static Ty infer(Gen *g, Node *n) {
  switch (n->kind) {
    case ND_INT: return TY_INT;
    case ND_FLOAT: return TY_FLOAT;
    case ND_STRING: return TY_STR;
    case ND_BOOL: return TY_BOOL;
    case ND_IDENT: return var_get(g, n->tok);
    case ND_CALL:
      if (n->kids[0]->kind == ND_IDENT) return func_ret(g, n->kids[0]->tok);
      return TY_UNK;
    case ND_UNARY:
      if (n->tok.kind == TOK_BANG) return TY_BOOL;
      return infer(g, n->kids[0]);
    case ND_BINARY: {
      if (is_cmp_or_logical(n->tok.kind)) return TY_BOOL;
      Ty a = infer(g, n->kids[0]), b = infer(g, n->kids[1]);
      if (a == TY_FLOAT || b == TY_FLOAT) return TY_FLOAT;
      if (a == TY_INT && b == TY_INT) return TY_INT;
      return TY_UNK;
    }
    default: return TY_UNK;
  }
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static void gen_expr(Gen *g, Node *n);

static const char *print_base(Token name) {
  if (name_is(name, "println")) return "opo_println";
  if (name_is(name, "print")) return "opo_print";
  if (name_is(name, "eprintln")) return "opo_eprintln";
  if (name_is(name, "eprint")) return "opo_eprint";
  return NULL;
}

/* the single value argument of a call, or NULL */
static Node *first_arg_value(Node *call) {
  for (int i = 1; i < call->nkids; i++)
    if (call->kids[i]->kind == ND_ARG)
      return call->kids[i]->kids[call->kids[i]->nkids - 1];
  return NULL;
}

static void gen_call(Gen *g, Node *n) {
  Node *callee = n->kids[0];
  Token method = (callee->kind == ND_MEMBER || callee->kind == ND_IDENT)
                     ? callee->tok
                     : (Token){0};
  const char *base = (method.len ? print_base(method) : NULL);
  if (base) {
    Node *arg = first_arg_value(n);
    Ty t = arg ? infer(g, arg) : TY_STR;
    const char *suffix = "";
    /* numeric/bool variants are only defined for stdout print/println */
    if (base[3] != 'e') /* not eprint* */
      suffix = (t == TY_INT) ? "_int" : (t == TY_FLOAT) ? "_f64"
             : (t == TY_BOOL) ? "_bool" : "";
    emitf(&g->out, "%s%s(", base, suffix);
    if (arg) gen_expr(g, arg);
    else emit(&g->out, "\"\"");
    emit(&g->out, ")");
    return;
  }
  if (callee->kind == ND_IDENT) {
    emit_tok(&g->out, callee->tok);
    emit(&g->out, "(");
    int printed = 0;
    for (int i = 1; i < n->nkids; i++) {
      if (n->kids[i]->kind != ND_ARG) continue;
      if (printed++) emit(&g->out, ", ");
      gen_expr(g, n->kids[i]->kids[n->kids[i]->nkids - 1]);
    }
    emit(&g->out, ")");
    return;
  }
  unsupported(g, n->tok, "this call form");
}

static void gen_expr(Gen *g, Node *n) {
  switch (n->kind) {
    case ND_INT: case ND_FLOAT: case ND_BOOL: case ND_IDENT:
      emit_tok(&g->out, n->tok);
      return;
    case ND_STRING:
      if (n->tok.len >= 3 && n->tok.start[0] == '"' && n->tok.start[1] == '"') {
        unsupported(g, n->tok, "multi-line strings");
        return;
      }
      emit_tok(&g->out, n->tok);
      return;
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
      emit(&g->out, op);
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
      emit(&g->out, "{\n");
      for (int i = 0; i < n->nkids; i++) gen_stmt(g, n->kids[i]);
      emit(&g->out, "}\n");
      return;
    case ND_VARDECL: {
      Node *type = NULL, *init = NULL;
      for (int i = 0; i < n->nkids; i++) {
        if (n->kids[i]->kind == ND_TYPE_NAME) type = n->kids[i];
        else init = n->kids[i];
      }
      Ty ty = type ? ty_from_typename(type) : (init ? infer(g, init) : TY_UNK);
      const char *ct = type ? c_type_of(type) : NULL;
      if (!ct) ct = c_type_from_ty(ty);
      if (!ct) { unsupported(g, n->tok, "this variable type"); return; }
      emitf(&g->out, "%s ", ct);
      emit_tok(&g->out, n->tok);
      if (init) { emit(&g->out, " = "); gen_expr(g, init); }
      emit(&g->out, ";\n");
      var_set(g, n->tok, ty);
      return;
    }
    case ND_ASSIGN:
      gen_expr(g, n->kids[0]);
      emit(&g->out, " ");
      emit_tok(&g->out, n->tok); /* =, +=, ... (same spelling in C) */
      emit(&g->out, " ");
      gen_expr(g, n->kids[1]);
      emit(&g->out, ";\n");
      return;
    case ND_RETURN:
      emit(&g->out, "return");
      if (n->nkids > 0) { emit(&g->out, " "); gen_expr(g, n->kids[0]); }
      emit(&g->out, ";\n");
      return;
    case ND_EXPRSTMT:
      gen_expr(g, n->kids[0]);
      emit(&g->out, ";\n");
      return;
    case ND_IF:
      emit(&g->out, "if (");
      gen_expr(g, n->kids[0]);
      emit(&g->out, ") ");
      gen_stmt(g, n->kids[1]);
      if (n->nkids > 2) { emit(&g->out, "else "); gen_stmt(g, n->kids[2]); }
      return;
    case ND_WHILE:
      emit(&g->out, "while (");
      gen_expr(g, n->kids[0]);
      emit(&g->out, ") ");
      gen_stmt(g, n->kids[1]);
      return;
    case ND_LOOP:
      emit(&g->out, "for (;;) ");
      gen_stmt(g, n->kids[0]);
      return;
    case ND_FOR: {
      Node *pat = n->kids[0], *iter = n->kids[1], *body = n->kids[2];
      if (pat->kind != ND_IDENT) { unsupported(g, n->tok, "destructuring for-loops"); return; }
      if (iter->kind != ND_RANGE) { unsupported(g, n->tok, "for-loops over non-ranges"); return; }
      var_set(g, pat->tok, TY_INT);
      const char *cmp = (iter->tok.kind == TOK_RANGE_CLOSED) ? "<=" : "<";
      emit(&g->out, "for (long long ");
      emit_tok(&g->out, pat->tok);
      emit(&g->out, " = ");
      gen_expr(g, iter->kids[0]);
      emit(&g->out, "; ");
      emit_tok(&g->out, pat->tok);
      emitf(&g->out, " %s ", cmp);
      gen_expr(g, iter->kids[1]);
      emit(&g->out, "; ");
      emit_tok(&g->out, pat->tok);
      emit(&g->out, "++) ");
      gen_stmt(g, body);
      return;
    }
    case ND_BREAK:
      if (n->nkids > 0) { unsupported(g, n->tok, "break with a value"); return; }
      emit(&g->out, "break;\n");
      return;
    case ND_CONTINUE:
      emit(&g->out, "continue;\n");
      return;
    default:
      unsupported(g, n->tok, "this statement");
      return;
  }
}

/* ------------------------------------------------------------------ */
/* Functions & top level                                               */
/* ------------------------------------------------------------------ */

static Node *find_kid(Node *n, NodeKind k) {
  for (int i = 0; i < n->nkids; i++)
    if (n->kids[i]->kind == k) return n->kids[i];
  return NULL;
}

/* reset per-function locals and seed them with the parameters */
static void seed_params(Gen *g, Node *fn) {
  g->nvars = 0;
  Node *params = find_kid(fn, ND_PARAMS);
  if (!params) return;
  for (int i = 0; i < params->nkids; i++) {
    Node *p = params->kids[i];
    var_set(g, p->tok, ty_from_typename(find_kid(p, ND_TYPE_NAME)));
  }
}

static void gen_func_signature(Gen *g, Node *fn) {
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
      const char *ct = c_type_of(find_kid(p, ND_TYPE_NAME));
      if (!ct) ct = "long long";
      if (printed++) emit(&g->out, ", ");
      emitf(&g->out, "%s ", ct);
      emit_tok(&g->out, p->tok);
    }
  if (!printed) emit(&g->out, "void");
  emit(&g->out, ")");
}

static void gen_func(Gen *g, Node *fn) {
  Node *body = find_kid(fn, ND_BLOCK);
  seed_params(g, fn);

  if (name_is(fn->tok, "main")) {
    emit(&g->out, "int main(void) {\n");
    if (body)
      for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
    emit(&g->out, "return 0;\n}\n\n");
    return;
  }

  gen_func_signature(g, fn);
  emit(&g->out, " {\n");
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
    "static void opo_eprint(const char *s){ fputs(s, stderr); }\n"
    "static void opo_println_int(long long v){ printf(\"%lld\\n\", v); }\n"
    "static void opo_print_int(long long v){ printf(\"%lld\", v); }\n"
    "static void opo_println_f64(double v){ printf(\"%g\\n\", v); }\n"
    "static void opo_print_f64(double v){ printf(\"%g\", v); }\n"
    "static void opo_println_bool(bool v){ printf(\"%s\\n\", v?\"true\":\"false\"); }\n"
    "static void opo_print_bool(bool v){ fputs(v?\"true\":\"false\", stdout); }\n\n";

char *codegen_c(Node *root, Diagnostics *out) {
  Gen g = {0};
  g.d = out;

  /* pre-pass: record function return types for call inference */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind != ND_FUNC) continue;
    Node *ret = find_kid(it, ND_RET);
    bind_add(&g.funcs, &g.nfuncs, &g.funcs_cap, it->tok,
             ret ? ty_from_typename(ret->kids[0]) : TY_UNK);
  }

  emit(&g.out, RUNTIME);

  /* forward declarations so call order doesn't matter */
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && !name_is(root->kids[i]->tok, "main")) {
      gen_func_signature(&g, root->kids[i]);
      emit(&g.out, ";\n");
    }
  emit(&g.out, "\n");

  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && !name_is(root->kids[i]->tok, "main"))
      gen_func(&g, root->kids[i]);
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && name_is(root->kids[i]->tok, "main"))
      gen_func(&g, root->kids[i]);

  free(g.funcs);
  free(g.vars);
  if (out->error_count > 0) {
    free(g.out.s);
    return NULL;
  }
  return g.out.s;
}
