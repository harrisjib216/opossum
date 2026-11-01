#include "mono.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static int tok_eq(Token a, Token b) {
  return a.len == b.len && a.len > 0 &&
         memcmp(a.start, b.start, (size_t)a.len) == 0;
}
static int tok_is(Token t, const char *s);

/* a token whose text is a freshly heap-allocated string (leaked; the compiler
 * is short-lived). Used for mangled names. */
static Token tok_owned(const char *s, int len) {
  char *buf = malloc((size_t)len + 1);
  memcpy(buf, s, (size_t)len);
  buf[len] = '\0';
  Token t = (Token){0};
  t.kind = TOK_IDENT;
  t.start = buf;
  t.len = len;
  return t;
}

/* deep copy of a subtree */
static Node *node_clone(const Node *n) {
  if (!n) return NULL;
  Node *c = node_new(n->kind, n->tok);
  c->flags = n->flags;
  c->file = n->file;
  for (int i = 0; i < n->nkids; i++) node_add(c, node_clone(n->kids[i]));
  return c;
}

static Node *find_child(Node *n, NodeKind k) {
  for (int i = 0; i < n->nkids; i++)
    if (n->kids[i]->kind == k) return n->kids[i];
  return NULL;
}

/* ------------------------------------------------------------------ */
/* generic declaration table                                           */
/* ------------------------------------------------------------------ */

typedef struct {
  Token name;
  Node *decl;         /* the generic STRUCT node */
  Token params[8];
  int nparams;
} Generic;

typedef struct {
  Token name;
  Node *decl;    /* the generic FUNC node */
  Token tvars[8]; /* type variables: explicit <T> params + protocol names used */
  int ntv;
} GFunc;

typedef struct {
  Generic gens[64];
  int ngen;
  Token allparams[128]; /* every type-parameter name in the program */
  int nallparams;
  char *done[256];      /* mangled names already materialized */
  int ndone;
  Node *monos[256];     /* generated specialized decls */
  int nmono;
  Token protocols[32];  /* protocol names (act as type variables) */
  int nproto;
  Token enums[64];      /* enum names (for array-literal element inference) */
  int nenum;
  GFunc gfuncs[64];
  int ngfunc;
  Node *fdecls[256];    /* every top-level function, for return-type lookup */
  Node *root;           /* the program: its structs, for field and method types */
  int nfdecl;
} Mono;

static int name_in(Token *arr, int n, Token t) {
  for (int i = 0; i < n; i++) if (tok_eq(arr[i], t)) return 1;
  return 0;
}

static Generic *find_generic(Mono *m, Token name) {
  for (int i = 0; i < m->ngen; i++)
    if (tok_eq(m->gens[i].name, name)) return &m->gens[i];
  return NULL;
}

/* is `t` the name of some generic type parameter (i.e. not a concrete type)? */
static int is_param_name(Mono *m, Token t) {
  for (int i = 0; i < m->nallparams; i++)
    if (tok_eq(m->allparams[i], t)) return 1;
  return 0;
}

static int already_done(Mono *m, const char *name) {
  for (int i = 0; i < m->ndone; i++)
    if (strcmp(m->done[i], name) == 0) return 1;
  return 0;
}

/* ------------------------------------------------------------------ */
/* mangling                                                            */
/* ------------------------------------------------------------------ */

/* "Box" + <i32,string> -> "Box_i32_string" (owned token). A parameterized
 * argument contributes its own arguments too, so `Box<List<i64>>` and
 * `Box<List<string>>` are two specializations rather than one `Box_List`
 * holding whichever was seen first. `args` is TYPE_ARGS */
/* A mangled name grows on the heap to its whole length. It was built in a
 * 256-byte buffer: `mangle` cut a long one short, so two specializations
 * sharing their first 255 bytes were one name, and `mangle_gfunc` kept adding
 * snprintf's would-be length, so a generic function name past about 250
 * characters wrote past the buffer. */
typedef struct { char *s; int n, cap; } MName;
static void mname_put(MName *b, const char *s, int len) {
  if (b->n + len + 1 > b->cap) {
    while (b->n + len + 1 > b->cap) b->cap = b->cap ? b->cap * 2 : 64;
    b->s = realloc(b->s, (size_t)b->cap);
  }
  memcpy(b->s + b->n, s, (size_t)len);
  b->n += len;
}
static Token mname_token(MName *b) {
  Token t = tok_owned(b->s ? b->s : "", b->n);
  free(b->s);
  return t;
}
static void mangle_arg(MName *b, Node *a) {
  mname_put(b, "_", 1);
  mname_put(b, a->tok.start, a->tok.len);
  Node *sub = find_child(a, ND_TYPE_ARGS);
  if (!sub) return;
  for (int i = 0; i < sub->nkids; i++) mangle_arg(b, sub->kids[i]);
}
static Token mangle(Token base, Node *args) {
  MName b = {0};
  mname_put(&b, base.start, base.len);
  for (int i = 0; i < args->nkids; i++) mangle_arg(&b, args->kids[i]);
  return mname_token(&b);
}

/* ------------------------------------------------------------------ */
/* substitution: param name -> concrete type token                     */
/* ------------------------------------------------------------------ */

typedef struct { Token param, concrete; Node *cnode; } Bind;

/* replace, in place, every TYPE_NAME/IDENT/GENERIC token that names a bound
 * parameter with its concrete type token — and, when the concrete type carries
 * type arguments of its own, with those too: `T` bound to `List<i64>` has to
 * become `List<i64>`, not a bare `List` whose element type is then unknown. */
static void subst(Node *n, Bind *b, int nb) {
  if (!n) return;
  if (n->kind == ND_TYPE_NAME || n->kind == ND_IDENT || n->kind == ND_GENERIC) {
    for (int i = 0; i < nb; i++)
      if (tok_eq(n->tok, b[i].param)) {
        n->tok = b[i].concrete;
        Node *sub = b[i].cnode ? find_child(b[i].cnode, ND_TYPE_ARGS) : NULL;
        if (sub && n->kind != ND_IDENT && !find_child(n, ND_TYPE_ARGS))
          node_add(n, node_clone(sub));
        break;
      }
  }
  for (int i = 0; i < n->nkids; i++) subst(n->kids[i], b, nb);
}

