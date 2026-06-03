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
static void bemit(Buf *b, const char *s) {
  size_t l = strlen(s);
  buf_reserve(b, l);
  memcpy(b->s + b->n, s, l);
  b->n += l;
  b->s[b->n] = '\0';
}
static void bemit_tok(Buf *b, Token t) {
  buf_reserve(b, (size_t)t.len);
  memcpy(b->s + b->n, t.start, (size_t)t.len);
  b->n += (size_t)t.len;
  b->s[b->n] = '\0';
}

/* ------------------------------------------------------------------ */
/* Types & tables                                                      */
/* ------------------------------------------------------------------ */

typedef enum { TY_UNK, TY_INT, TY_FLOAT, TY_STR, TY_BOOL } Ty;

typedef struct {
  Token name;
  Ty ty;
  Token sname;    /* struct type name (len 0 if not a struct) */
  int is_ptr;
  Token opt_elem; /* element type name (len 0 if not an optional) */
} Binding;

typedef struct {
  Token name;
  Ty ty;
} FieldInfo;

typedef struct {
  Token name;
  int has_self, self_ptr;
  Ty ret;
} MethodInfo;

typedef struct {
  Token name;
  FieldInfo fields[64];
  int nfields;
  MethodInfo methods[64];
  int nmethods;
} StructInfo;

typedef struct {
  Token name;
  Token variants[128];
  int nvariants;
} EnumInfo;

typedef struct {
  Token name;
  Token variants[64];
  int arity[64];      /* payload field count per variant */
  Node *ftype[64][8]; /* payload field type nodes */
  int nvariants;
} TaggedInfo;

typedef struct {
  Token name;
  Ty ret;
  int throws;
  Node *res_type; /* success return type node (NULL if no return type) */
  Token res_name; /* success type name for Res_<name> (len 0 if none) */
  int res_void;   /* function has no return type */
} FuncInfo;

typedef struct {
  Token name;
  Node *type;
} ResInfo;

typedef struct {
  Buf out;
  Diagnostics *d;
  FuncInfo funcs[256];
  int nfuncs;
  StructInfo structs[64];
  int nstructs;
  EnumInfo enums[64];
  int nenums;
  TaggedInfo tagged[32]; /* tagged unions (enums with payloads) */
  int ntagged;
  Token opt_elems[64]; /* distinct optional element type names in the program */
  int nopt;
  Token errs[128];     /* error variant names; code = index + 1 */
  int nerr;
  ResInfo res[64];     /* distinct success types of throwing functions */
  int nres;
  Binding vars[256];
  int nvars;
  int self_ptr;       /* is `self` a pointer in the method being emitted? */
  Token ret_opt;      /* element type if the current function returns an optional */
  int cur_throw_kind; /* 0 = non-throwing, 1 = throws void, 2 = throws value */
  Token cur_res_name; /* success type name of the current throwing function */
  Node *cur_ret_type; /* return type node of the current function (NULL if void) */
  Node *defers[64];   /* deferred statements registered in the current function */
  int defer_err[64];  /* 1 if the corresponding entry is an errdefer */
  int ndefer;
  int in_main;        /* emitting main()'s body */
  int tmp;            /* counter for generated temporaries */
} Gen;

static int name_is(Token t, const char *w) {
  size_t l = strlen(w);
  return (size_t)t.len == l && memcmp(t.start, w, l) == 0;
}
static int tok_eq(Token a, Token b) {
  return a.len == b.len && a.len > 0 &&
         memcmp(a.start, b.start, (size_t)a.len) == 0;
}

static void unsupported(Gen *g, Token at, const char *what) {
  diag_add(g->d, DIAG_ERROR, CODEGEN_E_UNSUPPORTED, at,
           "code generation does not support %s yet", what);
}

static Binding *var_find(Gen *g, Token name) {
  for (int i = g->nvars - 1; i >= 0; i--)
    if (tok_eq(g->vars[i].name, name)) return &g->vars[i];
  return NULL;
}
static Ty var_ty(Gen *g, Token name) {
  Binding *b = var_find(g, name);
  return b ? b->ty : TY_UNK;
}
static void var_set(Gen *g, Token name, Ty ty, Token sname, int is_ptr) {
  if (g->nvars >= 256) return;
  g->vars[g->nvars++] = (Binding){name, ty, sname, is_ptr, (Token){0}};
}
static void var_set_opt(Gen *g, Token name, Ty elem_ty, Token elem) {
  if (g->nvars >= 256) return;
  g->vars[g->nvars++] = (Binding){name, elem_ty, (Token){0}, 0, elem};
}
static FuncInfo *func_info(Gen *g, Token name) {
  for (int i = 0; i < g->nfuncs; i++)
    if (tok_eq(g->funcs[i].name, name)) return &g->funcs[i];
  return NULL;
}
static Ty func_ret(Gen *g, Token name) {
  FuncInfo *fi = func_info(g, name);
  return fi ? fi->ret : TY_UNK;
}
static int err_code(Gen *g, Token name) {
  for (int i = 0; i < g->nerr; i++)
    if (tok_eq(g->errs[i], name)) return i + 1;
  return 0;
}
static void err_add(Gen *g, Token name) {
  if (err_code(g, name)) return;
  if (g->nerr < 128) g->errs[g->nerr++] = name;
}
static void res_add(Gen *g, Token name, Node *type) {
  for (int i = 0; i < g->nres; i++)
    if (tok_eq(g->res[i].name, name)) return;
  if (g->nres < 64) g->res[g->nres++] = (ResInfo){name, type};
}
static StructInfo *struct_find(Gen *g, Token name) {
  for (int i = 0; i < g->nstructs; i++)
    if (tok_eq(g->structs[i].name, name)) return &g->structs[i];
  return NULL;
}
static MethodInfo *method_find(StructInfo *s, Token name) {
  for (int i = 0; i < s->nmethods; i++)
    if (tok_eq(s->methods[i].name, name)) return &s->methods[i];
  return NULL;
}
static EnumInfo *enum_find(Gen *g, Token name) {
  for (int i = 0; i < g->nenums; i++)
    if (tok_eq(g->enums[i].name, name)) return &g->enums[i];
  return NULL;
}
static int enum_has_variant(EnumInfo *e, Token name) {
  for (int i = 0; i < e->nvariants; i++)
    if (tok_eq(e->variants[i], name)) return 1;
  return 0;
}
static TaggedInfo *tagged_find(Gen *g, Token name) {
  for (int i = 0; i < g->ntagged; i++)
    if (tok_eq(g->tagged[i].name, name)) return &g->tagged[i];
  return NULL;
}
static int tagged_variant(TaggedInfo *t, Token name) {
  for (int i = 0; i < t->nvariants; i++)
    if (tok_eq(t->variants[i], name)) return i;
  return -1;
}
/* if `init` is a tagged-union constructor (Enum.variant[(...)]), return the
 * enum name token, else a zero-length token. */
static Token tagged_ctor_enum(Gen *g, Node *init) {
  Node *m = NULL;
  if (init && init->kind == ND_CALL && init->kids[0]->kind == ND_MEMBER)
    m = init->kids[0];
  else if (init && init->kind == ND_MEMBER)
    m = init;
  if (m && m->kids[0]->kind == ND_IDENT) {
    TaggedInfo *ti = tagged_find(g, m->kids[0]->tok);
    if (ti && tagged_variant(ti, m->tok) >= 0) return ti->name;
  }
  return (Token){0};
}

static Ty ty_from_name(Token t) {
  const char *ints[] = {"i8",   "i16", "i32",  "i64",   "u8",  "u16",
                        "u32",  "u64", "usize","isize", "byte","char"};
  for (size_t i = 0; i < sizeof(ints) / sizeof(ints[0]); i++)
    if (name_is(t, ints[i])) return TY_INT;
  if (name_is(t, "f32") || name_is(t, "f64")) return TY_FLOAT;
  if (name_is(t, "bool")) return TY_BOOL;
  if (name_is(t, "string")) return TY_STR;
  return TY_UNK;
}
static Ty ty_from_typename(Node *type) {
  if (!type || type->kind != ND_TYPE_NAME) return TY_UNK;
  return ty_from_name(type->tok);
}