/* ------------------------------------------------------------------ */
/* collecting instantiations + materializing specializations           */
/* ------------------------------------------------------------------ */

/* a node is a generic use if it's `Name<args...>`: an ND_GENERIC, or an
 * ND_TYPE_NAME carrying a TYPE_ARGS child. Returns the TYPE_ARGS node or NULL. */
static Node *generic_args(Node *n) {
  if (n->kind == ND_GENERIC) return find_child(n, ND_TYPE_ARGS);
  if (n->kind == ND_TYPE_NAME) return find_child(n, ND_TYPE_ARGS);
  return NULL;
}

/* all type-args concrete (no unresolved parameter)? */
static int args_concrete(Mono *m, Node *args) {
  for (int i = 0; i < args->nkids; i++)
    if (is_param_name(m, args->kids[i]->tok)) return 0;
  return 1;
}

static void materialize(Mono *m, Generic *g, Node *args);

/* scan a subtree for concrete instantiations of generic structs, materializing
 * each the first time it's seen (drives the worklist to a fixpoint) */
static void collect(Mono *m, Node *n) {
  if (!n) return;
  Node *args = generic_args(n);
  if (args) {
    Generic *g = find_generic(m, n->tok);
    if (g && g->nparams == args->nkids && args_concrete(m, args)) {
      Token mn = mangle(n->tok, args);
      if (!already_done(m, mn.start)) materialize(m, g, args);
    }
  }
  for (int i = 0; i < n->nkids; i++) collect(m, n->kids[i]);
}

/* clone the generic decl, substitute params, rename to the mangled name, and
 * record it; then scan the clone for further (nested) instantiations. */
static void materialize(Mono *m, Generic *g, Node *args) {
  Token mn = mangle(g->name, args);
  if (m->ndone < 256) m->done[m->ndone++] = (char *)mn.start;

  Bind binds[8];
  int nb = g->nparams < 8 ? g->nparams : 8;
  for (int i = 0; i < nb; i++) {
    binds[i].param = g->params[i];
    binds[i].concrete = args->kids[i]->tok;
    binds[i].cnode = args->kids[i];
  }

  Node *clone = node_clone(g->decl);
  /* drop the GENERICS child so it reads as a plain struct */
  int w = 0;
  for (int i = 0; i < clone->nkids; i++)
    if (clone->kids[i]->kind != ND_GENERICS) clone->kids[w++] = clone->kids[i];
  clone->nkids = w;
  subst(clone, binds, nb);
  clone->tok = mn; /* the specialized struct's name */

  if (m->nmono < 256) m->monos[m->nmono++] = clone;
  collect(m, clone); /* nested generic uses inside the specialization */
}

/* ------------------------------------------------------------------ */
/* rewrite instantiation sites to the mangled plain name               */
/* ------------------------------------------------------------------ */

static void rewrite(Mono *m, Node *n) {
  if (!n) return;
  Node *args = generic_args(n);
  if (args) {
    Generic *g = find_generic(m, n->tok);
    if (g && g->nparams == args->nkids && args_concrete(m, args)) {
      Token mn = mangle(n->tok, args);
      /* strip the TYPE_ARGS child and rename to the mangled type */
      int w = 0;
      for (int i = 0; i < n->nkids; i++)
        if (n->kids[i]->kind != ND_TYPE_ARGS) n->kids[w++] = n->kids[i];
      n->nkids = w;
      n->tok = mn;
      /* a `Name<..>` used as a value/receiver becomes a plain identifier */
      if (n->kind == ND_GENERIC) n->kind = ND_IDENT;
    }
  }
  for (int i = 0; i < n->nkids; i++) rewrite(m, n->kids[i]);
}

/* ================================================================== */
/* generic FUNCTION specialization (needs a little type inference)     */
/* ================================================================== */

/* a lightweight per-body type environment: name -> type / slice-of-type */
typedef struct { Token name, type, elem; int is_slice; } EnvV;
typedef struct {
  EnvV v[128];
  int n;
  Token self_type; /* the struct whose method this is ({0} in a free function) */
} Env;

static void env_set(Env *e, Token name, Token type, int is_slice, Token elem) {
  if (e->n < 128) e->v[e->n++] = (EnvV){name, type, elem, is_slice};
}
static EnvV *env_get(Env *e, Token name) {
  for (int i = e->n - 1; i >= 0; i--)
    if (tok_eq(e->v[i].name, name)) return &e->v[i];
  return NULL;
}

static GFunc *find_gfunc(Mono *m, Token name) {
  for (int i = 0; i < m->ngfunc; i++)
    if (tok_eq(m->gfuncs[i].name, name)) return &m->gfuncs[i];
  return NULL;
}

static Node *param_type_node(Node *param) {
  for (int i = 0; i < param->nkids; i++) {
    NodeKind k = param->kids[i]->kind;
    if (k == ND_TYPE_NAME || k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY ||
        k == ND_TYPE_PTR || k == ND_TYPE_OPTIONAL)
      return param->kids[i];
  }
  return NULL;
}

/* a Token naming a built-in type, pointing at a static string */
static Token tok_type(const char *s) {
  Token t = (Token){0};
  t.kind = TOK_IDENT;
  t.start = s;
  t.len = (int)strlen(s);
  return t;
}

/* the concrete type of a literal, or a zero token if it isn't one */
static Token literal_type(Node *n) {
  switch (n->kind) {
    case ND_INT:       return tok_type("i64");
    case ND_FLOAT:     return tok_type("f64");
    case ND_STRING:
    case ND_RAWSTRING: return tok_type("string");
    case ND_BOOL:      return tok_type("bool");
    case ND_CHAR:      return tok_type("char");
    default:           return (Token){0};
  }
}

/* the type a declaration's annotation names, if it's a plain `Name` */
static Token annot_type(Node *decl) {
  for (int i = 0; i < decl->nkids; i++)
    if (decl->kids[i]->kind == ND_TYPE_NAME && !find_child(decl->kids[i], ND_TYPE_ARGS))
      return decl->kids[i]->tok;
  return (Token){0};
}

/* the plain type name a function returns, or a zero token */
static Token ret_type_name(Node *fn) {
  Node *ret = find_child(fn, ND_RET);
  if (ret && ret->nkids > 0 && ret->kids[0]->kind == ND_TYPE_NAME &&
      !find_child(ret->kids[0], ND_TYPE_ARGS))
    return ret->kids[0]->tok;
  return (Token){0};
}

static Node *find_fdecl(Mono *m, Token name) {
  for (int i = 0; i < m->nfdecl; i++)
    if (tok_eq(m->fdecls[i]->tok, name)) return m->fdecls[i];
  return NULL;
}

static int gcall_binds(Mono *m, Env *env, Node *call, GFunc *gf, Bind *binds,
                       int depth);

static int call_binds(Mono *m, Env *env, Node *call, GFunc *gf, Bind *binds, int depth);

static void infer_val_at(Mono *m, Env *env, Node *n, Token *type, int *is_slice,
                         Token *elem, int depth);

/* a concrete struct (or the members an `extend` gives it) named `name`: a
 * declared one, or a specialization already made (`Wrap_i64`) */
static Node *find_sdecl(Mono *m, Token name, NodeKind kind) {
  for (int i = 0; m->root && i < m->root->nkids; i++) {
    Node *d = m->root->kids[i];
    if (d->kind == kind && tok_eq(d->tok, name) && !find_child(d, ND_GENERICS)) return d;
  }
  for (int i = 0; i < m->nmono; i++)
    if (m->monos[i]->kind == kind && tok_eq(m->monos[i]->tok, name)) return m->monos[i];
  return NULL;
}
/* the declaration of member `member` (an ND_FIELD or ND_FUNC) of struct `st` */
static Node *find_member(Mono *m, Token st, Token member, NodeKind kind) {
  Node *ds[2] = {find_sdecl(m, st, ND_STRUCT), NULL};
  for (int i = 0; m->root && i < m->root->nkids && !ds[1]; i++)
    if (m->root->kids[i]->kind == ND_EXTEND && tok_eq(m->root->kids[i]->tok, st))
      ds[1] = m->root->kids[i];
  for (int k = 0; k < 2; k++)
    for (int i = 0; ds[k] && i < ds[k]->nkids; i++)
      if (ds[k]->kids[i]->kind == kind && tok_eq(ds[k]->kids[i]->tok, member))
        return ds[k]->kids[i];
  return NULL;
}
/* a built-in scalar type name: `T(x)` converts to it */
static int scalar_name(Token t) {
  static const char *const names[] = {"i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64",
                                      "usize", "isize", "byte", "f32", "f64", "bool", "char"};
  for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
    if (tok_is(t, names[i])) return 1;
  return 0;
}

/* the type a call expression yields, if we can work it out */
static Token call_result_type(Mono *m, Env *env, Node *call, int depth) {
  if (depth > 8 || call->nkids == 0) return (Token){0};
  /* `recv.m(…)`: the method's declared result, on the receiver's struct */
  if (call->kids[0]->kind == ND_MEMBER && call->kids[0]->nkids == 1) {
    Token rt, re; int rsl;
    infer_val_at(m, env, call->kids[0]->kids[0], &rt, &rsl, &re, depth + 1);
    Node *fn = rt.len ? find_member(m, rt, call->kids[0]->tok, ND_FUNC) : NULL;
    Token t = fn ? ret_type_name(fn) : (Token){0};
    return is_param_name(m, t) ? (Token){0} : t;
  }
  if (call->kids[0]->kind != ND_IDENT && call->kids[0]->kind != ND_GENERIC)
    return (Token){0};
  Token callee = call->kids[0]->tok;
  /* a conversion `i32(x)` is an i32 */
  if (call->kids[0]->kind == ND_IDENT && scalar_name(callee) && !find_fdecl(m, callee))
    return callee;
  GFunc *gf = find_gfunc(m, callee);
  if (gf) {
    /* generic: bind its type variables here, then read the return type through
     * those bindings (`func idOf<T>(a: T) -> T` called with an i64 yields i64) */
    Bind binds[8];
    int nb = call_binds(m, env, call, gf, binds, depth + 1);
    if (nb != gf->ntv) return (Token){0};
    Token rt = ret_type_name(gf->decl);
    for (int i = 0; i < nb; i++)
      if (tok_eq(rt, binds[i].param)) return binds[i].concrete;
    return is_param_name(m, rt) ? (Token){0} : rt;
  }
  Node *fn = find_fdecl(m, callee);
  if (!fn) return (Token){0};
  Token rt = ret_type_name(fn);
  return is_param_name(m, rt) ? (Token){0} : rt;
}

/* the concrete type of an initializer/value; fills type, is_slice and elem */
static void infer_val_at(Mono *m, Env *env, Node *n, Token *type, int *is_slice,
                         Token *elem, int depth);

static void infer_val(Mono *m, Env *env, Node *n, Token *type, int *is_slice,
                      Token *elem) {
  infer_val_at(m, env, n, type, is_slice, elem, 0);
}