static const char *c_prim(Token t) {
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
static const char *c_from_ty(Ty t) {
  switch (t) {
    case TY_INT: return "long long";
    case TY_FLOAT: return "double";
    case TY_STR: return "const char*";
    case TY_BOOL: return "bool";
    default: return NULL;
  }
}

/* emit a C type for a type node (primitive, struct, or pointer) */
static void emit_ctype(Gen *g, Node *type) {
  if (!type) { bemit(&g->out, "void"); return; }
  if (type->kind == ND_TYPE_OPTIONAL) {
    bemit(&g->out, "Opt_");
    bemit_tok(&g->out, type->kids[0]->tok);
    return;
  }
  if (type->kind == ND_TYPE_PTR) {
    emit_ctype(g, type->kids[0]);
    bemit(&g->out, "*");
    return;
  }
  if (type->kind == ND_TYPE_NAME) {
    const char *c = c_prim(type->tok);
    if (c) { bemit(&g->out, c); return; }
    if (struct_find(g, type->tok) || enum_find(g, type->tok) ||
        tagged_find(g, type->tok)) {
      bemit_tok(&g->out, type->tok);
      return;
    }
    if (name_is(type->tok, "Context")) { bemit(&g->out, "void*"); return; }
  }
  bemit(&g->out, "long long"); /* best-effort fallback */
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

/* ------------------------------------------------------------------ */
/* Inference                                                           */
/* ------------------------------------------------------------------ */

/* the struct that a receiver expression has (var of struct type, or a type
 * name used for an associated call). NULL if unknown. */
static StructInfo *recv_struct(Gen *g, Node *recv) {
  if (recv->kind == ND_IDENT) {
    Binding *b = var_find(g, recv->tok);
    if (b && b->sname.len) return struct_find(g, b->sname);
    return struct_find(g, recv->tok); /* associated: Type.method(...) */
  }
  return NULL;
}

static Ty infer(Gen *g, Node *n) {
  switch (n->kind) {
    case ND_INT: return TY_INT;
    case ND_FLOAT: return TY_FLOAT;
    case ND_STRING: return TY_STR;
    case ND_BOOL: return TY_BOOL;
    case ND_IDENT: return var_ty(g, n->tok);
    case ND_ORELSE: return infer(g, n->kids[1]); /* yields the default's type */
    case ND_CALL: {
      Node *callee = n->kids[0];
      if (callee->kind == ND_IDENT) {
        if (name_is(callee->tok, "format")) return TY_STR;
        return func_ret(g, callee->tok);
      }
      if (callee->kind == ND_MEMBER) {
        StructInfo *s = recv_struct(g, callee->kids[0]);
        if (s) { MethodInfo *m = method_find(s, callee->tok); if (m) return m->ret; }
      }
      return TY_UNK;
    }
    case ND_UNARY:
      return n->tok.kind == TOK_BANG ? TY_BOOL : infer(g, n->kids[0]);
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
static void gen_stmt(Gen *g, Node *n);
static void emit_switch_ternary(Gen *g, Node *sw);
static void gen_switch_stmt(Gen *g, Node *sw);
static void emit_defers(Gen *g, int on_error);

static const char *print_base(Token name) {
  if (name_is(name, "println")) return "opo_println";
  if (name_is(name, "print")) return "opo_print";
  if (name_is(name, "eprintln")) return "opo_eprintln";
  if (name_is(name, "eprint")) return "opo_eprint";
  return NULL;
}
static Node *arg_value(Node *arg) { return arg->kids[arg->nkids - 1]; }

/* wrap a value/null into an Opt_<elem> literal (or copy an optional through) */
static void gen_opt_rhs(Gen *g, Token elem, Node *rhs) {
  if (rhs && rhs->kind == ND_IDENT) {
    Binding *b = var_find(g, rhs->tok);
    if (b && b->opt_elem.len) { gen_expr(g, rhs); return; } /* optional -> optional */
  }
  bemit(&g->out, "(Opt_");
  bemit_tok(&g->out, elem);
  if (!rhs || rhs->kind == ND_NULLLIT) {
    bemit(&g->out, "){ .has = false, .val = 0 }");
  } else {
    bemit(&g->out, "){ .has = true, .val = ");
    gen_expr(g, rhs);
    bemit(&g->out, " }");
  }
}

/* format("..{}..", a, b) -> opo_format("..%lld..", (long long)a, ...) */
static void gen_format(Gen *g, Node *n) {
  Node *args[64];
  int na = 0;
  for (int i = 1; i < n->nkids && na < 64; i++)
    if (n->kids[i]->kind == ND_ARG) args[na++] = arg_value(n->kids[i]);
  if (na == 0 || args[0]->kind != ND_STRING) {
    unsupported(g, n->tok, "format() with a non-literal format string");
    return;
  }
  Token f = args[0]->tok; /* includes surrounding quotes */
  bemit(&g->out, "opo_format(\"");
  int ai = 1; /* next value arg */
  Ty used[64];
  int nused = 0;
  for (int i = 1; i + 1 < f.len; i++) { /* skip the quotes */
    char c = f.start[i];
    if (c == '{' && i + 1 < f.len && f.start[i + 1] == '}') {
      Ty t = (ai < na) ? infer(g, args[ai]) : TY_STR;
      if (nused < 64) used[nused++] = t;
      ai++;
      i++; /* consume '}' */
      bemit(&g->out, t == TY_INT ? "%lld" : t == TY_FLOAT ? "%g" : "%s");
    } else if (c == '%') {
      bemit(&g->out, "%%");
    } else {
      char s[2] = {c, 0};
      bemit(&g->out, s);
    }
  }
  bemit(&g->out, "\"");
  for (int k = 0; k < nused; k++) {
    Node *a = args[k + 1];
    bemit(&g->out, ", ");
    if (used[k] == TY_INT) { bemit(&g->out, "(long long)("); gen_expr(g, a); bemit(&g->out, ")"); }
    else if (used[k] == TY_FLOAT) { bemit(&g->out, "(double)("); gen_expr(g, a); bemit(&g->out, ")"); }
    else if (used[k] == TY_BOOL) { bemit(&g->out, "(("); gen_expr(g, a); bemit(&g->out, ") ? \"true\" : \"false\")"); }
    else gen_expr(g, a);
  }
  bemit(&g->out, ")");
}

static void gen_structlit(Gen *g, Node *n) {
  bemit(&g->out, "(");
  bemit_tok(&g->out, n->kids[0]->tok); /* the type name */
  bemit(&g->out, "){");
  int printed = 0;
  for (int i = 1; i < n->nkids; i++) {
    Node *f = n->kids[i];
    if (printed++) bemit(&g->out, ", ");
    if (f->kind == ND_FIELDINIT) {
      bemit(&g->out, ".");
      bemit_tok(&g->out, f->tok);
      bemit(&g->out, " = ");
      gen_expr(g, f->kids[0]);
    } else {
      gen_expr(g, f); /* positional */
    }
  }
  bemit(&g->out, "}");
}

static void gen_call(Gen *g, Node *n) {
  Node *callee = n->kids[0];

  /* format(...) builtin */
  if (callee->kind == ND_IDENT && name_is(callee->tok, "format")) {
    gen_format(g, n);
    return;
  }

  /* tagged-union constructor: Enum.variant(args...) */
  if (callee->kind == ND_MEMBER && callee->kids[0]->kind == ND_IDENT) {
    TaggedInfo *ti = tagged_find(g, callee->kids[0]->tok);
    if (ti && tagged_variant(ti, callee->tok) >= 0) {
      bemit(&g->out, "(");
      bemit_tok(&g->out, ti->name);
      bemit(&g->out, "){ .tag = ");
      bemit_tok(&g->out, ti->name);
      bemit(&g->out, "_");
      bemit_tok(&g->out, callee->tok);
      int first = 1;
      for (int i = 1; i < n->nkids; i++) {
        if (n->kids[i]->kind != ND_ARG) continue;
        if (first) {
          bemit(&g->out, ", .u.");
          bemit_tok(&g->out, callee->tok);
          bemit(&g->out, " = { ");
          first = 0;
        } else {
          bemit(&g->out, ", ");
        }
        gen_expr(g, arg_value(n->kids[i]));
      }
      if (!first) bemit(&g->out, " }");
      bemit(&g->out, " }");
      return;
    }
  }

  /* print/println family */
  if (callee->kind == ND_MEMBER || callee->kind == ND_IDENT) {
    const char *base = print_base(callee->tok);
    if (base) {
      Node *arg = NULL;
      for (int i = 1; i < n->nkids; i++)
        if (n->kids[i]->kind == ND_ARG) { arg = arg_value(n->kids[i]); break; }
      Ty t = arg ? infer(g, arg) : TY_STR;
      const char *suffix = "";
      if (base[3] != 'e') /* numeric variants are stdout-only */
        suffix = (t == TY_INT) ? "_int" : (t == TY_FLOAT) ? "_f64"
               : (t == TY_BOOL) ? "_bool" : "";
      bemit(&g->out, base);
      bemit(&g->out, suffix);
      bemit(&g->out, "(");
      if (arg) gen_expr(g, arg); else bemit(&g->out, "\"\"");
      bemit(&g->out, ")");
      return;
    }
  }

  /* method / associated call: recv.method(args) */
  if (callee->kind == ND_MEMBER) {
    Node *recv = callee->kids[0];
    StructInfo *s = recv_struct(g, recv);
    MethodInfo *m = s ? method_find(s, callee->tok) : NULL;
    if (s && m) {
      int associated = (recv->kind == ND_IDENT && !var_find(g, recv->tok));
      Binding *rb = (recv->kind == ND_IDENT) ? var_find(g, recv->tok) : NULL;
      int recv_ptr = rb ? rb->is_ptr : 0;
      bemit_tok(&g->out, s->name);
      bemit(&g->out, "_");
      bemit_tok(&g->out, m->name);
      bemit(&g->out, "(");
      int printed = 0;
      if (m->has_self && !associated) {
        if (m->self_ptr) {
          if (!recv_ptr) bemit(&g->out, "&");
          gen_expr(g, recv);
        } else {
          if (recv_ptr) { bemit(&g->out, "(*"); gen_expr(g, recv); bemit(&g->out, ")"); }
          else gen_expr(g, recv);
        }
        printed = 1;
      }
      for (int i = 1; i < n->nkids; i++) {
        if (n->kids[i]->kind != ND_ARG) continue;
        if (printed++) bemit(&g->out, ", ");
        gen_expr(g, arg_value(n->kids[i]));
      }
      bemit(&g->out, ")");
      return;
    }
    unsupported(g, n->tok, "this method call");
    return;
  }

  /* plain function call */
  if (callee->kind == ND_IDENT) {
    bemit_tok(&g->out, callee->tok);
    bemit(&g->out, "(");
    int printed = 0;
    for (int i = 1; i < n->nkids; i++) {
      if (n->kids[i]->kind != ND_ARG) continue;
      if (printed++) bemit(&g->out, ", ");
      gen_expr(g, arg_value(n->kids[i]));
    }
    bemit(&g->out, ")");
    return;
  }
  unsupported(g, n->tok, "this call form");
}

static void gen_member(Gen *g, Node *n) {
  Node *base = n->kids[0];
  /* enum value: Color.red → Color_red */
  if (base->kind == ND_IDENT) {
    EnumInfo *e = enum_find(g, base->tok);
    if (e && enum_has_variant(e, n->tok)) {
      bemit_tok(&g->out, e->name);
      bemit(&g->out, "_");
      bemit_tok(&g->out, n->tok);
      return;
    }
    /* zero-payload tagged variant used as a value: Enum.variant */
    TaggedInfo *ti = tagged_find(g, base->tok);
    if (ti && tagged_variant(ti, n->tok) >= 0) {
      bemit(&g->out, "(");
      bemit_tok(&g->out, ti->name);
      bemit(&g->out, "){ .tag = ");
      bemit_tok(&g->out, ti->name);
      bemit(&g->out, "_");
      bemit_tok(&g->out, n->tok);
      bemit(&g->out, " }");
      return;
    }
  }
  int deref = 0;
  if (base->kind == ND_SELF) deref = g->self_ptr;
  else if (base->kind == ND_IDENT) {
    Binding *b = var_find(g, base->tok);
    if (b && b->is_ptr) deref = 1;
  }
  if (deref) { bemit(&g->out, "(*"); gen_expr(g, base); bemit(&g->out, ")"); }
  else gen_expr(g, base);
  bemit(&g->out, ".");
  bemit_tok(&g->out, n->tok);
}

static void gen_expr(Gen *g, Node *n) {
  switch (n->kind) {
    case ND_INT: case ND_FLOAT: case ND_BOOL: case ND_IDENT:
      bemit_tok(&g->out, n->tok);
      return;
    case ND_SELF: bemit(&g->out, "self"); return;
    case ND_STRING:
      if (n->tok.len >= 3 && n->tok.start[0] == '"' && n->tok.start[1] == '"') {
        unsupported(g, n->tok, "multi-line strings");
        return;
      }
      bemit_tok(&g->out, n->tok);
      return;
    case ND_BINARY: {
      const char *op = binop_c(n->tok.kind);
      if (!op) { unsupported(g, n->tok, "this operator"); return; }
      bemit(&g->out, "(");
      gen_expr(g, n->kids[0]);
      bemit(&g->out, " "); bemit(&g->out, op); bemit(&g->out, " ");
      gen_expr(g, n->kids[1]);
      bemit(&g->out, ")");
      return;
    }
    case ND_UNARY: {
      const char *op = unop_c(n->tok.kind);
      if (!op) { unsupported(g, n->tok, "this operator"); return; }
      bemit(&g->out, op);
      gen_expr(g, n->kids[0]);
      return;
    }
    case ND_MEMBER: gen_member(g, n); return;
    case ND_CALL: gen_call(g, n); return;
    case ND_STRUCTLIT: gen_structlit(g, n); return;
    case ND_SWITCH: emit_switch_ternary(g, n); return;
    case ND_ORELSE: /* a orelse b -> ((a).has ? (a).val : (b)) */
      bemit(&g->out, "((");
      gen_expr(g, n->kids[0]);
      bemit(&g->out, ").has ? (");
      gen_expr(g, n->kids[0]);
      bemit(&g->out, ").val : (");
      gen_expr(g, n->kids[1]);
      bemit(&g->out, "))");
      return;
    case ND_NULLLIT:
      unsupported(g, n->tok, "a bare null here (use it in an optional binding or `orelse`)");
      return;
    default: unsupported(g, n->tok, "this expression"); return;
  }
}

/* ------------------------------------------------------------------ */
/* error handling (throw / try / catch)                                */
/* ------------------------------------------------------------------ */

/* the throwing free function a call targets, or NULL */
static FuncInfo *call_target(Gen *g, Node *call) {
  if (call->kind == ND_CALL && call->kids[0]->kind == ND_IDENT)
    return func_info(g, call->kids[0]->tok);
  return NULL;
}

/* emit the integer error code of a throw operand (`error.X` → OpoErr_X) */
static void emit_err_code(Gen *g, Node *v) {
  if (v->kind == ND_MEMBER && v->kids[0]->kind == ND_IDENT &&
      name_is(v->kids[0]->tok, "error")) {
    bemit(&g->out, "OpoErr_");
    bemit_tok(&g->out, v->tok);
  } else {
    gen_expr(g, v); /* already an error code / variable */
  }
}

/* declare a guard temp holding a throwing call's result; name → `tmp` */
static FuncInfo *emit_guard(Gen *g, Node *call, char *tmp) {
  FuncInfo *fi = call_target(g, call);
  if (!fi || !fi->throws) {
    unsupported(g, call->tok, "try/catch on a non-throwing call");
    return NULL;
  }
  snprintf(tmp, 32, "__r%d", g->tmp++);
  if (fi->res_void) bemit(&g->out, "int ");
  else { bemit(&g->out, "Res_"); bemit_tok(&g->out, fi->res_name); bemit(&g->out, " "); }
  bemit(&g->out, tmp);
  bemit(&g->out, " = ");
  gen_expr(g, call);
  bemit(&g->out, ";\n");
  return fi;
}

/* emit the err test for a guard temp (`tmp` or `tmp.err`) */
static void emit_err_test(Gen *g, const char *tmp, int res_void) {
  bemit(&g->out, tmp);
  if (!res_void) bemit(&g->out, ".err");
}

/* `try call` — bind!=NULL declares bind->tok = the unwrapped value */
static void gen_try(Gen *g, Node *tryNode, Node *bind) {
  if (g->cur_throw_kind == 0) {
    unsupported(g, tryNode->tok, "`try` outside a throwing function");
    return;
  }
  char tmp[32];
  FuncInfo *fi = emit_guard(g, tryNode->kids[0], tmp);
  if (!fi) return;
  bemit(&g->out, "if (");
  emit_err_test(g, tmp, fi->res_void);
  bemit(&g->out, ") {\n");
  emit_defers(g, 1); /* error propagation runs defers + errdefers */
  bemit(&g->out, "return ");
  if (g->cur_throw_kind == 2) {
    bemit(&g->out, "(Res_");
    bemit_tok(&g->out, g->cur_res_name);
    bemit(&g->out, "){ .err = ");
    emit_err_test(g, tmp, fi->res_void);
    bemit(&g->out, " }");
  } else {
    emit_err_test(g, tmp, fi->res_void);
  }
  bemit(&g->out, ";\n}\n");
  if (bind) {
    if (fi->res_void) { unsupported(g, bind->tok, "binding the result of a void `try`"); return; }
    emit_ctype(g, fi->res_type);
    bemit(&g->out, " ");
    bemit_tok(&g->out, bind->tok);
    bemit(&g->out, " = ");
    bemit(&g->out, tmp);
    bemit(&g->out, ".value;\n");
    var_set(g, bind->tok, fi->ret, (Token){0}, 0);
  }
}

/* `call catch [(e)] handler` — bind!=NULL declares bind->tok */
static void gen_catch(Gen *g, Node *catchNode, Node *bind) {
  char tmp[32];
  FuncInfo *fi = emit_guard(g, catchNode->kids[0], tmp);
  if (!fi) return;
  Node *cap = (catchNode->nkids == 3) ? catchNode->kids[1] : NULL;
  Node *handler = catchNode->kids[catchNode->nkids - 1];

  if (bind) {
    if (fi->res_void) { unsupported(g, bind->tok, "binding a void-throwing catch"); return; }
    emit_ctype(g, fi->res_type);
    bemit(&g->out, " ");
    bemit_tok(&g->out, bind->tok);
    bemit(&g->out, ";\n");
  }
  bemit(&g->out, "if (");
  emit_err_test(g, tmp, fi->res_void);
  bemit(&g->out, ") {\n");
  if (cap) {
    bemit(&g->out, "const char* ");
    bemit_tok(&g->out, cap->tok);
    bemit(&g->out, " = opo_err_name(");
    emit_err_test(g, tmp, fi->res_void);
    bemit(&g->out, ");\n");
    var_set(g, cap->tok, TY_STR, (Token){0}, 0);
  }
  if (handler->kind == ND_BLOCK) {
    for (int i = 0; i < handler->nkids; i++) gen_stmt(g, handler->kids[i]);
  } else if (bind) {
    bemit_tok(&g->out, bind->tok);
    bemit(&g->out, " = ");
    gen_expr(g, handler);
    bemit(&g->out, ";\n");
  } else {
    gen_expr(g, handler);
    bemit(&g->out, ";\n");
  }
  bemit(&g->out, "}");
  if (bind) {
    bemit(&g->out, " else { ");
    bemit_tok(&g->out, bind->tok);
    bemit(&g->out, " = ");
    bemit(&g->out, tmp);
    bemit(&g->out, ".value; }");
    var_set(g, bind->tok, fi->ret, (Token){0}, 0);
  }
  bemit(&g->out, "\n");
}

/* emit registered defers in reverse (LIFO) order at a scope exit.
 * on_error: regular `defer`s always run; `errdefer`s run only on error. */
static void emit_defers(Gen *g, int on_error) {
  for (int i = g->ndefer - 1; i >= 0; i--) {
    if (g->defer_err[i] && !on_error) continue;
    gen_stmt(g, g->defers[i]->kids[0]);
  }
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

static void gen_stmt(Gen *g, Node *n) {
  switch (n->kind) {
    case ND_BLOCK:
      bemit(&g->out, "{\n");
      for (int i = 0; i < n->nkids; i++) gen_stmt(g, n->kids[i]);
      bemit(&g->out, "}\n");
      return;
    case ND_VARDECL: {
      Node *type = NULL, *init = NULL;
      for (int i = 0; i < n->nkids; i++) {
        NodeKind k = n->kids[i]->kind;
        if (k == ND_TYPE_NAME || k == ND_TYPE_PTR || k == ND_TYPE_OPTIONAL)
          type = n->kids[i];
        else init = n->kids[i];
      }
      /* error-handling initializers: `let x = try f()` / `let x = f() catch ...` */
      if (init && init->kind == ND_TRY) { gen_try(g, init, n); return; }
      if (init && init->kind == ND_CATCH) { gen_catch(g, init, n); return; }
      /* optional-typed variable: `var x: T? = null | value` */
      if (type && type->kind == ND_TYPE_OPTIONAL) {
        Token elem = type->kids[0]->tok;
        bemit(&g->out, "Opt_");
        bemit_tok(&g->out, elem);
        bemit(&g->out, " ");
        bemit_tok(&g->out, n->tok);
        bemit(&g->out, " = ");
        gen_opt_rhs(g, elem, init);
        bemit(&g->out, ";\n");
        var_set_opt(g, n->tok, ty_from_name(elem), elem);
        return;
      }
      /* struct/tagged-union variable (declared type, struct-literal, or ctor) */
      Token sname = (Token){0};
      if (type && type->kind == ND_TYPE_NAME &&
          (struct_find(g, type->tok) || tagged_find(g, type->tok)))
        sname = type->tok;
      else if (init && init->kind == ND_STRUCTLIT)
        sname = init->kids[0]->tok;
      else if (tagged_ctor_enum(g, init).len)
        sname = tagged_ctor_enum(g, init);
      if (sname.len) {
        bemit_tok(&g->out, sname);
        bemit(&g->out, " ");
        bemit_tok(&g->out, n->tok);
        if (init) { bemit(&g->out, " = "); gen_expr(g, init); }
        bemit(&g->out, ";\n");
        var_set(g, n->tok, TY_UNK, sname, 0);
        return;
      }
      Ty ty = type ? ty_from_typename(type) : (init ? infer(g, init) : TY_UNK);
      const char *ct = (type && type->kind == ND_TYPE_NAME) ? c_prim(type->tok) : NULL;
      if (!ct) ct = c_from_ty(ty);
      if (!ct) { unsupported(g, n->tok, "this variable type"); return; }
      bemit(&g->out, ct);
      bemit(&g->out, " ");
      bemit_tok(&g->out, n->tok);
      if (init) { bemit(&g->out, " = "); gen_expr(g, init); }
      bemit(&g->out, ";\n");
      var_set(g, n->tok, ty, (Token){0}, 0);
      return;
    }
    case ND_ASSIGN: {
      /* plain assignment to an optional var wraps the rhs into Opt_<elem> */
      if (n->tok.kind == TOK_EQ && n->kids[0]->kind == ND_IDENT) {
        Binding *b = var_find(g, n->kids[0]->tok);
        if (b && b->opt_elem.len) {
          gen_expr(g, n->kids[0]);
          bemit(&g->out, " = ");
          gen_opt_rhs(g, b->opt_elem, n->kids[1]);
          bemit(&g->out, ";\n");
          return;
        }
      }
      gen_expr(g, n->kids[0]);
      bemit(&g->out, " ");
      bemit_tok(&g->out, n->tok);
      bemit(&g->out, " ");
      gen_expr(g, n->kids[1]);
      bemit(&g->out, ";\n");
      return;
    }
    case ND_DEFER:
    case ND_ERRDEFER:
      if (g->ndefer < 64) {
        g->defer_err[g->ndefer] = (n->kind == ND_ERRDEFER);
        g->defers[g->ndefer++] = n;
      }
      return;
    case ND_THROW:
      emit_defers(g, 1); /* error exit: run defers + errdefers */
      if (g->cur_throw_kind == 2) {
        bemit(&g->out, "return (Res_");
        bemit_tok(&g->out, g->cur_res_name);
        bemit(&g->out, "){ .err = ");
        emit_err_code(g, n->kids[0]);
        bemit(&g->out, " };\n");
      } else {
        bemit(&g->out, "return ");
        emit_err_code(g, n->kids[0]);
        bemit(&g->out, ";\n");
      }
      return;
    case ND_RETURN: {
      /* success exit. with defers, capture the value first so cleanup runs
       * after the return value is computed. */
      if (g->ndefer > 0 && g->cur_throw_kind != 1 &&
          (g->cur_throw_kind == 2 || g->ret_opt.len || g->cur_ret_type)) {
        char r[32];
        snprintf(r, sizeof(r), "__ret%d", g->tmp++);
        if (g->cur_throw_kind == 2) { bemit(&g->out, "Res_"); bemit_tok(&g->out, g->cur_res_name); }
        else if (g->ret_opt.len) { bemit(&g->out, "Opt_"); bemit_tok(&g->out, g->ret_opt); }
        else emit_ctype(g, g->cur_ret_type);
        bemit(&g->out, " ");
        bemit(&g->out, r);
        bemit(&g->out, " = ");
        if (g->cur_throw_kind == 2) {
          bemit(&g->out, "(Res_"); bemit_tok(&g->out, g->cur_res_name);
          bemit(&g->out, "){ .err = 0, .value = ");
          if (n->nkids > 0) gen_expr(g, n->kids[0]); else bemit(&g->out, "0");
          bemit(&g->out, " }");
        } else if (g->ret_opt.len) {
          gen_opt_rhs(g, g->ret_opt, n->nkids > 0 ? n->kids[0] : NULL);
        } else {
          bemit(&g->out, "(");
          if (n->nkids > 0) gen_expr(g, n->kids[0]); else bemit(&g->out, "0");
          bemit(&g->out, ")");
        }
        bemit(&g->out, ";\n");
        emit_defers(g, 0);
        bemit(&g->out, "return ");
        bemit(&g->out, r);
        bemit(&g->out, ";\n");
        return;
      }
      emit_defers(g, 0); /* no return value depends on the defers */
      if (g->cur_throw_kind == 1) { bemit(&g->out, "return 0;\n"); return; }
      if (g->cur_throw_kind == 2) {
        bemit(&g->out, "return (Res_");
        bemit_tok(&g->out, g->cur_res_name);
        bemit(&g->out, "){ .err = 0, .value = ");
        if (n->nkids > 0) gen_expr(g, n->kids[0]); else bemit(&g->out, "0");
        bemit(&g->out, " };\n");
        return;
      }
      bemit(&g->out, "return");
      if (n->nkids > 0) {
        bemit(&g->out, " ");
        if (g->ret_opt.len) gen_opt_rhs(g, g->ret_opt, n->kids[0]);
        else gen_expr(g, n->kids[0]);
      } else if (g->in_main) {
        bemit(&g->out, " 0");
      }
      bemit(&g->out, ";\n");
      return;
    }
    case ND_EXPRSTMT:
      if (n->kids[0]->kind == ND_TRY) { gen_try(g, n->kids[0], NULL); return; }
      if (n->kids[0]->kind == ND_CATCH) { gen_catch(g, n->kids[0], NULL); return; }
      gen_expr(g, n->kids[0]);
      bemit(&g->out, ";\n");
      return;
    case ND_IF:
      bemit(&g->out, "if (");
      gen_expr(g, n->kids[0]);
      bemit(&g->out, ") ");
      gen_stmt(g, n->kids[1]);
      if (n->nkids > 2) { bemit(&g->out, "else "); gen_stmt(g, n->kids[2]); }
      return;
    case ND_IFLET: {
      /* if let name = opt { body } else { ... } */
      Node *subj = n->kids[0], *body = n->kids[1];
      if (subj->kind != ND_IDENT) { unsupported(g, n->tok, "if-let over a non-variable"); return; }
      Binding *b = var_find(g, subj->tok);
      if (!b || !b->opt_elem.len) { unsupported(g, n->tok, "if-let over a non-optional"); return; }
      Token elem = b->opt_elem;
      char tmp[32];
      snprintf(tmp, sizeof(tmp), "__opt%d", g->tmp++);
      bemit(&g->out, "{\nOpt_");
      bemit_tok(&g->out, elem);
      bemit(&g->out, " ");
      bemit(&g->out, tmp);
      bemit(&g->out, " = ");
      gen_expr(g, subj);
      bemit(&g->out, ";\nif (");
      bemit(&g->out, tmp);
      bemit(&g->out, ".has) {\n");
      const char *ct = c_from_ty(ty_from_name(elem));
      const char *cp = c_prim(elem);
      bemit(&g->out, cp ? cp : (ct ? ct : "long long"));
      bemit(&g->out, " ");
      bemit_tok(&g->out, n->tok); /* bound name */
      bemit(&g->out, " = ");
      bemit(&g->out, tmp);
      bemit(&g->out, ".val;\n");
      var_set(g, n->tok, ty_from_name(elem), (Token){0}, 0);
      for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
      bemit(&g->out, "}\n");
      if (n->nkids > 2) { bemit(&g->out, "else "); gen_stmt(g, n->kids[2]); }
      bemit(&g->out, "}\n");
      return;
    }
    case ND_WHILE:
      bemit(&g->out, "while (");
      gen_expr(g, n->kids[0]);
      bemit(&g->out, ") ");
      gen_stmt(g, n->kids[1]);
      return;
    case ND_LOOP:
      bemit(&g->out, "for (;;) ");
      gen_stmt(g, n->kids[0]);
      return;
    case ND_FOR: {
      Node *pat = n->kids[0], *iter = n->kids[1], *body = n->kids[2];
      if (pat->kind != ND_IDENT) { unsupported(g, n->tok, "destructuring for-loops"); return; }
      if (iter->kind != ND_RANGE) { unsupported(g, n->tok, "for-loops over non-ranges"); return; }
      var_set(g, pat->tok, TY_INT, (Token){0}, 0);
      const char *cmp = (iter->tok.kind == TOK_RANGE_CLOSED) ? "<=" : "<";
      bemit(&g->out, "for (long long ");
      bemit_tok(&g->out, pat->tok);
      bemit(&g->out, " = ");
      gen_expr(g, iter->kids[0]);
      bemit(&g->out, "; ");
      bemit_tok(&g->out, pat->tok);
      bemit(&g->out, " "); bemit(&g->out, cmp); bemit(&g->out, " ");
      gen_expr(g, iter->kids[1]);
      bemit(&g->out, "; ");
      bemit_tok(&g->out, pat->tok);
      bemit(&g->out, "++) ");
      gen_stmt(g, body);
      return;
    }
    case ND_BREAK:
      if (n->nkids > 0) { unsupported(g, n->tok, "break with a value"); return; }
      bemit(&g->out, "break;\n");
      return;
    case ND_CONTINUE:
      bemit(&g->out, "continue;\n");
      return;
    case ND_SWITCH:
      gen_switch_stmt(g, n);
      return;
    default:
      unsupported(g, n->tok, "this statement");
      return;
  }
}

/* ------------------------------------------------------------------ */
/* switch lowering (to ?: chains or if/else chains)                    */
/* ------------------------------------------------------------------ */

/* emit a boolean test of `subj` against one pattern */
static void emit_pat_cond(Gen *g, Node *subj, Node *pat) {
  if (pat->kind == ND_RANGE) {
    bemit(&g->out, "(");
    gen_expr(g, subj);
    bemit(&g->out, " >= ");
    gen_expr(g, pat->kids[0]);
    bemit(&g->out, " && ");
    gen_expr(g, subj);
    bemit(&g->out, pat->tok.kind == TOK_RANGE_CLOSED ? " <= " : " < ");
    gen_expr(g, pat->kids[1]);
    bemit(&g->out, ")");
  } else {
    bemit(&g->out, "(");
    gen_expr(g, subj);
    bemit(&g->out, " == ");
    gen_expr(g, pat);
    bemit(&g->out, ")");
  }
}

/* the disjunction of an arm's patterns: (p0 || p1 || ...) */
static void emit_arm_cond(Gen *g, Node *subj, Node *arm) {
  int npat = arm->nkids - 1; /* last kid is the body */
  bemit(&g->out, "(");
  for (int p = 0; p < npat; p++) {
    if (p) bemit(&g->out, " || ");
    emit_pat_cond(g, subj, arm->kids[p]);
  }
  bemit(&g->out, ")");
}

/* collect non-else arms (returns the else arm via *else_arm) */
static int collect_arms(Node *sw, Node **arms, Node **else_arm) {
  int n = 0;
  *else_arm = NULL;
  for (int i = 1; i < sw->nkids; i++) {
    Node *a = sw->kids[i];
    if (a->kind != ND_ARM) continue;
    if (a->flags & F_ELSE) *else_arm = a;
    else arms[n++] = a;
  }
  return n;
}

/* the tagged union a switch subject has, or NULL */
static TaggedInfo *subject_tagged(Gen *g, Node *subj) {
  if (subj->kind == ND_IDENT) {
    Binding *b = var_find(g, subj->tok);
    if (b && b->sname.len) return tagged_find(g, b->sname);
  }
  return NULL;
}

/* the variant name token of a tagged pattern (`circle` or `circle(r)`) */
static Token pattern_variant(Node *pat) {
  if (pat->kind == ND_CALL) return pat->kids[0]->tok;
  return pat->tok;
}

/* declare the payload bindings of a `variant(a, b)` pattern */
static void emit_tagged_bindings(Gen *g, Node *subj, TaggedInfo *ti, Node *pat) {
  if (pat->kind != ND_CALL) return;
  Token vname = pat->kids[0]->tok;
  int vi = tagged_variant(ti, vname);
  if (vi < 0) return;
  int f = 0;
  for (int i = 1; i < pat->nkids; i++) {
    if (pat->kids[i]->kind != ND_ARG) continue;
    Node *name = arg_value(pat->kids[i]);
    if (f < ti->arity[vi]) emit_ctype(g, ti->ftype[vi][f]);
    else bemit(&g->out, "long long");
    bemit(&g->out, " ");
    bemit_tok(&g->out, name->tok);
    bemit(&g->out, " = ");
    gen_expr(g, subj);
    bemit(&g->out, ".u.");
    bemit_tok(&g->out, vname);
    char fb[8];
    snprintf(fb, sizeof(fb), ".f%d", f);
    bemit(&g->out, fb);
    bemit(&g->out, ";\n");
    var_set(g, name->tok, f < ti->arity[vi] ? ty_from_typename(ti->ftype[vi][f]) : TY_UNK,
            (Token){0}, 0);
    f++;
  }
}

/* condition matching any of an arm's variant patterns: (s.tag==A || s.tag==B) */
static void emit_tagged_cond(Gen *g, Node *subj, TaggedInfo *ti, Node *arm) {
  int npat = arm->nkids - 1;
  bemit(&g->out, "(");
  for (int j = 0; j < npat; j++) {
    if (j) bemit(&g->out, " || ");
    bemit(&g->out, "(");
    gen_expr(g, subj);
    bemit(&g->out, ".tag == ");
    bemit_tok(&g->out, ti->name);
    bemit(&g->out, "_");
    bemit_tok(&g->out, pattern_variant(arm->kids[j]));
    bemit(&g->out, ")");
  }
  bemit(&g->out, ")");
}

/* pick a C result type for a tagged switch-expression by scanning all arms */
static const char *tagged_result_ctype(Gen *g, Node *sw) {
  int any_str = 0, any_int = 0, any_bool = 0;
  for (int i = 1; i < sw->nkids; i++) {
    Node *a = sw->kids[i];
    if (a->kind != ND_ARM) continue;
    Ty t = infer(g, a->kids[a->nkids - 1]);
    if (t == TY_FLOAT) return "double";
    if (t == TY_STR) any_str = 1;
    if (t == TY_BOOL) any_bool = 1;
    if (t == TY_INT) any_int = 1;
  }
  return any_str ? "const char*" : any_bool ? "bool" : any_int ? "long long" : "long long";
}

/* tagged switch as a statement-expression `({ ... })` (so arms can bind payloads) */
static void emit_tagged_switch(Gen *g, Node *sw, TaggedInfo *ti) {
  Node *subj = sw->kids[0];
  Node *arms[64], *else_arm;
  int na = collect_arms(sw, arms, &else_arm);
  char res[32];
  snprintf(res, sizeof(res), "__sw%d", g->tmp++);
  bemit(&g->out, "({ ");
  bemit(&g->out, tagged_result_ctype(g, sw));
  bemit(&g->out, " ");
  bemit(&g->out, res);
  bemit(&g->out, ";\n");
  for (int k = 0; k < na; k++) {
    int last_uncond = (k == na - 1 && !else_arm && k > 0);
    bemit(&g->out, k == 0 ? "if " : last_uncond ? "else " : "else if ");
    if (!last_uncond) { emit_tagged_cond(g, subj, ti, arms[k]); bemit(&g->out, " "); }
    bemit(&g->out, "{\n");
    if (arms[k]->nkids - 1 == 1) emit_tagged_bindings(g, subj, ti, arms[k]->kids[0]);
    bemit(&g->out, res);
    bemit(&g->out, " = (");
    gen_expr(g, arms[k]->kids[arms[k]->nkids - 1]);
    bemit(&g->out, ");\n}\n");
  }
  if (else_arm) {
    bemit(&g->out, "else {\n");
    bemit(&g->out, res);
    bemit(&g->out, " = (");
    gen_expr(g, else_arm->kids[else_arm->nkids - 1]);
    bemit(&g->out, ");\n}\n");
  }
  bemit(&g->out, res);
  bemit(&g->out, "; })");
}

/* switch as an expression → a chain of ?: (or a tagged statement-expression) */
static void emit_switch_ternary(Gen *g, Node *sw) {
  Node *subj = sw->kids[0];
  TaggedInfo *ti = subject_tagged(g, subj);
  if (ti) { emit_tagged_switch(g, sw, ti); return; }

  Node *arms[64], *else_arm;
  int na = collect_arms(sw, arms, &else_arm);

  Node *fallback;
  int conds;
  if (else_arm) { fallback = else_arm->kids[else_arm->nkids - 1]; conds = na; }
  else if (na > 0) { fallback = arms[na - 1]->kids[arms[na - 1]->nkids - 1]; conds = na - 1; }
  else { unsupported(g, sw->tok, "empty switch"); return; }

  for (int k = 0; k < conds; k++) {
    emit_arm_cond(g, subj, arms[k]);
    bemit(&g->out, " ? (");
    gen_expr(g, arms[k]->kids[arms[k]->nkids - 1]);
    bemit(&g->out, ") : ");
  }
  bemit(&g->out, "(");
  gen_expr(g, fallback);
  bemit(&g->out, ")");
}

/* a switch arm body in statement position (block or expression) */
static void gen_arm_body(Gen *g, Node *body) {
  if (body->kind == ND_BLOCK) gen_stmt(g, body);
  else { bemit(&g->out, "{ "); gen_expr(g, body); bemit(&g->out, "; }\n"); }
}

/* switch as a statement → if / else if / else */
static void gen_switch_stmt(Gen *g, Node *sw) {
  Node *subj = sw->kids[0];
  TaggedInfo *ti = subject_tagged(g, subj);
  Node *arms[64], *else_arm;
  int na = collect_arms(sw, arms, &else_arm);
  for (int k = 0; k < na; k++) {
    bemit(&g->out, k == 0 ? "if " : "else if ");
    if (ti) emit_tagged_cond(g, subj, ti, arms[k]);
    else emit_arm_cond(g, subj, arms[k]);
    bemit(&g->out, " {\n");
    if (ti && arms[k]->nkids - 1 == 1) emit_tagged_bindings(g, subj, ti, arms[k]->kids[0]);
    Node *body = arms[k]->kids[arms[k]->nkids - 1];
    if (body->kind == ND_BLOCK)
      for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
    else { gen_expr(g, body); bemit(&g->out, ";\n"); }
    bemit(&g->out, "}\n");
  }
  if (else_arm) {
    bemit(&g->out, "else ");
    gen_arm_body(g, else_arm->kids[else_arm->nkids - 1]);
  }
}

/* ------------------------------------------------------------------ */
/* Functions, methods, structs                                         */
/* ------------------------------------------------------------------ */

static Node *find_kid(Node *n, NodeKind k) {
  for (int i = 0; i < n->nkids; i++)
    if (n->kids[i]->kind == k) return n->kids[i];
  return NULL;
}
static Node *param_type(Node *param) {
  for (int i = 0; i < param->nkids; i++) {
    NodeKind k = param->kids[i]->kind;
    if (k == ND_TYPE_NAME || k == ND_TYPE_PTR || k == ND_TYPE_OPTIONAL ||
        k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY || k == ND_TYPE_MANYPTR)
      return param->kids[i];
  }
  return NULL;
}

/* free function signature (used for prototypes and definitions) */
static void gen_func_sig(Gen *g, Node *fn) {
  Node *ret = find_kid(fn, ND_RET);
  if (fn->flags & F_THROWS) {
    if (ret && ret->kids[0]->kind == ND_TYPE_NAME) {
      bemit(&g->out, "Res_");
      bemit_tok(&g->out, ret->kids[0]->tok);
    } else {
      bemit(&g->out, "int"); /* throws void → 0 = ok, else error code */
    }
  } else {
    emit_ctype(g, ret ? ret->kids[0] : NULL);
  }
  bemit(&g->out, " ");
  bemit_tok(&g->out, fn->tok);
  bemit(&g->out, "(");
  Node *params = find_kid(fn, ND_PARAMS);
  int printed = 0;
  if (params)
    for (int i = 0; i < params->nkids; i++) {
      Node *p = params->kids[i];
      if (printed++) bemit(&g->out, ", ");
      emit_ctype(g, param_type(p));
      bemit(&g->out, " ");
      bemit_tok(&g->out, p->tok);
    }
  if (!printed) bemit(&g->out, "void");
  bemit(&g->out, ")");
}

/* method signature: `Ret Struct_method(Struct[*] self, ...)` */
static void gen_method_sig(Gen *g, Token sname, Node *fn) {
  Node *ret = find_kid(fn, ND_RET);
  emit_ctype(g, ret ? ret->kids[0] : NULL);
  bemit(&g->out, " ");
  bemit_tok(&g->out, sname);
  bemit(&g->out, "_");
  bemit_tok(&g->out, fn->tok);
  bemit(&g->out, "(");
  Node *params = find_kid(fn, ND_PARAMS);
  int printed = 0;
  if (params)
    for (int i = 0; i < params->nkids; i++) {
      Node *p = params->kids[i];
      if (printed++) bemit(&g->out, ", ");
      if (name_is(p->tok, "self")) {
        bemit_tok(&g->out, sname);
        if (param_type(p) && param_type(p)->kind == ND_TYPE_PTR)
          bemit(&g->out, "*");
        bemit(&g->out, " self");
      } else {
        emit_ctype(g, param_type(p));
        bemit(&g->out, " ");
        bemit_tok(&g->out, p->tok);
      }
    }
  if (!printed) bemit(&g->out, "void");
  bemit(&g->out, ")");
}

static void seed_body(Gen *g, Node *fn, Token sname, int self_is_ptr) {
  g->nvars = 0;
  g->self_ptr = self_is_ptr;
  Node *ret = find_kid(fn, ND_RET);
  g->ret_opt = (ret && ret->kids[0]->kind == ND_TYPE_OPTIONAL)
                   ? ret->kids[0]->kids[0]->tok
                   : (Token){0};
  g->cur_throw_kind = (fn->flags & F_THROWS) ? (ret ? 2 : 1) : 0;
  g->cur_res_name = (ret && ret->kids[0]->kind == ND_TYPE_NAME)
                        ? ret->kids[0]->tok
                        : (Token){0};
  g->cur_ret_type = ret ? ret->kids[0] : NULL;
  g->ndefer = 0;
  g->in_main = 0;
  Node *params = find_kid(fn, ND_PARAMS);
  if (!params) return;
  for (int i = 0; i < params->nkids; i++) {
    Node *p = params->kids[i];
    Node *pt = param_type(p);
    Token ps = (Token){0};
    if (pt && pt->kind == ND_TYPE_OPTIONAL) {
      var_set_opt(g, p->tok, ty_from_name(pt->kids[0]->tok), pt->kids[0]->tok);
      continue;
    }
    int ptr = (pt && pt->kind == ND_TYPE_PTR);
    Node *named = (pt && pt->kind == ND_TYPE_PTR) ? pt->kids[0] : pt;
    if (named && named->kind == ND_TYPE_NAME &&
        (struct_find(g, named->tok) || tagged_find(g, named->tok)))
      ps = named->tok;
    if (name_is(p->tok, "self") && sname.len) { ps = sname; }
    var_set(g, p->tok, ty_from_typename(pt), ps, ptr);
  }
}

static void gen_body(Gen *g, Node *fn) {
  Node *body = find_kid(fn, ND_BLOCK);
  bemit(&g->out, " {\n");
  if (body)
    for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
  emit_defers(g, 0); /* defers run on fall-through (success) exit */
  bemit(&g->out, "}\n\n");
}

static void gen_free_func(Gen *g, Node *fn) {
  if (name_is(fn->tok, "main")) {
    seed_body(g, fn, (Token){0}, 0);
    g->in_main = 1;
    bemit(&g->out, "int main(void) {\n");
    /* main's capability params become unused zero locals so they can be passed on */
    Node *params = find_kid(fn, ND_PARAMS);
    if (params)
      for (int i = 0; i < params->nkids; i++) {
        Node *p = params->kids[i];
        emit_ctype(g, param_type(p));
        bemit(&g->out, " ");
        bemit_tok(&g->out, p->tok);
        bemit(&g->out, " = 0; (void)");
        bemit_tok(&g->out, p->tok);
        bemit(&g->out, ";\n");
      }
    Node *body = find_kid(fn, ND_BLOCK);
    if (body)
      for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
    emit_defers(g, 0);
    bemit(&g->out, "return 0;\n}\n\n");
    return;
  }
  seed_body(g, fn, (Token){0}, 0);
  gen_func_sig(g, fn);
  gen_body(g, fn);
}

static void gen_struct_def(Gen *g, Node *st) {
  bemit(&g->out, "typedef struct {\n");
  for (int i = 0; i < st->nkids; i++) {
    Node *m = st->kids[i];
    if (m->kind != ND_FIELD) continue;
    bemit(&g->out, "  ");
    emit_ctype(g, param_type(m)); /* field type lives like a param type */
    bemit(&g->out, " ");
    bemit_tok(&g->out, m->tok);
    bemit(&g->out, ";\n");
  }
  bemit(&g->out, "} ");
  bemit_tok(&g->out, st->tok);
  bemit(&g->out, ";\n\n");
}

/* a variant's explicit value (`= expr`), or NULL */
static Node *variant_value(Node *v) {
  for (int i = 0; i < v->nkids; i++) {
    NodeKind k = v->kids[i]->kind;
    int is_type = (k == ND_TYPE_NAME || k == ND_TYPE_PTR || k == ND_TYPE_OPTIONAL ||
                   k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY || k == ND_TYPE_MANYPTR);
    if (!is_type) return v->kids[i];
  }
  return NULL;
}
/* a plain enum has no payload (no variant carries a type) */
static int is_plain_enum(Node *en) {
  for (int i = 0; i < en->nkids; i++) {
    Node *v = en->kids[i];
    if (v->kind != ND_VARIANT) continue;
    for (int j = 0; j < v->nkids; j++) {
      NodeKind k = v->kids[j]->kind;
      if (k == ND_TYPE_NAME || k == ND_TYPE_PTR || k == ND_TYPE_OPTIONAL ||
          k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY || k == ND_TYPE_MANYPTR)
        return 0;
    }
  }
  return 1;
}

static void gen_enum_def(Gen *g, Node *en) {
  bemit(&g->out, "typedef enum {\n");
  for (int i = 0; i < en->nkids; i++) {
    Node *v = en->kids[i];
    if (v->kind != ND_VARIANT) continue;
    bemit(&g->out, "  ");
    bemit_tok(&g->out, en->tok);
    bemit(&g->out, "_");
    bemit_tok(&g->out, v->tok);
    Node *val = variant_value(v);
    if (val) { bemit(&g->out, " = "); gen_expr(g, val); }
    bemit(&g->out, ",\n");
  }
  bemit(&g->out, "} ");
  bemit_tok(&g->out, en->tok);
  bemit(&g->out, ";\n\n");
}

/* tagged union → tag enum + struct { tag; union { per-variant payload } u; } */
static void gen_tagged_def(Gen *g, TaggedInfo *ti) {
  bemit(&g->out, "typedef enum {");
  for (int i = 0; i < ti->nvariants; i++) {
    bemit(&g->out, i ? ", " : " ");
    bemit_tok(&g->out, ti->name);
    bemit(&g->out, "_");
    bemit_tok(&g->out, ti->variants[i]);
  }
  bemit(&g->out, " } ");
  bemit_tok(&g->out, ti->name);
  bemit(&g->out, "Tag;\n");

  bemit(&g->out, "typedef struct {\n  ");
  bemit_tok(&g->out, ti->name);
  bemit(&g->out, "Tag tag;\n  union {\n");
  for (int i = 0; i < ti->nvariants; i++) {
    if (ti->arity[i] == 0) continue;
    bemit(&g->out, "    struct { ");
    for (int f = 0; f < ti->arity[i]; f++) {
      emit_ctype(g, ti->ftype[i][f]);
      char fb[12];
      snprintf(fb, sizeof(fb), " f%d; ", f);
      bemit(&g->out, fb);
    }
    bemit(&g->out, "} ");
    bemit_tok(&g->out, ti->variants[i]);
    bemit(&g->out, ";\n");
  }
  bemit(&g->out, "  } u;\n} ");
  bemit_tok(&g->out, ti->name);
  bemit(&g->out, ";\n\n");
}

/* ------------------------------------------------------------------ */
/* Table building                                                      */
/* ------------------------------------------------------------------ */

static void record_enum(Gen *g, Node *en) {
  if (g->nenums >= 64) return;
  EnumInfo *ei = &g->enums[g->nenums++];
  ei->name = en->tok;
  ei->nvariants = 0;
  for (int i = 0; i < en->nkids; i++)
    if (en->kids[i]->kind == ND_VARIANT && ei->nvariants < 128)
      ei->variants[ei->nvariants++] = en->kids[i]->tok;
}

static int type_node(NodeKind k) {
  return k == ND_TYPE_NAME || k == ND_TYPE_PTR || k == ND_TYPE_OPTIONAL ||
         k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY || k == ND_TYPE_MANYPTR;
}

static void record_tagged(Gen *g, Node *en) {
  if (g->ntagged >= 32) return;
  TaggedInfo *ti = &g->tagged[g->ntagged++];
  ti->name = en->tok;
  ti->nvariants = 0;
  for (int i = 0; i < en->nkids; i++) {
    Node *v = en->kids[i];
    if (v->kind != ND_VARIANT || ti->nvariants >= 64) continue;
    int idx = ti->nvariants++;
    ti->variants[idx] = v->tok;
    int a = 0;
    for (int j = 0; j < v->nkids && a < 8; j++)
      if (type_node(v->kids[j]->kind)) ti->ftype[idx][a++] = v->kids[j];
    ti->arity[idx] = a;
  }
}

static void record_struct(Gen *g, Node *st) {
  if (g->nstructs >= 64) return;
  StructInfo *si = &g->structs[g->nstructs++];
  memset(si, 0, sizeof(*si));
  si->name = st->tok;
  for (int i = 0; i < st->nkids; i++) {
    Node *m = st->kids[i];
    if (m->kind == ND_FIELD && si->nfields < 64) {
      si->fields[si->nfields].name = m->tok;
      si->fields[si->nfields].ty = ty_from_typename(param_type(m));
      si->nfields++;
    } else if (m->kind == ND_FUNC && si->nmethods < 64) {
      MethodInfo *mi = &si->methods[si->nmethods++];
      mi->name = m->tok;
      Node *ret = find_kid(m, ND_RET);
      mi->ret = ret ? ty_from_typename(ret->kids[0]) : TY_UNK;
      Node *params = find_kid(m, ND_PARAMS);
      mi->has_self = mi->self_ptr = 0;
      if (params && params->nkids > 0 && name_is(params->kids[0]->tok, "self")) {
        mi->has_self = 1;
        Node *pt = param_type(params->kids[0]);
        mi->self_ptr = (pt && pt->kind == ND_TYPE_PTR);
      }
    }
  }
}

/* collect every primitive optional element type used anywhere in the tree */
static void opt_add(Gen *g, Token elem) {
  if (!c_prim(elem)) return; /* only primitive optionals this slice */
  for (int i = 0; i < g->nopt; i++)
    if (tok_eq(g->opt_elems[i], elem)) return;
  if (g->nopt < 64) g->opt_elems[g->nopt++] = elem;
}
static void collect_optionals(Gen *g, Node *n) {
  if (!n) return;
  if (n->kind == ND_TYPE_OPTIONAL && n->nkids > 0 &&
      n->kids[0]->kind == ND_TYPE_NAME)
    opt_add(g, n->kids[0]->tok);
  for (int i = 0; i < n->nkids; i++) collect_optionals(g, n->kids[i]);
}
static void gen_opt_defs(Gen *g) {
  for (int i = 0; i < g->nopt; i++) {
    bemit(&g->out, "typedef struct { bool has; ");
    bemit(&g->out, c_prim(g->opt_elems[i]));
    bemit(&g->out, " val; } Opt_");
    bemit_tok(&g->out, g->opt_elems[i]);
    bemit(&g->out, ";\n");
  }
  if (g->nopt) bemit(&g->out, "\n");
}

/* gather error variant names from error sets and `error.X` references */
static void collect_errors(Gen *g, Node *n) {
  if (!n) return;
  if (n->kind == ND_ERRORSET) {
    for (int i = 0; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ERRVARIANT) err_add(g, n->kids[i]->tok);
  } else if (n->kind == ND_MEMBER && n->kids[0]->kind == ND_IDENT &&
             name_is(n->kids[0]->tok, "error")) {
    err_add(g, n->tok);
  }
  for (int i = 0; i < n->nkids; i++) collect_errors(g, n->kids[i]);
}

static void gen_err_defs(Gen *g) {
  if (!g->nerr) return;
  bemit(&g->out, "typedef enum { OpoErr_ok = 0");
  for (int i = 0; i < g->nerr; i++) {
    bemit(&g->out, ", OpoErr_");
    bemit_tok(&g->out, g->errs[i]);
  }
  bemit(&g->out, " } OpoErr;\n");
  bemit(&g->out, "static const char *opo_err_name(int c){ switch (c) {\n");
  for (int i = 0; i < g->nerr; i++) {
    bemit(&g->out, "  case OpoErr_");
    bemit_tok(&g->out, g->errs[i]);
    bemit(&g->out, ": return \"");
    bemit_tok(&g->out, g->errs[i]);
    bemit(&g->out, "\";\n");
  }
  bemit(&g->out, "  default: return \"error\";\n} }\n\n");
}

/* Res_<T> result structs for throwing functions that return a value */
static void gen_res_defs(Gen *g) {
  for (int i = 0; i < g->nres; i++) {
    bemit(&g->out, "typedef struct { int err; ");
    emit_ctype(g, g->res[i].type);
    bemit(&g->out, " value; } Res_");
    bemit_tok(&g->out, g->res[i].name);
    bemit(&g->out, ";\n");
  }
  if (g->nres) bemit(&g->out, "\n");
}

static const char *RUNTIME =
    "/* generated by the opossum compiler */\n"
    "#include <stdio.h>\n"
    "#include <stdint.h>\n"
    "#include <stddef.h>\n"
    "#include <stdbool.h>\n"
    "#include <stdarg.h>\n\n"
    "static const char *opo_format(const char *fmt, ...){\n"
    "  static char pool[8][1024]; static int idx = 0;\n"
    "  char *buf = pool[idx]; idx = (idx + 1) & 7;\n"
    "  va_list ap; va_start(ap, fmt); vsnprintf(buf, 1024, fmt, ap); va_end(ap);\n"
    "  return buf;\n}\n"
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
  Gen *g = calloc(1, sizeof(Gen));
  g->d = out;

  /* pre-pass: tables */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind == ND_FUNC && g->nfuncs < 256) {
      Node *ret = find_kid(it, ND_RET);
      FuncInfo *fi = &g->funcs[g->nfuncs++];
      fi->name = it->tok;
      fi->throws = (it->flags & F_THROWS) != 0;
      fi->res_type = ret ? ret->kids[0] : NULL;
      fi->res_void = (ret == NULL);
      fi->ret = ret ? ty_from_typename(ret->kids[0]) : TY_UNK;
      fi->res_name = (ret && ret->kids[0]->kind == ND_TYPE_NAME)
                         ? ret->kids[0]->tok : (Token){0};
      if (fi->throws && ret && ret->kids[0]->kind == ND_TYPE_NAME)
        res_add(g, ret->kids[0]->tok, ret->kids[0]);
    } else if (it->kind == ND_STRUCT) {
      record_struct(g, it);
    } else if (it->kind == ND_ENUM) {
      if (is_plain_enum(it)) record_enum(g, it);
      else record_tagged(g, it);
    }
  }
  collect_optionals(g, root);
  collect_errors(g, root);

  bemit(&g->out, RUNTIME);

  /* optional, error, enum, tagged-union, struct, then result typedefs */
  gen_opt_defs(g);
  gen_err_defs(g);
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_ENUM && is_plain_enum(root->kids[i]))
      gen_enum_def(g, root->kids[i]);
  for (int i = 0; i < g->ntagged; i++) gen_tagged_def(g, &g->tagged[i]);
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_STRUCT) gen_struct_def(g, root->kids[i]);
  gen_res_defs(g);

  /* forward declarations: free funcs (non-main) + methods */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind == ND_FUNC && !name_is(it->tok, "main")) {
      gen_func_sig(g, it);
      bemit(&g->out, ";\n");
    } else if (it->kind == ND_STRUCT) {
      for (int j = 0; j < it->nkids; j++)
        if (it->kids[j]->kind == ND_FUNC) {
          gen_method_sig(g, it->tok, it->kids[j]);
          bemit(&g->out, ";\n");
        }
    }
  }
  bemit(&g->out, "\n");

  /* method definitions */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind != ND_STRUCT) continue;
    for (int j = 0; j < it->nkids; j++) {
      Node *m = it->kids[j];
      if (m->kind != ND_FUNC) continue;
      Node *params = find_kid(m, ND_PARAMS);
      int self_ptr = 0;
      if (params && params->nkids > 0 && name_is(params->kids[0]->tok, "self")) {
        Node *pt = param_type(params->kids[0]);
        self_ptr = (pt && pt->kind == ND_TYPE_PTR);
      }
      seed_body(g, m, it->tok, self_ptr);
      gen_method_sig(g, it->tok, m);
      gen_body(g, m);
    }
  }

  /* free function definitions, main last */
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && !name_is(root->kids[i]->tok, "main"))
      gen_free_func(g, root->kids[i]);
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && name_is(root->kids[i]->tok, "main"))
      gen_free_func(g, root->kids[i]);

  char *result = g->out.s;
  int had_errors = out->error_count > 0;
  free(g);
  if (had_errors) { free(result); return NULL; }
  return result;
}