static void infer_val_at(Mono *m, Env *env, Node *n, Token *type, int *is_slice,
                         Token *elem, int depth) {
  *type = (Token){0}; *is_slice = 0; *elem = (Token){0};
  if (!n || depth > 8) return;
  if (n->kind == ND_CALL) { *type = call_result_type(m, env, n, depth); return; }
  Token lit = literal_type(n);
  if (lit.len) { *type = lit; return; }
  /* a binary/unary expression has the type of its operands (comparisons and
   * logical ops are bool) */
  if (n->kind == ND_UNARY && n->nkids == 1) {
    infer_val_at(m, env, n->kids[0], type, is_slice, elem, depth + 1);
    return;
  }
  if (n->kind == ND_BINARY && n->nkids == 2) {
    switch (n->tok.kind) {
      case TOK_EQEQ: case TOK_BANGEQ: case TOK_LT: case TOK_LE:
      case TOK_GT: case TOK_GE: case TOK_AMPAMP: case TOK_PIPEPIPE:
        *type = tok_type("bool");
        return;
      default: break;
    }
    Token a, e; int sl;
    infer_val_at(m, env, n->kids[0], &a, &sl, &e, depth + 1);
    if (!a.len) infer_val_at(m, env, n->kids[1], &a, &sl, &e, depth + 1);
    *type = a;
    return;
  }
  if (n->kind == ND_IDENT) {
    EnvV *v = env_get(env, n->tok);
    if (v) { *type = v->type; *is_slice = v->is_slice; *elem = v->elem; }
    return;
  }
  if (n->kind == ND_ARRAYLIT) {
    *is_slice = 1;
    if (n->nkids > 0) {
      Node *f = n->kids[0];
      if (f->kind == ND_STRUCTLIT) *elem = f->kids[0]->tok;
      else if (f->kind == ND_CALL && f->kids[0]->kind == ND_MEMBER &&
               f->kids[0]->kids[0]->kind == ND_IDENT &&
               name_in(m->enums, m->nenum, f->kids[0]->kids[0]->tok))
        *elem = f->kids[0]->kids[0]->tok; /* Enum.variant(...) */
    }
    return;
  }
  if (n->kind == ND_STRUCTLIT) { *type = n->kids[0]->tok; return; }
  /* in a method, `self` is its struct; `s.f` has the field's declared type */
  if (n->kind == ND_SELF) { *type = env->self_type; return; }
  if (n->kind == ND_MEMBER && n->nkids == 1) {
    Token bt, be; int bsl;
    infer_val_at(m, env, n->kids[0], &bt, &bsl, &be, depth + 1);
    if (bsl && tok_is(n->tok, "len")) { *type = tok_type("i64"); return; }
    Node *f = bt.len ? find_member(m, bt, n->tok, ND_FIELD) : NULL;
    Node *ft = f ? param_type_node(f) : NULL;
    if (!ft || find_child(ft, ND_TYPE_ARGS)) return;
    if (ft->kind == ND_TYPE_NAME) *type = ft->tok;
    else if ((ft->kind == ND_TYPE_SLICE || ft->kind == ND_TYPE_ARRAY) &&
             ft->kids[ft->nkids - 1]->kind == ND_TYPE_NAME) {
      *is_slice = 1;
      *elem = ft->kids[ft->nkids - 1]->tok;
    }
    if (is_param_name(m, *type) || is_param_name(m, *elem)) {
      *type = (Token){0}; *is_slice = 0; *elem = (Token){0};
    }
    return;
  }
  /* `xs[i]` is an element of `xs`, and `xs[a..<b]` is a slice of them */
  if (n->kind == ND_INDEX && n->nkids == 2) {
    Token bt, be; int bsl;
    infer_val_at(m, env, n->kids[0], &bt, &bsl, &be, depth + 1);
    if (!bsl) return;
    if (n->kids[1]->kind == ND_RANGE) { *is_slice = 1; *elem = be; }
    else *type = be;
    return;
  }
}

static void materialize_gfunc(Mono *m, GFunc *gf, Bind *binds, int nb, Token mangled);
static void walk_body(Mono *m, Node *fn, Token self_type);

/* an untyped constant: a literal, or arithmetic over literals. Its type is
 * only a default (i64 / f64), so it decides a type variable last. */
static int untyped_lit(Node *n, int depth) {
  if (!n || depth > 16) return 0;
  if (n->kind == ND_INT || n->kind == ND_FLOAT) return 1;
  if (n->kind == ND_UNARY && n->nkids == 1 && n->tok.kind == TOK_MINUS)
    return untyped_lit(n->kids[0], depth + 1);
  if (n->kind == ND_BINARY && n->nkids == 2)
    switch (n->tok.kind) {
      case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH: case TOK_PERCENT:
        return untyped_lit(n->kids[0], depth + 1) && untyped_lit(n->kids[1], depth + 1);
      default: return 0;
    }
  return 0;
}

/* infer one binding per type variable of `gf` by matching each parameter's type
 * against the corresponding argument at this call site. Returns the number of
 * type variables successfully bound (== gf->ntv means the call is resolvable).
 * An argument of a concrete type decides over a literal, which only adapts:
 * `first(big_u64, 1)` is `first_u64`, not `first_i64` with `big` reinterpreted
 * (F29), and of two literals a float one decides, so `first(1.5, 2)` is
 * `first_f64` rather than a truncation of 1.5. Sema has already required the
 * concrete arguments of one type variable to agree. */
static int gcall_binds(Mono *m, Env *env, Node *call, GFunc *gf, Bind *binds,
                       int depth) {
  Node *params = find_child(gf->decl, ND_PARAMS);
  Node *args[16]; int na = 0;
  for (int i = 1; i < call->nkids && na < 16; i++)
    if (call->kids[i]->kind == ND_ARG)
      args[na++] = call->kids[i]->kids[call->kids[i]->nkids - 1];
  int nb = 0;
  for (int ti = 0; ti < gf->ntv; ti++) {
    Token tv = gf->tvars[ti];
    Token concrete = (Token){0};
    int weak = 0; /* `concrete` came from a literal */
    int pi = 0;
    if (params)
      for (int j = 0; j < params->nkids && pi < na; j++, pi++) {
        Node *pt = param_type_node(params->kids[j]);
        if (!pt) continue;
        Token at, ae; int asl;
        infer_val_at(m, env, args[pi], &at, &asl, &ae, depth);
        if (pt->kind == ND_TYPE_NAME && tok_eq(pt->tok, tv) && at.len) {
          int lit = untyped_lit(args[pi], 0);
          if (!concrete.len || (weak && !lit) || (weak && lit && tok_is(at, "f64"))) {
            concrete = at;
            weak = lit;
          } else if (!lit) {
            concrete = at; /* (agreeing) concrete arguments: the last one */
          }
        } else if ((pt->kind == ND_TYPE_SLICE || pt->kind == ND_TYPE_ARRAY) &&
                   pt->nkids > 0 && pt->kids[0]->kind == ND_TYPE_NAME &&
                   tok_eq(pt->kids[0]->tok, tv) && ae.len) {
          concrete = ae;
          weak = 0;
        }
      }
    if (concrete.len) binds[nb++] = (Bind){tv, concrete, NULL};
  }
  return nb;
}

/* The bindings of a call, one per type variable of `gf` in its order, or
 * fewer when one is unknown. Type arguments on the call decide the explicit
 * `<T>` variables: written (`make<i64>()`), or what sema checked the call
 * with, which it writes there (F7); the arguments decide the rest (a
 * protocol-typed parameter's) and, without type arguments, all of them. */
static int call_binds(Mono *m, Env *env, Node *call, GFunc *gf, Bind *binds, int depth) {
  Bind inf[8];
  int ninf = gcall_binds(m, env, call, gf, inf, depth);
  Node *callee = call->kids[0];
  Node *ta = callee->kind == ND_GENERIC ? find_child(callee, ND_TYPE_ARGS) : NULL;
  Node *gens = find_child(gf->decl, ND_GENERICS);
  int nexp = 0;
  if (gens)
    for (int i = 0; i < gens->nkids; i++)
      if (gens->kids[i]->kind == ND_GENERIC_PARAM) nexp++;
  if (ta && ta->nkids != nexp) return 0;
  int nb = 0;
  for (int ti = 0; ti < gf->ntv; ti++) {
    if (ta && ti < nexp) { /* explicit params come first in tvars */
      Node *a = ta->kids[ti];
      if (a->kind != ND_TYPE_NAME || is_param_name(m, a->tok)) return nb;
      binds[nb++] = (Bind){gf->tvars[ti], a->tok, find_child(a, ND_TYPE_ARGS) ? a : NULL};
      continue;
    }
    int k = 0;
    while (k < ninf && !tok_eq(inf[k].param, gf->tvars[ti])) k++;
    if (k == ninf) return nb;
    binds[nb++] = inf[k];
  }
  return nb;
}

/* "maxOf" bound to {T -> i64} becomes "maxOf_i64"; a type with arguments
 * brings them too (`List<i64>` → `_List_i64`), so two never share a name */
static Token mangle_gfunc(GFunc *gf, Bind *binds, int nb) {
  MName b = {0};
  mname_put(&b, gf->name.start, gf->name.len);
  for (int i = 0; i < nb; i++) {
    if (binds[i].cnode) {
      mangle_arg(&b, binds[i].cnode);
      continue;
    }
    mname_put(&b, "_", 1);
    mname_put(&b, binds[i].concrete.start, binds[i].concrete.len);
  }
  return mname_token(&b);
}

/* walk statements, tracking types, and specialize any generic-function calls */
static void walk(Mono *m, Env *env, Node *n) {
  if (!n) return;
  /* extend the environment */
  if (n->kind == ND_VARDECL) {
    Node *init = NULL;
    for (int i = 0; i < n->nkids; i++) {
      NodeKind k = n->kids[i]->kind;
      if (k != ND_TYPE_NAME && k != ND_TYPE_PTR && k != ND_TYPE_OPTIONAL &&
          k != ND_TYPE_SLICE && k != ND_TYPE_ARRAY)
        init = n->kids[i];
    }
    Token t, e; int sl;
    infer_val(m, env, init, &t, &sl, &e);
    /* an explicit annotation wins over whatever the initializer suggests */
    Token an = annot_type(n);
    if (an.len && !is_param_name(m, an)) { t = an; sl = 0; e = (Token){0}; }
    env_set(env, n->tok, t, sl, e);
  } else if (n->kind == ND_FOR) {
    Node *pat = n->kids[0], *iter = n->kids[1];
    if (pat->kind == ND_IDENT) {
      Token t, e; int sl;
      infer_val(m, env, iter, &t, &sl, &e);
      if (sl) env_set(env, pat->tok, e, 0, (Token){0}); /* loop var = element */
    }
  }
  /* specialize a call to a generic function */
  if (n->kind == ND_CALL && (n->kids[0]->kind == ND_IDENT || n->kids[0]->kind == ND_GENERIC)) {
    Node *callee = n->kids[0];
    GFunc *gf = find_gfunc(m, callee->tok);
    if (gf) {
      Bind binds[8];
      int nb = call_binds(m, env, n, gf, binds, 0);
      if (nb == gf->ntv && nb > 0) {
        Token mangled = mangle_gfunc(gf, binds, nb);
        if (!already_done(m, mangled.start))
          materialize_gfunc(m, gf, binds, nb, mangled);
        callee->tok = mangled; /* rewrite the call target: a plain call now */
        if (callee->kind == ND_GENERIC) {
          int w = 0;
          for (int i = 0; i < callee->nkids; i++)
            if (callee->kids[i]->kind != ND_TYPE_ARGS) callee->kids[w++] = callee->kids[i];
          callee->nkids = w;
          callee->kind = ND_IDENT;
        }
      }
    }
  }
  for (int i = 0; i < n->nkids; i++) walk(m, env, n->kids[i]);
}

/* clone a generic function, substitute type variables, rename, and record it */
static void materialize_gfunc(Mono *m, GFunc *gf, Bind *binds, int nb, Token mangled) {
  if (m->ndone < 256) m->done[m->ndone++] = (char *)mangled.start;
  Node *clone = node_clone(gf->decl);
  int w = 0;
  for (int i = 0; i < clone->nkids; i++)
    if (clone->kids[i]->kind != ND_GENERICS) clone->kids[w++] = clone->kids[i];
  clone->nkids = w;
  subst(clone, binds, nb);
  clone->tok = mangled;
  /* what the binding made of its types (`b: Wrap<T>` is now a `Wrap<i64>`):
   * those instantiations, made and named as everywhere else */
  int from = m->nmono;
  collect(m, clone);
  for (int i = from; i < m->nmono; i++) rewrite(m, m->monos[i]);
  rewrite(m, clone);
  if (m->nmono < 256) m->monos[m->nmono++] = clone;
  /* the specialization's own body: seed a param env and walk for nested calls */
  walk_body(m, clone, (Token){0});
}

/* seed an env from a function's parameters, then walk its body for calls */
static void walk_body(Mono *m, Node *fn, Token self_type) {
  Env env = {0};
  env.self_type = self_type;
  Node *params = find_child(fn, ND_PARAMS);
  if (params)
    for (int i = 0; i < params->nkids; i++) {
      Node *pt = param_type_node(params->kids[i]);
      if (!pt) continue;
      if (pt->kind == ND_TYPE_NAME)
        env_set(&env, params->kids[i]->tok, pt->tok, 0, (Token){0});
      else if ((pt->kind == ND_TYPE_PTR || pt->kind == ND_TYPE_OPTIONAL) &&
               pt->nkids > 0 && pt->kids[0]->kind == ND_TYPE_NAME)
        env_set(&env, params->kids[i]->tok, pt->kids[0]->tok, 0, (Token){0});
      else if ((pt->kind == ND_TYPE_SLICE || pt->kind == ND_TYPE_ARRAY) &&
               pt->nkids > 0 && pt->kids[0]->kind == ND_TYPE_NAME)
        env_set(&env, params->kids[i]->tok, (Token){0}, 1, pt->kids[0]->tok);
    }
  Node *body = find_child(fn, ND_BLOCK);
  if (body) walk(m, &env, body);
}

/* specialize generic calls anywhere inside a top-level declaration: plain
 * functions and tests, plus the methods of a struct/extend block */
static void walk_decl(Mono *m, Node *it) {
  if (it->kind == ND_FUNC || it->kind == ND_TEST || it->kind == ND_FUZZ) {
    if (it->kind == ND_FUNC && find_gfunc(m, it->tok)) return; /* a template */
    walk_body(m, it, (Token){0});
    return;
  }
  if (it->kind == ND_STRUCT || it->kind == ND_EXTEND)
    for (int i = 0; i < it->nkids; i++)
      if (it->kids[i]->kind == ND_FUNC) walk_body(m, it->kids[i], it->tok);
}

/* is this FUNC generic — explicit <T> params, or a param typed by a protocol? */
static void collect_gfunc(Mono *m, Node *fn) {
  Token tvars[8]; int ntv = 0;
  Node *gens = find_child(fn, ND_GENERICS);
  if (gens)
    for (int i = 0; i < gens->nkids; i++)
      if (gens->kids[i]->kind == ND_GENERIC_PARAM && ntv < 8)
        tvars[ntv++] = gens->kids[i]->tok;
  /* protocol-typed params make the function implicitly generic */
  Node *params = find_child(fn, ND_PARAMS);
  if (params)
    for (int i = 0; i < params->nkids; i++) {
      Node *pt = param_type_node(params->kids[i]);
      Token nm = (Token){0};
      if (pt && pt->kind == ND_TYPE_NAME) nm = pt->tok;
      else if (pt && (pt->kind == ND_TYPE_SLICE || pt->kind == ND_TYPE_ARRAY) &&
               pt->nkids > 0 && pt->kids[0]->kind == ND_TYPE_NAME)
        nm = pt->kids[0]->tok;
      if (nm.len && name_in(m->protocols, m->nproto, nm) &&
          !name_in(tvars, ntv, nm) && ntv < 8)
        tvars[ntv++] = nm;
    }
  if (ntv == 0 || m->ngfunc >= 64) return;
  GFunc *g = &m->gfuncs[m->ngfunc++];
  g->name = fn->tok;
  g->decl = fn;
  g->ntv = ntv;
  for (int i = 0; i < ntv; i++) g->tvars[i] = tvars[i];
}

/* ------------------------------------------------------------------ */
/* driver                                                              */
/* ------------------------------------------------------------------ */

static int tok_is(Token t, const char *s) {
  int n = (int)strlen(s);
  return t.len == n && memcmp(t.start, s, (size_t)n) == 0;
}

/* types-as-values: lower a comptime type-function to a generic struct.
 *   func Name(comp T: type, …) -> type { return struct { fields } }
 * becomes
 *   struct Name<T, …> { fields }
 * so the existing generic machinery instantiates it — via `Name<T>` or the
 * call-style `Name(T)` the parser rewrites to the same shape. Types are thus
 * first-class compile-time values: a function computes and returns one. */
static void lower_type_functions(Node *root) {
  for (int i = 0; i < root->nkids; i++) {
    Node *fn = root->kids[i];
    if (fn->kind != ND_FUNC) continue;
    Node *ret = find_child(fn, ND_RET);
    if (!ret || ret->nkids == 0 || ret->kids[0]->kind != ND_TYPE_NAME ||
        !tok_is(ret->kids[0]->tok, "type"))
      continue;
    Node *body = find_child(fn, ND_BLOCK);
    if (!body) continue;
    Node *stexpr = NULL; /* the returned `struct { … }` type expression */
    for (int j = 0; j < body->nkids; j++) {
      Node *st = body->kids[j];
      if (st->kind == ND_RETURN && st->nkids > 0 && st->kids[0]->kind == ND_STRUCT) {
        stexpr = st->kids[0];
        break;
      }
    }
    if (!stexpr) continue;

    Node *st = node_new(ND_STRUCT, fn->tok);
    st->flags = fn->flags;
    Node *params = find_child(fn, ND_PARAMS);
    if (params && params->nkids > 0) {
      Node *gens = node_new(ND_GENERICS, fn->tok);
      for (int p = 0; p < params->nkids; p++)
        if (params->kids[p]->kind == ND_PARAM)
          node_add(gens, node_new(ND_GENERIC_PARAM, params->kids[p]->tok));
      node_add(st, gens);
    }
    for (int f = 0; f < stexpr->nkids; f++) node_add(st, stexpr->kids[f]);
    root->kids[i] = st; /* replace the function with the struct (fn leaked) */
  }
}

void monomorphize(Node *root) {
  lower_type_functions(root); /* types-as-values → generic structs (before mono) */
  Mono *m = calloc(1, sizeof(Mono));
  m->root = root;

  /* 1. collect generic struct declarations + all parameter names */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind != ND_STRUCT) continue;
    Node *gens = find_child(it, ND_GENERICS);
    if (!gens) continue;
    if (m->ngen >= 64) continue;
    Generic *g = &m->gens[m->ngen++];
    g->name = it->tok;
    g->decl = it;
    g->nparams = 0;
    for (int j = 0; j < gens->nkids; j++)
      if (gens->kids[j]->kind == ND_GENERIC_PARAM && g->nparams < 8) {
        g->params[g->nparams++] = gens->kids[j]->tok;
        if (m->nallparams < 128) m->allparams[m->nallparams++] = gens->kids[j]->tok;
      }
  }
  /* also collect protocols, enum names, and generic/protocol functions */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind == ND_PROTOCOL && m->nproto < 32) m->protocols[m->nproto++] = it->tok;
    else if (it->kind == ND_ENUM && m->nenum < 64) m->enums[m->nenum++] = it->tok;
  }
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC) {
      collect_gfunc(m, root->kids[i]);
      if (m->nfdecl < 256) m->fdecls[m->nfdecl++] = root->kids[i];
    }

  if (m->ngen == 0 && m->ngfunc == 0) { free(m); return; }

  /* 2. materialize concrete struct instantiations (worklist to fixpoint) */
  for (int i = 0; i < root->nkids; i++) collect(m, root->kids[i]);

  /* 3. rewrite all struct instantiation sites (original + specializations) */
  for (int i = 0; i < root->nkids; i++) rewrite(m, root->kids[i]);
  for (int i = 0; i < m->nmono; i++) rewrite(m, m->monos[i]);

  /* 4. specialize generic-function calls (walk every non-generic body, including
   * struct methods and the bodies of already-materialized struct specializations;
   * materialize_gfunc appends to m->monos as it goes, so re-read nmono) */
  for (int i = 0; i < root->nkids; i++) walk_decl(m, root->kids[i]);
  for (int i = 0; i < m->nmono; i++) walk_decl(m, m->monos[i]);

  /* 5. drop generic struct decls, generic/protocol function templates, and
   * protocol declarations; keep everything else */
  int w = 0;
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    int drop = (it->kind == ND_STRUCT && find_child(it, ND_GENERICS)) ||
               (it->kind == ND_FUNC && find_gfunc(m, it->tok)) ||
               it->kind == ND_PROTOCOL;
    if (!drop) root->kids[w++] = it;
  }
  root->nkids = w;

  /* 6. append the specializations */
  for (int i = 0; i < m->nmono; i++) node_add(root, m->monos[i]);

  free(m);
}

/* ================================================================== */
/* struct field defaults (F26)                                         */
/* ================================================================== */

/* After specialization, every literal of a declared struct is completed so
 * both backends see each field spelled out: an omitted field takes a copy of
 * its declared default, and an omitted field without one takes its type's
 * zero value where zero bits would not be a valid value (`""` for a string,
 * an empty List/Map, `T{}` for a struct field — which in turn applies T's own
 * defaults). Any other omitted field is left to the backend's zeroing. A local
 * declared without a value gets the same zero value as its initializer.
 *
 * sema guarantees a default is a constant expression, so copying it into the
 * literal cannot change its meaning — except that a top-level `const` it names
 * could be shadowed by a local at the literal, so those are inlined here. */

typedef struct {
  Node *structs[512];
  int ns;
  Node *consts[512];
  int nc;
} Fill;

static int fill_is_type(NodeKind k) {
  return k == ND_TYPE_NAME || k == ND_TYPE_OPTIONAL || k == ND_TYPE_PTR ||
         k == ND_TYPE_MANYPTR || k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY ||
         k == ND_TYPE_FUNC || k == ND_TYPE_MEMBER;
}
static Node *fill_type_kid(Node *n) {
  for (int i = 0; i < n->nkids; i++)
    if (fill_is_type(n->kids[i]->kind)) return n->kids[i];
  return NULL;
}
static Node *fill_value_kid(Node *n) {
  for (int i = 0; i < n->nkids; i++)
    if (!fill_is_type(n->kids[i]->kind) && n->kids[i]->kind != ND_ATTR) return n->kids[i];
  return NULL;
}
static Node *fill_find(Node **arr, int n, Token name) {
  for (int i = 0; i < n; i++)
    if (tok_eq(arr[i]->tok, name)) return arr[i];
  return NULL;
}
static int fill_num_type(Token t) {
  const char *names[] = {"i8",  "i16", "i32",   "i64",   "u8",   "u16", "u32",
                         "u64", "usize", "isize", "byte", "f32", "f64"};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    if (tok_is(t, names[i])) return 1;
  return 0;
}

/* deep copy of a default expression with top-level consts inlined; a const
 * with a numeric type keeps it as a conversion, so `SCALE / 4` stays a float
 * division when `const SCALE: f64 = 2` */
static Node *clone_default(Fill *f, Node *n, int depth) {
  if (n->kind == ND_IDENT && depth < 16) {
    Node *d = fill_find(f->consts, f->nc, n->tok);
    Node *init = d ? fill_value_kid(d) : NULL;
    if (init) {
      Node *v = clone_default(f, init, depth + 1);
      Node *ty = fill_type_kid(d);
      if (!ty || ty->kind != ND_TYPE_NAME || !fill_num_type(ty->tok)) return v;
      Node *call = node_new(ND_CALL, n->tok);
      Node *arg = node_new(ND_ARG, n->tok);
      node_add(call, node_new(ND_IDENT, ty->tok));
      node_add(arg, v);
      node_add(call, arg);
      return call;
    }
  }
  Node *c = node_new(n->kind, n->tok);
  c->flags = n->flags;
  c->file = n->file;
  for (int i = 0; i < n->nkids; i++) node_add(c, clone_default(f, n->kids[i], depth));
  return c;
}

/* the length of `[N]T` when N is a plain integer literal; 0 otherwise */
static long long fill_arr_len(Node *n) {
  if (!n || n->kind != ND_INT) return 0;
  long long v = 0;
  for (int i = 0; i < n->tok.len; i++) {
    char c = n->tok.start[i];
    if (c == '_') continue;
    if (c < '0' || c > '9') return 0; /* hex/octal: leave it to the backend */
    v = v * 10 + (c - '0');
    if (v > 4096) return 0;
  }
  return v;
}

static Node *zero_value(Fill *f, Node *t, Token at);

/* the zero value of `[N]T`: N copies of T's zero value, but only when zero
 * bits are not a valid T. `[2]Holder` used to leave every element zeroed, so a
 * string field in it was NULL and reading `.len` crashed with no diagnostic. */
static Node *zero_array(Fill *f, Node *t, Token at) {
  long long n = fill_arr_len(t->kids[0]);
  Node *et = t->kids[t->nkids - 1];
  if (n <= 0) return NULL;
  Node *first = zero_value(f, et, at);
  if (!first) return NULL; /* scalar elements: all-zero bits is the zero value */
  Node *lit = node_new(ND_ARRAYLIT, at);
  node_add(lit, first);
  for (long long i = 1; i < n; i++) node_add(lit, zero_value(f, et, at));
  return lit;
}

/* the zero value of a field type, when zero bits would not be a valid value */
static Node *zero_value(Fill *f, Node *t, Token at) {
  if (t && t->kind == ND_TYPE_ARRAY && t->nkids >= 2) return zero_array(f, t, at);
  if (!t || t->kind != ND_TYPE_NAME) return NULL;
  Node *targs = find_child(t, ND_TYPE_ARGS);
  if (!targs && tok_is(t->tok, "string")) {
    Token s = at;
    s.kind = TOK_STRING;
    s.start = "\"\"";
    s.len = 2;
    return node_new(ND_STRING, s);
  }
  if (targs && (tok_is(t->tok, "List") || tok_is(t->tok, "Map"))) {
    Node *lit = node_new(ND_STRUCTLIT, at);
    Node *head = node_new(ND_GENERIC, t->tok);
    node_add(head, node_clone(targs));
    node_add(lit, head);
    return lit;
  }
  if (!targs && fill_find(f->structs, f->ns, t->tok)) {
    Node *lit = node_new(ND_STRUCTLIT, at);
    node_add(lit, node_new(ND_IDENT, t->tok));
    return lit;
  }
  return NULL;
}

#define FILL_MAX_NEST 64

static void fill_walk(Fill *f, Node *n, Node **stack, int depth);

/* complete one literal of struct `st`. `stack` holds the structs whose
 * generated values enclose this literal: meeting one again is a by-value
 * cycle (an invalid, infinitely large type) — leave it for the backend. */
static void fill_literal(Fill *f, Node *lit, Node *st, Node **stack, int depth) {
  for (int i = 0; i < depth; i++)
    if (stack[i] == st) return;
  if (depth >= FILL_MAX_NEST) return;
  Node *fields[256];
  int nf = 0;
  for (int i = 0; i < st->nkids; i++)
    if (st->kids[i]->kind == ND_FIELD) {
      if (nf == 256) return;
      fields[nf++] = st->kids[i];
    }
  char set[256] = {0};
  int pos = 0;
  for (int i = 1; i < lit->nkids; i++) {
    Node *k = lit->kids[i];
    if (k->kind != ND_FIELDINIT) {
      if (pos < nf) set[pos] = 1;
      pos++;
      continue;
    }
    for (int j = 0; j < nf; j++)
      if (tok_eq(fields[j]->tok, k->tok)) { set[j] = 1; break; }
  }
  int first_new = lit->nkids;
  for (int j = 0; j < nf; j++) {
    if (set[j]) continue;
    Node *def = fill_value_kid(fields[j]);
    Node *val = def ? clone_default(f, def, 0)
                    : zero_value(f, fill_type_kid(fields[j]), fields[j]->tok);
    if (!val) continue;
    Node *fi = node_new(ND_FIELDINIT, fields[j]->tok);
    node_add(fi, val);
    node_add(lit, fi);
  }
  stack[depth] = st;
  for (int i = first_new; i < lit->nkids; i++) fill_walk(f, lit->kids[i], stack, depth + 1);
}

static void fill_walk(Fill *f, Node *n, Node **stack, int depth) {
  if (!n) return;
  /* a local declared without a value (`var r: Rect`) is zero-initialized
   * (§3): give it the same zero value an omitted field would get */
  if (n->kind == ND_BLOCK)
    for (int i = 0; i < n->nkids; i++) {
      Node *vd = n->kids[i];
      if (vd->kind != ND_VARDECL || fill_value_kid(vd)) continue;
      Node *zero = zero_value(f, fill_type_kid(vd), vd->tok);
      if (zero) node_add(vd, zero);
    }
  int nk = n->nkids; /* values fill_literal appends are walked there */
  for (int i = 0; i < nk; i++) fill_walk(f, n->kids[i], stack, depth);
  if (n->kind == ND_STRUCTLIT && n->nkids > 0 &&
      (n->kids[0]->kind == ND_IDENT || n->kids[0]->kind == ND_MEMBER)) {
    Node *st = fill_find(f->structs, f->ns, n->kids[0]->tok);
    if (st) fill_literal(f, n, st, stack, depth);
  }
}

void fill_field_defaults(Node *root) {
  Fill *f = calloc(1, sizeof(Fill));
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind == ND_STRUCT && !find_child(it, ND_GENERICS) && f->ns < 512)
      f->structs[f->ns++] = it;
    else if (it->kind == ND_VARDECL && (it->flags & F_CONST) && f->nc < 512)
      f->consts[f->nc++] = it;
  }
  Node *stack[FILL_MAX_NEST];
  for (int i = 0; i < root->nkids; i++) fill_walk(f, root->kids[i], stack, 0);
  free(f);
}
