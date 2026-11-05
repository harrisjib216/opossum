#include "sema.h"
#include "comptime.h"
#include "num.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

typedef enum {
  T_UNKNOWN, /* could not be determined — never the source of an error */
  T_VOID,
  T_BOOL,
  T_INT,    /* concrete integer; `name` distinguishes i32 from i64, etc. */
  T_FLOAT,  /* concrete float; `name` distinguishes f32 from f64 */
  T_STRING,
  T_OPT,    /* an optional (T?) or `null` */
  T_NAMED,  /* struct / enum / other nominal type */
} TKind;

typedef struct {
  TKind kind;
  int untyped;  /* literal constant (int/float) that adapts to context */
  Token name;   /* for T_INT / T_FLOAT / T_NAMED */
} Type;

static Type t_of(TKind k) { return (Type){k, 0, {0}}; }
static int t_numeric(Type t) { return t.kind == T_INT || t.kind == T_FLOAT; }

static int name_is(Token t, const char *w) {
  size_t l = strlen(w);
  return (size_t)t.len == l && memcmp(t.start, w, l) == 0;
}
static int is_int_name(Token t) {
  const char *n[] = {"i8",  "i16", "i32",   "i64",  "u8",   "u16",
                     "u32", "u64", "usize", "isize","byte", "char"};
  for (size_t i = 0; i < sizeof(n) / sizeof(n[0]); i++)
    if (name_is(t, n[i])) return 1;
  return 0;
}
static int is_float_name(Token t) { return name_is(t, "f32") || name_is(t, "f64"); }

/* ------------------------------------------------------------------ */
/* Scopes                                                              */
/* ------------------------------------------------------------------ */

/* sema-only binding flags, layered above the AST's F_* bits */
enum { S_PARAM = 1 << 20 };

typedef struct {
  Token name;
  int flags; /* binding flags: F_VAR means mutable; otherwise immutable */
  Type type;
  Node *tnode; /* declared type node (`*T`, `[]T`, `[N]T`, …), or NULL */
  /* the module a top-level declaration came from, for `pub` visibility (§14);
   * NULL for locals and parameters, which are never cross-module */
  const char *file;
  /* the lambda an unannotated `let f = (x: i32) => …` was bound to, so a call
   * `f(n)` can be checked against its parameters (F29); NULL otherwise */
  Node *lambda;
  /* the value a `const` binding names, so a use of it folds to that value and
   * is range-checked where it lands (a local `const` as much as a top-level
   * one); NULL otherwise */
  Node *cinit;
  /* a local `let`/`var`'s initializer, so a returned slice can be traced to
   * the frame storage it views (check_frame_view); NULL otherwise */
  Node *vinit;
} Sym;

typedef struct Scope {
  Sym *syms;
  int n, cap;
  struct Scope *parent;
} Scope;

static void scope_init(Scope *s, Scope *parent) {
  s->syms = NULL;
  s->n = s->cap = 0;
  s->parent = parent;
}
static void scope_free(Scope *s) { free(s->syms); }

static int tok_eq(Token a, Token b) {
  return a.len == b.len && memcmp(a.start, b.start, (size_t)a.len) == 0;
}

static Sym *scope_find_local(Scope *s, Token t) {
  for (int i = 0; i < s->n; i++)
    if (tok_eq(s->syms[i].name, t)) return &s->syms[i];
  return NULL;
}
static Sym *scope_lookup(Scope *s, Token t) {
  for (; s; s = s->parent) {
    Sym *r = scope_find_local(s, t);
    if (r) return r;
  }
  return NULL;
}
static void scope_add(Scope *s, Token t, int flags, Type type, Node *tnode) {
  if (s->n == s->cap) {
    s->cap = s->cap ? s->cap * 2 : 8;
    s->syms = realloc(s->syms, (size_t)s->cap * sizeof(Sym));
  }
  s->syms[s->n].name = t;
  s->syms[s->n].flags = flags;
  s->syms[s->n].type = type;
  s->syms[s->n].tnode = tnode;
  s->syms[s->n].file = NULL;
  s->syms[s->n].lambda = NULL;
  s->syms[s->n].cinit = NULL;
  s->syms[s->n].vinit = NULL;
  s->n++;
}

/* ------------------------------------------------------------------ */
/* Analysis context                                                    */
/* ------------------------------------------------------------------ */

/* Program-wide signatures, collected before checking bodies so calls can be
 * resolved regardless of declaration order (slice 3: cross-item type flow). */
typedef struct {
  Token name;
  Type ret;
  Node *decl;  /* the ND_FUNC node, for per-parameter type nodes */
} FnSig;

/* The tables grow as needed: a fixed cap (it was 48 fields, 256 methods, 128
 * structs and enums, 256 functions) left everything past it untyped, so a
 * 49th field's type mix passed unreported (E0011, E0012). */
typedef struct {
  Token name;
  struct { Token name; Type type; Node *tnode; int flags; const char *file; }
      *fields;
  int nfields, capfields;
  /* `mut_recv`: the receiver is a mutable `self: *T` — a mutating method */
  struct { Token name; Type ret; Node *decl; int mut_recv; int flags;
           const char *file; } *methods;
  int nmethods, capmethods;
} StructSig;

/* an enum (plain or tagged union); its variants are the decl's ND_VARIANT kids */
typedef struct {
  Token name;
  Node *decl;
} EnumSig;

/* a constant sema typed, to be written back as one literal (§6) */
typedef struct {
  Node *n;
  Token at;      /* where it was: the literal keeps that position */
  NodeKind kind; /* ND_INT, ND_FLOAT or ND_BOOL */
  int neg;       /* a negative number becomes `-` over the literal */
  char *text;
} Fold;

typedef struct {
  FnSig *fns;
  int nfns, capfns;
  StructSig *structs;
  int nstructs, capstructs;
  EnumSig *enums;
  int nenums, capenums;
  Node *root; /* the program, for looking up top-level declarations */
  struct Scope *module; /* the module scope, where a re-checked body starts */
  int inst_depth; /* generic bodies being re-checked under a binding (F29) */
  /* type nodes sema spelled itself (a slice of an array's element, a
   * literal's type, …): never part of the tree, freed when sema is done */
  Node **made;
  int nmade, capmade;
  /* constants that got a type, written back as literals when sema is done;
   * the constant errors already reported, by where they start; the diagnostics
   * that are real (a quiet probe writes to its own); and the untyped `const`
   * declarations too wide for any backend's storage, dropped once every use of
   * them is a literal */
  Fold *folds;
  int nfolds, capfolds;
  Node **reported;
  int nreported, capreported;
  Diagnostics *main_d;
  Node **drop;
  int ndrop, capdrop;
  /* the type an unannotated `let xs = [200, 300]` got from its elements, to
   * be written into the declaration as its annotation when sema is done
   * (F49): pairs of (ND_VARDECL, type node) */
  Node **annot;
  int nannot, capannot;
  /* the type arguments sema worked out for a call of a generic function, to
   * be written onto the call as if spelled (`second<i64>(xs)`) when sema is
   * done (F7): pairs of (ND_CALL, ND_TYPE_ARGS) */
  Node **gcall;
  int ngcall, capgcall;
  /* the result type of an expression-bodied lambda, written into it as an
   * ND_RET when sema is done: pairs of (ND_LAMBDA, type node) */
  Node **lamret;
  int nlamret, caplamret;
} SemaTables;

/* one enclosing loop, for labels and `loop` as a value (§8) */
typedef struct {
  Token label; /* the name it was declared with; len 0 if unlabeled */
  int isval;   /* it is a `loop` in value position, so it must yield a value */
  int nbval;   /* how many `break v` have left it so far */
  Type btype;  /* the type the first of those carried */
} LoopFrame;

#define MAXLOOP 32

typedef struct {
  Diagnostics *d;
  Scope *scope;
  SemaTables *t; /* shared signature tables (never copied by value) */
  int loop_depth;
  LoopFrame loops[MAXLOOP]; /* enclosing loops, innermost last */
  int fn_throws;  /* may the current function emit errors? */
  int fn_has_ret; /* does it declare a `-> T` return type? */
  Node *fn_ret_tnode; /* its declared return type node, for `return <const>` */
  int in_lambda;  /* inside a lambda body (relax throw/try checks) */
  Token self_type; /* the struct/enum whose members are being checked (for `self`) */
  const char *cur_file; /* the module whose declaration is being checked (§14) */
  Token fn_name;   /* the function whose body is being checked, for messages */
  int fn_never;    /* it is declared `-> never`: it may not return (F34) */
  Node *fn_gens;   /* its ND_GENERICS (`<T: P>`), or NULL */
  /* the type arguments `self` has in a method of a generic struct that is
   * being re-checked for one instantiation (`Box<i64>`); NULL otherwise, and
   * `self` then reads as `Box<T>` */
  Node *self_targs;
  /* the function type the lambda about to be checked must have, and how the
   * receiving end reads in a message (check_lambda_body); NULL otherwise */
  Node *lambda_ftn;
  const char *lambda_what;
} Ctx;

#define ERR(c, code, tok, ...)                                                  \
  diag_add((c)->d, DIAG_ERROR, (code), (tok), __VA_ARGS__)

static void define_full(Ctx *c, Token t, int flags, int dup_code, Type type,
                        Node *tnode) {
  if (scope_find_local(c->scope, t)) {
    ERR(c, dup_code, t, "redefinition of `%.*s`", t.len, t.start);
    return;
  }
  scope_add(c->scope, t, flags, type, tnode);
}
static void define_typed(Ctx *c, Token t, int flags, int dup_code, Type type) {
  define_full(c, t, flags, dup_code, type, NULL);
}
static void define(Ctx *c, Token t, int flags, int dup_code) {
  define_typed(c, t, flags, dup_code, t_of(T_UNKNOWN));
}

/* ------------------------------------------------------------------ */
/* Visibility (§14: `pub` crosses a module boundary, nothing else does) */
/* ------------------------------------------------------------------ */

/* Two declarations are in the same module when they were parsed from the same
 * file — one file is one module (§14). The import resolver splices every
 * imported module into a single tree, so the file each node remembers is the
 * only module boundary left by the time sema runs. */
static int same_module(const char *a, const char *b) {
  if (a == b) return 1;
  if (!a || !b) return 0;
  return strcmp(a, b) == 0;
}

/* Is a declaration made in `file` with `flags` hidden from the code currently
 * being checked? Inside one module everything is visible; across a module
 * boundary only `pub` is. */
static int hidden(Ctx *c, const char *file, int flags) {
  if (flags & F_PUB) return 0;
  if (!file || !c->cur_file) return 0; /* unknown provenance: stay quiet */
  return !same_module(file, c->cur_file);
}

/* `what` is "function", "field", … — the word that precedes `pub` in the fix */
static void err_private(Ctx *c, int code, Token at, Token name,
                        const char *file, const char *what) {
  ERR(c, code, at,
      "`%.*s` is private to module `%s`; mark the %s `pub` to use it from "
      "another module",
      name.len, name.start, file ? file : "?", what);
}

/* a member names its owner, so the declaration to mark `pub` is unambiguous */
static void err_private_member(Ctx *c, Token at, Token owner, Token name,
                               const char *file, const char *what) {
  ERR(c, SEMA_E_PRIVATE_MEMBER, at,
      "`%.*s.%.*s` is private to module `%s`; mark the %s `pub` to use it from "
      "another module",
      owner.len, owner.start, name.len, name.start, file ? file : "?", what);
}

/* ------------------------------------------------------------------ */
/* Type inference & the flagship type rules                            */
/* ------------------------------------------------------------------ */

/* map a type-annotation node to a Type */
static Type type_of_typenode(Node *t) {
  if (!t) return t_of(T_UNKNOWN);
  switch (t->kind) {
    case ND_TYPE_NAME:
      if (is_int_name(t->tok)) return (Type){T_INT, 0, t->tok};
      if (is_float_name(t->tok)) return (Type){T_FLOAT, 0, t->tok};
      if (name_is(t->tok, "bool")) return t_of(T_BOOL);
      if (name_is(t->tok, "string")) return t_of(T_STRING);
      if (name_is(t->tok, "void") || name_is(t->tok, "never")) return t_of(T_VOID);
      return (Type){T_NAMED, 0, t->tok};
    case ND_TYPE_OPTIONAL:
      return t_of(T_OPT);
    default:
      return t_of(T_UNKNOWN); /* pointers, slices, arrays, fn types, … */
  }
}

/* the declared type node of a param/field (skips name + default expr) */
static Node *decl_type_node(Node *n) {
  for (int i = 0; i < n->nkids; i++) {
    NodeKind k = n->kids[i]->kind;
    if (k == ND_TYPE_NAME || k == ND_TYPE_OPTIONAL || k == ND_TYPE_PTR ||
        k == ND_TYPE_MANYPTR || k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY ||
        k == ND_TYPE_FUNC || k == ND_TYPE_MEMBER)
      return n->kids[i];
  }
  return NULL;
}

/* a single- or many-item pointer type node */
static int is_ptr_tnode(Node *t) {
  return t && (t->kind == ND_TYPE_PTR || t->kind == ND_TYPE_MANYPTR);
}
/* `*T` (the pointee may be written) as opposed to `*const T` */
static int is_mut_ptr_tnode(Node *t) {
  return is_ptr_tnode(t) && !(t->flags & F_PTRCONST);
}

static Node *fn_params(Node *fn) {
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_PARAMS) return fn->kids[i];
  return NULL;
}

/* the receiver parameter of a method (`self`, `self: T` or `self: *T`), or NULL
 * for a free/associated function */
static Node *self_param(Node *fn) {
  Node *ps = fn_params(fn);
  if (!ps) return NULL;
  for (int i = 0; i < ps->nkids; i++)
    if (ps->kids[i]->kind == ND_PARAM && ps->kids[i]->tok.kind == TOK_KW_SELF)
      return ps->kids[i];
  return NULL;
}

/* ------------------------------------------------------------------ */
/* Signature collection (slice 3)                                      */
/* ------------------------------------------------------------------ */

/* the `-> T` return type of a func, or void if it declares none */
static Type fn_return_type(Node *fn) {
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_RET)
      return type_of_typenode(fn->kids[i]->nkids ? fn->kids[i]->kids[0] : NULL);
  return t_of(T_VOID);
}

/* a parameter is required unless it carries a default-value expression */
static int param_has_default(Node *p) {
  for (int i = 0; i < p->nkids; i++) {
    NodeKind k = p->kids[i]->kind;
    if (k != ND_TYPE_NAME && k != ND_TYPE_OPTIONAL && k != ND_TYPE_PTR &&
        k != ND_TYPE_MANYPTR && k != ND_TYPE_SLICE && k != ND_TYPE_ARRAY &&
        k != ND_TYPE_FUNC && k != ND_TYPE_MEMBER)
      return 1; /* a non-type child = a default expression */
  }
  return 0;
}

static FnSig *fn_lookup(Ctx *c, Token name) {
  for (int i = 0; i < c->t->nfns; i++)
    if (tok_eq(c->t->fns[i].name, name)) return &c->t->fns[i];
  return NULL;
}
static StructSig *struct_lookup(Ctx *c, Token name) {
  for (int i = 0; i < c->t->nstructs; i++)
    if (tok_eq(c->t->structs[i].name, name)) return &c->t->structs[i];
  return NULL;
}
static EnumSig *enum_lookup(Ctx *c, Token name) {
  for (int i = 0; i < c->t->nenums; i++)
    if (tok_eq(c->t->enums[i].name, name)) return &c->t->enums[i];
  return NULL;
}
static int enum_has_variant(EnumSig *e, Token v) {
  for (int i = 0; i < e->decl->nkids; i++)
    if (e->decl->kids[i]->kind == ND_VARIANT && tok_eq(e->decl->kids[i]->tok, v))
      return 1;
  return 0;
}

/* room for one more entry in a growable table */
#define GROW(arr, n, cap)                                                   \
  do {                                                                      \
    if ((n) == (cap)) {                                                     \
      (cap) = (cap) ? (cap) * 2 : 16;                                       \
      (arr) = realloc((arr), (size_t)(cap) * sizeof *(arr));                \
    }                                                                       \
  } while (0)

/* collect every top-level function and struct signature. The tables only grow
 * here, before any body is checked, so a pointer into them stays valid. */
static void collect_signatures(Ctx *c, Node *root) {
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind == ND_FUNC) {
      GROW(c->t->fns, c->t->nfns, c->t->capfns);
      FnSig *f = &c->t->fns[c->t->nfns++];
      f->name = it->tok;
      f->decl = it;
      f->ret = fn_return_type(it);
      /* a generic function's return type is a type variable — it only becomes
       * concrete after monomorphization, so don't type-check against it here */
      for (int j = 0; j < it->nkids; j++)
        if (it->kids[j]->kind == ND_GENERICS) { f->ret = t_of(T_UNKNOWN); break; }
    } else if (it->kind == ND_ENUM) {
      GROW(c->t->enums, c->t->nenums, c->t->capenums);
      c->t->enums[c->t->nenums].name = it->tok;
      c->t->enums[c->t->nenums].decl = it;
      c->t->nenums++;
    } else if (it->kind == ND_STRUCT || it->kind == ND_EXTEND) {
      StructSig *s = struct_lookup(c, it->tok);
      if (!s) {
        GROW(c->t->structs, c->t->nstructs, c->t->capstructs);
        s = &c->t->structs[c->t->nstructs++];
        *s = (StructSig){0};
        s->name = it->tok;
      }
      for (int j = 0; j < it->nkids; j++) {
        Node *m = it->kids[j];
        if (m->kind == ND_FIELD) {
          GROW(s->fields, s->nfields, s->capfields);
          s->fields[s->nfields].name = m->tok;
          s->fields[s->nfields].tnode = decl_type_node(m);
          s->fields[s->nfields].type = type_of_typenode(decl_type_node(m));
          s->fields[s->nfields].flags = m->flags;
          s->fields[s->nfields].file = m->file;
          s->nfields++;
        } else if (m->kind == ND_FUNC) {
          GROW(s->methods, s->nmethods, s->capmethods);
          Node *recv = self_param(m);
          s->methods[s->nmethods].name = m->tok;
          s->methods[s->nmethods].ret = fn_return_type(m);
          s->methods[s->nmethods].decl = m;
          s->methods[s->nmethods].mut_recv =
              recv && is_mut_ptr_tnode(decl_type_node(recv));
          s->methods[s->nmethods].flags = m->flags;
          s->methods[s->nmethods].file = m->file;
          s->nmethods++;
        }
      }
    }
  }
}

static Type infer(Ctx *c, Node *n);

/* the value expression inside a call's ND_ARG wrapper */
static Node *arg_value(Node *a) { return a->nkids ? a->kids[0] : a; }

/* require an expression to be bool (unknown is tolerated) */
static void need_bool(Ctx *c, Node *n, int code, const char *what) {
  Type t = infer(c, n);
  if (t.kind != T_UNKNOWN && t.kind != T_BOOL)
    ERR(c, code, n->tok, "%s must be `bool`", what);
}

static void err_float_at_int(Ctx *c, Token at, Token name);
static int same_name(Type a, Type b);
static Node *nominal_decl(Ctx *c, Token name);
static Node *top_decl(Ctx *c, NodeKind kind, Token name);
static Node *find_kid_kind(Node *n, NodeKind k);

/* Is `t` a type variable of the function, or of the generic struct, being
 * checked (`a: T` in `func f<T>`)? It stands for many types, so sema does not
 * judge an operator on it; each instantiation is checked with `T` bound. */
static int is_tvar_type(Ctx *c, Type t) {
  if (t.kind != T_NAMED || nominal_decl(c, t.name)) return 0;
  Node *st = c->self_type.len ? top_decl(c, ND_STRUCT, c->self_type) : NULL;
  Node *gs[2] = {c->fn_gens, st ? find_kid_kind(st, ND_GENERICS) : NULL};
  for (int g = 0; g < 2; g++)
    for (int i = 0; gs[g] && i < gs[g]->nkids; i++)
      if (gs[g]->kids[i]->kind == ND_GENERIC_PARAM && tok_eq(gs[g]->kids[i]->tok, t.name))
        return 1;
  return 0;
}

/* combine two operands of an arithmetic/comparison op, enforcing the
 * no-implicit-coercion rule. Returns the resulting numeric type. */
static Type unify_numeric(Ctx *c, Node *at, Type a, Type b) {
  if (a.kind == T_UNKNOWN || b.kind == T_UNKNOWN) return t_of(T_UNKNOWN);
  if (is_tvar_type(c, a) || is_tvar_type(c, b)) return t_of(T_UNKNOWN);
  if (!t_numeric(a) || !t_numeric(b)) {
    ERR(c, SEMA_E_NUM_MIX, at->tok,
        "operator needs numeric operands");
    return t_of(T_UNKNOWN);
  }
  if (a.untyped && b.untyped)
    return (a.kind == T_FLOAT || b.kind == T_FLOAT) ? (Type){T_FLOAT, 1, {0}}
                                                    : (Type){T_INT, 1, {0}};
  if (a.untyped) { /* an int literal may also serve as a float */
    if (a.kind == T_INT || b.kind == T_FLOAT) return b;
  }
  if (b.untyped) {
    if (b.kind == T_INT || a.kind == T_FLOAT) return a;
  }
  /* a float literal against a sized integer: it has no integer value, so this
   * is a narrowing the spec never does implicitly (§6) */
  if (a.untyped && a.kind == T_FLOAT && b.kind == T_INT && b.name.len) {
    err_float_at_int(c, at->tok, b.name);
    return t_of(T_UNKNOWN);
  }
  if (b.untyped && b.kind == T_FLOAT && a.kind == T_INT && a.name.len) {
    err_float_at_int(c, at->tok, a.name);
    return t_of(T_UNKNOWN);
  }
  /* both concrete: must be the exact same type */
  if (a.kind == b.kind && same_name(a, b)) return a;
  ERR(c, SEMA_E_NUM_MIX, at->tok,
      "mixing `%.*s` and `%.*s` needs an explicit conversion (e.g. `%.*s(x)`)",
      a.name.len, a.name.start, b.name.len, b.name.start, b.name.len, b.name.start);
  return t_of(T_UNKNOWN);
}

/* `byte` is another spelling of `u8` (§5) */
static int is_u8_name(Token t) { return name_is(t, "u8") || name_is(t, "byte"); }

static int same_name(Type a, Type b) {
  if (a.kind == T_INT && b.kind == T_INT && is_u8_name(a.name) && is_u8_name(b.name))
    return 1;
  return a.name.len == b.name.len &&
         memcmp(a.name.start, b.name.start, (size_t)a.name.len) == 0;
}

/* is a value of type `v` assignable to a target of type `target`? */
static int assignable(Type target, Type v) {
  if (target.kind == T_UNKNOWN || v.kind == T_UNKNOWN) return 1;
  switch (target.kind) {
    /* `target.untyped` = a binding inferred from a literal (`var x = 1`); it
     * adapts to any concrete value of the same numeric kind on later assignment. */
    case T_INT:   return v.kind == T_INT && (target.untyped || v.untyped || same_name(target, v));
    case T_FLOAT: return (v.kind == T_FLOAT && (target.untyped || v.untyped || same_name(target, v))) ||
                         (v.kind == T_INT && v.untyped); /* int literal → float */
    case T_BOOL:   return v.kind == T_BOOL;
    case T_STRING: return v.kind == T_STRING;
    case T_OPT:    return 1; /* optionals accept null / wrapped values */
    case T_NAMED:  return 1; /* nominal compat is checked elsewhere */
    default:       return 1;
  }
}

static int is_compare(TokenKind k) {
  return k == TOK_EQEQ || k == TOK_BANGEQ || k == TOK_LT || k == TOK_LE ||
         k == TOK_GT || k == TOK_GE;
}
static int is_logical(TokenKind k) { return k == TOK_AMPAMP || k == TOK_PIPEPIPE; }
static int is_arith(TokenKind k) {
  switch (k) {
    case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH:
    case TOK_PERCENT: case TOK_PLUSPCT: case TOK_MINUSPCT: case TOK_STARPCT:
    case TOK_AMP: case TOK_PIPE: case TOK_CARET: case TOK_SHL: case TOK_SHR:
      return 1;
    default: return 0;
  }
}

/* structural equality (`a == b` on two struct values): every field must have
 * an equality of its own. Collections, slices, arrays, pointers and function
 * fields have none — those are rejected rather than silently compared. */
static int field_eq_ok(Ctx *c, Node *t, int depth, Token *bad, Token owner) {
  (void)owner;
  if (!t || depth > 8) return 1; /* unresolved: stay conservative */
  if (t->kind != ND_TYPE_NAME) return 0;
  for (int i = 0; i < t->nkids; i++)
    if (t->kids[i]->kind == ND_TYPE_ARGS) return 0; /* List<T>, Map<K,V>, … */
  if (name_is(t->tok, "List") || name_is(t->tok, "Map") || name_is(t->tok, "Set"))
    return 0;
  StructSig *nested = struct_lookup(c, t->tok);
  if (nested) {
    for (int i = 0; i < nested->nfields; i++) {
      if (bad) *bad = nested->fields[i].name;
      if (!field_eq_ok(c, nested->fields[i].tnode, depth + 1, bad, nested->name))
        return 0;
    }
  }
  return 1;
}

/* check an `==` / `!=` whose operands are nominal (struct) values */
static void check_struct_eq(Ctx *c, Node *n, Type a, Type b) {
  if (a.kind != T_NAMED || b.kind != T_NAMED) return;
  StructSig *sa = struct_lookup(c, a.name), *sb = struct_lookup(c, b.name);
  if (!sa || !sb) return;
  if (!same_name(a, b)) {
    ERR(c, SEMA_E_STRUCT_EQ, n->tok,
        "cannot compare `%.*s` with `%.*s`", a.name.len, a.name.start,
        b.name.len, b.name.start);
    return;
  }
  Token bad = (Token){0};
  for (int i = 0; i < sa->nfields; i++) {
    bad = sa->fields[i].name;
    if (!field_eq_ok(c, sa->fields[i].tnode, 0, &bad, sa->name)) {
      ERR(c, SEMA_E_STRUCT_EQ, n->tok,
          "`%.*s` has no structural equality: field `%.*s` is a type that "
          "cannot be compared with `==`",
          a.name.len, a.name.start, bad.len, bad.start);
      return;
    }
  }
}

/* ------------------------------------------------------------------ */
/* Untyped constants (§6) and the type they take (F26, F33)             */
/* ------------------------------------------------------------------ */

static Node *top_decl(Ctx *c, NodeKind kind, Token name);
static Node *value_kid(Node *n);
static Token first_tok(Node *n);
static int is_type_kind(NodeKind k);
static Node *call_arg(Node *n, int i); /* fwd */
static Token owned_tok(Token at, const char *text);

/* The value a `const` named `name` stands for, as seen from here: a local
 * `const` (its binding remembers it) or a top-level one. NULL when the name is
 * no `const`, or a binding of the same name shadows it. */
static Node *const_value(Ctx *c, Token name) {
  Sym *s = scope_lookup(c->scope, name);
  if (!s || !(s->flags & F_CONST)) return NULL;
  if (s->cinit) return s->cinit;
  Node *d = top_decl(c, ND_VARDECL, name);
  return d ? value_kid(d) : NULL;
}

/* the inclusive range of a sized integer type: `byte` is `u8`, `char` is a
 * Unicode scalar held in 32 bits (§5), and `usize`/`isize` are 64-bit here
 * (aarch64 only). Returns 0 for anything else, including `i128`/`u128`. */
static int int_type_bits(Token name, int *is_signed, int *bits) {
  static const struct { const char *n; int sg, bits; } tab[] = {
      {"i8", 1, 8},    {"i16", 1, 16},  {"i32", 1, 32},  {"i64", 1, 64},
      {"isize", 1, 64},{"u8", 0, 8},    {"byte", 0, 8},  {"u16", 0, 16},
      {"u32", 0, 32},  {"char", 0, 32}, {"u64", 0, 64},  {"usize", 0, 64},
  };
  for (size_t i = 0; i < sizeof tab / sizeof tab[0]; i++) {
    if (!name_is(name, tab[i].n)) continue;
    *is_signed = tab[i].sg;
    *bits = tab[i].bits;
    return 1;
  }
  return 0;
}

/* is `op` an operator an untyped constant expression may use? (The wrapping
 * `+%`/`-%`/`*%` need a width, which an untyped constant does not have.) */
static int is_const_op(TokenKind op) {
  switch (op) {
    case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH: case TOK_PERCENT:
    case TOK_AMP: case TOK_PIPE: case TOK_CARET: case TOK_SHL: case TOK_SHR:
      return 1;
    default: return 0;
  }
}
static void num_binop(Num *r, TokenKind op, const Num *a, const Num *b) {
  switch (op) {
    case TOK_PLUS: num_add(r, a, b); return;
    case TOK_MINUS: num_sub(r, a, b); return;
    case TOK_STAR: num_mul(r, a, b); return;
    case TOK_SLASH: num_quo(r, a, b); return;
    case TOK_PERCENT: num_rem(r, a, b); return;
    case TOK_AMP: num_bits(r, '&', a, b); return;
    case TOK_PIPE: num_bits(r, '|', a, b); return;
    case TOK_CARET: num_bits(r, '^', a, b); return;
    case TOK_SHL: num_shl(r, a, b); return;
    case TOK_SHR: num_shr(r, a, b); return;
    default: num_none(r, NUM_NONE); return;
  }
}

/* The exact value of a constant expression (§6): integer and float literals,
 * a `const`, `-`/`~` and the arithmetic, bitwise and shift operators over
 * them, and a conversion `T(c)` that keeps the value (which is why `comp 1 <<
 * 10` folds too — `comp` is a flag on the expression). There is no width
 * until the value meets a type, so `(1 << 100) >> 98` is 4. `r->st` is
 * NUM_NONE for anything that is not a constant (a local, a call, a wrapping
 * operator), and says what went wrong in one that is (a division by zero, a
 * negative shift count, a value past the precision). */
static void const_eval(Ctx *c, Node *n, Num *r, int depth);

/* A `comp { … }` block: what the compile-time interpreter makes of it is an
 * untyped constant like any other, checked against the type it gets (F42:
 * `let x: u8 = comp { return 300 }` printed 44). A bool, or no value at all,
 * is not one. (A `comp` call has its function's result type.) */
static void comptime_num(Ctx *c, Node *n, Num *r) {
  CTVal v = comptime_eval(c->t->root, n);
  if (!v.ok || v.is_bool) {
    num_none(r, NUM_NONE);
    return;
  }
  num_u64(r, v.v < 0 ? 0 - (uint64_t)v.v : (uint64_t)v.v);
  r->neg = v.v < 0;
}

static void const_eval_plain(Ctx *c, Node *n, Num *r, int depth) {
  switch (n->kind) {
    case ND_INT: num_parse_int(r, n->tok.start, n->tok.len); return;
    case ND_FLOAT: num_parse_float(r, n->tok.start, n->tok.len); return;
    case ND_UNARY:
      if (n->nkids != 1 || (n->tok.kind != TOK_MINUS && n->tok.kind != TOK_TILDE)) break;
      const_eval(c, n->kids[0], r, depth + 1);
      if (n->tok.kind == TOK_MINUS) num_neg(r, r);
      else num_not(r, r);
      if (r->st == NUM_NOTINT) num_none(r, NUM_NONE);
      return;
    case ND_BINARY: {
      if (n->nkids != 2 || !is_const_op(n->tok.kind)) break;
      const_eval(c, n->kids[0], r, depth + 1);
      if (r->st == NUM_NONE) return;
      Num b;
      const_eval(c, n->kids[1], &b, depth + 1);
      num_binop(r, n->tok.kind, r, &b);
      if (r->st == NUM_NOTINT) num_none(r, NUM_NONE); /* `1.5 % 2`: the backends' */
      return;
    }
    case ND_IDENT: {
      /* a `const`, unless a binding of the same name shadows it; one declared
       * a float (`const SCALE: f64 = 2`) is a float, so `SCALE / 4` is 0.5 */
      Node *v = const_value(c, n->tok);
      if (v) {
        const_eval(c, v, r, depth + 1);
        Sym *s = scope_lookup(c->scope, n->tok);
        if (r->st == NUM_OK && s && !s->type.untyped && s->type.kind == T_FLOAT)
          r->is_float = 1;
        return;
      }
      break;
    }
    case ND_CALL: {
      /* `T(c)` on an integer constant: the conversion is checked (§6), so when
       * it is legal the value is unchanged. When it is not, the conversion's
       * own range check reports it, and like an overflowing fold it is not a
       * value — so `let x: u8 = u8(300)` is one error, not two. `wrapTruncate`
       * does not fold: its whole point is to change the value. */
      Node *callee = n->kids[0], *v = call_arg(n, 0);
      int sg, bits;
      if (callee->kind != ND_IDENT || !v || call_arg(n, 1) ||
          !int_type_bits(callee->tok, &sg, &bits))
        break;
      const_eval(c, v, r, depth + 1);
      if (r->st == NUM_OK && !num_fits_int(r, sg, bits)) num_none(r, NUM_NONE);
      return;
    }
    default: break;
  }
  num_none(r, NUM_NONE);
}
static void const_eval(Ctx *c, Node *n, Num *r, int depth) {
  if (!n || depth > 32) { num_none(r, NUM_NONE); return; }
  if (n->kind == ND_BLOCK && (n->flags & F_COMP)) comptime_num(c, n, r);
  else const_eval_plain(c, n, r, depth);
}

/* is this a compile-time *float* constant? (`1.5`, `-1.5`, `1.5 * 2`, a
 * top-level `const` bound to one) */
static int is_float_const(Ctx *c, Node *n, int depth) {
  if (!n || depth > 32) return 0;
  switch (n->kind) {
    case ND_FLOAT: return 1;
    case ND_UNARY:
      return n->nkids == 1 && n->tok.kind == TOK_MINUS &&
             is_float_const(c, n->kids[0], depth + 1);
    case ND_BINARY:
      return n->nkids == 2 && is_arith(n->tok.kind) &&
             (is_float_const(c, n->kids[0], depth + 1) ||
              is_float_const(c, n->kids[1], depth + 1));
    case ND_IDENT: {
      Node *v = const_value(c, n->tok);
      return v && is_float_const(c, v, depth + 1);
    }
    default: return 0;
  }
}

/* ---- writing a typed constant back as one literal ---------------------- */

/* Once a constant has a type, sema has its exact value and every backend
 * should read that and nothing else: computed again at run time, `1 << 63`
 * and `4611686018427387904 * 2` overflow an i64 before they ever reach the
 * `u64` they are for. So each constant that gets a type is written back as a
 * literal — after every check has run, so no check reads a rewritten tree, and
 * never under a copy sema makes for itself (a generic body re-checked for one
 * binding), which it frees. */
static int plain_literal(Node *n, NodeKind kind) {
  if (n && n->kind == ND_UNARY && n->tok.kind == TOK_MINUS && n->nkids == 1) n = n->kids[0];
  return n && n->kind == kind;
}
static char *tok_text(Token t) {
  char *s = malloc((size_t)t.len + 1);
  memcpy(s, t.start, (size_t)t.len);
  s[t.len] = '\0';
  return s;
}
static void fold_later(Ctx *c, Node *n, NodeKind kind, int neg, char *text) {
  SemaTables *t = c->t;
  if (t->inst_depth > 0) { free(text); return; }
  if (t->nfolds == t->capfolds) {
    t->capfolds = t->capfolds ? t->capfolds * 2 : 32;
    t->folds = realloc(t->folds, (size_t)t->capfolds * sizeof *t->folds);
  }
  Fold *f = &t->folds[t->nfolds++];
  f->n = n;
  f->at = first_tok(n);
  f->kind = kind;
  f->neg = neg;
  f->text = text;
}
/* `n`, whose value is the whole number `v`, as an integer literal */
static void fold_int(Ctx *c, Node *n, const Num *v) {
  if (plain_literal(n, ND_INT) || c->t->inst_depth > 0) return;
  fold_later(c, n, ND_INT, v->neg, num_int_text(v));
}
/* `n` as a float literal of the value `d` it has in its float type */
static void fold_float(Ctx *c, Node *n, double d) {
  if (plain_literal(n, ND_FLOAT) || c->t->inst_depth > 0) return;
  char buf[48];
  num_float_text(d < 0 ? -d : d, buf, sizeof buf);
  fold_later(c, n, ND_FLOAT, d < 0, strdup(buf));
}
/* `n`, a comparison of two constants, as `true` or `false` */
static void fold_bool(Ctx *c, Node *n, int v) {
  fold_later(c, n, ND_BOOL, 0, strdup(v ? "true" : "false"));
}

/* ---- what a constant expression can get wrong -------------------------- */

/* the node a constant expression's error starts at: the operator that divided
 * by zero, the literal too wide to hold */
static Node *const_origin(Ctx *c, Node *n, int st, int depth) {
  if (!n || depth > 32) return n;
  if (n->kind == ND_IDENT) {
    Node *v = const_value(c, n->tok);
    return v ? const_origin(c, v, st, depth + 1) : n;
  }
  if ((n->kind == ND_UNARY || n->kind == ND_BINARY || n->kind == ND_CALL) && n->nkids) {
    for (int i = 0; i < n->nkids; i++) {
      Node *k = n->kids[i]->kind == ND_ARG ? arg_value(n->kids[i]) : n->kids[i];
      if (n->kind == ND_CALL && i == 0) continue;
      Num v;
      const_eval(c, k, &v, depth + 1);
      if (v.st == st) return const_origin(c, k, st, depth + 1);
    }
  }
  return n;
}
/* report a constant expression that has no value, once, where it goes wrong:
 * E0066 for a division by zero, E0044 for a negative shift count or a value
 * past the precision. Returns 1 when `v` was such an error. */
static int const_error(Ctx *c, Node *expr, const Num *v) {
  if (v->st == NUM_OK || v->st == NUM_NONE || v->st == NUM_NOTINT) return 0;
  Node *o = const_origin(c, expr, v->st, 0);
  SemaTables *t = c->t;
  /* reported once per origin, and only for real: a quiet probe or a copy
   * checked for a generic binding goes to a diagnostics list of its own */
  if (c->d != t->main_d) return 1;
  for (int i = 0; i < t->nreported; i++)
    if (t->reported[i] == o) return 1;
  if (t->nreported == t->capreported) {
    t->capreported = t->capreported ? t->capreported * 2 : 16;
    t->reported = realloc(t->reported, (size_t)t->capreported * sizeof *t->reported);
  }
  t->reported[t->nreported++] = o;
  Token at = o->kind == ND_BINARY || o->kind == ND_UNARY ? o->tok : first_tok(o);
  if (v->st == NUM_DIVZERO)
    ERR(c, SEMA_E_CONST_DIVZERO, at, "division by zero in a constant expression");
  else if (v->st == NUM_NEGSHIFT)
    ERR(c, SEMA_E_INT_RANGE, at,
        "a constant shift count must be 0 or more (§6); this one is negative");
  else if (o->kind == ND_INT)
    ERR(c, SEMA_E_INT_RANGE, at,
        "this integer literal is wider than the %d bits an integer constant holds (§6)",
        NUM_INT_BITS);
  else if (o->kind == ND_FLOAT)
    ERR(c, SEMA_E_INT_RANGE, at, "this float literal is too large for any float type (§6)");
  else
    ERR(c, SEMA_E_INT_RANGE, at,
        "this constant expression needs more than the %d bits an integer constant "
        "holds (§6)",
        NUM_INT_BITS);
  return 1;
}

/* ---- a constant meets a type ------------------------------------------- */

static void int_range_text(int sg, int bits, char *out, size_t cap) {
  Num lo, hi;
  num_u64(&hi, bits == 64 ? (sg ? 9223372036854775807ULL : ~0ULL)
                          : (sg ? (1ULL << (bits - 1)) - 1 : (1ULL << bits) - 1));
  num_u64(&lo, sg ? (bits == 64 ? 9223372036854775808ULL : 1ULL << (bits - 1)) : 0);
  char *l = num_int_text(&lo), *h = num_int_text(&hi);
  snprintf(out, cap, "%s%s to %s", sg ? "-" : "", l, h);
  free(l);
  free(h);
}

/* `expr` sits where a value of the sized integer type `name` is required: an
 * integer constant the type cannot hold is a compile error, never a silent
 * truncation (`let u: u8 = 256` used to print 0); one it can hold is written
 * back as that exact value. `slack` is 1 for the end of a half-open `a..<b`,
 * which may name one past the maximum. `hint` is appended to the message (a
 * default type says how to choose another). Returns 1 when it reported. */
static int int_fits(Ctx *c, Node *expr, Token name, int slack, const char *hint) {
  int sg, bits;
  if (!int_type_bits(name, &sg, &bits)) return 0;
  Num v;
  const_eval(c, expr, &v, 0);
  if (v.st != NUM_OK) return const_error(c, expr, &v);
  if (v.is_float) return 0; /* E0045, where a float meets an integer type */
  if (num_fits_int(&v, sg, bits)) {
    fold_int(c, expr, &v);
    return 0;
  }
  if (slack && !v.neg) { /* one past the maximum */
    Num one, below;
    num_u64(&one, 1);
    num_sub(&below, &v, &one);
    if (num_fits_int(&below, sg, bits)) {
      fold_int(c, expr, &v);
      return 0;
    }
  }
  char range[96], *txt = num_int_text(&v);
  int_range_text(sg, bits, range, sizeof range);
  Node *lit = plain_literal(expr, ND_INT) ? expr : NULL;
  if (lit && lit->kind == ND_INT && !num_fits_int(&v, 0, 64)) /* report it as written */
    ERR(c, SEMA_E_INT_RANGE, lit->tok,
        "the integer literal `%.*s` does not fit in `%.*s` (range %s)%s", lit->tok.len,
        lit->tok.start, name.len, name.start, range, hint);
  else
    ERR(c, SEMA_E_INT_RANGE, first_tok(expr), "%s%s does not fit in `%.*s` (range %s)%s",
        v.neg ? "-" : "", txt, name.len, name.start, range, hint);
  free(txt);
  return 1;
}
static void check_int_fits_slack(Ctx *c, Node *expr, Token name, int slack) {
  int_fits(c, expr, name, slack, "");
}
static void check_int_const_fits(Ctx *c, Node *expr, Token name) {
  int_fits(c, expr, name, 0, "");
}

/* `expr` sits where an `f32` or `f64` is required: a constant is rounded to
 * the nearest value of that type, and one past its largest finite value is a
 * compile error, never an infinity (`let f: f32 = 1e39` printed `inf`). An
 * integer constant may be a float (`let x: f64 = 1 << 70`). */
static int float_fits(Ctx *c, Node *expr, Token name, const char *hint) {
  int f32 = name_is(name, "f32");
  if (!f32 && !name_is(name, "f64")) return 0;
  Num v;
  const_eval(c, expr, &v, 0);
  if (v.st != NUM_OK) return const_error(c, expr, &v);
  int over;
  double d = f32 ? num_round(&v, 24, -126, 127, &over) : num_round(&v, 53, -1022, 1023, &over);
  if (over) {
    ERR(c, SEMA_E_INT_RANGE, first_tok(expr),
        "this constant does not fit in `%.*s` (its largest finite value is %s)%s",
        name.len, name.start, f32 ? "3.40282347e+38" : "1.7976931348623157e+308", hint);
    return 1;
  }
  /* every backend reads a float literal as its nearest f64, and converts a
   * small integer exactly; anything else is written back as the value */
  if (plain_literal(expr, ND_INT) && num_fits_int(&v, 1, 25)) return 0;
  if (plain_literal(expr, ND_FLOAT) &&
      (!f32 || (double)(float)num_round(&v, 53, -1022, 1023, &over) == d))
    return 0;
  if (c->t->inst_depth == 0) {
    char buf[48];
    num_float_text(d < 0 ? -d : d, buf, sizeof buf);
    fold_later(c, expr, ND_FLOAT, d < 0, strdup(buf));
  }
  return 0;
}

/* `expr` is an untyped constant with no type to take but its default (§3, §6:
 * a `let`/`var`, a value printed or formatted, a type variable only constants
 * decide): `i64` for an integer, `f64` for a float. One that does not fit is
 * an error that says how to give it another type. */
static int default_fits(Ctx *c, Node *expr, const char *hint) {
  static const char i64s[] = "i64", f64s[] = "f64";
  Num v;
  const_eval(c, expr, &v, 0);
  if (v.st != NUM_OK) return const_error(c, expr, &v);
  Token name = first_tok(expr);
  name.start = v.is_float ? f64s : i64s;
  name.len = 3;
  if (v.is_float) return float_fits(c, expr, name, "");
  char h[160];
  snprintf(h, sizeof h, ", an untyped constant's default type (§6)%s",
           num_fits_int(&v, 0, 64) ? hint : "");
  return int_fits(c, expr, name, 0, h);
}

static void err_float_at_int(Ctx *c, Token at, Token name) {
  ERR(c, SEMA_E_FLOAT_AT_INT, at,
      "a float literal cannot be used where `%.*s` is required "
      "(§6: no silent narrowing — write an integer, or convert explicitly)",
      name.len, name.start);
}

static void type_shift_lefts(Ctx *c, Node *e, Token name, int depth); /* fwd */

/* `expr` is used where the declared type `tnode` is required. Checks what sema
 * can fold: an integer constant the type cannot hold, and a float constant
 * where an integer is wanted. Recurses through `T?` and into array/slice
 * literals, so a typed array checks each element. */
static void check_const_range(Ctx *c, Node *tnode, Node *expr) {
  if (!tnode || !expr) return;
  switch (tnode->kind) {
    case ND_TYPE_OPTIONAL:
      if (tnode->nkids) check_const_range(c, tnode->kids[0], expr);
      return;
    case ND_TYPE_SLICE:
    case ND_TYPE_ARRAY: {
      /* `[]T` holds the element type; `[N]T` holds it last, after the length */
      Node *el = tnode->nkids ? tnode->kids[tnode->nkids - 1] : NULL;
      if (expr->kind != ND_ARRAYLIT || !el) return;
      for (int i = 0; i < expr->nkids; i++)
        check_const_range(c, el, expr->kids[i]);
      return;
    }
    case ND_TYPE_NAME:
      if (expr->kind == ND_ARRAYLIT) return;
      for (int i = 0; i < tnode->nkids; i++)
        if (tnode->kids[i]->kind == ND_TYPE_ARGS) return; /* `List<u8>`, … */
      if (is_float_name(tnode->tok)) { /* `let f: f32 = 1e39` */
        float_fits(c, expr, tnode->tok, "");
        return;
      }
      if (!is_int_name(tnode->tok)) return;
      if (is_float_const(c, expr, 0)) {
        err_float_at_int(c, first_tok(expr), tnode->tok);
        return;
      }
      check_int_const_fits(c, expr, tnode->tok);
      type_shift_lefts(c, expr, tnode->tok, 0); /* `let x: u8 = 1 << n` */
      return;
    default:
      return; /* pointers, function types, `T.U`, … */
  }
}

/* An untyped float constant that meets an `f32` — in a comparison, an
 * arithmetic operation, a compound assignment or a switch pattern — is an
 * `f32`, rounded to nearest (§6, as in Go): with `f: f32 = 0.1`, `f == 0.1`
 * holds and `f > 0.1` does not. Every backend reads a float literal as an f64
 * (C compared `(double)f == 0.1`, false), so the constant is written back as
 * the conversion `f32(c)`, which they all type as an f32: the comparison is
 * of two f32s and `f * 0.1` is single-precision. An integer constant needs no
 * conversion: each backend already gives it the float operand's type, and
 * float_fits writes one an f32 cannot hold exactly as the value it rounds to.
 * `expr` has passed float_fits. */
static void f32_operand(Ctx *c, Node *expr, Token name) {
  if (!name_is(name, "f32") || c->t->inst_depth > 0 || !is_float_const(c, expr, 0)) return;
  for (int i = 0; i < c->t->nfolds; i++) /* once, however often it is checked */
    if (c->t->folds[i].n == expr && c->t->folds[i].kind == ND_CALL) return;
  fold_later(c, expr, ND_CALL, 0, tok_text(name));
}

/* `x == 300` / `x + 300` where `x` is a sized integer: the untyped operand
 * adapts to `x`'s type, so it has to fit in it. The right operand of a shift
 * is exempt — it is a bit count, not a value of the left-hand type. */
static void check_untyped_operands(Ctx *c, Node *n, Type r, Type a, Type b) {
  if (r.kind == T_FLOAT && !r.untyped && r.name.len && n->nkids == 2) {
    for (int k = 0; k < 2; k++)
      if ((k ? b : a).untyped && !float_fits(c, n->kids[k], r.name, ""))
        f32_operand(c, n->kids[k], r.name); /* `f == 0.1` compares two f32s */
    return;
  }
  if (r.kind != T_INT || r.untyped || !r.name.len || n->nkids != 2) return;
  if (a.untyped) {
    check_int_const_fits(c, n->kids[0], r.name);
    type_shift_lefts(c, n->kids[0], r.name, 0);
  }
  if (b.untyped && n->tok.kind != TOK_SHL && n->tok.kind != TOK_SHR) {
    check_int_const_fits(c, n->kids[1], r.name);
    type_shift_lefts(c, n->kids[1], r.name, 0);
  }
}

static int is_untyped_const(Ctx *c, Node *n, int depth); /* fwd */
static Type quiet_type(Ctx *c, Node *e);                  /* fwd */

/* `1 << n` with a count that is not a constant: the shift has the type of
 * what is shifted, and an untyped constant there takes the type the shift is
 * used as (§6, as in Go), so `let x: u8 = 1 << n` shifts a `u8` — and a count
 * of 8 or more traps, as for any `u8`. The constant is written back as that
 * conversion, `u8(1) << n`, which both backends already type. Applied to an
 * expression `e` of untyped integer type used where `name` is required. */
static void type_shift_lefts(Ctx *c, Node *e, Token name, int depth) {
  if (!e || depth > 32) return;
  if (e->kind == ND_UNARY && e->nkids == 1 &&
      (e->tok.kind == TOK_MINUS || e->tok.kind == TOK_TILDE)) {
    type_shift_lefts(c, e->kids[0], name, depth + 1);
    return;
  }
  if (e->kind != ND_BINARY || e->nkids != 2 || !is_arith(e->tok.kind)) return;
  Num v;
  const_eval(c, e, &v, 0);
  if (v.st != NUM_NONE) return; /* a constant: checked whole, where it lands */
  if (e->tok.kind == TOK_SHL || e->tok.kind == TOK_SHR) {
    Node *l = e->kids[0];
    if (is_untyped_const(c, l, 0) && !is_float_const(c, l, 0) &&
        !int_fits(c, l, name, 0, "") && c->t->inst_depth == 0)
      fold_later(c, l, ND_CALL, 0, tok_text(name));
    return;
  }
  for (int i = 0; i < 2; i++)
    if (quiet_type(c, e->kids[i]).untyped) type_shift_lefts(c, e->kids[i], name, depth + 1);
}

/* `a << n` / `a >> n` (§6): the count may be any integer type, signed or
 * unsigned, and the result has the type of what is shifted. A negative count
 * traps at run time, as one at or past the width does; one that is a
 * constant must be 0 or more. Constants on both sides are a constant shift,
 * evaluated exactly. */
static Type shift_type(Ctx *c, Node *n, Type a, Type b) {
  if (a.kind == T_UNKNOWN || is_tvar_type(c, a)) return t_of(T_UNKNOWN);
  if (is_tvar_type(c, b)) b = t_of(T_UNKNOWN);
  if (!t_numeric(a) || (b.kind != T_UNKNOWN && !t_numeric(b))) {
    ERR(c, SEMA_E_NUM_MIX, n->tok, "operator needs numeric operands");
    return t_of(T_UNKNOWN);
  }
  Num av, cv;
  const_eval(c, n->kids[0], &av, 0);
  const_eval(c, n->kids[1], &cv, 0);
  if (b.kind == T_FLOAT && !(cv.st == NUM_OK && num_is_int(&cv))) {
    ERR(c, SEMA_E_NUM_MIX, first_tok(n->kids[1]),
        "a shift count is an integer, of any integer type (§6)");
    return t_of(T_UNKNOWN);
  }
  if (a.kind == T_FLOAT) {
    if (!(a.untyped && av.st == NUM_OK && num_is_int(&av))) {
      ERR(c, SEMA_E_NUM_MIX, first_tok(n->kids[0]), "only an integer can be shifted (§6)");
      return t_of(T_UNKNOWN);
    }
    a = (Type){T_INT, 1, {0}}; /* `4.0 << 1` is the integer constant 8 */
  }
  if (av.st == NUM_NONE && cv.st != NUM_NONE) { /* `x << 3`: a constant count */
    if (const_error(c, n->kids[1], &cv)) return a;
    if (cv.neg) {
      ERR(c, SEMA_E_INT_RANGE, first_tok(n->kids[1]),
          "a constant shift count must be 0 or more (§6); this one is negative");
      return a;
    }
    if (!num_fits_int(&cv, 0, 64)) {
      ERR(c, SEMA_E_INT_RANGE, first_tok(n->kids[1]),
          "this shift count is past the width of every integer type");
      return a;
    }
    fold_int(c, n->kids[1], &cv);
  }
  if (!a.untyped) return a;
  return (Type){T_INT, 1, {0}};
}

/* `& | ^ ~` act on an integer's bits, and `%` and the wrapping `+% -% *%` on
 * its width (§6); a float has neither. `f % 2.0` and `f & g` reached clang as
 * invalid C, and natively `~f` printed `f`. */
static int int_only_op(TokenKind op) {
  switch (op) {
    case TOK_AMP: case TOK_PIPE: case TOK_CARET: case TOK_TILDE: case TOK_PERCENT:
    case TOK_PLUSPCT: case TOK_MINUSPCT: case TOK_STARPCT:
      return 1;
    default: return 0;
  }
}
static void type_text(Type t, char *buf, size_t cap);
/* 1 (and reported) when `op`, of type `r`, is one of those on a float */
static int float_at_int_op(Ctx *c, Token at, TokenKind op, Type r) {
  if (r.kind != T_FLOAT || !int_only_op(op)) return 0;
  char got[80];
  type_text(r, got, sizeof got);
  ERR(c, SEMA_E_NUM_MIX, at, "`%.*s` takes integers, not %s (§6)", at.len, at.start, got);
  return 1;
}

/* The type of `a op b` for an arithmetic, bitwise or shift operator `op`,
 * reporting what is wrong with it (§6). A compound assignment `t op= v` is
 * `t = t op v`, so it is checked here too, `n` being its ND_ASSIGN: then
 * `operands` is 0, its constant having been checked against `t` already. */
static Type arith_type(Ctx *c, Node *n, TokenKind op, Type a, Type b, int operands) {
  if (op == TOK_SHL || op == TOK_SHR) return shift_type(c, n, a, b);
  Type r = unify_numeric(c, n, a, b);
  if (float_at_int_op(c, n->tok, op, r)) return t_of(T_UNKNOWN);
  if (operands) check_untyped_operands(c, n, r, a, b);
  return r;
}

/* the operator a compound assignment applies: `+` for `+=` */
static TokenKind compound_op(TokenKind k) {
  switch (k) {
    case TOK_PLUSEQ: return TOK_PLUS;
    case TOK_MINUSEQ: return TOK_MINUS;
    case TOK_STAREQ: return TOK_STAR;
    case TOK_SLASHEQ: return TOK_SLASH;
    case TOK_PERCENTEQ: return TOK_PERCENT;
    case TOK_AMPEQ: return TOK_AMP;
    case TOK_PIPEEQ: return TOK_PIPE;
    case TOK_CARETEQ: return TOK_CARET;
    case TOK_SHLEQ: return TOK_SHL;
    case TOK_SHREQ: return TOK_SHR;
    default: return TOK_EQ;
  }
}

/* the value of the `i`th ND_ARG of a call, or NULL */
static Node *call_arg(Node *n, int i) {
  int k = 0;
  for (int j = 1; j < n->nkids; j++)
    if (n->kids[j]->kind == ND_ARG && k++ == i) return arg_value(n->kids[j]);
  return NULL;
}

/* `wrapTruncate(T, x)` (§6) — the explicit opt-in to silent truncation, the
 * one conversion that keeps the low bits instead of trapping. `T` names a
 * sized integer type and the result has that type; a float has no low bits to
 * keep, so `wrapTruncate(f32, x)` and `wrapTruncate(i32, 1.5)` are errors. */
static Type check_wrap_truncate(Ctx *c, Node *n, int nargs, Type vt) {
  Node *t = call_arg(n, 0), *v = call_arg(n, 1);
  if (nargs != 2 || !t || t->kind != ND_IDENT || !is_int_name(t->tok)) {
    ERR(c, SEMA_E_WRAPTRUNC, n->kids[0]->tok,
        "`wrapTruncate(T, x)` takes a sized integer type and a value "
        "(§6: `wrapTruncate(i32, n)`)");
    return t_of(T_UNKNOWN);
  }
  if (v && is_float_const(c, v, 0)) {
    err_float_at_int(c, first_tok(v), t->tok);
    return (Type){T_INT, 0, t->tok};
  }
  if (v && vt.kind == T_FLOAT) /* a float variable has no low bits either */
    ERR(c, SEMA_E_FLOAT_AT_INT, first_tok(v),
        "`wrapTruncate` keeps the low bits of an integer, and a float has none "
        "(§6: convert it first — `wrapTruncate(%.*s, i64(x))`)",
        t->tok.len, t->tok.start);
  return (Type){T_INT, 0, t->tok};
}

/* Is `n` an untyped constant — literals, `-`/`~` and arithmetic over them, or
 * a `const` bound to one? Only such an initializer gives a `let`/`var` the
 * default type: an untyped result of anything else (`opt orelse 0`, a range's
 * loop variable) is a type sema does not know, not a literal's. */
static int is_untyped_const(Ctx *c, Node *n, int depth) {
  if (!n || depth > 32) return 0;
  if (n->kind == ND_BLOCK && (n->flags & F_COMP)) { /* `comp { return 5 }` */
    CTVal v = comptime_eval(c->t->root, n);
    return v.ok && !v.is_bool;
  }
  switch (n->kind) {
    case ND_INT:
    case ND_FLOAT:
      return 1;
    case ND_UNARY:
      return n->nkids == 1 && (n->tok.kind == TOK_MINUS || n->tok.kind == TOK_TILDE) &&
             is_untyped_const(c, n->kids[0], depth + 1);
    case ND_BINARY:
      return n->nkids == 2 && is_arith(n->tok.kind) &&
             is_untyped_const(c, n->kids[0], depth + 1) &&
             is_untyped_const(c, n->kids[1], depth + 1);
    case ND_IDENT: {
      Sym *s = scope_lookup(c->scope, n->tok);
      return s && (s->flags & F_CONST) && s->type.untyped;
    }
    default:
      return 0;
  }
}

/* the type an untyped constant takes when a runtime binding holds it: `i64`
 * for an integer, `f64` for a float (as `n := 5` is an `int` in Go) */
static Type default_type(Type t, Token at) {
  static const char i64s[] = "i64", f64s[] = "f64";
  Token name = at;
  name.start = t.kind == T_FLOAT ? f64s : i64s;
  name.len = 3;
  return (Type){t.kind == T_FLOAT ? T_FLOAT : T_INT, 0, name};
}

static StructSig *member_owner(Ctx *c, Node *recv, Type rt, Node **targs);
static Type through_targs(Ctx *c, StructSig *s, Node *tn, Type t, Node *targs);
static Node *ret_tnode(Node *fn);
static Node *find_kid_kind(Node *n, NodeKind k);
static int is_local_name(Ctx *c, Token t);
static void type_text(Type t, char *buf, size_t cap);
static Node *nominal_decl(Ctx *c, Token name);
static Node *value_tnode(Ctx *c, Node *e, int depth);
static Node *call_tnode(Ctx *c, Node *n, int depth);
static Type tn_type(Ctx *c, Node *tn);
static Type named_type(TKind k, const char *name, Token at);
static Node *opt_payload(Node *tn);
static Node *elem_tnode(Ctx *c, Node *tn);
static Node *branch_value(Node *b);
static Type lambda_result(Ctx *c, Node *lam);
static Type branches_type(Ctx *c, Node *n, int report);
static int check_branch_values(Ctx *c, Node *tn, Node *n, const char *what,
                               const char *verb);
static Node *type_tnode(Ctx *c, Type t, Token at);
static int tnode_fits(Ctx *c, Node *want, Node *got);
static void tnode_spell(Node *tn, char *buf, size_t cap, int depth);
static void define_arm_payloads(Ctx *c, Node *sw, Node *arm);
static Type quiet_type(Ctx *c, Node *e);
static void check_value_type_v(Ctx *c, Node *tn, Node *expr, const char *what,
                               const char *verb);
static Node *lit_arr_tnode(Ctx *c, Node *lit, int dflt, int depth);
static Node *lit_elem_tnode(Ctx *c, Node *lit, int dflt, int depth);
static int check_lit_elems(Ctx *c, Node *tn, Node *lit);
static Node *got_tnode(Ctx *c, Node *e);
static int known_shape(Ctx *c, Node *tn);
static int is_tvar_tnode(Ctx *c, Node *tn);
static Node *clone_type(Node *n, int depth);
static Node *keep_made(Ctx *c, Node *n);

/* Does `base` (of type `bt`) have the built-in `.len`: a string, a `[N]T`, a
 * `[]T`, or a `List`, `Map` or `Channel` that no struct of that name shadows? */
static int has_builtin_len(Ctx *c, Node *base, Type bt) {
  if (bt.kind == T_STRING) return 1;
  Node *tn = got_tnode(c, base);
  if (!tn) return 0;
  if (tn->kind == ND_TYPE_SLICE || tn->kind == ND_TYPE_ARRAY) return 1;
  return tn->kind == ND_TYPE_NAME && !struct_lookup(c, tn->tok) &&
         (name_is(tn->tok, "string") || name_is(tn->tok, "List") ||
          name_is(tn->tok, "Map") || name_is(tn->tok, "Channel"));
}

/* The enum whose case `e` names, `Color.blue` or `Shape.rect(…)`, or NULL. Its
 * value has that enum's type, not its backing integer's: `takes(Color.blue)`
 * passed 2 to an `i64` parameter (F41). */
static EnumSig *enum_case_of(Ctx *c, Node *e) {
  if (e && e->kind == ND_CALL && e->nkids) e = e->kids[0];
  if (!e || e->kind != ND_MEMBER || !e->nkids || e->kids[0]->kind != ND_IDENT ||
      is_local_name(c, e->kids[0]->tok))
    return NULL;
  EnumSig *en = enum_lookup(c, e->kids[0]->tok);
  return en && enum_has_variant(en, e->tok) ? en : NULL;
}

/* the enum a value of type `t` belongs to, or NULL */
static EnumSig *enum_of_type(Ctx *c, Type t) {
  return t.kind == T_NAMED ? enum_lookup(c, t.name) : NULL;
}

/* An enum value is not a number (§9): comparing one with a number, or with a
 * case of another enum, compared backing integers (F41). 1 if reported. */
static int check_enum_compare(Ctx *c, Token at, Type a, Type b) {
  EnumSig *ea = enum_of_type(c, a), *eb = enum_of_type(c, b);
  if (!ea && !eb) return 0;
  if (ea && eb) {
    if (same_name(a, b)) return 0;
    ERR(c, SEMA_E_NUM_MIX, at, "cannot compare a `%.*s` with a `%.*s`", a.name.len,
        a.name.start, b.name.len, b.name.start);
    return 1;
  }
  Type e = ea ? a : b, o = ea ? b : a;
  if (!t_numeric(o)) return 0;
  char got[80];
  type_text(o, got, sizeof got);
  ERR(c, SEMA_E_NUM_MIX, at,
      "cannot compare a `%.*s` with %s: an enum value is not a number (§9)",
      e.name.len, e.name.start, got);
  return 1;
}

/* An index is an integer (§11d): `xs[Color.blue]`, `xs[true]` and `xs[1.0]`
 * read the element at the backing integer, at 1 and at 1. */
static void check_index_value(Ctx *c, Node *ix) {
  Type it = quiet_type(c, ix);
  if (it.kind == T_FLOAT && it.untyped) {
    ERR(c, SEMA_E_FLOAT_AT_INT, first_tok(ix),
        "a float literal cannot be an index (§6: no silent narrowing — write an integer)");
    return;
  }
  if (!(it.kind == T_BOOL || it.kind == T_STRING || it.kind == T_FLOAT || it.kind == T_OPT ||
        (it.kind == T_NAMED && nominal_decl(c, it.name))))
    return;
  char got[80];
  type_text(it, got, sizeof got);
  ERR(c, SEMA_E_ASSIGN_TYPE, first_tok(ix), "an index is an integer, but this value is %s",
      got);
}
/* ...of a string, an array, a slice or a List (`bt` is what is indexed); a
 * Map's key is no index */
static void check_index_type(Ctx *c, Node *n, Type bt) {
  if (n->nkids < 2) return;
  if (bt.kind != T_STRING && !elem_tnode(c, got_tnode(c, n->kids[0]))) return;
  Node *ix = n->kids[1];
  if (ix->kind != ND_RANGE) {
    check_index_value(c, ix);
    return;
  }
  for (int i = 0; i < ix->nkids; i++) check_index_value(c, ix->kids[i]);
}

/* Why the operand `e` (of type `t`) of a comparison has no `==` (`eq`) or no
 * order: an array, a slice or a collection has neither, a value of an enum
 * whose cases carry payloads has neither, and a struct has no order (its
 * `==` is check_struct_eq's). NULL when it has what `op` needs, or sema
 * cannot tell. C refused each in clang; natively `xs < ys` and `p < q`
 * compared addresses or nothing and printed `true` or `false`. */
static const char *no_compare(Ctx *c, Node *e, Type t, int eq) {
  Node *tn = got_tnode(c, e);
  if (tn && (tn->kind == ND_TYPE_ARRAY || tn->kind == ND_TYPE_SLICE)) return "an array or a slice";
  if (tn && tn->kind == ND_TYPE_NAME && !struct_lookup(c, tn->tok) &&
      find_kid_kind(tn, ND_TYPE_ARGS)) {
    if (name_is(tn->tok, "List")) return "a `List`";
    if (name_is(tn->tok, "Map")) return "a `Map`";
  }
  if (t.kind != T_NAMED || is_tvar_type(c, t)) return NULL;
  Node *en = top_decl(c, ND_ENUM, t.name);
  for (int i = 0; en && i < en->nkids; i++) {
    Node *v = en->kids[i];
    for (int j = 0; v->kind == ND_VARIANT && j < v->nkids; j++)
      if (is_type_kind(v->kids[j]->kind)) return "a value of an enum whose cases carry payloads";
  }
  if (!eq && (top_decl(c, ND_STRUCT, t.name) || top_decl(c, ND_UNION, t.name)))
    return "a struct value";
  return NULL;
}
/* 1 (and reported) when a comparison's operands cannot be compared so */
static int check_comparable(Ctx *c, Node *n, Type a, Type b) {
  int eq = n->tok.kind == TOK_EQEQ || n->tok.kind == TOK_BANGEQ;
  for (int i = 0; i < 2; i++) {
    const char *why = no_compare(c, n->kids[i], i ? b : a, eq);
    if (!why) continue;
    if (eq)
      ERR(c, SEMA_E_STRUCT_EQ, n->tok, "`%.*s` cannot compare %s: it has no equality",
          n->tok.len, n->tok.start, why);
    else
      ERR(c, SEMA_E_NUM_MIX, n->tok, "`%.*s` cannot order %s", n->tok.len, n->tok.start, why);
    return 1;
  }
  return 0;
}

/* infer a type for an expression, checking it (and its children) as we go */
static Type infer(Ctx *c, Node *n) {
  if (!n) return t_of(T_UNKNOWN);
  switch (n->kind) {
    case ND_INT: return (Type){T_INT, 1, {0}};
    case ND_FLOAT: return (Type){T_FLOAT, 1, {0}};
    case ND_STRING:
    case ND_RAWSTRING: return t_of(T_STRING);
    case ND_BOOL: return t_of(T_BOOL);
    case ND_NULLLIT: return t_of(T_OPT);
    /* `loop { ... break v ... }` in value position: the type of its break value
     * (§8). Every break of one loop shares a type, so the first one decides. */
    case ND_LOOP: return infer(c, ast_loop_break_value(n));
    case ND_IDENT:
    case ND_SELF: {
      Sym *s = scope_lookup(c->scope, n->tok);
      return s ? s->type : t_of(T_UNKNOWN);
    }
    case ND_BINARY: {
      Type a = infer(c, n->kids[0]);
      Type b = infer(c, n->kids[1]);
      TokenKind op = n->tok.kind;
      if (is_logical(op)) {
        if (a.kind != T_UNKNOWN && a.kind != T_BOOL)
          ERR(c, SEMA_E_NONBOOL_OP, n->kids[0]->tok, "operand of `&&`/`||` must be `bool`");
        if (b.kind != T_UNKNOWN && b.kind != T_BOOL)
          ERR(c, SEMA_E_NONBOOL_OP, n->kids[1]->tok, "operand of `&&`/`||` must be `bool`");
        return t_of(T_BOOL);
      }
      if (is_compare(op)) {
        /* `xs < ys`, `p < q` on structs, `l == m` on Lists (§6, §9) */
        if (check_comparable(c, n, a, b)) return t_of(T_BOOL);
        if (op == TOK_EQEQ || op == TOK_BANGEQ) check_struct_eq(c, n, a, b);
        /* `opt == 8080` compares the payload when there is one (the backends
         * do), so the value has the payload's type: `opt_u8 == 300` never
         * holds, and `opt_i64 == k_i32` mixes two types */
        if ((op == TOK_EQEQ || op == TOK_BANGEQ) && (a.kind == T_OPT) != (b.kind == T_OPT)) {
          int left = a.kind == T_OPT;
          Type p = tn_type(c, opt_payload(value_tnode(c, n->kids[left ? 0 : 1], 0)));
          if (p.kind == T_UNKNOWN || p.kind == T_OPT) return t_of(T_BOOL);
          if (left) a = p;
          else b = p;
        }
        if (check_enum_compare(c, n->tok, a, b)) return t_of(T_BOOL);
        if (t_numeric(a) || t_numeric(b))
          check_untyped_operands(c, n, unify_numeric(c, n, a, b), a, b);
        /* two constants compare exactly, before either has a type (§6):
         * `18446744073709551615 > 0` holds, though as an i64 it is -1 */
        if (a.untyped && b.untyped && t_numeric(a) && t_numeric(b)) {
          Num x, y;
          const_eval(c, n->kids[0], &x, 0);
          const_eval(c, n->kids[1], &y, 0);
          if (!const_error(c, n->kids[0], &x) && !const_error(c, n->kids[1], &y) &&
              x.st == NUM_OK && y.st == NUM_OK) {
            int k = num_cmp(&x, &y);
            TokenKind op2 = n->tok.kind;
            fold_bool(c, n, op2 == TOK_EQEQ ? k == 0 : op2 == TOK_BANGEQ ? k != 0
                            : op2 == TOK_LT ? k < 0 : op2 == TOK_LE ? k <= 0
                            : op2 == TOK_GT ? k > 0 : k >= 0);
          }
        }
        return t_of(T_BOOL);
      }
      if (is_arith(op)) return arith_type(c, n, op, a, b, 1);
      /* `ch <- v`: a `Channel<T>` carries `T`s */
      if (op == TOK_CHANARROW) {
        Node *ct = value_tnode(c, n->kids[0], 0);
        Node *e = ct && ct->kind == ND_TYPE_NAME && name_is(ct->tok, "Channel")
                      ? elem_tnode(c, ct) : NULL;
        if (e) {
          check_const_range(c, e, n->kids[1]);
          check_value_type_v(c, e, n->kids[1], "a value sent on this channel", "must be");
        }
        return t_of(T_VOID);
      }
      return t_of(T_UNKNOWN);
    }
    case ND_UNARY: {
      Type x = infer(c, n->kids[0]);
      if (n->tok.kind == TOK_BANG) {
        if (x.kind != T_UNKNOWN && x.kind != T_BOOL)
          ERR(c, SEMA_E_NONBOOL_OP, n->kids[0]->tok, "operand of `!` must be `bool`");
        return t_of(T_BOOL);
      }
      if (n->tok.kind == TOK_MINUS || n->tok.kind == TOK_TILDE) {
        /* `-Color.blue` negated its backing integer, and `-true` was `true`
         * in C and -1 natively */
        if (x.kind == T_BOOL || x.kind == T_STRING || x.kind == T_OPT ||
            (x.kind == T_NAMED && nominal_decl(c, x.name))) {
          ERR(c, SEMA_E_NUM_MIX, n->tok, "operator needs numeric operands");
          return t_of(T_UNKNOWN);
        }
        if (float_at_int_op(c, n->tok, n->tok.kind, x)) return t_of(T_UNKNOWN);
        return x;
      }
      /* `*p` is its pointee and `<-ch` its channel's element */
      if (n->tok.kind == TOK_STAR || n->tok.kind == TOK_CHANARROW)
        return tn_type(c, value_tnode(c, n, 0));
      return t_of(T_UNKNOWN); /* &x */
    }
    case ND_ORELSE: {
      Type a = infer(c, n->kids[0]);
      Type d = infer(c, n->kids[1]);
      /* `a orelse 3` with `a: i64`: a value that is never null has no default
       * (§10), and reached clang as a struct access on an integer */
      if ((a.kind == T_INT || a.kind == T_FLOAT || a.kind == T_BOOL || a.kind == T_STRING ||
           (a.kind == T_NAMED && nominal_decl(c, a.name))) &&
          !opt_payload(value_tnode(c, n->kids[0], 0))) {
        char got[80];
        type_text(a, got, sizeof got);
        ERR(c, SEMA_E_ORELSE, n->tok,
            "`orelse` takes an optional, but this value is %s, which is never null (§10)", got);
        return a;
      }
      /* `opt orelse 0` with `opt: i64?` is an `i64`, and the default has to be
       * one: it was the default's type, so an untyped `0` let an `i64` pass
       * where an `i32` is declared */
      Node *pt = opt_payload(value_tnode(c, n->kids[0], 0));
      Type p = tn_type(c, pt);
      if (p.kind == T_UNKNOWN || p.kind == T_OPT) return d;
      check_const_range(c, pt, n->kids[1]);
      check_value_type_v(c, pt, n->kids[1], "the default of this `orelse`", "must be");
      return p;
    }
    case ND_OPTMEMBER: /* `p?.v` is an optional */
      infer(c, n->kids[0]);
      return t_of(T_OPT);
    case ND_CALL: {
      Node *callee = n->kids[0];
      int nargs = 0;
      Type a0 = t_of(T_UNKNOWN), a1 = t_of(T_UNKNOWN); /* the first two arguments' types */
      for (int i = 1; i < n->nkids; i++)
        if (n->kids[i]->kind == ND_ARG) {
          Type at = infer(c, arg_value(n->kids[i]));
          if (nargs == 0) a0 = at;
          if (nargs++ == 1) a1 = at;
        } else infer(c, n->kids[i]); /* check other children */
      /* `Shape.rect(3, 4)` is a `Shape` */
      EnumSig *ec = enum_case_of(c, n);
      if (ec) return (Type){T_NAMED, 0, ec->name};
      /* `T(x)` converts a number (§6). An enum value is none (§9), so
       * `i64(Color.blue)` is no way to its backing integer; `i64(true)` was 1,
       * and `i64("abc")` the string's address */
      if (callee->kind == ND_IDENT && nargs == 1 &&
          (a0.kind == T_BOOL || a0.kind == T_STRING || a0.kind == T_OPT ||
           (a0.kind == T_NAMED && nominal_decl(c, a0.name))) &&
          (is_int_name(callee->tok) || is_float_name(callee->tok)) &&
          !is_local_name(c, callee->tok)) {
        char got[80];
        type_text(a0, got, sizeof got);
        if (enum_of_type(c, a0))
          ERR(c, SEMA_E_ASSIGN_TYPE, first_tok(call_arg(n, 0)),
              "`%.*s(…)` converts a number, but this value is a `%.*s` (§9: an enum "
              "value is not a number)",
              callee->tok.len, callee->tok.start, a0.name.len, a0.name.start);
        else
          ERR(c, SEMA_E_ASSIGN_TYPE, first_tok(call_arg(n, 0)),
              "`%.*s(…)` converts a number, but this value is %s (§6)",
              callee->tok.len, callee->tok.start, got);
        return (Type){is_int_name(callee->tok) ? T_INT : T_FLOAT, 0, callee->tok};
      }
      if (callee->kind == ND_IDENT) {
        if (name_is(callee->tok, "format")) return t_of(T_STRING);
        if (name_is(callee->tok, "wrapTruncate"))
          return check_wrap_truncate(c, n, nargs, a1);
        if (is_int_name(callee->tok)) {
          /* `T(x)` is checked at run time (§6); a constant the type cannot hold
           * is known now, so it never gets that far */
          if (nargs == 1) check_int_const_fits(c, call_arg(n, 0), callee->tok);
          return (Type){T_INT, 0, callee->tok};
        }
        if (is_float_name(callee->tok)) {
          /* `f32(1e39)` has no value either; `f64(1 << 70)` is exact */
          if (nargs == 1) float_fits(c, call_arg(n, 0), callee->tok, "");
          return (Type){T_FLOAT, 0, callee->tok};
        }
        if (name_is(callee->tok, "bool")) return t_of(T_BOOL);
        /* a call through a binding of function type has its declared result:
         * `takes(f(n))` with `f: func(i64) -> i64` passed an i64 to an i32 */
        Sym *fs = scope_lookup(c->scope, callee->tok);
        if (fs && fs->tnode && fs->tnode->kind == ND_TYPE_FUNC) {
          Node *r = find_kid_kind(fs->tnode, ND_RET);
          return r && r->nkids ? type_of_typenode(r->kids[0]) : t_of(T_VOID);
        }
        /* `let f = (x: i64) => x`: `f(n)` has the lambda's result */
        if (fs && fs->lambda && is_local_name(c, callee->tok))
          return lambda_result(c, fs->lambda);
        if (is_local_name(c, callee->tok)) return t_of(T_UNKNOWN);
        /* a call to a known top-level function: its return type. The argument
         * count is checked once, by check_call_args, which knows about defaults
         * and named arguments (§7) — counting raw arguments here would both
         * miss `f(y: 2)` and double-report `f(1, 2, 3)`. */
        FnSig *f = fn_lookup(c, callee->tok);
        /* a generic one's, with its type variables bound as the call binds
         * them: `id(n)` for `id<T>(x: T) -> T` is an `i64` */
        if (f && f->ret.kind == T_UNKNOWN && f->decl &&
            find_kid_kind(f->decl, ND_GENERICS))
          return tn_type(c, call_tnode(c, n, 0));
        if (f) return f->ret;
      }
      if (callee->kind == ND_GENERIC) return tn_type(c, call_tnode(c, n, 0));
      /* method call recv.m(...): resolve the return type from the struct,
       * read through the receiver's type arguments (`-> T` on a `Box<i64>`) */
      if (callee->kind == ND_MEMBER) {
        Type rt = infer(c, callee->kids[0]);
        Node *targs = NULL;
        StructSig *s = member_owner(c, callee->kids[0], rt, &targs);
        if (s)
          for (int m = 0; m < s->nmethods; m++)
            if (tok_eq(s->methods[m].name, callee->tok))
              return through_targs(c, s, ret_tnode(s->methods[m].decl),
                                   s->methods[m].ret, targs);
      }
      /* `Type.make(…)`, a protocol method, `p?.m()`, `m.get(k)` */
      if (callee->kind == ND_MEMBER || callee->kind == ND_OPTMEMBER) {
        if (callee->kind == ND_OPTMEMBER) infer(c, callee->kids[0]);
        Node *rt = call_tnode(c, n, 0);
        if (rt) return tn_type(c, rt);
      }
      return t_of(T_UNKNOWN);
    }
    case ND_STRUCTLIT:
      for (int i = 1; i < n->nkids; i++) infer(c, n->kids[i]);
      return (Type){T_NAMED, 0, n->kids[0]->tok};
    case ND_MEMBER: {
      EnumSig *ec = enum_case_of(c, n); /* `Color.blue` is a `Color` */
      if (ec) return (Type){T_NAMED, 0, ec->name};
      Type base = infer(c, n->kids[0]);
      /* field access on a value of known struct type (or a pointer to one) →
       * the field's type, read through the value's type arguments */
      Node *targs = NULL;
      StructSig *s = member_owner(c, n->kids[0], base, &targs);
      if (s)
        for (int f = 0; f < s->nfields; f++)
          if (tok_eq(s->fields[f].name, n->tok))
            return through_targs(c, s, s->fields[f].tnode, s->fields[f].type, targs);
      /* the length of a string, an array, a slice or a collection is an
       * `i64`, as Go's `len` is an `int`; untyped, it adapted to whatever it
       * was handed, and `takes8(a.len)` on a `[200]i64` printed -56 (F39) */
      if (!s && name_is(n->tok, "len") && has_builtin_len(c, n->kids[0], base))
        return named_type(T_INT, "i64", n->tok);
      return t_of(T_UNKNOWN);
    }
    case ND_INDEX: {
      Type bt = t_of(T_UNKNOWN);
      for (int i = 0; i < n->nkids; i++) {
        Type t = infer(c, n->kids[i]);
        if (i == 0) bt = t;
      }
      if (n->nkids < 2) return t_of(T_UNKNOWN);
      check_index_type(c, n, bt);
      int range = n->kids[1]->kind == ND_RANGE;
      /* a string's byte is a `u8`, as `for b in s` gives it (§5) */
      if (bt.kind == T_STRING)
        return range ? bt : named_type(T_INT, "u8", n->tok);
      /* an element of a `[N]T`, `[]T`, `[*]T` or `List<T>` is a `T` */
      return range ? t_of(T_UNKNOWN) : tn_type(c, value_tnode(c, n, 0));
    }
    case ND_TRY: { /* `try f()` is what `f` returns */
      Type t = t_of(T_UNKNOWN);
      for (int i = 0; i < n->nkids; i++) {
        Type k = infer(c, n->kids[i]);
        if (i == 0) t = k;
      }
      return t;
    }
    case ND_CATCH: {
      /* `f() catch v` is what `f` returns, and `v` has to be one of those */
      Type t = infer(c, n->kids[0]);
      Node *h = n->kids[n->nkids - 1];
      if (n->nkids != 2 || h->kind == ND_BLOCK) return t;
      if (h->kind == ND_NULLLIT) return t.kind == T_UNKNOWN ? t : t_of(T_OPT);
      infer(c, h);
      Node *tn = value_tnode(c, n->kids[0], 0);
      if (t.kind != T_UNKNOWN && tn) {
        check_const_range(c, tn, h);
        check_value_type_v(c, tn, h, "the value of this `catch`", "must be");
      }
      return t;
    }
    case ND_IF:     /* `if c { a } else { b }` in value position */
    case ND_SWITCH: /* a `switch` expression */
      return branches_type(c, n, 0);
    case ND_BLOCK: { /* `comp { … }`: an untyped constant, or a bool (§13) */
      if (!(n->flags & F_COMP)) return t_of(T_UNKNOWN);
      CTVal v = comptime_eval(c->t->root, n);
      if (!v.ok) return t_of(T_UNKNOWN);
      if (!v.is_bool) return (Type){T_INT, 1, {0}};
      fold_bool(c, n, (int)v.v); /* C printed a `comp` bool as 1 */
      return t_of(T_BOOL);
    }
    default:
      return t_of(T_UNKNOWN);
  }
}

/* ------------------------------------------------------------------ */
/* Mutation rules (§3 `let` is immutable, §7 params are immutable,      */
/* §9 a `self: *T` method needs a `var` receiver)                       */
/* ------------------------------------------------------------------ */

enum { MUT_NO = 0, MUT_YES = 1, MUT_UNKNOWN = -1 };

/* infer a type without reporting: the expression itself is checked by the
 * normal walk, the mutation rules only need its shape */
static Type quiet_type(Ctx *c, Node *e) {
  Diagnostics quiet;
  diag_init(&quiet, c->d->path);
  Diagnostics *saved = c->d;
  c->d = &quiet;
  Type t = infer(c, e);
  c->d = saved;
  diag_free(&quiet);
  return t;
}

static StructSig *struct_of_expr(Ctx *c, Node *e);
static Node *field_tnode(Ctx *c, StructSig *s, Node *tn, Node *recv);
static Node *elem_tnode(Ctx *c, Node *tn);

/* the declared type node of the storage an expression denotes, or NULL when
 * sema cannot tell (a call result, a `List`/`Map` element, an unannotated
 * binding whose type is not a known struct, …) */
static Node *storage_tnode(Ctx *c, Node *e) {
  if (!e) return NULL;
  switch (e->kind) {
    case ND_IDENT:
    case ND_SELF: {
      Sym *s = scope_lookup(c->scope, e->tok);
      return s ? s->tnode : NULL;
    }
    case ND_MEMBER:
    case ND_OPTMEMBER: {
      StructSig *s = struct_of_expr(c, e->nkids ? e->kids[0] : NULL);
      if (!s) return NULL;
      for (int f = 0; f < s->nfields; f++)
        if (tok_eq(s->fields[f].name, e->tok))
          return field_tnode(c, s, s->fields[f].tnode, e->kids[0]);
      return NULL;
    }
    case ND_INDEX: {
      /* an element of a `[N]T`, `[]T`, `[*]T` or `List<T>`; `xs[a..<b]` is
       * a slice, no element */
      if (e->nkids < 2 || e->kids[1]->kind == ND_RANGE) return NULL;
      return elem_tnode(c, storage_tnode(c, e->kids[0]));
    }
    case ND_UNARY:
      if (e->tok.kind == TOK_STAR && e->nkids) {
        Node *b = storage_tnode(c, e->kids[0]);
        if (is_ptr_tnode(b)) return b->nkids ? b->kids[0] : NULL;
      }
      return NULL;
    default:
      return NULL;
  }
}

/* the struct/extend signature an expression's value belongs to, auto-dereffing
 * pointers (`p.field` on a `*T` reads the pointee, Go-style) */
static StructSig *struct_of_expr(Ctx *c, Node *e) {
  if (!e) return NULL;
  Node *tn = storage_tnode(c, e);
  while (tn && (is_ptr_tnode(tn) || tn->kind == ND_TYPE_OPTIONAL))
    tn = tn->nkids ? tn->kids[0] : NULL;
  if (tn) return tn->kind == ND_TYPE_NAME ? struct_lookup(c, tn->tok) : NULL;
  if (e->kind == ND_SELF)
    return c->self_type.len ? struct_lookup(c, c->self_type) : NULL;
  Type t = quiet_type(c, e);
  return t.kind == T_NAMED ? struct_lookup(c, t.name) : NULL;
}

/* why a place cannot be written: the hop that blocks it. `at` is the deepest
 * sub-expression that decides (the binding, or the `*const` pointer the path
 * goes through); `why` says which of the two it is. */
enum { B_BINDING, B_CONSTPTR, B_CONSTSLICE };
typedef struct {
  Node *at;
  int why; /* B_BINDING: `at` is a `let`/param/value receiver; else a const view */
} Blame;

/* May the storage `e` denotes be written? MUT_UNKNOWN whenever sema cannot
 * prove it either way — the rule never guesses. A `*T` grants write access to
 * its pointee, so `p.n = 1` and `self.n = 1` (on `self: *T`) are fine even
 * though the pointer binding itself is immutable; `*const T` does not. */
static int lval_mut_ex(Ctx *c, Node *e, Blame *b) {
  if (!e) return MUT_UNKNOWN;
  switch (e->kind) {
    case ND_IDENT: {
      Sym *s = scope_lookup(c->scope, e->tok);
      if (!s) return MUT_UNKNOWN;
      if (s->flags & F_VAR) return MUT_YES;
      if (b) b->at = e;
      return MUT_NO;
    }
    case ND_SELF: {
      Sym *s = scope_lookup(c->scope, e->tok);
      if (!s) return MUT_UNKNOWN;
      if (is_ptr_tnode(s->tnode)) {
        if (is_mut_ptr_tnode(s->tnode)) return MUT_YES;
        if (b) { b->at = e; b->why = B_CONSTPTR; }
        return MUT_NO;
      }
      if (b) b->at = e; /* a value receiver (`self` / `self: T`) is immutable */
      return MUT_NO;
    }
    case ND_MEMBER:
    case ND_OPTMEMBER: {
      Node *base = e->nkids ? e->kids[0] : NULL;
      Node *btn = storage_tnode(c, base);
      if (is_ptr_tnode(btn)) {
        if (is_mut_ptr_tnode(btn)) return MUT_YES;
        if (b) { b->at = base; b->why = B_CONSTPTR; }
        return MUT_NO;
      }
      if (btn && btn->kind != ND_TYPE_NAME && btn->kind != ND_TYPE_ARRAY &&
          btn->kind != ND_TYPE_MEMBER)
        return MUT_UNKNOWN; /* a slice's `.len`, an optional, a fn type, … */
      if (!btn && !struct_of_expr(c, base)) return MUT_UNKNOWN;
      /* a field is exactly as mutable as the value that holds it */
      return lval_mut_ex(c, base, b);
    }
    case ND_INDEX: {
      Node *base = e->nkids ? e->kids[0] : NULL;
      Node *btn = storage_tnode(c, base);
      if (is_ptr_tnode(btn)) {
        if (is_mut_ptr_tnode(btn)) return MUT_YES;
        if (b) { b->at = base; b->why = B_CONSTPTR; }
        return MUT_NO;
      }
      if (btn && btn->kind == ND_TYPE_SLICE) {
        if (!(btn->flags & F_SLICECONST)) return MUT_YES;
        if (b) { b->at = base; b->why = B_CONSTSLICE; }
        return MUT_NO;
      }
      if (btn && btn->kind == ND_TYPE_ARRAY) return lval_mut_ex(c, base, b);
      return MUT_UNKNOWN; /* List / Map / string / unannotated: stay quiet */
    }
    case ND_UNARY:
      if (e->tok.kind == TOK_STAR && e->nkids) {
        Node *btn = storage_tnode(c, e->kids[0]);
        if (is_ptr_tnode(btn)) {
          if (is_mut_ptr_tnode(btn)) return MUT_YES;
          if (b) { b->at = e->kids[0]; b->why = B_CONSTPTR; }
          return MUT_NO;
        }
      }
      return MUT_UNKNOWN;
    default:
      return MUT_UNKNOWN;
  }
}

/* the receiver of a mutating method: `p.m()` where `p: *T` writes the pointee */
static int recv_mut(Ctx *c, Node *e, Blame *b) {
  Node *tn = storage_tnode(c, e);
  if (is_ptr_tnode(tn)) {
    if (is_mut_ptr_tnode(tn)) return MUT_YES;
    if (b) { b->at = e; b->why = B_CONSTPTR; }
    return MUT_NO;
  }
  return lval_mut_ex(c, e, b);
}

/* is `e` the whole place, or the root of a longer field/element path? */
static int is_path(Node *e) {
  return e && (e->kind == ND_MEMBER || e->kind == ND_OPTMEMBER ||
               e->kind == ND_INDEX ||
               (e->kind == ND_UNARY && e->tok.kind == TOK_STAR));
}

/* "immutable binding `x`" / "parameter `p`" / "the value receiver `self`" /
 * "`p`, a `*const` pointer" */
static void blame_desc(Ctx *c, Blame b, char *buf, size_t cap) {
  Node *at = b.at;
  if (b.why != B_BINDING) {
    const char *what = b.why == B_CONSTSLICE ? "a `[]const` slice"
                                             : "a `*const` pointer";
    if (at && at->kind == ND_SELF)
      snprintf(buf, cap, "the `*const` receiver `self`");
    else if (at && (at->kind == ND_IDENT || at->kind == ND_MEMBER ||
                    at->kind == ND_OPTMEMBER))
      snprintf(buf, cap, "`%.*s`, %s", at->tok.len, at->tok.start, what);
    else
      snprintf(buf, cap, "%s", what);
    return;
  }
  if (at && at->kind == ND_SELF) {
    snprintf(buf, cap, "the value receiver `self`");
    return;
  }
  if (at && at->kind == ND_IDENT) {
    Sym *s = scope_lookup(c->scope, at->tok);
    snprintf(buf, cap, "%s `%.*s`",
             (s && (s->flags & S_PARAM)) ? "parameter" : "immutable binding",
             at->tok.len, at->tok.start);
    return;
  }
  snprintf(buf, cap, "an immutable value");
}

/* the fix-it hint that goes with blame_desc */
static const char *blame_hint(Ctx *c, Blame b) {
  if (b.why == B_CONSTSLICE) return "declare it `[]T` instead of `[]const T`";
  if (b.why == B_CONSTPTR) return "declare it `*T` instead of `*const T`";
  if (b.at && b.at->kind == ND_SELF) return "declare the receiver as `self: *T`";
  if (b.at && b.at->kind == ND_IDENT) {
    Sym *s = scope_lookup(c->scope, b.at->tok);
    if (s && (s->flags & S_PARAM))
      return "parameters are immutable — take a `*T` to mutate the caller's value";
  }
  return "declare it with `var`";
}

/* report at the hop that has to change, when it has a name of its own */
static Token blame_token(Blame b, Node *fallback) {
  if (b.at && (b.at->kind == ND_IDENT || b.at->kind == ND_SELF ||
               b.at->kind == ND_MEMBER || b.at->kind == ND_OPTMEMBER))
    return b.at->tok;
  return fallback->tok;
}

/* `x = …` / `x += …` where the target is a `let`, a parameter, a `*const`
 * pointee, or a field or element reached from one */
static void check_assign_target(Ctx *c, Node *lv) {
  Blame b = {0};
  if (lval_mut_ex(c, lv, &b) != MUT_NO) return;
  char d[160];
  blame_desc(c, b, d, sizeof d);
  ERR(c, SEMA_E_IMMUTABLE, blame_token(b, lv), "cannot assign %s %s (%s)",
      is_path(lv) ? "through" : "to", d, blame_hint(c, b));
}

/* `&x` handed to a mutable `*T`: the place must be writable (`*const T` is fine) */
static void check_mut_borrow(Ctx *c, Node *ptype, Node *arg) {
  if (!ptype || !arg) return;
  if (ptype->kind != ND_TYPE_PTR || (ptype->flags & F_PTRCONST)) return;
  if (arg->kind != ND_UNARY || arg->tok.kind != TOK_AMP || !arg->nkids) return;
  Node *place = arg->kids[0];
  Blame b = {0};
  if (lval_mut_ex(c, place, &b) != MUT_NO) return;
  char d[160];
  blame_desc(c, b, d, sizeof d);
  ERR(c, SEMA_E_MUT_BORROW, blame_token(b, arg),
      "cannot take a mutable pointer to %s (%s, or take `*const T`)", d,
      blame_hint(c, b));
}

/* the nth ND_PARAM of a parameter list (ignoring non-param children) */
static Node *nth_param(Node *ps, int n) {
  int seen = 0;
  for (int j = 0; j < ps->nkids; j++) {
    if (ps->kids[j]->kind != ND_PARAM) continue;
    if (seen == n) return ps->kids[j];
    seen++;
  }
  return NULL;
}

/* ---- default and named arguments (§7) ---------------------------------- */

#define MAX_CALL_PARAMS 64

/* Is `t` bound nearer than the module scope — a local or a parameter? Such a
 * binding hides the top-level declaration of the same name, so `f(…)` then
 * calls the local's value and the function's parameter list says nothing. */
static int is_local_name(Ctx *c, Token t) {
  for (Scope *s = c->scope; s; s = s->parent)
    if (scope_find_local(s, t)) return s->parent != NULL;
  return 0;
}

/* The declaration a call names, when sema can resolve it: a top-level function
 * (an imported one too — `resolve_imports` splices modules into one tree, and
 * strips `mod.` qualifiers), a method on a receiver of known struct type, or a
 * function reached through its type's name (`Type.make(…)`). `*with_self` is 1
 * for `Type.method(value, …)`, which hands the receiver over as the first
 * argument; a receiver written before the dot is never one of the arguments.
 *
 * NULL means "sema cannot tell": a builtin, a function value held in a local,
 * a collection or string method, a receiver whose type sema does not know.
 * Such a call is left exactly as written (check_unbound_args). */
static Node *call_target(Ctx *c, Node *n, int *with_self) {
  *with_self = 0;
  Node *callee = n->nkids ? n->kids[0] : NULL;
  if (!callee) return NULL;
  /* ND_GENERIC is `f<T>(…)`: its token is still the function's name */
  if (callee->kind == ND_IDENT || callee->kind == ND_GENERIC) {
    if (is_local_name(c, callee->tok)) return NULL;
    FnSig *f = fn_lookup(c, callee->tok);
    return f ? f->decl : NULL;
  }
  if (callee->kind != ND_MEMBER && callee->kind != ND_OPTMEMBER) return NULL;
  Node *recv = callee->nkids ? callee->kids[0] : NULL;
  if (!recv) return NULL;
  int assoc = 0;
  StructSig *s = struct_of_expr(c, recv);
  if (!s && recv->kind == ND_IDENT && !is_local_name(c, recv->tok)) {
    s = struct_lookup(c, recv->tok);
    assoc = 1;
  }
  if (!s) return NULL;
  for (int m = 0; m < s->nmethods; m++) {
    if (!tok_eq(s->methods[m].name, callee->tok)) continue;
    Node *d = s->methods[m].decl;
    if (!d) return NULL;
    *with_self = assoc && self_param(d) != NULL;
    return d;
  }
  return NULL;
}

/* The parameters a call binds, in order: the declaration's, without the
 * receiver unless the call passes it (`with_self`). -1 when there are more
 * than this pass tracks. */
static int bindable_params(Node *decl, int with_self, Node *out[], int max) {
  Node *ps = fn_params(decl);
  int np = 0;
  if (!ps) return 0;
  for (int j = 0; j < ps->nkids; j++) {
    if (ps->kids[j]->kind != ND_PARAM) continue;
    if (ps->kids[j]->tok.kind == TOK_KW_SELF && !with_self) continue;
    if (np == max) return -1;
    out[np++] = ps->kids[j];
  }
  return np;
}

/* E0013 still speaks in argument counts, now over the *bindable* range: a
 * defaulted parameter widens the low end. */
static void arity_err(Ctx *c, Token at, Token fname, Node *params[], int np,
                      int nargs) {
  int nreq = 0;
  for (int j = 0; j < np; j++)
    if (!param_has_default(params[j])) nreq++;
  if (nreq == np)
    ERR(c, SEMA_E_ARITY, at, "`%.*s` takes %d argument%s but %d were given",
        fname.len, fname.start, np, np == 1 ? "" : "s", nargs);
  else
    ERR(c, SEMA_E_ARITY, at, "`%.*s` takes %d to %d arguments but %d were given",
        fname.len, fname.start, nreq, np, nargs);
}

/* Bind a call's arguments to parameters (§7): positional arguments first, in
 * order, then named ones in any order among themselves; each parameter at most
 * once, and every parameter without a default exactly once. `slot[j]` comes
 * back holding the ND_ARG bound to parameter j, or NULL (its default applies).
 * Errors point at the call (`at`); `fname` is the declaration's name. Returns
 * 1 only when the binding is complete and legal. */
static int bind_args(Ctx *c, Node *n, Node *params[], int np, Node *slot[],
                     Token at, Token fname) {
  for (int j = 0; j < np; j++) slot[j] = NULL;
  int pos = 0, named = 0, nargs = 0, ok = 1, arity_said = 0;
  for (int i = 1; i < n->nkids; i++)
    if (n->kids[i]->kind == ND_ARG) nargs++;
  for (int i = 1; i < n->nkids; i++) {
    Node *a = n->kids[i];
    if (a->kind != ND_ARG) continue;
    if (!(a->flags & F_NAMED)) {
      if (named) {
        ok = 0;
        ERR(c, SEMA_E_ARG_ORDER, first_tok(arg_value(a)),
            "a positional argument cannot follow a named one (in a call to "
            "`%.*s`); name it too, or move it before the named ones",
            fname.len, fname.start);
      } else if (pos >= np) {
        ok = 0;
        if (!arity_said) arity_err(c, at, fname, params, np, nargs);
        arity_said = 1;
      } else {
        slot[pos] = a;
      }
      pos++;
      continue;
    }
    named = 1;
    int idx = -1;
    for (int j = 0; j < np && idx < 0; j++)
      if (tok_eq(params[j]->tok, a->tok)) idx = j;
    if (idx < 0) {
      ok = 0;
      ERR(c, SEMA_E_NO_PARAM, a->tok, "`%.*s` has no parameter named `%.*s`",
          fname.len, fname.start, a->tok.len, a->tok.start);
    } else if (slot[idx]) {
      ok = 0;
      ERR(c, SEMA_E_DUP_ARG, a->tok,
          "parameter `%.*s` of `%.*s` is given a value more than once",
          a->tok.len, a->tok.start, fname.len, fname.start);
    } else {
      slot[idx] = a;
    }
  }
  /* a parameter with neither an argument nor a default: still an arity error
   * (E0013), now naming what is missing */
  for (int j = 0; j < np; j++) {
    if (slot[j] || param_has_default(params[j])) continue;
    ok = 0;
    if (arity_said) continue;
    ERR(c, SEMA_E_ARITY, at,
        "call to `%.*s` gives no value for parameter `%.*s`, which has no "
        "default",
        fname.len, fname.start, params[j]->tok.len, params[j]->tok.start);
    arity_said = 1; /* one arity error per call is enough */
  }
  return ok;
}

/* the numeric type names a `const` may carry into a copied default as a
 * conversion — the same list fill_field_defaults uses (mono.c) */
static int is_conv_num_name(Token t) {
  return (is_int_name(t) && !name_is(t, "char")) || is_float_name(t);
}

/* A copy of a parameter's default for one call site. The default is a constant
 * expression (check_param_default), but copied verbatim it would be read where
 * the *call* is, and a local `LIMIT` there would hide the top-level `const
 * LIMIT` it names. So each top-level const is replaced by its value, and one
 * declared with a numeric type keeps that type as a conversion (`i64(40)`) —
 * exactly how fill_field_defaults copies a field default. Every node remembers
 * the module it came from, as the original did. */
static Node *clone_default(Ctx *c, Node *n, int depth) {
  if (n->kind == ND_IDENT && depth < 16) {
    Node *d = top_decl(c, ND_VARDECL, n->tok);
    Node *init = (d && (d->flags & F_CONST)) ? value_kid(d) : NULL;
    if (init) {
      Node *v = clone_default(c, init, depth + 1);
      Node *ty = decl_type_node(d);
      if (!ty || ty->kind != ND_TYPE_NAME || ty->nkids || !is_conv_num_name(ty->tok))
        return v;
      Node *call = node_new(ND_CALL, n->tok);
      Node *conv = node_new(ND_IDENT, ty->tok);
      Node *arg = node_new(ND_ARG, n->tok);
      call->file = conv->file = arg->file = n->file;
      call->flags |= F_ARGSFILLED; /* a conversion: nothing to bind */
      node_add(arg, v);
      node_add(call, conv);
      node_add(call, arg);
      return call;
    }
  }
  Node *k = node_new(n->kind, n->tok);
  k->flags = n->flags;
  k->label = n->label;
  k->file = n->file;
  for (int i = 0; i < n->nkids; i++) node_add(k, clone_default(c, n->kids[i], depth));
  return k;
}

/* Rewrite a bound call into plain positional form: a named argument moves to
 * its parameter's position and every omitted defaulted parameter gets its own
 * copy of the default. Both backends (and monomorphization, which runs inside
 * them, after sema) then only ever see an ordinary positional call, so none of
 * them has to know that §7 exists. */
static void fill_call_args(Ctx *c, Node *n, Node *params[], int np, Node *slot[]) {
  Node *ordered[MAX_CALL_PARAMS];
  for (int j = 0; j < np; j++) {
    Node *a = slot[j];
    if (a) {
      a->flags &= ~F_NAMED; /* it is positional now; `tok` stays for diagnostics */
      ordered[j] = a;
      continue;
    }
    Node *def = value_kid(params[j]);
    if (!def) return; /* cannot happen: bind_args proved every hole has a default */
    Node *arg = node_new(ND_ARG, params[j]->tok);
    arg->file = params[j]->file;
    arg->flags |= F_DEFAULTED;
    node_add(arg, clone_default(c, def, 0));
    ordered[j] = arg;
  }
  Node *callee = n->kids[0];
  n->nkids = 0; /* the old children are all in `ordered` (or are the callee) */
  node_add(n, callee);
  for (int j = 0; j < np; j++) node_add(n, ordered[j]);
}

/* A call sema cannot resolve is left exactly as written, so a backend would
 * bind its arguments by position — a name on one of them would be read by no
 * one (`f(1, c: 5, b: 2)` computed with b = 5). That is an error instead. The
 * exceptions: a case of a union or of an enum sema cannot see (a declared
 * enum's case is bound by bind_payload); and the one builtin with a named
 * parameter, `Channel<T>(buffer: n)` (§16). */
static void check_unbound_args(Ctx *c, Node *n) {
  Node *callee = n->kids[0];
  if (callee->kind == ND_MEMBER && callee->nkids &&
      callee->kids[0]->kind == ND_IDENT && !is_local_name(c, callee->kids[0]->tok) &&
      (enum_lookup(c, callee->kids[0]->tok) || top_decl(c, ND_UNION, callee->kids[0]->tok)))
    return;
  int chan = (callee->kind == ND_GENERIC || callee->kind == ND_IDENT) &&
             name_is(callee->tok, "Channel") && !is_local_name(c, callee->tok) &&
             !struct_lookup(c, callee->tok);
  int nargs = 0;
  for (int i = 1; i < n->nkids; i++) {
    Node *a = n->kids[i];
    if (a->kind != ND_ARG) continue;
    if (chan && ++nargs == 2)
      ERR(c, SEMA_E_ARITY, callee->tok,
          "`Channel` takes at most one argument, its `buffer` size");
    if (!(a->flags & F_NAMED)) continue;
    if (chan) {
      if (!name_is(a->tok, "buffer"))
        ERR(c, SEMA_E_NO_PARAM, a->tok,
            "`Channel` has no parameter named `%.*s` (its one parameter is "
            "`buffer`)",
            a->tok.len, a->tok.start);
      continue;
    }
    ERR(c, SEMA_E_NO_PARAM, a->tok,
        "cannot match the named argument `%.*s`: the parameters of `%.*s` are "
        "not known here (a builtin, a function value, or a method on a value "
        "whose type sema cannot tell); pass it by position",
        a->tok.len, a->tok.start, callee->tok.len, callee->tok.start);
  }
}

/* The case of a declared enum that `Shape.rect(…)` constructs, or NULL. */
static Node *payload_case(Ctx *c, Node *n) {
  Node *callee = n->kids[0];
  if (callee->kind != ND_MEMBER || !callee->nkids || callee->kids[0]->kind != ND_IDENT ||
      is_local_name(c, callee->kids[0]->tok))
    return NULL;
  EnumSig *e = enum_lookup(c, callee->kids[0]->tok);
  for (int i = 0; e && i < e->decl->nkids; i++)
    if (e->decl->kids[i]->kind == ND_VARIANT && tok_eq(e->decl->kids[i]->tok, callee->tok))
      return e->decl->kids[i];
  return NULL;
}

/* a token for text sema made up (a name for a message), owned for good */
static Token owned_tok(Token at, const char *text) {
  size_t n = strlen(text);
  char *buf = malloc(n + 1);
  memcpy(buf, text, n + 1);
  at.start = buf;
  at.len = (int)n;
  return at;
}

/* `Shape.rect(h: 4.0, w: 3.0)` for `rect(w: f64, h: f64)`: a payload binds like
 * a function's parameters (§7) — by position, then by label — and was bound by
 * position only, so that call built w = 4, h = 3 (F31). Each payload slot
 * becomes a parameter named by its label; an unlabeled one has a name no
 * argument can spell, so it binds by position only. */
static void bind_payload(Ctx *c, Node *n, Node *v) {
  Node *params[MAX_CALL_PARAMS], *slot[MAX_CALL_PARAMS];
  int np = 0;
  for (int i = 1; i < n->nkids; i++)
    if (n->kids[i]->kind != ND_ARG) return;
  for (int i = 0; i < v->nkids; i++) {
    Node *t = v->kids[i];
    if (!is_type_kind(t->kind)) continue;
    if (np == MAX_CALL_PARAMS) return;
    char name[32];
    snprintf(name, sizeof name, "payload %d", np + 1);
    Node *p = node_new(ND_PARAM, t->label.len ? t->label : owned_tok(t->tok, name));
    p->file = v->file;
    node_add(p, t); /* shares the type node; `p` is never freed */
    params[np++] = p;
  }
  Node *callee = n->kids[0];
  char full[160];
  snprintf(full, sizeof full, "%.*s.%.*s", callee->kids[0]->tok.len,
           callee->kids[0]->tok.start, callee->tok.len, callee->tok.start);
  if (!bind_args(c, n, params, np, slot, callee->tok, owned_tok(v->tok, full))) return;
  fill_call_args(c, n, params, np, slot);
}

/* A call: check the §7 binding rules, and when they hold, normalize the call
 * so everything after sema sees positional arguments only. Runs once per call
 * — `F_ARGSFILLED` makes a second visit a no-op. */
static void check_call_args(Ctx *c, Node *n) {
  if (!n->nkids || (n->flags & F_ARGSFILLED)) return;
  n->flags |= F_ARGSFILLED;
  int with_self = 0;
  Node *decl = call_target(c, n, &with_self);
  if (!decl) {
    Node *v = payload_case(c, n);
    if (v) bind_payload(c, n, v);
    else check_unbound_args(c, n);
    return;
  }
  Node *params[MAX_CALL_PARAMS], *slot[MAX_CALL_PARAMS];
  int np = bindable_params(decl, with_self, params, MAX_CALL_PARAMS);
  if (np < 0) { check_unbound_args(c, n); return; }
  /* only ND_ARG children are reordered; a call shaped some other way is left be */
  for (int i = 1; i < n->nkids; i++)
    if (n->kids[i]->kind != ND_ARG) { check_unbound_args(c, n); return; }
  if (!bind_args(c, n, params, np, slot, n->kids[0]->tok, decl->tok)) return;
  fill_call_args(c, n, params, np, slot);
}

/* a call: the receiver of a mutating method must be mutable, every `&x` passed
 * to a mutable `*T` parameter must name a mutable place, and a constant
 * argument must fit its parameter's type */
static void check_mut_call(Ctx *c, Node *n) {
  Node *callee = n->nkids ? n->kids[0] : NULL;
  if (!callee) return;
  Node *ps = NULL;
  /* ND_GENERIC is `f<T>(…)`: its token is still the function's name */
  if (callee->kind == ND_IDENT || callee->kind == ND_GENERIC) {
    FnSig *f = fn_lookup(c, callee->tok);
    if (f && f->decl) ps = fn_params(f->decl);
  } else if (callee->kind == ND_MEMBER || callee->kind == ND_OPTMEMBER) {
    Node *recv = callee->nkids ? callee->kids[0] : NULL;
    StructSig *s = struct_of_expr(c, recv);
    if (s)
      for (int m = 0; m < s->nmethods; m++) {
        if (!tok_eq(s->methods[m].name, callee->tok)) continue;
        if (s->methods[m].mut_recv) {
          Blame b = {0};
          if (recv_mut(c, recv, &b) == MUT_NO) {
            char d[160];
            blame_desc(c, b, d, sizeof d);
            ERR(c, SEMA_E_MUT_RECV, blame_token(b, recv),
                "cannot call mutating method `%.*s` on %s (%s)", callee->tok.len,
                callee->tok.start, d, blame_hint(c, b));
          }
        }
        if (s->methods[m].decl) ps = fn_params(s->methods[m].decl);
        break;
      }
  }
  if (!ps) return;
  /* arguments line up after the receiver parameter, when there is one */
  int base = (ps->nkids > 0 && ps->kids[0]->kind == ND_PARAM &&
              ps->kids[0]->tok.kind == TOK_KW_SELF)
                 ? 1
                 : 0;
  int pos = 0;
  for (int i = 1; i < n->nkids; i++) {
    Node *a = n->kids[i];
    if (a->kind != ND_ARG) continue;
    Node *p = NULL;
    if (a->flags & F_NAMED) {
      for (int j = 0; j < ps->nkids; j++)
        if (ps->kids[j]->kind == ND_PARAM && tok_eq(ps->kids[j]->tok, a->tok)) {
          p = ps->kids[j];
          break;
        }
    } else {
      p = nth_param(ps, base + pos);
      pos++;
    }
    if (p && !(a->flags & F_DEFAULTED)) { /* a default was checked at its declaration */
      check_mut_borrow(c, decl_type_node(p), arg_value(a));
      /* `take(300)` where `take(x: u8)`: the constant must fit the parameter */
      check_const_range(c, decl_type_node(p), arg_value(a));
    }
  }
}

/* `T{ p: &x }` — a `*T` field needs a mutable place just like a `*T` parameter */
static void check_mut_structlit(Ctx *c, Node *n) {
  if (!n->nkids) return;
  Node *name = n->kids[0];
  StructSig *s = struct_lookup(c, name->tok);
  if (!s) return;
  for (int i = 1; i < n->nkids; i++) {
    Node *fi = n->kids[i];
    if (fi->kind != ND_FIELDINIT || !fi->nkids) continue;
    for (int f = 0; f < s->nfields; f++)
      if (tok_eq(s->fields[f].name, fi->tok)) {
        check_mut_borrow(c, s->fields[f].tnode, fi->kids[0]);
        break;
      }
  }
}

/* ------------------------------------------------------------------ */
/* Values against their declared types (F29: §6 across boundaries)     */
/* ------------------------------------------------------------------ */

static int mentions_tvar(Node *t, Node *gens, int depth);
static Node *find_kid_kind(Node *n, NodeKind k);

/* a copy of a type node, for a binding whose type sema spells itself */
static Node *clone_type(Node *n, int depth) {
  Node *k = node_new(n->kind, n->tok);
  k->flags = n->flags;
  k->file = n->file;
  if (depth < 16)
    for (int i = 0; i < n->nkids; i++) node_add(k, clone_type(n->kids[i], depth + 1));
  return k;
}

/* The struct, enum or union a type name declares, or NULL. A type variable, a
 * protocol, a capability or a collection is none of these, and a value of
 * such a type is one sema does not judge. */
static Node *nominal_decl(Ctx *c, Token name) {
  Node *d = top_decl(c, ND_STRUCT, name);
  if (!d) d = top_decl(c, ND_ENUM, name);
  if (!d) d = top_decl(c, ND_UNION, name);
  return d;
}

/* how a value's type reads in a message */
static void type_text(Type t, char *buf, size_t cap) {
  switch (t.kind) {
    case T_INT:
    case T_FLOAT:
      if (t.untyped || !t.name.len)
        snprintf(buf, cap, "%s", t.kind == T_INT ? "an integer" : "a float");
      else
        snprintf(buf, cap, "`%.*s`", t.name.len, t.name.start);
      return;
    case T_BOOL: snprintf(buf, cap, "`bool`"); return;
    case T_STRING: snprintf(buf, cap, "`string`"); return;
    case T_OPT: snprintf(buf, cap, "an optional"); return;
    case T_NAMED: snprintf(buf, cap, "`%.*s`", t.name.len, t.name.start); return;
    case T_VOID: snprintf(buf, cap, "`void` (no value)"); return;
    default: snprintf(buf, cap, "of another type"); return;
  }
}

/* how a declared type reads in a message: `u8`, `u8?`, `Point` */
static void tnode_text(Node *tn, char *buf, size_t cap) {
  Node *in = (tn && tn->kind == ND_TYPE_OPTIONAL && tn->nkids) ? tn->kids[0] : tn;
  if (in && in->kind == ND_TYPE_NAME)
    snprintf(buf, cap, "`%.*s%s`", in->tok.len, in->tok.start, in != tn ? "?" : "");
  else
    snprintf(buf, cap, "its declared type");
}

/* May a value of type `v` stand where `tn` is declared? 0 only when it
 * certainly may not. Anything sema cannot type — a pointer, a slice, a
 * collection, a type variable, a protocol — passes, as everywhere in sema. */
static int value_fits(Ctx *c, Node *tn, Type v, int depth) {
  if (!tn || v.kind == T_UNKNOWN || depth > 8) return 1;
  if (v.kind == T_NAMED && !nominal_decl(c, v.name)) return 1;
  if (tn->kind == ND_TYPE_OPTIONAL) {
    if (v.kind == T_OPT) return 1; /* `null`, or another optional */
    return tn->nkids ? value_fits(c, tn->kids[0], v, depth + 1) : 1;
  }
  if (tn->kind != ND_TYPE_NAME || find_kid_kind(tn, ND_TYPE_ARGS)) return 1;
  Type t = type_of_typenode(tn);
  switch (t.kind) {
    case T_INT:
    case T_FLOAT:
    case T_BOOL:
    case T_STRING:
      return assignable(t, v);
    case T_NAMED:
      if (!nominal_decl(c, t.name)) return 1;
      return v.kind == T_NAMED && tok_eq(v.name, t.name);
    default:
      return 1;
  }
}

/* two concrete types are one type (a literal is never "concrete") */
static int types_agree(Type a, Type b) {
  if (a.kind != b.kind) return 0;
  if (a.kind == T_INT || a.kind == T_FLOAT || a.kind == T_NAMED) return same_name(a, b);
  return 1;
}

static void check_lambda_sig(Ctx *c, Node *ftn, Node *fn_params_node, Token at,
                             int at_call, const char *what);
static void check_lambda_body(Ctx *c, Node *ftn, Node *lam, const char *what);
static void check_fn_result(Ctx *c, Node *ftn, Node *decl, Token at, const char *what);
/* a type variable and the concrete type a call binds it to */
typedef struct { Token tv; Token concrete; } TBind;

static Node *clone_subst(Node *n, TBind *b, int nb);
static void check(Ctx *c, Node *n);
static int block_exits(Ctx *c, Node *b, int depth);

/* `expr` is handed to something declared `tn`: an argument to its parameter,
 * a value to a struct field, a `return` value to the function's type. Without
 * this, §6's "no implicit numeric coercion" held inside a function and not
 * across its boundary: an `i64` passed to an `i32` parameter was truncated
 * (F29). `what` names the receiving end for the message. A float constant at
 * an integer type is E0045, reported by check_const_range. */
static void check_value_type_v(Ctx *c, Node *tn, Node *expr, const char *what,
                               const char *verb) {
  if (!tn || !expr) return;
  Node *in = (tn->kind == ND_TYPE_OPTIONAL && tn->nkids) ? tn->kids[0] : tn;
  if (tn->kind == ND_TYPE_FUNC) {
    /* a lambda, or a named function, where a function type is declared */
    if (expr->kind == ND_LAMBDA && expr->nkids) {
      check_lambda_sig(c, tn, expr->kids[0], first_tok(expr), 0, what);
      check_lambda_body(c, tn, expr, what);
    } else if (expr->kind == ND_IDENT && !is_local_name(c, expr->tok)) {
      FnSig *f = fn_lookup(c, expr->tok);
      if (f && f->decl && !find_kid_kind(f->decl, ND_GENERICS)) {
        check_lambda_sig(c, tn, fn_params(f->decl), expr->tok, 1, what);
        check_fn_result(c, tn, f->decl, expr->tok, what);
      }
    }
    return;
  }
  if (in->kind == ND_TYPE_NAME && is_int_name(in->tok) && is_float_const(c, expr, 0))
    return;
  if (check_branch_values(c, tn, expr, what, verb)) return;
  if (check_lit_elems(c, tn, expr)) return; /* `[a, b]` where `[]T` is declared */
  Type v = quiet_type(c, expr);
  if (value_fits(c, tn, v, 0)) {
    /* what a slice, an array, a collection or an optional holds, and where a
     * pointer points, is never converted: `[]i64` read as a `[]i32` reads the
     * wrong bytes, and `&n` is no `i32` */
    Node *got = got_tnode(c, expr);
    if (!got || tnode_fits(c, tn, got)) return;
    char want[120], have[120];
    tnode_spell(tn, want, sizeof want, 0);
    tnode_spell(got, have, sizeof have, 0);
    ERR(c, SEMA_E_ASSIGN_TYPE, first_tok(expr), "%s %s `%s`, but this value is `%s`",
        what, verb, want, have);
    return;
  }
  char want[80], got[80];
  tnode_text(tn, want, sizeof want);
  type_text(v, got, sizeof got);
  if (in->kind == ND_TYPE_NAME && (is_int_name(in->tok) || is_float_name(in->tok)) &&
      t_numeric(v))
    ERR(c, SEMA_E_ASSIGN_TYPE, first_tok(expr),
        "%s %s %s, but this value is %s (§6: no implicit numeric conversion; "
        "convert it explicitly with `%.*s(…)`)",
        what, verb, want, got, in->tok.len, in->tok.start);
  else
    ERR(c, SEMA_E_ASSIGN_TYPE, first_tok(expr), "%s %s %s, but this value is %s",
        what, verb, want, got);
}

static void check_value_type(Ctx *c, Node *tn, Node *expr, const char *what) {
  check_value_type_v(c, tn, expr, what, "is");
}

/* the result type a function type declares, or NULL for none (or `void`) */
static Node *fn_type_ret(Node *ftn) {
  Node *r = find_kid_kind(ftn, ND_RET);
  Node *t = r && r->nkids ? r->kids[0] : NULL;
  return t && !(t->kind == ND_TYPE_NAME && name_is(t->tok, "void")) ? t : NULL;
}

/* A named function where `func(…) -> R` is declared must return an `R`:
 * called through the function type, a `-> i32` read as an `i64` (or the
 * reverse) is whatever the register held. (Where no result is declared, one
 * the function returns is simply not read.) */
static void check_fn_result(Ctx *c, Node *ftn, Node *decl, Token at, const char *what) {
  Node *want = fn_type_ret(ftn), *got = ret_tnode(decl);
  if (got && got->kind == ND_TYPE_NAME && name_is(got->tok, "void")) got = NULL;
  char tw[80], tg[80];
  if (!want) return;
  if (got) {
    Type a = type_of_typenode(want), b = type_of_typenode(got);
    if (a.kind == T_UNKNOWN || b.kind == T_UNKNOWN || find_kid_kind(want, ND_TYPE_ARGS) ||
        find_kid_kind(got, ND_TYPE_ARGS))
      return;
    if (a.kind == T_NAMED && !nominal_decl(c, a.name)) return;
    if (b.kind == T_NAMED && !nominal_decl(c, b.name)) return;
    if (types_agree(a, b)) return;
  }
  tnode_text(want, tw, sizeof tw);
  tnode_text(got, tg, sizeof tg);
  ERR(c, SEMA_E_ASSIGN_TYPE, at, "%s is a function returning %s, but `%.*s` returns %s",
      what, tw, decl->tok.len, decl->tok.start, got ? tg : "nothing");
}

/* a diagnostic collected elsewhere, reported as it stands */
static void diag_take(Diagnostics *to, const Diagnostic *e) {
  diag_add(to, e->sev, e->code, (Token){0}, "%s", e->msg);
  Diagnostic *dg = &to->data[to->count - 1];
  dg->line = e->line;
  dg->col = e->col;
  dg->file = e->file;
}

/* A lambda where the function type `ftn` is declared: its result has to be
 * the declared result (`func(i64) -> i32` held `(x: i64) => x`, and a call
 * through it truncated), and a parameter written without a type has the
 * declared parameter's type. A lambda has no result type of its own, so its
 * body is checked again — a copy, as check_instantiation does — with the
 * function type in force, and what only that check finds is reported where it
 * is, in the lambda. */
/* A backend calls a lambda without knowing what it returns but by its own
 * guesses: a captured bool printed 1, and a `u8` result added past 255
 * without a trap. The type sema checked its body with is written into it. */
static void lam_result_later(Ctx *c, Node *lam, Node *tn) {
  SemaTables *t = c->t;
  if (!tn || c->t->inst_depth > 0 || c->d != t->main_d || find_kid_kind(lam, ND_RET)) return;
  for (int i = 0; i < t->nlamret; i += 2)
    if (t->lamret[i] == lam) return;
  if (t->nlamret + 2 > t->caplamret) {
    t->caplamret = t->caplamret ? t->caplamret * 2 : 16;
    t->lamret = realloc(t->lamret, (size_t)t->caplamret * sizeof *t->lamret);
  }
  t->lamret[t->nlamret++] = lam;
  t->lamret[t->nlamret++] = clone_type(tn, 0);
}

static void check_lambda_body(Ctx *c, Node *ftn, Node *lam, const char *what) {
  if (lam->nkids < 2 || c->t->inst_depth >= 4) return;
  Node *want[MAX_CALL_PARAMS];
  int nw = 0;
  for (int i = 0; i < ftn->nkids && nw < MAX_CALL_PARAMS; i++)
    if (ftn->kids[i]->kind != ND_RET) want[nw++] = ftn->kids[i];
  /* an untyped parameter has the type it is checked with here, and gets it
   * written in when sema is done, as an annotation (F49): the C backend
   * declared `(x) => x * 3` held as a `func(i64) -> i64` with a `void x` */
  if (c->t->inst_depth == 0 && c->d == c->t->main_d) {
    if (lam->kids[lam->nkids - 1]->kind != ND_BLOCK) lam_result_later(c, lam, fn_type_ret(ftn));
    Node *lps = lam->kids[0];
    SemaTables *t = c->t;
    for (int i = 0, k = 0; i < lps->nkids; i++) {
      Node *p = lps->kids[i];
      if (p->kind != ND_PARAM) continue;
      int dup = decl_type_node(p) != NULL || k >= nw;
      for (int j = 0; j < t->nannot && !dup; j += 2) dup = t->annot[j] == p;
      if (!dup) {
        if (t->nannot + 2 > t->capannot) {
          t->capannot = t->capannot ? t->capannot * 2 : 16;
          t->annot = realloc(t->annot, (size_t)t->capannot * sizeof *t->annot);
        }
        t->annot[t->nannot++] = p;
        t->annot[t->nannot++] = clone_type(want[k], 0);
      }
      k++;
    }
  }
  Node *plain = clone_subst(lam, NULL, 0), *bound = clone_subst(lam, NULL, 0);
  Node *ps = bound->kids[0];
  for (int i = 0, k = 0; i < ps->nkids; i++) {
    if (ps->kids[i]->kind != ND_PARAM) continue;
    if (!decl_type_node(ps->kids[i]) && k < nw)
      node_add(ps->kids[i], clone_type(want[k], 0));
    k++;
  }
  Diagnostics dp, db;
  diag_init(&dp, c->d->path);
  diag_init(&db, c->d->path);
  Ctx ic = *c;
  ic.lambda_ftn = NULL;
  ic.lambda_what = NULL;
  ic.d = &dp;
  c->t->inst_depth++;
  check(&ic, plain);
  ic.d = &db;
  ic.lambda_ftn = ftn;
  ic.lambda_what = what;
  check(&ic, bound);
  c->t->inst_depth--;
  for (int i = 0; i < db.count; i++) {
    Diagnostic *e = &db.data[i];
    if (e->sev != DIAG_ERROR) continue;
    int seen = 0;
    for (int j = 0; j < dp.count && !seen; j++)
      seen = dp.data[j].code == e->code && dp.data[j].line == e->line &&
             dp.data[j].col == e->col;
    if (!seen) diag_take(c->d, e);
  }
  diag_free(&dp);
  diag_free(&db);
  node_free(plain);
  node_free(bound);
}

/* A lambda (or a named function) where `func(A, B) -> R` is declared: each of
 * its parameters that states a type must state the same one, or the call
 * through the function type would hand it a value of another type. A lambda's
 * mismatch is reported at its parameter; a named function's at the use
 * (`at_call`), since its declaration is not where the mistake is. */
static void check_lambda_sig(Ctx *c, Node *ftn, Node *ps, Token at, int at_call,
                             const char *what) {
  Node *want[MAX_CALL_PARAMS];
  int nw = 0, np = 0;
  for (int i = 0; i < ftn->nkids && nw < MAX_CALL_PARAMS; i++)
    if (ftn->kids[i]->kind != ND_RET) want[nw++] = ftn->kids[i];
  if (!ps) return;
  for (int i = 0; i < ps->nkids; i++) {
    Node *p = ps->kids[i];
    if (p->kind != ND_PARAM) continue;
    Node *pt = decl_type_node(p);
    int k = np++;
    if (!pt || k >= nw) continue;
    Type a = type_of_typenode(pt), b = type_of_typenode(want[k]);
    if (a.kind == T_UNKNOWN || b.kind == T_UNKNOWN || a.kind == T_VOID ||
        find_kid_kind(pt, ND_TYPE_ARGS) || find_kid_kind(want[k], ND_TYPE_ARGS))
      continue;
    if (a.kind == T_NAMED && !nominal_decl(c, a.name)) continue;
    if (b.kind == T_NAMED && !nominal_decl(c, b.name)) continue;
    if (types_agree(a, b)) continue;
    char tw[80], tg[80];
    tnode_text(want[k], tw, sizeof tw);
    tnode_text(pt, tg, sizeof tg);
    ERR(c, SEMA_E_ASSIGN_TYPE, at_call ? at : p->tok,
        "%s is a function whose parameter %d is %s, but this one declares %s",
        what, k + 1, tw, tg);
  }
  if (np != nw)
    ERR(c, SEMA_E_ASSIGN_TYPE, at,
        "%s is a function of %d parameter%s, but this one takes %d", what, nw,
        nw == 1 ? "" : "s", np);
}

/* the struct or extend block a method is declared in, or NULL */
static Node *method_owner(Ctx *c, Node *decl) {
  Node *root = c->t->root;
  if (!root) return NULL;
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind != ND_STRUCT && it->kind != ND_EXTEND) continue;
    for (int j = 0; j < it->nkids; j++)
      if (it->kids[j] == decl) return it;
  }
  return NULL;
}

/* `tn` read through a generic struct's type arguments: in a method of
 * `Box<T>` called on a `Box<i32>`, a parameter `x: T` is an `i32`. NULL when
 * `tn` names a type variable sema cannot resolve (it is then not judged). */
static Node *subst_tvars(Node *tn, Node *gens, Node *targs) {
  if (!tn || !gens || !mentions_tvar(tn, gens, 0)) return tn;
  if (!targs || tn->kind != ND_TYPE_NAME || tn->nkids) return NULL;
  int k = 0;
  for (int i = 0; i < gens->nkids; i++) {
    if (gens->kids[i]->kind != ND_GENERIC_PARAM) continue;
    if (tok_eq(gens->kids[i]->tok, tn->tok))
      return k < targs->nkids ? targs->kids[k] : NULL;
    k++;
  }
  return NULL;
}

/* the declared type node of a receiver, through pointers and optionals */
static Node *recv_tnode(Ctx *c, Node *recv) {
  Node *tn = storage_tnode(c, recv);
  while (tn && (is_ptr_tnode(tn) || tn->kind == ND_TYPE_OPTIONAL))
    tn = tn->nkids ? tn->kids[0] : NULL;
  return tn;
}

/* the type variables of the struct a signature belongs to, or NULL */
static Node *struct_gens(Ctx *c, StructSig *s) {
  Node *st = top_decl(c, ND_STRUCT, s->name);
  return st ? find_kid_kind(st, ND_GENERICS) : NULL;
}

/* The struct whose field or method `recv.name` reaches — by the receiver's
 * type `rt`, or through a pointer to it — and in `*targs` the type arguments
 * the receiver declares for it (`Box<i64>`), or NULL. */
static StructSig *member_owner(Ctx *c, Node *recv, Type rt, Node **targs) {
  *targs = NULL;
  Node *tn = recv_tnode(c, recv);
  StructSig *s = rt.kind == T_NAMED ? struct_lookup(c, rt.name) : NULL;
  if (!s && tn && tn->kind == ND_TYPE_NAME) s = struct_lookup(c, tn->tok);
  if (s && tn && tn->kind == ND_TYPE_NAME && tok_eq(tn->tok, s->name))
    *targs = find_kid_kind(tn, ND_TYPE_ARGS);
  return s;
}

/* A member's declared type `tn` (whose Type is `t`) as a receiver with type
 * arguments `targs` sees it: in a generic struct, `v: T` on a `Box<i64>` is an
 * `i64`. A type variable that does not resolve to a concrete type (a `Box<T>`
 * inside its own methods) is unknown, as it always was there. */
static Type through_targs(Ctx *c, StructSig *s, Node *tn, Type t, Node *targs) {
  Node *gens = struct_gens(c, s);
  if (!gens || !mentions_tvar(tn, gens, 0)) return t;
  Node *sub = subst_tvars(tn, gens, targs);
  return sub && !mentions_tvar(sub, gens, 0) ? type_of_typenode(sub) : t_of(T_UNKNOWN);
}

/* the declared type node of field `tn` of `s`, reached from `recv`: through
 * the receiver's type arguments when it resolves, else as declared */
static Node *field_tnode(Ctx *c, StructSig *s, Node *tn, Node *recv) {
  Node *gens = struct_gens(c, s);
  if (!gens || !mentions_tvar(tn, gens, 0)) return tn;
  Node *rt = recv_tnode(c, recv);
  Node *targs = rt && rt->kind == ND_TYPE_NAME && tok_eq(rt->tok, s->name)
                    ? find_kid_kind(rt, ND_TYPE_ARGS) : NULL;
  Node *sub = subst_tvars(tn, gens, targs);
  return sub && !mentions_tvar(sub, gens, 0) ? sub : tn;
}

/* `self` written without a type, in a method of a struct, is a value of that
 * struct: of `Box<T>` in a generic one, or of the instantiation being
 * re-checked (`Box<i64>`, `c->self_targs`). It was untyped, so nothing in a
 * method body that read `self.v` was checked: `-> i32 { return self.v }` with
 * `v: i64` truncated. */
static void type_self(Ctx *c, Scope *fscope, Node *fn) {
  Node *sp = self_param(fn);
  if (!sp || decl_type_node(sp) || !c->self_type.len) return;
  Node *st = top_decl(c, ND_STRUCT, c->self_type);
  Sym *s = st ? scope_find_local(fscope, sp->tok) : NULL;
  if (!s) return;
  Node *tn = node_new(ND_TYPE_NAME, st->tok);
  Node *gens = find_kid_kind(st, ND_GENERICS);
  if (gens) {
    Node *ta = c->self_targs ? clone_type(c->self_targs, 0) : NULL;
    if (!ta) {
      ta = node_new(ND_TYPE_ARGS, st->tok);
      for (int i = 0; i < gens->nkids; i++)
        if (gens->kids[i]->kind == ND_GENERIC_PARAM)
          node_add(ta, node_new(ND_TYPE_NAME, gens->kids[i]->tok));
    }
    node_add(tn, ta);
  }
  s->tnode = tn; /* not part of the tree: never freed with it */
  s->type = (Type){T_NAMED, 0, st->tok};
}

static void check_func(Ctx *c, Node *fn);

/* a copy of `n` in which every type name that names a bound type variable
 * names its concrete type instead (keeping its own position) */
static Node *clone_subst(Node *n, TBind *b, int nb) {
  Node *k = node_new(n->kind, n->tok);
  k->flags = n->flags;
  k->label = n->label;
  k->file = n->file;
  if (n->kind == ND_TYPE_NAME && !n->nkids)
    for (int i = 0; i < nb; i++)
      if (tok_eq(n->tok, b[i].tv)) {
        k->tok.start = b[i].concrete.start;
        k->tok.len = b[i].concrete.len;
        break;
      }
  for (int i = 0; i < n->nkids; i++) node_add(k, clone_subst(n->kids[i], b, nb));
  return k;
}

/* check a copy of the generic function `decl` (substituted by `b`) on its own,
 * collecting what it reports */
static void check_copy(Ctx *c, Node *decl, TBind *b, int nb, Diagnostics *into) {
  Node *copy = clone_subst(decl, b, nb);
  /* bound, without its `<T>` it reads as an ordinary function; unbound it
   * keeps it, so it reads as the generic body does (where an operator on a
   * `T` is not judged) and masks exactly what that body reports */
  int w = 0;
  for (int i = 0; i < copy->nkids; i++)
    if (!nb || copy->kids[i]->kind != ND_GENERICS) copy->kids[w++] = copy->kids[i];
  copy->nkids = w;
  Node *owner = method_owner(c, decl);
  Ctx ic = *c;
  ic.d = into;
  ic.scope = c->t->module;
  ic.self_type = owner ? owner->tok : (Token){0};
  ic.self_targs = NULL;
  /* a method of `Box<T>` checked for `T` = `i64`: `self` is a `Box<i64>` */
  Node *ogens = owner ? find_kid_kind(owner, ND_GENERICS) : NULL;
  Node *ta = NULL;
  for (int i = 0; ogens && nb && i < ogens->nkids; i++) {
    Node *gp = ogens->kids[i];
    if (gp->kind != ND_GENERIC_PARAM) continue;
    int k = 0;
    while (k < nb && !tok_eq(b[k].tv, gp->tok)) k++;
    if (k == nb) { ta = NULL; break; }
    if (!ta) ta = node_new(ND_TYPE_ARGS, owner->tok);
    node_add(ta, node_new(ND_TYPE_NAME, b[k].concrete));
  }
  ic.self_targs = ta;
  if (decl->file) ic.cur_file = decl->file;
  check_func(&ic, copy);
  node_free(copy);
  if (ta) node_free(ta);
}

/* Monomorphization gives a generic function one body per binding of its type
 * variables, and only then are its values concrete: `h<T>(x: T) -> i32
 * { return x }` is fine for an `i32` and a silent truncation for an `i64`.
 * So the body is checked again as the specialization will be, and whatever it
 * reports that the generic body does not is an error at the call that asked
 * for that specialization. */
static void check_instantiation(Ctx *c, Node *decl, TBind *b, int nb, Token at) {
  if (!find_kid_kind(decl, ND_BLOCK) || c->t->inst_depth >= 4) return;
  c->t->inst_depth++;
  Diagnostics plain, bound;
  diag_init(&plain, c->d->path);
  diag_init(&bound, c->d->path);
  check_copy(c, decl, NULL, 0, &plain);
  check_copy(c, decl, b, nb, &bound);
  c->t->inst_depth--;
  for (int i = 0; i < bound.count; i++) {
    Diagnostic *e = &bound.data[i];
    if (e->sev != DIAG_ERROR) continue;
    int seen = 0;
    for (int j = 0; j < plain.count && !seen; j++)
      seen = plain.data[j].code == e->code && plain.data[j].line == e->line &&
             plain.data[j].col == e->col;
    if (seen) continue;
    char binds[96];
    size_t used = 0;
    binds[0] = '\0';
    for (int k = 0; k < nb && used + 40 < sizeof binds; k++)
      used += (size_t)snprintf(binds + used, sizeof binds - used, "%s`%.*s` = `%.*s`",
                               k ? ", " : "", b[k].tv.len, b[k].tv.start,
                               b[k].concrete.len, b[k].concrete.start);
    ERR(c, e->code, at, "`%.*s` with %s does not type-check at %d:%d: %s",
        decl->tok.len, decl->tok.start, binds, e->line, e->col, e->msg);
    break; /* one is enough to say this specialization is wrong */
  }
  diag_free(&plain);
  diag_free(&bound);
}

/* `pair<T>(a: T, b: T)`: monomorphization specializes the function for one
 * type per type variable, so every argument a type variable stands for has to
 * be of that one type — otherwise all but one are converted silently into it
 * (`first(n_i64, small_i32)` printed a truncated `n`). The first argument of a
 * concrete type decides; a constant must fit what it decided. */
static void check_generic_args(Ctx *c, Node *decl, Node *gens, Node *params[],
                               Node *args[], int np, Token at, TBind *extra,
                               int nextra) {
  TBind tb[8];
  int ntb = 0, all = 1;
  /* the bindings the receiver already decided (`T` of a `Box<i64>`) */
  for (int k = 0; k < nextra && ntb < 8; k++) tb[ntb++] = extra[k];
  static const char lit_i64[] = "i64", lit_f64[] = "f64", t_bool[] = "bool",
                    t_string[] = "string";
  for (int g = 0; g < gens->nkids; g++) {
    Node *gp = gens->kids[g];
    if (gp->kind != ND_GENERIC_PARAM) continue;
    Type bound = t_of(T_UNKNOWN);
    int lits = 0, flit = 0; /* untyped constants seen, and whether one is a float */
    for (int pass = 0; pass < 2; pass++)
      for (int j = 0; j < np; j++) {
        Node *tn = decl_type_node(params[j]);
        if (!tn || tn->kind != ND_TYPE_NAME || tn->nkids || !tok_eq(tn->tok, gp->tok))
          continue;
        Node *e = arg_value(args[j]);
        Type v = quiet_type(c, e);
        if (v.kind == T_UNKNOWN || v.kind == T_OPT || v.kind == T_VOID) continue;
        if (v.kind == T_NAMED && !nominal_decl(c, v.name)) continue;
        char tb[80], tv[80];
        if (pass == 0) {
          if (v.untyped) {
            lits++;
            if (v.kind == T_FLOAT) flit = 1;
            continue;
          }
          if (bound.kind == T_UNKNOWN) { bound = v; continue; }
          if (types_agree(bound, v)) continue;
          type_text(bound, tb, sizeof tb);
          type_text(v, tv, sizeof tv);
          ERR(c, SEMA_E_ASSIGN_TYPE, first_tok(e),
              "`%.*s` takes one type for `%.*s`, and an earlier argument made it "
              "%s, but this value is %s (§6: no implicit conversion; convert it "
              "explicitly)",
              decl->tok.len, decl->tok.start, gp->tok.len, gp->tok.start, tb, tv);
          continue;
        }
        /* pass 1: an untyped constant against the type the others decided */
        if (!v.untyped || bound.kind == T_UNKNOWN) continue;
        if (bound.kind == T_INT && bound.name.len) {
          if (is_float_const(c, e, 0)) err_float_at_int(c, first_tok(e), bound.name);
          else check_int_const_fits(c, e, bound.name);
        } else if (bound.kind != T_FLOAT) {
          type_text(bound, tb, sizeof tb);
          type_text(v, tv, sizeof tv);
          ERR(c, SEMA_E_ASSIGN_TYPE, first_tok(e),
              "`%.*s` takes one type for `%.*s`, and an earlier argument made it "
              "%s, but this value is %s",
              decl->tok.len, decl->tok.start, gp->tok.len, gp->tok.start, tb, tv);
        }
      }
    /* the type the specialization gets: what the arguments decided, or for
     * constants alone the default monomorphization gives them */
    Token conc = {0};
    if (bound.kind == T_INT || bound.kind == T_FLOAT || bound.kind == T_NAMED)
      conc = bound.name;
    else if (bound.kind == T_BOOL) conc.start = t_bool, conc.len = 4;
    else if (bound.kind == T_STRING) conc.start = t_string, conc.len = 6;
    else if (bound.kind == T_UNKNOWN && lits) {
      conc.start = flit ? lit_f64 : lit_i64, conc.len = 3;
      /* only constants decide: each takes the default type (§6) */
      for (int j = 0; j < np; j++) {
        Node *tn = decl_type_node(params[j]);
        if (tn && tn->kind == ND_TYPE_NAME && !tn->nkids && tok_eq(tn->tok, gp->tok) &&
            is_untyped_const(c, arg_value(args[j]), 0))
          default_fits(c, arg_value(args[j]), "");
      }
    }
    if (!conc.len || ntb == 8) { all = 0; continue; }
    tb[ntb].tv = gp->tok;
    tb[ntb].concrete = conc;
    ntb++;
  }
  if (all && ntb) check_instantiation(c, decl, tb, ntb, at);
}

/* The concrete types a receiver's type arguments bind its struct's type
 * variables to (`Box<i64>`: `T` = `i64`). 0 unless every one is a plain type
 * name that is no type variable itself; sema then has nothing to bind. */
static int owner_binds(Ctx *c, Node *ogens, Node *otargs, TBind *out, int max) {
  if (!ogens || !otargs) return 0;
  int n = 0, k = 0;
  for (int i = 0; i < ogens->nkids; i++) {
    Node *gp = ogens->kids[i];
    if (gp->kind != ND_GENERIC_PARAM) continue;
    Node *ta = k < otargs->nkids ? otargs->kids[k] : NULL;
    k++;
    if (!ta || ta->kind != ND_TYPE_NAME || ta->nkids || n == max) return 0;
    if (c->fn_gens && mentions_tvar(ta, c->fn_gens, 0)) return 0;
    if (mentions_tvar(ta, ogens, 0)) return 0; /* `Box<T>` inside its own methods */
    out[n].tv = gp->tok;
    out[n].concrete = ta->tok;
    n++;
  }
  return k == otargs->nkids ? n : 0;
}

/* A method a protocol declares, for a call through a value of protocol type
 * (`d.draw(n)` with `d: Drawable`, or `d: T` where `T: Drawable`) — the
 * conforming type's method has the same parameters. NULL otherwise. */
static Node *protocol_method(Ctx *c, Node *recv, Token name) {
  Node *tn = recv_tnode(c, recv);
  if (!tn || tn->kind != ND_TYPE_NAME) return NULL;
  Token pname = tn->tok;
  for (int i = 0; c->fn_gens && i < c->fn_gens->nkids; i++) {
    Node *gp = c->fn_gens->kids[i];
    if (gp->kind == ND_GENERIC_PARAM && tok_eq(gp->tok, tn->tok) && gp->nkids &&
        gp->kids[0]->kind == ND_TYPE_NAME)
      pname = gp->kids[0]->tok; /* `T: Drawable` */
  }
  Node *proto = top_decl(c, ND_PROTOCOL, pname);
  if (!proto) return NULL;
  for (int i = 0; i < proto->nkids; i++)
    if (proto->kids[i]->kind == ND_FUNC && tok_eq(proto->kids[i]->tok, name))
      return proto->kids[i];
  return NULL;
}

/* ------------------------------------------------------------------ */
/* The type of a value that is no declared place                       */
/* ------------------------------------------------------------------ */

/* An element, a loop variable, `opt orelse 0`, `try f()`, a generic call's
 * result and the like were untyped, so each passed silently where an `i32` is
 * declared: an `i64` element printed 705032704 for 5000000000. value_tnode
 * spells the type of such a value as a type node — the structure an element,
 * a payload or a pointee is read from — and tn_type reads it as a Type. */

/* keep a type node sema spelled itself until sema is done */
static Node *keep_made(Ctx *c, Node *n) {
  SemaTables *t = c->t;
  if (t->nmade == t->capmade) {
    t->capmade = t->capmade ? t->capmade * 2 : 64;
    t->made = realloc(t->made, (size_t)t->capmade * sizeof(Node *));
  }
  t->made[t->nmade++] = n;
  return n;
}

/* a type node `kind` around a copy of `inner`: `[]T` of an array's `T` */
static Node *made_wrap(Ctx *c, NodeKind kind, Token at, Node *inner) {
  Node *n = node_new(kind, at);
  if (inner) node_add(n, clone_type(inner, 0));
  return keep_made(c, n);
}

/* a type sema names itself (`u8` for a string's byte) */
static Type named_type(TKind k, const char *name, Token at) {
  at.start = name;
  at.len = (int)strlen(name);
  return (Type){k, 0, at};
}

/* the name a concrete Type is spelled with, or a zero token */
static Token type_name_tok(Ctx *c, Type t, Token at) {
  static const char t_bool[] = "bool", t_string[] = "string";
  Token none = {0};
  switch (t.kind) {
    case T_INT:
    case T_FLOAT: return t.untyped || !t.name.len ? none : t.name;
    case T_BOOL: return named_type(T_BOOL, t_bool, at).name;
    case T_STRING: return named_type(T_STRING, t_string, at).name;
    case T_NAMED: return nominal_decl(c, t.name) ? t.name : none;
    default: return none;
  }
}

/* is `tn` a bare type variable of the function or generic struct being
 * checked? It stands for many types, and sema does not judge its values. */
static int is_tvar_tnode(Ctx *c, Node *tn) {
  if (!tn || tn->kind != ND_TYPE_NAME || tn->nkids) return 0;
  if (c->fn_gens && mentions_tvar(tn, c->fn_gens, 0)) return 1;
  Node *st = c->self_type.len ? top_decl(c, ND_STRUCT, c->self_type) : NULL;
  Node *g = st ? find_kid_kind(st, ND_GENERICS) : NULL;
  return g && mentions_tvar(tn, g, 0);
}

/* the Type a type node spells, a type variable being unknown */
static Type tn_type(Ctx *c, Node *tn) {
  if (!tn || is_tvar_tnode(c, tn)) return t_of(T_UNKNOWN);
  return type_of_typenode(tn);
}

/* the element a container type holds — `[N]T`, `[]T`, `[*]T`, `List<T>`,
 * `Channel<T>` — or NULL */
static Node *elem_tnode(Ctx *c, Node *tn) {
  if (!tn) return NULL;
  switch (tn->kind) {
    case ND_TYPE_SLICE:
    case ND_TYPE_MANYPTR:
      return tn->nkids ? tn->kids[0] : NULL;
    case ND_TYPE_ARRAY:
      return tn->nkids > 1 ? tn->kids[1] : NULL;
    case ND_TYPE_NAME: {
      Node *ta = find_kid_kind(tn, ND_TYPE_ARGS);
      if (!ta || ta->nkids != 1 || struct_lookup(c, tn->tok)) return NULL;
      return name_is(tn->tok, "List") || name_is(tn->tok, "Channel") ? ta->kids[0] : NULL;
    }
    default:
      return NULL;
  }
}

/* the payload of an optional type node (`T` of `T?`), or NULL */
static Node *opt_payload(Node *tn) {
  return tn && tn->kind == ND_TYPE_OPTIONAL && tn->nkids ? tn->kids[0] : NULL;
}

/* the value a branch produces in value position: a block's last expression
 * (`if c { a } else { b }`), or the arm's expression itself */
static Node *branch_value(Node *b) {
  if (!b || b->kind != ND_BLOCK) return b;
  if (!b->nkids) return NULL;
  /* read from outside the block, a name it declares would be another's */
  for (int i = 0; i + 1 < b->nkids; i++)
    if (b->kids[i]->kind == ND_VARDECL) return NULL;
  Node *last = b->kids[b->nkids - 1];
  return last->kind == ND_EXPRSTMT && last->nkids ? last->kids[0] : NULL;
}

static int pattern_variant(Node *pat, Token *variant, Token *qual);
static Type subject_type(Ctx *c, Node *subj);

/* A switch arm's payload patterns bind names (`circle(r) => …`), by position
 * as the backends bind them, each with its payload's type. They were never
 * declared, so `r` was untyped — or an outer `r`. Defines them in the current
 * scope, which the caller opened for the arm. */
static void define_arm_payloads(Ctx *c, Node *sw, Node *arm) {
  EnumSig *se = NULL;
  int known = 0;
  for (int p = 0; p + 1 < arm->nkids; p++) {
    Node *pat = arm->kids[p];
    Token name, qual;
    if (pat->kind != ND_CALL || !pattern_variant(pat, &name, &qual)) continue;
    if (!known) {
      Type st = subject_type(c, sw->kids[0]);
      se = st.kind == T_NAMED ? enum_lookup(c, st.name) : NULL;
      known = 1;
    }
    EnumSig *e = qual.len ? enum_lookup(c, qual) : se;
    if (!e && !qual.len) /* a bare case of the one enum that declares it */
      for (int i = 0; i < c->t->nenums; i++)
        if (enum_has_variant(&c->t->enums[i], name)) {
          if (e) { e = NULL; break; }
          e = &c->t->enums[i];
        }
    Node *v = NULL;
    for (int i = 0; e && i < e->decl->nkids && !v; i++)
      if (e->decl->kids[i]->kind == ND_VARIANT && tok_eq(e->decl->kids[i]->tok, name))
        v = e->decl->kids[i];
    if (!v) continue;
    Node *types[MAX_CALL_PARAMS];
    int nt = 0;
    for (int i = 0; i < v->nkids && nt < MAX_CALL_PARAMS; i++)
      if (is_type_kind(v->kids[i]->kind)) types[nt++] = v->kids[i];
    for (int j = 1, k = 0; j < pat->nkids; j++) {
      if (pat->kids[j]->kind != ND_ARG) continue;
      Node *b = arg_value(pat->kids[j]);
      int slot = k++;
      if (b->kind != ND_IDENT || name_is(b->tok, "_") || slot >= nt ||
          scope_find_local(c->scope, b->tok))
        continue;
      define_full(c, b->tok, F_LET, SEMA_E_DUP, tn_type(c, types[slot]), types[slot]);
    }
  }
}

/* `T` read off an argument's type node `at` where the parameter declares `pt`
 * (`xs: []T` given a `[]i64` is `i64`), or NULL */
static Node *match_tvar(Node *pt, Node *at, Token tv, int depth) {
  if (!pt || !at || depth > 16) return NULL;
  if (pt->kind == ND_TYPE_NAME && !pt->nkids && tok_eq(pt->tok, tv)) return at;
  if (pt->kind != at->kind || pt->nkids != at->nkids) return NULL;
  if (pt->kind == ND_TYPE_NAME && !tok_eq(pt->tok, at->tok)) return NULL;
  for (int i = 0; i < pt->nkids; i++) {
    if (pt->kind == ND_TYPE_ARRAY && i == 0) continue; /* the length */
    Node *m = match_tvar(pt->kids[i], at->kids[i], tv, depth + 1);
    if (m) return m;
  }
  return NULL;
}

static Node *value_tnode(Ctx *c, Node *e, int depth);

/* The concrete type a call of the generic `decl` binds each of its type
 * variables to, as monomorphization will: `f<i64>(…)` says so; otherwise the
 * first argument of a concrete type a variable stands for (`x: T`, `xs: []T`,
 * `o: T?`) decides, and constants alone make it `i64` or `f64`. */
static int call_tvar_binds(Ctx *c, Node *n, Node *decl, Node *gens, TBind *out,
                           int max) {
  static const char lit_i64[] = "i64", lit_f64[] = "f64";
  Node *callee = n->kids[0];
  Node *ta = callee->kind == ND_GENERIC ? find_kid_kind(callee, ND_TYPE_ARGS) : NULL;
  Node *ps = fn_params(decl);
  int nb = 0, k = 0;
  for (int g = 0; g < gens->nkids && nb < max; g++) {
    Node *gp = gens->kids[g];
    if (gp->kind != ND_GENERIC_PARAM) continue;
    int gi = k++;
    Token conc = {0};
    int lit = 0, flit = 0;
    if (ta) {
      if (gi < ta->nkids && ta->kids[gi]->kind == ND_TYPE_NAME && !ta->kids[gi]->nkids)
        conc = ta->kids[gi]->tok;
    } else {
      for (int j = 0, ai = 0; ps && j < ps->nkids && !conc.len; j++) {
        Node *p = ps->kids[j];
        if (p->kind != ND_PARAM || p->tok.kind == TOK_KW_SELF) continue;
        Node *arg = call_arg(n, ai++), *pt = decl_type_node(p);
        if (!arg || !pt) continue;
        if (pt->kind == ND_TYPE_NAME && !pt->nkids && tok_eq(pt->tok, gp->tok)) {
          Type v = quiet_type(c, arg);
          if (v.untyped) {
            lit = 1;
            if (v.kind == T_FLOAT) flit = 1;
            continue;
          }
          conc = type_name_tok(c, v, gp->tok);
        } else {
          Node *m = match_tvar(pt, value_tnode(c, arg, 1), gp->tok, 0);
          if (m && m->kind == ND_TYPE_NAME && !m->nkids && !is_tvar_tnode(c, m))
            conc = m->tok;
        }
      }
      if (!conc.len && lit) {
        conc = gp->tok;
        conc.start = flit ? lit_f64 : lit_i64;
        conc.len = 3;
      }
    }
    if (!conc.len) continue;
    out[nb].tv = gp->tok;
    out[nb].concrete = conc;
    nb++;
  }
  return nb;
}

/* F7. Monomorphization specializes a generic function by what each call binds
 * its type variables to, and it worked that out again from the syntax alone:
 * a field, a method's result, an element, a conversion, a struct or an enum
 * argument, or any argument to a `[]T` or `Box<T>` parameter bound nothing,
 * so the call went to a function that was never made (an undeclared one in
 * C, an undefined symbol natively). sema knows each argument's type, so the
 * binding it checked is written onto the call as type arguments
 * (`second(xs)` becomes `second<i64>(xs)`) when sema is done, and
 * monomorphization takes those as written. */

/* the type `pt` (a parameter's type) gives the variable `tv` when the
 * argument is an `at`: as match_tvar, and an array passed for a slice is its
 * elements' (`[2]i64` for `[]T` binds `i64`) */
static Node *arg_tvar(Node *pt, Node *at, Token tv) {
  if (pt && at && pt->kind == ND_TYPE_SLICE && at->kind == ND_TYPE_ARRAY && pt->nkids == 1 &&
      at->nkids > 1)
    return match_tvar(pt->kids[0], at->kids[at->nkids - 1], tv, 1);
  return match_tvar(pt, at, tv, 0);
}

/* Is the function or struct being checked generic? A call in its body may
 * bind a type variable to one of its own, which only its specialization
 * decides (monomorphization binds those). */
static int in_generic_body(Ctx *c) {
  if (c->fn_gens) return 1;
  Node *st = c->self_type.len ? top_decl(c, ND_STRUCT, c->self_type) : NULL;
  return st && find_kid_kind(st, ND_GENERICS);
}

static int tnode_has_tvar(Ctx *c, Node *tn);
static void bind_generic_call(Ctx *c, Node *n) {
  static const char lit_i64[] = "i64", lit_f64[] = "f64";
  Node *callee = n->nkids ? n->kids[0] : NULL;
  if (!callee || callee->kind != ND_IDENT || is_local_name(c, callee->tok)) return;
  FnSig *f = fn_lookup(c, callee->tok);
  Node *gens = f && f->decl ? find_kid_kind(f->decl, ND_GENERICS) : NULL;
  if (!gens || c->t->inst_depth > 0 || c->d != c->t->main_d) return;
  Node *ps = fn_params(f->decl);
  Node *ta = node_new(ND_TYPE_ARGS, callee->tok);
  ta->file = callee->file;
  for (int g = 0; g < gens->nkids; g++) {
    Node *gp = gens->kids[g];
    if (gp->kind != ND_GENERIC_PARAM) continue;
    Node *bound = NULL; /* the first argument of a type decides, as in mono */
    int lit = 0, flit = 0;
    for (int j = 0, ai = 0; ps && j < ps->nkids && !bound; j++) {
      Node *p = ps->kids[j];
      if (p->kind != ND_PARAM || p->tok.kind == TOK_KW_SELF) continue;
      Node *arg = call_arg(n, ai++), *pt = decl_type_node(p);
      if (!arg || !pt || !mentions_tvar(pt, gens, 0)) continue;
      if (pt->kind == ND_TYPE_NAME && !pt->nkids && tok_eq(pt->tok, gp->tok)) {
        Type v = quiet_type(c, arg);
        if (v.untyped) {
          lit = 1;
          if (v.kind == T_FLOAT) flit = 1;
          continue;
        }
        Node *at = value_tnode(c, arg, 1);
        if (at && at->kind == ND_TYPE_NAME) {
          bound = at;
        } else if (!at) {
          Token t = type_name_tok(c, v, gp->tok);
          if (t.len) bound = keep_made(c, node_new(ND_TYPE_NAME, t));
        } else {
          bound = at; /* `[]i64`, `i64?`: refused below */
        }
      } else {
        Node *at = arg->kind == ND_ARRAYLIT ? lit_arr_tnode(c, arg, 1, 0) : value_tnode(c, arg, 1);
        bound = arg_tvar(pt, at, gp->tok);
      }
    }
    if (!bound && lit) {
      Token t = gp->tok;
      t.start = flit ? lit_f64 : lit_i64;
      t.len = 3;
      bound = keep_made(c, node_new(ND_TYPE_NAME, t));
    }
    if (bound && tnode_has_tvar(c, bound)) bound = NULL; /* its specialization decides */
    if (!bound) {
      node_free(ta);
      if (in_generic_body(c)) return; /* maybe bound by its specialization */
      /* the spec infers a type variable from the arguments (§13); one that
       * appears only in the result (`func make<T>() -> T`) has to be written */
      ERR(c, SEMA_E_GENERIC_UNBOUND, callee->tok,
          "no argument of this call decides `%.*s` of `%.*s`: write it, as in `%.*s<i64>(…)`",
          gp->tok.len, gp->tok.start, callee->tok.len, callee->tok.start, callee->tok.len,
          callee->tok.start);
      return;
    }
    if (bound->kind != ND_TYPE_NAME) {
      node_free(ta);
      const char *what = bound->kind == ND_TYPE_SLICE    ? "a slice"
                         : bound->kind == ND_TYPE_ARRAY    ? "an array"
                         : bound->kind == ND_TYPE_OPTIONAL ? "an optional"
                         : bound->kind == ND_TYPE_FUNC     ? "a function"
                                                           : "a pointer";
      ERR(c, 9001, callee->tok,
          "`%.*s` of `%.*s` stands for %s here; a generic function is specialized "
          "only for a named type (a number, bool, string, struct, enum or "
          "collection) yet",
          gp->tok.len, gp->tok.start, callee->tok.len, callee->tok.start, what);
      return;
    }
    node_add(ta, clone_type(bound, 0));
  }
  SemaTables *t = c->t;
  for (int i = 0; i < t->ngcall; i += 2)
    if (t->gcall[i] == n) { node_free(ta); return; }
  if (t->ngcall + 2 > t->capgcall) {
    t->capgcall = t->capgcall ? t->capgcall * 2 : 16;
    t->gcall = realloc(t->gcall, (size_t)t->capgcall * sizeof *t->gcall);
  }
  t->gcall[t->ngcall++] = n;
  t->gcall[t->ngcall++] = ta;
}

/* `rt` with the type variables of `gens` bound by `b`, or NULL when one of
 * them is not bound */
static Node *subst_result(Ctx *c, Node *rt, Node *gens, TBind *b, int nb) {
  if (!rt || !gens || !mentions_tvar(rt, gens, 0)) return rt;
  if (!nb) return NULL;
  Node *r = keep_made(c, clone_subst(rt, b, nb));
  return mentions_tvar(r, gens, 0) ? NULL : r;
}

/* the result type node of a call, when sema can tell */
static Node *call_tnode(Ctx *c, Node *n, int depth) {
  Node *callee = n->nkids ? n->kids[0] : NULL;
  if (!callee) return NULL;
  EnumSig *ec = enum_case_of(c, n); /* `Shape.rect(3, 4)` is a `Shape` */
  if (ec) return keep_made(c, node_new(ND_TYPE_NAME, ec->name));
  if (callee->kind == ND_IDENT || callee->kind == ND_GENERIC) {
    Sym *fs = scope_lookup(c->scope, callee->tok);
    if (fs && fs->tnode && fs->tnode->kind == ND_TYPE_FUNC) return fn_type_ret(fs->tnode);
    if (is_local_name(c, callee->tok)) return NULL;
    FnSig *f = fn_lookup(c, callee->tok);
    if (!f || !f->decl) {
      /* `Channel<i64>(…)`, `List<i64>()`: a value of the type it names */
      Node *ta = callee->kind == ND_GENERIC ? find_kid_kind(callee, ND_TYPE_ARGS) : NULL;
      if (!ta) return NULL;
      Node *tn = keep_made(c, node_new(ND_TYPE_NAME, callee->tok));
      node_add(tn, clone_type(ta, 0));
      return tn;
    }
    Node *gens = find_kid_kind(f->decl, ND_GENERICS);
    Node *rt = ret_tnode(f->decl);
    if (!gens || !mentions_tvar(rt, gens, 0)) return rt;
    TBind b[8];
    int nb = call_tvar_binds(c, n, f->decl, gens, b, 8);
    return subst_result(c, rt, gens, b, nb);
  }
  if (callee->kind != ND_MEMBER && callee->kind != ND_OPTMEMBER) return NULL;
  Node *recv = callee->nkids ? callee->kids[0] : NULL;
  if (!recv) return NULL;
  int ws = 0;
  Node *decl = call_target(c, n, &ws);
  if (!decl) decl = protocol_method(c, recv, callee->tok);
  if (decl) {
    Node *rt = ret_tnode(decl);
    /* a method of `Box<T>` called on a `Box<i64>`: `-> T` is an `i64` */
    Node *owner = method_owner(c, decl);
    Node *ogens = owner ? find_kid_kind(owner, ND_GENERICS) : NULL;
    if (rt && ogens && mentions_tvar(rt, ogens, 0)) {
      Node *rtn = recv_tnode(c, recv);
      Node *otargs = rtn && rtn->kind == ND_TYPE_NAME && tok_eq(rtn->tok, owner->tok)
                         ? find_kid_kind(rtn, ND_TYPE_ARGS) : NULL;
      TBind ob[8];
      int nob = owner_binds(c, ogens, otargs, ob, 8);
      rt = subst_result(c, rt, ogens, ob, nob);
    }
    Node *mg = find_kid_kind(decl, ND_GENERICS);
    if (rt && mg && mentions_tvar(rt, mg, 0)) {
      TBind b[8];
      int nb = call_tvar_binds(c, n, decl, mg, b, 8);
      rt = subst_result(c, rt, mg, b, nb);
    }
    if (rt && rt->kind == ND_TYPE_NAME && name_is(rt->tok, "void")) return NULL;
    /* `p?.m()` is a `T?` */
    if (rt && callee->kind == ND_OPTMEMBER && rt->kind != ND_TYPE_OPTIONAL)
      rt = made_wrap(c, ND_TYPE_OPTIONAL, callee->tok, rt);
    return rt;
  }
  /* a string's methods (§5): `s.toInt()` is an `i64` — it was untyped, so
   * `takes(s.toInt() catch 0)` truncated a long number — `toFloat()` an
   * `f64`, and `indexOf`/`lastIndexOf` an `i64?`, an index as a length is
   * one (F39) */
  if (quiet_type(c, recv).kind == T_STRING) {
    static const char t_i64[] = "i64", t_f64[] = "f64";
    Token tn = callee->tok;
    int index = name_is(tn, "indexOf") || name_is(tn, "lastIndexOf");
    const char *r = name_is(tn, "toInt") || index ? t_i64 : name_is(tn, "toFloat") ? t_f64
                  : NULL;
    if (!r) return NULL;
    tn.start = r;
    tn.len = (int)strlen(r);
    Node *t = keep_made(c, node_new(ND_TYPE_NAME, tn));
    return index ? made_wrap(c, ND_TYPE_OPTIONAL, callee->tok, t) : t;
  }
  /* `m.get(k)` on a `Map<K, V>` is a `V?` */
  Node *rtn = value_tnode(c, recv, depth + 1);
  if (rtn && rtn->kind == ND_TYPE_NAME && name_is(rtn->tok, "Map") &&
      !struct_lookup(c, rtn->tok) && name_is(callee->tok, "get")) {
    Node *ta = find_kid_kind(rtn, ND_TYPE_ARGS);
    if (ta && ta->nkids == 2) return made_wrap(c, ND_TYPE_OPTIONAL, callee->tok, ta->kids[1]);
  }
  return NULL;
}

/* The declared type node of the value `e` produces, when sema can tell: the
 * storage it names (storage_tnode), or what an element, a slice, a pointee, a
 * receive, an unwrap, a call or a literal makes of its operands' types.
 * NULL otherwise. Never infers `e` itself, so infer may use it on `e`. */
static Node *value_tnode(Ctx *c, Node *e, int depth) {
  if (!e || depth > 16) return NULL;
  switch (e->kind) {
    case ND_MEMBER: {
      EnumSig *ec = enum_case_of(c, e); /* `Color.blue` is a `Color` */
      if (ec) return keep_made(c, node_new(ND_TYPE_NAME, ec->name));
      return storage_tnode(c, e);
    }
    case ND_IDENT:
    case ND_SELF:
      return storage_tnode(c, e);
    case ND_OPTMEMBER: {
      /* `p?.v` is a `V?`, one optional however long the chain */
      Node *f = storage_tnode(c, e);
      if (!f) return NULL;
      return f->kind == ND_TYPE_OPTIONAL ? f : made_wrap(c, ND_TYPE_OPTIONAL, e->tok, f);
    }
    case ND_INDEX: {
      if (e->nkids < 2) return NULL;
      /* `[200, 300][0]`: a literal nothing declares a type for has its own */
      Node *bt = e->kids[0]->kind == ND_ARRAYLIT ? lit_arr_tnode(c, e->kids[0], 1, depth + 1)
                                                 : value_tnode(c, e->kids[0], depth + 1);
      if (e->kids[1]->kind != ND_RANGE) return elem_tnode(c, bt);
      /* `xs[a..<b]` is a slice of what `xs` holds */
      if (bt && bt->kind == ND_TYPE_SLICE) return bt;
      if (bt && bt->kind == ND_TYPE_ARRAY && bt->nkids > 1)
        return made_wrap(c, ND_TYPE_SLICE, e->tok, bt->kids[1]);
      return NULL;
    }
    case ND_UNARY: {
      if (!e->nkids) return NULL;
      Node *k = value_tnode(c, e->kids[0], depth + 1);
      switch (e->tok.kind) {
        case TOK_STAR: /* `*p` */
          return is_ptr_tnode(k) && k->nkids ? k->kids[0] : NULL;
        case TOK_CHANARROW: /* `<-ch` */
          return k && k->kind == ND_TYPE_NAME && name_is(k->tok, "Channel")
                     ? elem_tnode(c, k) : NULL;
        case TOK_MINUS:
        case TOK_TILDE:
          return k;
        case TOK_AMP: { /* `&x` points at an `x`; at a `let`, as a `*const` */
          if (!k) k = type_tnode(c, quiet_type(c, e->kids[0]), e->tok);
          if (!k) return NULL;
          Node *p = made_wrap(c, ND_TYPE_PTR, e->tok, k);
          if (lval_mut_ex(c, e->kids[0], NULL) == MUT_NO) p->flags |= F_PTRCONST;
          return p;
        }
        default:
          return NULL;
      }
    }
    case ND_ORELSE: {
      if (e->nkids < 2) return NULL;
      Node *p = opt_payload(value_tnode(c, e->kids[0], depth + 1));
      return p ? p : value_tnode(c, e->kids[1], depth + 1);
    }
    case ND_TRY:
      return e->nkids ? value_tnode(c, e->kids[0], depth + 1) : NULL;
    case ND_CATCH: {
      if (!e->nkids) return NULL;
      Node *t = value_tnode(c, e->kids[0], depth + 1);
      /* `f() catch null` is a `T?` */
      if (t && e->kids[e->nkids - 1]->kind == ND_NULLLIT && t->kind != ND_TYPE_OPTIONAL)
        return made_wrap(c, ND_TYPE_OPTIONAL, e->tok, t);
      return t;
    }
    case ND_CALL:
      return call_tnode(c, e, depth);
    case ND_STRUCTLIT: {
      Node *h = e->nkids ? e->kids[0] : NULL;
      if (!h || (h->kind != ND_IDENT && h->kind != ND_GENERIC)) return NULL;
      Node *tn = keep_made(c, node_new(ND_TYPE_NAME, h->tok));
      Node *ta = h->kind == ND_GENERIC ? find_kid_kind(h, ND_TYPE_ARGS) : NULL;
      if (ta) node_add(tn, clone_type(ta, 0));
      return tn;
    }
    case ND_IF: {
      /* `if c { a } else { b }` in value position: its branches' type */
      for (int i = 1; i < e->nkids; i++) {
        Node *t = value_tnode(c, branch_value(e->kids[i]), depth + 1);
        if (t) return t;
      }
      return NULL;
    }
    case ND_SWITCH:
      for (int i = 1; i < e->nkids; i++) {
        Node *arm = e->kids[i];
        if (arm->kind != ND_ARM || !arm->nkids) continue;
        Node *t = value_tnode(c, branch_value(arm->kids[arm->nkids - 1]), depth + 1);
        if (t) return t;
      }
      return NULL;
    case ND_LOOP:
      return value_tnode(c, ast_loop_break_value(e), depth + 1);
    case ND_ARRAYLIT: /* `[n, 20]` with `n: i8` is a `[2]i8` */
      return lit_arr_tnode(c, e, 0, depth + 1);
    default:
      return NULL;
  }
}

/* ---- the type of an array literal (§11d, F49) ---------------------------- */

/* The element type of the array literal `lit`, as its elements decide it: the
 * first element that has a type of its own, which every other one then has to
 * have. Constants alone adapt to the type the literal is used at; with
 * `dflt`, for a literal nothing declares a type for, they decide too: `i64`,
 * or `f64` with a float among them, as a `let` of one constant is an `i64`
 * (§3, §6). NULL when an element is one sema cannot type (a call it does not
 * know, a type variable), and for `[]`. */
static Node *lit_elem_tnode(Ctx *c, Node *lit, int dflt, int depth) {
  static const char t_i64[] = "i64", t_f64[] = "f64";
  if (!lit || lit->kind != ND_ARRAYLIT || !lit->nkids || depth > 8) return NULL;
  Node *el = NULL;
  int consts = 0, flt = 0;
  for (int i = 0; i < lit->nkids; i++) {
    Node *e = lit->kids[i];
    if (is_untyped_const(c, e, 0)) {
      consts++;
      if (is_float_const(c, e, 0)) flt = 1;
      continue;
    }
    Node *tn = e->kind == ND_ARRAYLIT ? lit_arr_tnode(c, e, dflt, depth + 1)
                                      : value_tnode(c, e, depth + 1);
    if (!tn) tn = type_tnode(c, quiet_type(c, e), first_tok(e));
    if (!tn || !known_shape(c, tn)) return NULL;
    if (!el) el = tn;
  }
  if (el) return el;
  if (!dflt || !consts) return NULL;
  return keep_made(c, node_new(ND_TYPE_NAME, named_type(T_INT, flt ? t_f64 : t_i64,
                                                        first_tok(lit)).name));
}

/* ...and the literal's own type, `[N]T` */
static Node *lit_arr_tnode(Ctx *c, Node *lit, int dflt, int depth) {
  Node *el = lit_elem_tnode(c, lit, dflt, depth);
  if (!el) return NULL;
  char n[24];
  snprintf(n, sizeof n, "%d", lit->nkids);
  Token at = first_tok(lit);
  at.kind = TOK_INT;
  Node *arr = keep_made(c, node_new(ND_TYPE_ARRAY, lit->tok));
  node_add(arr, node_new(ND_INT, owned_tok(at, n)));
  node_add(arr, clone_type(el, 0));
  return arr;
}

/* Each element of the array literal `lit`, where `tn` — a `[N]T` or a `[]T`,
 * or an optional one — is declared, has to be a `T`: `let a: []i8 = [m, n]`
 * with `n: i64` truncated `n`, as `[m, n]` with no type did. 1 when `lit` is
 * such a literal and it was checked. (A constant's range is check_const_range's.) */
static int check_lit_elems(Ctx *c, Node *tn, Node *lit) {
  if (!lit || lit->kind != ND_ARRAYLIT || !tn) return 0;
  if (tn->kind == ND_TYPE_OPTIONAL) tn = opt_payload(tn);
  if (!tn || (tn->kind != ND_TYPE_ARRAY && tn->kind != ND_TYPE_SLICE)) return 0;
  Node *el = elem_tnode(c, tn);
  if (!el || is_tvar_tnode(c, el)) return 1;
  for (int i = 0; i < lit->nkids; i++)
    check_value_type_v(c, el, lit->kids[i], "an element of this array", "is");
  return 1;
}

/* the type node of a value `e` handed somewhere: value_tnode's, and an array
 * literal of constants alone has its default type there, which is what the
 * backends build (`let x: i64 = [1, 2]` is a `[2]i64`) */
static Node *got_tnode(Ctx *c, Node *e) {
  if (e && e->kind == ND_ARRAYLIT) return lit_arr_tnode(c, e, 1, 0);
  return value_tnode(c, e, 0);
}

/* the first `return v` of a lambda's block body (not of a nested lambda) */
static Node *first_return_value(Node *n, int depth) {
  if (!n || depth > 64 || n->kind == ND_LAMBDA) return NULL;
  if (n->kind == ND_RETURN) return n->nkids ? n->kids[0] : NULL;
  for (int i = 0; i < n->nkids; i++) {
    Node *v = first_return_value(n->kids[i], depth + 1);
    if (v) return v;
  }
  return NULL;
}

/* The type of what a lambda bound by `let` returns, read with its parameters
 * in scope (`let f = (x: i64) => x`: `f(n)` is an `i64`). Quiet: the lambda
 * itself is checked where it is written. */
static Type lambda_result(Ctx *c, Node *lam) {
  if (!lam || lam->nkids < 2 || c->t->inst_depth >= 4) return t_of(T_UNKNOWN);
  Node *body = lam->kids[1];
  Node *v = body->kind == ND_BLOCK ? first_return_value(body, 0) : body;
  if (!v) return t_of(T_UNKNOWN);
  Scope s;
  scope_init(&s, c->scope);
  Diagnostics quiet;
  diag_init(&quiet, c->d->path);
  Ctx lc = *c;
  lc.scope = &s;
  lc.d = &quiet;
  Node *ps = lam->kids[0];
  for (int i = 0; i < ps->nkids; i++)
    if (ps->kids[i]->kind == ND_PARAM)
      define_full(&lc, ps->kids[i]->tok, F_LET | S_PARAM, SEMA_E_DUP_PARAM,
                  tn_type(&lc, decl_type_node(ps->kids[i])), decl_type_node(ps->kids[i]));
  c->t->inst_depth++;
  Type t = infer(&lc, v);
  c->t->inst_depth--;
  diag_free(&quiet);
  scope_free(&s);
  return t;
}

/* Two values one expression produces — the branches of an `if`, the arms of a
 * `switch` — and the type they agree on; a constant adapts to the other.
 * Unknown when they disagree, and then `report` says so: a binding needs one
 * type, while `println(switch …)` prints each arm at its own. */
static Type merge_branches(Ctx *c, Node *at, Type a, Type b, int report) {
  if (a.kind == T_UNKNOWN || a.kind == T_VOID) return b.untyped ? t_of(T_UNKNOWN) : b;
  if (b.kind == T_UNKNOWN || b.kind == T_VOID) return a.untyped ? t_of(T_UNKNOWN) : a;
  if (a.untyped && b.untyped)
    return (a.kind == T_FLOAT || b.kind == T_FLOAT) ? (Type){T_FLOAT, 1, {0}} : a;
  if (a.untyped && t_numeric(b) && (a.kind == T_INT || b.kind == T_FLOAT)) return b;
  if (b.untyped && t_numeric(a) && (b.kind == T_INT || a.kind == T_FLOAT)) return a;
  if (a.kind == T_OPT && b.kind == T_OPT) return a;
  if (a.kind == T_NAMED && b.kind == T_NAMED &&
      (!nominal_decl(c, a.name) || !nominal_decl(c, b.name)))
    return t_of(T_UNKNOWN);
  if (types_agree(a, b)) return a;
  if (report) {
    char ta[80], tb[80];
    type_text(a, ta, sizeof ta);
    type_text(b, tb, sizeof tb);
    ERR(c, SEMA_E_ASSIGN_TYPE, first_tok(at),
        "this value is %s, but an earlier branch of the same expression is %s, "
        "and a binding has one type (§6: no implicit conversion; convert one of "
        "them explicitly)",
        tb, ta);
  }
  return t_of(T_UNKNOWN);
}

/* the type of an `if` or `switch` in value position: what its branches agree
 * on, each read in its own scope (a switch arm with the names its patterns
 * bind); their own statements are checked by the walk */
static Type branches_type(Ctx *c, Node *n, int report) {
  Type t = t_of(T_UNKNOWN);
  int first = 1;
  for (int i = 1; i < n->nkids; i++) {
    Node *b = n->kids[i];
    if (n->kind == ND_SWITCH && (b->kind != ND_ARM || !b->nkids)) continue;
    Node *v = branch_value(n->kind == ND_SWITCH ? b->kids[b->nkids - 1] : b);
    if (!v) continue;
    Scope s;
    scope_init(&s, c->scope);
    Scope *saved = c->scope;
    c->scope = &s;
    if (n->kind == ND_SWITCH) define_arm_payloads(c, n, b);
    Type bt = quiet_type(c, v);
    c->scope = saved;
    scope_free(&s);
    t = first ? bt : merge_branches(c, v, t, bt, report);
    first = 0;
  }
  return t;
}

/* `takes(if c { a } else { b })`: each branch is handed to the declared type */
static int check_branch_values(Ctx *c, Node *tn, Node *n, const char *what,
                               const char *verb) {
  if (!n || !((n->kind == ND_IF && n->nkids > 2) || n->kind == ND_SWITCH)) return 0;
  for (int i = 1; i < n->nkids; i++) {
    Node *b = n->kids[i];
    if (n->kind == ND_SWITCH && (b->kind != ND_ARM || !b->nkids)) continue;
    Node *v = branch_value(n->kind == ND_SWITCH ? b->kids[b->nkids - 1] : b);
    if (!v) continue;
    Scope s;
    scope_init(&s, c->scope);
    Scope *saved = c->scope;
    c->scope = &s;
    if (n->kind == ND_SWITCH) define_arm_payloads(c, n, b);
    check_value_type_v(c, tn, v, what, verb);
    c->scope = saved;
    scope_free(&s);
  }
  return 1;
}

/* a declared type node for a concrete Type sema inferred (`var x = n` with
 * `n: i64` declares nothing, but `x` is an `i64`) */
static Node *type_tnode(Ctx *c, Type t, Token at) {
  Token name = type_name_tok(c, t, at);
  return name.len ? keep_made(c, node_new(ND_TYPE_NAME, name)) : NULL;
}

/* ---- compound types: what a container holds, where a pointer points ---- */

/* a type name sema knows the whole meaning of: a built-in scalar, a declared
 * struct, enum or union, or a built-in collection with its type arguments.
 * Anything else (a protocol, a type variable, a capability) it does not judge. */
static int known_type_name(Ctx *c, Node *tn) {
  if (!tn || tn->kind != ND_TYPE_NAME || is_tvar_tnode(c, tn)) return 0;
  Token t = tn->tok;
  if (is_int_name(t) || is_float_name(t) || name_is(t, "bool") || name_is(t, "string"))
    return !tn->nkids;
  if (nominal_decl(c, t)) return 1;
  return (name_is(t, "List") || name_is(t, "Map") || name_is(t, "Channel")) &&
         find_kid_kind(tn, ND_TYPE_ARGS);
}

/* is `tn` a shape sema can compare: a pointer, a slice, an array, an optional
 * or a known type name */
static int known_shape(Ctx *c, Node *tn) {
  if (!tn) return 0;
  switch (tn->kind) {
    case ND_TYPE_PTR:
    case ND_TYPE_MANYPTR:
    case ND_TYPE_SLICE:
    case ND_TYPE_ARRAY:
    case ND_TYPE_OPTIONAL:
      return 1;
    case ND_TYPE_NAME:
      return known_type_name(c, tn);
    default:
      return 0;
  }
}

/* Are `a` and `b` one type? What a slice, an array, a collection or an
 * optional holds and what a pointer points at is never converted: a `[]i64`
 * read as a `[]i32` reads the wrong bytes. 0 only when certainly not. */
static int tnode_same(Ctx *c, Node *a, Node *b, int depth) {
  if (!a || !b || depth > 16) return 1;
  if (!known_shape(c, a) || !known_shape(c, b)) return 1;
  int pa = a->kind == ND_TYPE_PTR || a->kind == ND_TYPE_MANYPTR;
  int pb = b->kind == ND_TYPE_PTR || b->kind == ND_TYPE_MANYPTR;
  if (pa && pb) /* `*T` and `[*]T` are both an address of a `T` */
    return tnode_same(c, a->kids[0], b->kids[0], depth + 1);
  if (a->kind != b->kind) return 0;
  switch (a->kind) {
    case ND_TYPE_SLICE:
    case ND_TYPE_OPTIONAL:
      return tnode_same(c, a->kids[0], b->kids[0], depth + 1);
    case ND_TYPE_ARRAY: {
      if (a->nkids < 2 || b->nkids < 2) return 1;
      Node *la = a->kids[0], *lb = b->kids[0];
      if (la->kind == ND_INT && lb->kind == ND_INT) {
        Num x, y;
        num_parse_int(&x, la->tok.start, la->tok.len);
        num_parse_int(&y, lb->tok.start, lb->tok.len);
        if (x.st == NUM_OK && y.st == NUM_OK && num_cmp(&x, &y) != 0) return 0;
      }
      return tnode_same(c, a->kids[1], b->kids[1], depth + 1);
    }
    case ND_TYPE_NAME: {
      Type ta = type_of_typenode(a), tb = type_of_typenode(b);
      if (ta.kind != tb.kind) return 0;
      if ((ta.kind == T_INT || ta.kind == T_FLOAT || ta.kind == T_NAMED) && !same_name(ta, tb))
        return 0;
      Node *xa = find_kid_kind(a, ND_TYPE_ARGS), *xb = find_kid_kind(b, ND_TYPE_ARGS);
      if (!xa || !xb) return 1;
      if (xa->nkids != xb->nkids) return 0;
      for (int i = 0; i < xa->nkids; i++)
        if (!tnode_same(c, xa->kids[i], xb->kids[i], depth + 1)) return 0;
      return 1;
    }
    default:
      return 1;
  }
}

/* May a value whose type node is `got` stand where `want` is declared, as far
 * as its structure goes? A `T` may stand for a `T?`, a `[N]T` for a `[]T`;
 * otherwise the two are one type. (Scalars are judged by value_fits.) */
static int tnode_fits(Ctx *c, Node *want, Node *got) {
  if (!want || !got) return 1;
  if (want->kind == ND_TYPE_OPTIONAL && got->kind != ND_TYPE_OPTIONAL)
    return tnode_fits(c, opt_payload(want), got);
  if (want->kind == ND_TYPE_SLICE && got->kind == ND_TYPE_ARRAY && got->nkids > 1)
    return tnode_same(c, want->kids[0], got->kids[1], 1);
  /* a string is a byte view (§5): it and a `[]u8` stand for each other */
  if ((want->kind == ND_TYPE_SLICE && got->kind == ND_TYPE_NAME && name_is(got->tok, "string")) ||
      (got->kind == ND_TYPE_SLICE && want->kind == ND_TYPE_NAME && name_is(want->tok, "string")))
    return 1;
  return tnode_same(c, want, got, 0);
}

/* how a type node reads in a message: `[]i64`, `*i32`, `List<i64>`, `u8?` */
static void tnode_spell(Node *tn, char *buf, size_t cap, int depth) {
  if (!cap) return;
  buf[0] = '\0';
  if (!tn || depth > 8) { snprintf(buf, cap, "?"); return; }
  char in[120];
  switch (tn->kind) {
    case ND_TYPE_NAME: {
      Node *ta = find_kid_kind(tn, ND_TYPE_ARGS);
      size_t u = (size_t)snprintf(buf, cap, "%.*s", tn->tok.len, tn->tok.start);
      for (int i = 0; ta && i < ta->nkids && u + 2 < cap; i++) {
        tnode_spell(ta->kids[i], in, sizeof in, depth + 1);
        u += (size_t)snprintf(buf + u, cap - u, "%s%s", i ? ", " : "<", in);
      }
      if (ta && u + 1 < cap) snprintf(buf + u, cap - u, ">");
      return;
    }
    case ND_TYPE_OPTIONAL:
      tnode_spell(tn->nkids ? tn->kids[0] : NULL, in, sizeof in, depth + 1);
      snprintf(buf, cap, "%s?", in);
      return;
    case ND_TYPE_PTR:
    case ND_TYPE_MANYPTR:
    case ND_TYPE_SLICE:
      tnode_spell(tn->nkids ? tn->kids[0] : NULL, in, sizeof in, depth + 1);
      snprintf(buf, cap, "%s%s%s",
               tn->kind == ND_TYPE_PTR ? "*" : tn->kind == ND_TYPE_MANYPTR ? "[*]" : "[]",
               (tn->flags & (F_PTRCONST | F_SLICECONST)) ? "const " : "", in);
      return;
    case ND_TYPE_ARRAY:
      tnode_spell(tn->nkids > 1 ? tn->kids[1] : NULL, in, sizeof in, depth + 1);
      if (tn->nkids && tn->kids[0]->kind == ND_INT)
        snprintf(buf, cap, "[%.*s]%s", tn->kids[0]->tok.len, tn->kids[0]->tok.start, in);
      else
        snprintf(buf, cap, "[N]%s", in);
      return;
    default:
      snprintf(buf, cap, "?");
      return;
  }
}

/* A call's arguments against the parameters they bind (F29). It runs after
 * check_call_args, so a call sema resolved is positional with one argument per
 * parameter; a spliced-in default was checked at its declaration. */
static void check_call_types(Ctx *c, Node *n) {
  Node *callee = n->nkids ? n->kids[0] : NULL;
  if (!callee) return;
  char what[200];
  Node *args[MAX_CALL_PARAMS];
  int na = 0;
  for (int i = 1; i < n->nkids; i++) {
    if (n->kids[i]->kind != ND_ARG || na == MAX_CALL_PARAMS) return;
    args[na++] = n->kids[i];
  }

  /* a function value: a lambda bound by `let`, or a binding of function type */
  if (callee->kind == ND_IDENT && is_local_name(c, callee->tok)) {
    Sym *s = scope_lookup(c->scope, callee->tok);
    Node *pt[MAX_CALL_PARAMS];
    int np = 0;
    if (s && s->lambda && s->lambda->nkids) {
      Node *ps = s->lambda->kids[0];
      for (int j = 0; j < ps->nkids && np < MAX_CALL_PARAMS; j++)
        if (ps->kids[j]->kind == ND_PARAM) pt[np++] = decl_type_node(ps->kids[j]);
    } else if (s && s->tnode && s->tnode->kind == ND_TYPE_FUNC) {
      for (int j = 0; j < s->tnode->nkids && np < MAX_CALL_PARAMS; j++)
        if (s->tnode->kids[j]->kind != ND_RET) pt[np++] = s->tnode->kids[j];
    } else {
      return;
    }
    for (int j = 0; j < na && j < np; j++) {
      if (!pt[j] || (args[j]->flags & F_NAMED)) continue;
      snprintf(what, sizeof what, "parameter %d of `%.*s`", j + 1, callee->tok.len,
               callee->tok.start);
      check_value_type(c, pt[j], arg_value(args[j]), what);
    }
    return;
  }

  int with_self = 0;
  Node *decl = call_target(c, n, &with_self);
  Node *recv = (callee->kind == ND_MEMBER || callee->kind == ND_OPTMEMBER) && callee->nkids
                   ? callee->kids[0] : NULL;

  /* `Shape.rect(3.0, h)`: a payload enum case takes values of its payload types */
  if (!decl && recv && recv->kind == ND_IDENT && !is_local_name(c, recv->tok)) {
    EnumSig *e = enum_lookup(c, recv->tok);
    Node *v = NULL;
    for (int i = 0; e && i < e->decl->nkids && !v; i++)
      if (e->decl->kids[i]->kind == ND_VARIANT && tok_eq(e->decl->kids[i]->tok, callee->tok))
        v = e->decl->kids[i];
    if (v) {
      int k = 0;
      for (int i = 0; i < v->nkids; i++) {
        if (!is_type_kind(v->kids[i]->kind)) continue;
        if (k < na) {
          Token lab = v->kids[i]->label;
          if (lab.len)
            snprintf(what, sizeof what, "payload `%.*s` of `%.*s.%.*s`", lab.len,
                     lab.start, recv->tok.len, recv->tok.start, callee->tok.len,
                     callee->tok.start);
          else
            snprintf(what, sizeof what, "payload %d of `%.*s.%.*s`", k + 1,
                     recv->tok.len, recv->tok.start, callee->tok.len, callee->tok.start);
          check_value_type(c, v->kids[i], arg_value(args[k]), what);
        }
        k++;
      }
      return;
    }
  }

  Node *params[MAX_CALL_PARAMS];
  int np;
  if (!decl && recv && (decl = protocol_method(c, recv, callee->tok)) != NULL)
    with_self = 0;
  /* what goes into a collection has its element type: `l.append(n)` on a
   * `List<i32>` stored an `i64` truncated, as `m.put(k, v)` does a value */
  if (!decl && recv) {
    Node *ct = value_tnode(c, recv, 0);
    Node *ta = ct && ct->kind == ND_TYPE_NAME && !struct_lookup(c, ct->tok)
                   ? find_kid_kind(ct, ND_TYPE_ARGS) : NULL;
    Node *want[2] = {NULL, NULL};
    if (ta && name_is(ct->tok, "List") && ta->nkids == 1 && na == 1 &&
        name_is(callee->tok, "append"))
      want[0] = ta->kids[0];
    if (ta && name_is(ct->tok, "Map") && ta->nkids == 2 && na == 2 &&
        (name_is(callee->tok, "put") || name_is(callee->tok, "set"))) {
      want[0] = ta->kids[0];
      want[1] = ta->kids[1];
    }
    for (int j = 0; j < 2 && j < na; j++) {
      if (!want[j]) continue;
      snprintf(what, sizeof what, "%s of this `%.*s`",
               ct->tok.len == 3 ? (j ? "a value" : "a key") : "an element",
               ct->tok.len, ct->tok.start);
      check_const_range(c, want[j], arg_value(args[j]));
      check_value_type(c, want[j], arg_value(args[j]), what);
    }
  }
  if (!decl) return;
  np = bindable_params(decl, with_self, params, MAX_CALL_PARAMS);
  if (np < 0 || np != na) return; /* an arity error was reported already */
  for (int j = 0; j < na; j++)
    if (args[j]->flags & F_NAMED) return; /* unbound: reported by check_call_args */

  Node *gens = find_kid_kind(decl, ND_GENERICS);
  /* a method of a generic struct, called on a value whose type arguments are
   * known: its type variables read through them */
  Node *owner = method_owner(c, decl);
  Node *ogens = owner ? find_kid_kind(owner, ND_GENERICS) : NULL;
  Node *otargs = NULL;
  if (ogens && recv) {
    Node *rt = recv_tnode(c, recv);
    if (rt && rt->kind == ND_TYPE_NAME && tok_eq(rt->tok, owner->tok))
      otargs = find_kid_kind(rt, ND_TYPE_ARGS);
  }
  TBind ob[8];
  int nob = owner_binds(c, ogens, otargs, ob, 8);
  /* type arguments written on the call (`id<i32>(x)`) are its binding, so
   * each argument has its parameter's type with them in place: `id<i32>(big)`
   * passed an i64 to an i32 silently once such a call ran (F7) */
  Node *eta = gens && callee->kind == ND_GENERIC ? find_kid_kind(callee, ND_TYPE_ARGS) : NULL;
  TBind eb[8];
  int neb = 0;
  if (eta) {
    int ng = 0;
    for (int g = 0; g < gens->nkids; g++) ng += gens->kids[g]->kind == ND_GENERIC_PARAM;
    if (eta->nkids != ng) {
      ERR(c, SEMA_E_ARITY, callee->tok, "`%.*s` takes %d type argument%s, but this call writes %d",
          callee->tok.len, callee->tok.start, ng, ng == 1 ? "" : "s", eta->nkids);
      return;
    }
    neb = call_tvar_binds(c, n, decl, gens, eb, 8);
  }
  for (int j = 0; j < np; j++) {
    if (args[j]->flags & F_DEFAULTED) continue;
    Node *tn = decl_type_node(params[j]);
    if (gens && mentions_tvar(tn, gens, 0)) {
      if (!neb) continue; /* check_generic_args */
      tn = subst_result(c, tn, gens, eb, neb);
      if (!tn) continue;
      check_const_range(c, tn, arg_value(args[j]));
    }
    tn = subst_tvars(tn, ogens, otargs);
    if (!tn) continue;
    snprintf(what, sizeof what, "parameter `%.*s` of `%.*s`", params[j]->tok.len,
             params[j]->tok.start, decl->tok.len, decl->tok.start);
    check_value_type(c, tn, arg_value(args[j]), what);
  }
  /* the method's body as monomorphization will give it for this receiver:
   * `Box<i64>`'s `get(self) -> i32 { return self.v }` truncated */
  if (gens && neb) check_instantiation(c, decl, eb, neb, callee->tok);
  else if (gens) check_generic_args(c, decl, gens, params, args, np, callee->tok, ob, nob);
  else if (nob) check_instantiation(c, decl, ob, nob, callee->tok);
}

/* ------------------------------------------------------------------ */
/* Walk                                                                */
/* ------------------------------------------------------------------ */

static void check(Ctx *c, Node *n);
static void check_func(Ctx *c, Node *fn);
static void check_item_inner(Ctx *c, Node *item);

static void check_kids(Ctx *c, Node *n) {
  for (int i = 0; i < n->nkids; i++) check(c, n->kids[i]);
}

/* define each parameter in a PARAMS node, and check any default exprs */
static void define_params(Ctx *c, Node *params) {
  for (int j = 0; j < params->nkids; j++) {
    Node *p = params->kids[j];
    define_full(c, p->tok, F_LET | S_PARAM, SEMA_E_DUP_PARAM,
                type_of_typenode(decl_type_node(p)), decl_type_node(p));
    for (int q = 0; q < p->nkids; q++) {
      check(c, p->kids[q]); /* default expr */
      /* `func f(x: u8 = 300)`: a default is a value of the parameter's type */
      if (!is_type_kind(p->kids[q]->kind))
        check_const_range(c, decl_type_node(p), p->kids[q]);
    }
  }
}

/* ------------------------------------------------------------------ */
/* switch exhaustiveness                                               */
/* ------------------------------------------------------------------ */

/* the variant a pattern names — `red`, `.red`, `Color.red`, `circle(r)` or
 * `Shape.circle(r)` — with its qualifier (`Color`, or empty when bare).
 * Returns 0 for patterns of any other shape (literals, ranges, …). */
static int pattern_variant(Node *pat, Token *variant, Token *qual) {
  Node *p = pat->kind == ND_CALL ? pat->kids[0] : pat;
  if (p->kind == ND_IDENT) {
    *variant = p->tok;
    *qual = (Token){0};
    return 1;
  }
  if (p->kind == ND_MEMBER && p->nkids > 0 && p->kids[0]->kind == ND_IDENT) {
    *variant = p->tok;
    *qual = p->kids[0]->tok;
    return 1;
  }
  return 0;
}

/* the type of a switch subject, without reporting anything: the subject's own
 * expression is checked by the normal walk, this only needs a type */
static Type subject_type(Ctx *c, Node *subj) {
  if (subj->kind == ND_SELF)
    return c->self_type.len ? (Type){T_NAMED, 0, c->self_type} : t_of(T_UNKNOWN);
  if (subj->kind == ND_MEMBER && subj->nkids > 0 && subj->kids[0]->kind == ND_SELF) {
    StructSig *s = c->self_type.len ? struct_lookup(c, c->self_type) : NULL;
    if (s)
      for (int f = 0; f < s->nfields; f++)
        if (tok_eq(s->fields[f].name, subj->tok)) return s->fields[f].type;
    return t_of(T_UNKNOWN);
  }
  Diagnostics quiet;
  diag_init(&quiet, c->d->path);
  Diagnostics *saved = c->d;
  c->d = &quiet;
  Type t = infer(c, subj);
  c->d = saved;
  diag_free(&quiet);
  return t;
}

/* does some arm pattern of `sw` name variant `v`? */
static int switch_covers(Node *sw, Token v) {
  for (int i = 1; i < sw->nkids; i++) {
    Node *arm = sw->kids[i];
    if (arm->kind != ND_ARM || (arm->flags & F_ELSE)) continue;
    for (int p = 0; p + 1 < arm->nkids; p++) {
      Token name, qual;
      if (pattern_variant(arm->kids[p], &name, &qual) && tok_eq(name, v)) return 1;
    }
  }
  return 0;
}

/* list the variants of `e` no arm covers into buf ("`a`, `b`"); returns the count */
static int missing_variants(Node *sw, EnumSig *e, char *buf, size_t cap) {
  int n = 0, listed = 0;
  size_t used = 0;
  buf[0] = '\0';
  for (int i = 0; i < e->decl->nkids; i++) {
    Node *v = e->decl->kids[i];
    if (v->kind != ND_VARIANT || switch_covers(sw, v->tok)) continue;
    /* keep room for the " and N more" tail */
    if (listed == n && used + (size_t)v->tok.len + 20 < cap) {
      used += (size_t)snprintf(buf + used, cap - used, "%s`%.*s`", n ? ", " : "",
                               v->tok.len, v->tok.start);
      listed++;
    }
    n++;
  }
  if (listed < n) snprintf(buf + used, cap - used, " and %d more", n - listed);
  return n;
}

/* A switch over an enum (plain or tagged union) must cover every variant or
 * have an `else` arm. A switch *expression* must always produce a value, so
 * over anything that is not an enum it needs an `else` too (a `bool` subject
 * is exhaustive with both `true` and `false`). The subject's type comes from
 * inference when it is known; otherwise from the arms: a qualified pattern
 * (`Color.red`) names the enum, and bare patterns (`red`, `circle(r)`) are
 * resolved against every enum that declares all of them. Returns 1 when some
 * arm is certain to match — the missing-return check (F34) needs to know. */
static int check_switch_exhaustive(Ctx *c, Node *sw, int is_expr) {
  enum { SK_UNKNOWN, SK_ENUM, SK_BOOL, SK_OTHER } kind = SK_UNKNOWN;
  int has_else = 0, npats = 0;
  for (int i = 1; i < sw->nkids; i++) {
    Node *arm = sw->kids[i];
    if (arm->kind != ND_ARM) continue;
    if (arm->flags & F_ELSE) has_else = 1;
    else npats += arm->nkids - 1;
  }
  if (has_else) return 1;

  EnumSig *cands[128];
  int ncand = 0;
  Type t = subject_type(c, sw->kids[0]);
  EnumSig *known = t.kind == T_NAMED ? enum_lookup(c, t.name) : NULL;
  if (known) {
    cands[ncand++] = known;
    kind = SK_ENUM;
  } else if (t.kind == T_BOOL) {
    kind = SK_BOOL;
  } else if (t.kind == T_INT || t.kind == T_FLOAT || t.kind == T_STRING ||
             t.kind == T_OPT || (t.kind == T_NAMED && struct_lookup(c, t.name))) {
    kind = SK_OTHER;
  } else {
    /* unknown subject type: let the patterns say what it is */
    Token qual_enum = {0};
    int all_bare = 1, all_bool = npats > 0, not_enum = npats == 0;
    for (int i = 1; i < sw->nkids; i++) {
      Node *arm = sw->kids[i];
      if (arm->kind != ND_ARM) continue;
      for (int p = 0; p + 1 < arm->nkids; p++) {
        Node *pat = arm->kids[p];
        Token name, qual;
        if (pat->kind != ND_BOOL) all_bool = 0;
        if (!pattern_variant(pat, &name, &qual)) { not_enum = 1; continue; } /* a literal, range, … */
        if (!qual.len) continue;
        all_bare = 0;
        if (name_is(qual, "error")) { not_enum = 1; continue; } /* an error value */
        if (!enum_lookup(c, qual)) continue; /* qualified by something sema can't see */
        if (qual_enum.len && !tok_eq(qual_enum, qual)) return 0; /* two enums: unclear */
        qual_enum = qual;
      }
    }
    if (qual_enum.len) {
      cands[ncand++] = enum_lookup(c, qual_enum);
      kind = SK_ENUM;
    } else if (all_bool) {
      kind = SK_BOOL;
    } else if (not_enum) {
      kind = SK_OTHER;
    } else if (all_bare) {
      for (int e = 0; e < c->t->nenums && ncand < 128; e++) {
        int all_in = 1;
        for (int i = 1; i < sw->nkids && all_in; i++) {
          Node *arm = sw->kids[i];
          if (arm->kind != ND_ARM) continue;
          for (int p = 0; p + 1 < arm->nkids && all_in; p++) {
            Token name, qual;
            pattern_variant(arm->kids[p], &name, &qual);
            if (!enum_has_variant(&c->t->enums[e], name)) all_in = 0;
          }
        }
        if (all_in) cands[ncand++] = &c->t->enums[e];
      }
      /* bare names no declared enum has all of: constants, or an enum sema
       * can't see — leave it to the backend's no-match trap */
      kind = ncand ? SK_ENUM : SK_UNKNOWN;
    }
  }

  switch (kind) {
    case SK_ENUM: {
      char first[140];
      int nmissing = 0;
      for (int i = 0; i < ncand; i++) {
        char buf[140];
        int m = missing_variants(sw, cands[i], buf, sizeof buf);
        if (m == 0) return 1; /* exhaustive for this enum */
        if (i == 0) { nmissing = m; memcpy(first, buf, sizeof first); }
      }
      ERR(c, SEMA_E_NONEXHAUSTIVE, sw->tok,
          "`switch` on `%.*s` is not exhaustive: missing %s (add %s or an `else` arm)",
          cands[0]->name.len, cands[0]->name.start, first,
          nmissing == 1 ? "an arm for it" : "arms for them");
      return 0;
    }
    case SK_BOOL: {
      Token tt = {.start = "true", .len = 4}, ff = {.start = "false", .len = 5};
      int has_t = 0, has_f = 0;
      for (int i = 1; i < sw->nkids; i++) {
        Node *arm = sw->kids[i];
        if (arm->kind != ND_ARM) continue;
        for (int p = 0; p + 1 < arm->nkids; p++) {
          if (arm->kids[p]->kind != ND_BOOL) continue;
          if (tok_eq(arm->kids[p]->tok, tt)) has_t = 1;
          if (tok_eq(arm->kids[p]->tok, ff)) has_f = 1;
        }
      }
      if (has_t && has_f) return 1;
      if (!is_expr) return 0;
      ERR(c, SEMA_E_NONEXHAUSTIVE, sw->tok,
          "`switch` expression on a `bool` is not exhaustive: missing %s (add %s or an `else` arm)",
          !has_t && !has_f ? "`true`, `false`" : has_t ? "`false`" : "`true`",
          !has_t && !has_f ? "arms for them" : "an arm for it");
      return 0;
    }
    case SK_OTHER:
      if (!is_expr) return 0;
      ERR(c, SEMA_E_NONEXHAUSTIVE, sw->tok,
          "`switch` expression needs an `else` arm: its subject is not an enum, "
          "so when no arm matches there is no value to produce");
      return 0;
    default:
      return 0;
  }
}

/* a switch: its exhaustiveness, then its subject, patterns and arm bodies.
 * `is_expr` is 0 for a switch in statement position (a block's direct child). */
/* `switch x { 300 => … }` where `x: u8`: an arm that can never match is a
 * silent wrong answer, so its constant has to fit the subject's type */
static void check_switch_arm_ranges(Ctx *c, Node *sw) {
  if (!sw->nkids) return;
  Type t = subject_type(c, sw->kids[0]);
  if (t.kind == T_FLOAT && !t.untyped && t.name.len) {
    /* `switch f { 0.1 => … }` over an `f32`: the pattern is `f32(0.1)` */
    for (int i = 1; i < sw->nkids; i++) {
      Node *arm = sw->kids[i];
      if (arm->kind != ND_ARM || (arm->flags & F_ELSE)) continue;
      for (int p = 0; p + 1 < arm->nkids; p++) {
        Node *pat = arm->kids[p];
        int nv = pat->kind == ND_RANGE ? pat->nkids : 1;
        for (int k = 0; k < nv; k++) {
          Node *v = pat->kind == ND_RANGE ? pat->kids[k] : pat;
          if (quiet_type(c, v).untyped && !float_fits(c, v, t.name, ""))
            f32_operand(c, v, t.name);
        }
      }
    }
    return;
  }
  if (t.kind != T_INT || t.untyped || !t.name.len) return;
  for (int i = 1; i < sw->nkids; i++) {
    Node *arm = sw->kids[i];
    if (arm->kind != ND_ARM || (arm->flags & F_ELSE)) continue;
    for (int p = 0; p + 1 < arm->nkids; p++) {
      Node *pat = arm->kids[p];
      if (pat->kind == ND_RANGE)
        /* `0..<256` covers all of `u8`: an exclusive end may be one past it */
        for (int k = 0; k < pat->nkids; k++)
          check_int_fits_slack(c, pat->kids[k], t.name,
                               k == 1 && pat->tok.kind == TOK_RANGE_HALF);
      else
        check_int_const_fits(c, pat, t.name);
    }
  }
}

/* An arm matches when its pattern equals the subject, so the two have one
 * type: `switch n { Color.blue => … }` over an `i64` matched `n == 2`, and
 * `switch c { 2 => … }` over a `Color` its backing integer (F41). */
static void check_switch_arm_types(Ctx *c, Node *sw) {
  if (!sw->nkids) return;
  Type t = subject_type(c, sw->kids[0]);
  if (!enum_of_type(c, t) && !t_numeric(t)) return;
  for (int i = 1; i < sw->nkids; i++) {
    Node *arm = sw->kids[i];
    if (arm->kind != ND_ARM || (arm->flags & F_ELSE)) continue;
    for (int p = 0; p + 1 < arm->nkids; p++) {
      Node *pat = arm->kids[p];
      Node *v = pat->kind == ND_RANGE && pat->nkids ? pat->kids[0] : pat;
      Type pt = quiet_type(c, v);
      if (!enum_of_type(c, t) && !enum_of_type(c, pt)) continue;
      if (enum_of_type(c, t) && enum_of_type(c, pt) && same_name(t, pt)) continue;
      if (!enum_of_type(c, pt) && !t_numeric(pt)) continue;
      char want[80], got[80];
      type_text(t, want, sizeof want);
      type_text(pt, got, sizeof got);
      ERR(c, SEMA_E_NUM_MIX, first_tok(pat),
          "this pattern is %s, but the `switch` is over %s (an enum value is not "
          "a number, §9)",
          got, want);
    }
  }
}

static void check_switch(Ctx *c, Node *sw, int is_expr) {
  check_switch_exhaustive(c, sw, is_expr);
  check_switch_arm_ranges(c, sw);
  check_switch_arm_types(c, sw);
  for (int i = 0; i < sw->nkids; i++) {
    Node *arm = sw->kids[i];
    if (i == 0 || arm->kind != ND_ARM) {
      check(c, arm);
      continue;
    }
    /* each arm in a scope of its own, with the names its patterns bind */
    Scope s;
    scope_init(&s, c->scope);
    Scope *saved = c->scope;
    c->scope = &s;
    define_arm_payloads(c, sw, arm);
    check(c, arm);
    c->scope = saved;
    scope_free(&s);
  }
}

/* a node in statement position: a `switch` there produces no value */
static void check_stmt(Ctx *c, Node *n) {
  if (n && n->kind == ND_SWITCH) check_switch(c, n, 0);
  else check(c, n);
}

/* ------------------------------------------------------------------ */
/* Struct literals and field defaults (F26)                            */
/* ------------------------------------------------------------------ */

static int is_type_kind(NodeKind k) {
  return k == ND_TYPE_NAME || k == ND_TYPE_OPTIONAL || k == ND_TYPE_PTR ||
         k == ND_TYPE_MANYPTR || k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY ||
         k == ND_TYPE_FUNC || k == ND_TYPE_MEMBER;
}

/* the value child of a field (`name: T = expr`) or a vardecl, or NULL */
static Node *value_kid(Node *n) {
  for (int i = 0; i < n->nkids; i++)
    if (!is_type_kind(n->kids[i]->kind) && n->kids[i]->kind != ND_ATTR) return n->kids[i];
  return NULL;
}

/* the top-level declaration of `kind` named `name`, or NULL */
static Node *top_decl(Ctx *c, NodeKind kind, Token name) {
  Node *root = c->t->root;
  if (!root) return NULL;
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == kind && tok_eq(root->kids[i]->tok, name))
      return root->kids[i];
  return NULL;
}

/* May `n` be a field default? A default is copied into every literal that
 * omits the field, so it must mean the same thing wherever it lands: a
 * literal, an operator over constants, a numeric conversion `T(const)`, an
 * enum case, a top-level `const`, or an array/struct literal (or an empty
 * `List<T>{}` / `Map<K, V>{}`) built from those. No locals, calls or `self`. */
static int is_const_expr(Ctx *c, Node *n, int depth) {
  if (!n || depth > 16) return 0;
  switch (n->kind) {
    case ND_INT: case ND_FLOAT: case ND_STRING: case ND_RAWSTRING:
    case ND_CHAR: case ND_BOOL: case ND_NULLLIT:
      return 1;
    case ND_UNARY:
      return n->nkids == 1 &&
             (n->tok.kind == TOK_MINUS || n->tok.kind == TOK_BANG ||
              n->tok.kind == TOK_TILDE) &&
             is_const_expr(c, n->kids[0], depth + 1);
    case ND_BINARY:
      return n->nkids == 2 && is_const_expr(c, n->kids[0], depth + 1) &&
             is_const_expr(c, n->kids[1], depth + 1);
    case ND_IDENT: {
      Node *d = top_decl(c, ND_VARDECL, n->tok);
      return d && (d->flags & F_CONST) && is_const_expr(c, value_kid(d), depth + 1);
    }
    case ND_MEMBER: { /* `Enum.case` (a case without a payload) */
      if (n->nkids != 1 || n->kids[0]->kind != ND_IDENT) return 0;
      Node *e = top_decl(c, ND_ENUM, n->kids[0]->tok);
      if (!e) return 0;
      for (int i = 0; i < e->nkids; i++) {
        Node *v = e->kids[i];
        if (v->kind != ND_VARIANT || !tok_eq(v->tok, n->tok)) continue;
        for (int j = 0; j < v->nkids; j++)
          if (is_type_kind(v->kids[j]->kind)) return 0; /* payload case */
        return 1;
      }
      return 0;
    }
    case ND_CALL: { /* numeric conversion of a constant: `f32(1)` */
      Node *callee = n->kids[0];
      if (n->nkids != 2 || callee->kind != ND_IDENT || n->kids[1]->kind != ND_ARG ||
          (!is_int_name(callee->tok) && !is_float_name(callee->tok)))
        return 0;
      return is_const_expr(c, arg_value(n->kids[1]), depth + 1);
    }
    case ND_ARRAYLIT:
      for (int i = 0; i < n->nkids; i++)
        if (!is_const_expr(c, n->kids[i], depth + 1)) return 0;
      return 1;
    case ND_STRUCTLIT: {
      Node *head = n->kids[0];
      if (head->kind == ND_GENERIC &&
          (name_is(head->tok, "List") || name_is(head->tok, "Map")))
        return n->nkids == 1; /* a fresh, empty collection */
      if (head->kind != ND_IDENT || !top_decl(c, ND_STRUCT, head->tok)) return 0;
      for (int i = 1; i < n->nkids; i++) {
        Node *f = n->kids[i];
        if (!is_const_expr(c, f->kind == ND_FIELDINIT ? f->kids[0] : f, depth + 1))
          return 0;
      }
      return 1;
    }
    default:
      return 0;
  }
}

/* the word for a top-level declaration, used in the visibility message */
static const char *decl_word(Ctx *c, Token name) {
  Node *root = c->t->root;
  if (root)
    for (int i = 0; i < root->nkids; i++) {
      Node *d = root->kids[i];
      if (!tok_eq(d->tok, name)) continue;
      switch (d->kind) {
        case ND_FUNC: return "function";
        case ND_STRUCT: return "struct";
        case ND_ENUM: return "enum";
        case ND_UNION: return "union";
        case ND_PROTOCOL: return "protocol";
        case ND_ERRORSET: return "error set";
        case ND_VARDECL: return (d->flags & F_CONST) ? "const" : "binding";
        default: break;
      }
    }
  return "declaration";
}

/* A name that resolves to another module's non-`pub` top-level declaration. */
static void check_name_visible(Ctx *c, Token at) {
  Sym *s = scope_lookup(c->scope, at);
  if (!s || !s->file) return; /* a local, a parameter, or not resolvable */
  if (!hidden(c, s->file, s->flags)) return;
  err_private(c, SEMA_E_PRIVATE, at, at, s->file, decl_word(c, at));
}

/* Type annotations: `let x: Secret` reaches for a name just like an
 * expression does, and generic arguments (`List<Secret>`) do too. */
static void check_type_visible(Ctx *c, Node *t, int depth) {
  if (!t || depth > 16) return;
  if (t->kind == ND_TYPE_NAME) check_name_visible(c, t->tok);
  for (int i = 0; i < t->nkids; i++)
    if (is_type_kind(t->kids[i]->kind) || t->kids[i]->kind == ND_TYPE_ARGS)
      check_type_visible(c, t->kids[i], depth + 1);
}

/* `recv.name`: a field or method of a struct declared in another module has to
 * be `pub` too — otherwise the API boundary would only be skin deep. */
static void check_member_visible(Ctx *c, Node *n) {
  if (!n->nkids) return;
  StructSig *st = struct_of_expr(c, n->kids[0]);
  if (!st) return;
  for (int f = 0; f < st->nfields; f++)
    if (tok_eq(st->fields[f].name, n->tok)) {
      if (hidden(c, st->fields[f].file, st->fields[f].flags))
        err_private_member(c, n->tok, st->name, n->tok, st->fields[f].file,
                           "field");
      return;
    }
  for (int m = 0; m < st->nmethods; m++)
    if (tok_eq(st->methods[m].name, n->tok)) {
      if (hidden(c, st->methods[m].file, st->methods[m].flags))
        err_private_member(c, n->tok, st->name, n->tok, st->methods[m].file,
                           "method");
      return;
    }
}

/* What a `Context` holds (§12: `alloc`, `fs`, `net`, `clock`, `rand`, `io`),
 * and what the backends give it besides: the program's arguments and the
 * channel that says it was cancelled. */
static int is_ctx_member(Token name) {
  static const char *const m[] = {"io", "fs", "net", "clock", "rand", "alloc", "args", "cancel"};
  for (size_t i = 0; i < sizeof m / sizeof m[0]; i++)
    if (name_is(name, m[i])) return 1;
  return 0;
}

/* `ctx.x` on the built-in `Context` (one the program does not declare itself):
 * `x` has to be one of its members. `ctx.bogus` passed, C printed `(null)`
 * for it, and `ctx.bogus.println("hi")` printed `hi` in both backends. */
static void check_ctx_member(Ctx *c, Node *n) {
  if (!n->nkids || is_ctx_member(n->tok)) return;
  Type t = quiet_type(c, n->kids[0]);
  if (t.kind != T_NAMED || !name_is(t.name, "Context") || nominal_decl(c, t.name) ||
      struct_lookup(c, t.name))
    return;
  ERR(c, SEMA_E_CTX_MEMBER, n->tok,
      "`Context` has no member `%.*s` (§12: it holds `io`, `fs`, `net`, `clock`, `rand`, "
      "`alloc`, `args` and `cancel`)",
      n->tok.len, n->tok.start);
}

/* Does struct `name` declare a field or a method `m`, in its declaration or in
 * an `extend` block? (Read from the declarations: a signature keeps 48 fields.) */
static int struct_has_member(Ctx *c, Token name, Token m) {
  Node *root = c->t->root;
  for (int i = 0; root && i < root->nkids; i++) {
    Node *d = root->kids[i];
    if ((d->kind != ND_STRUCT && d->kind != ND_EXTEND) || !tok_eq(d->tok, name)) continue;
    for (int j = 0; j < d->nkids; j++)
      if ((d->kids[j]->kind == ND_FIELD || d->kids[j]->kind == ND_FUNC) &&
          tok_eq(d->kids[j]->tok, m))
        return 1;
  }
  return 0;
}

/* `p.zz` where `p` is a value of a declared struct (or a pointer to one): `zz`
 * has to be one of its fields or methods. It reached clang as an unknown
 * field, and natively an E9001. */
static void check_struct_member(Ctx *c, Node *n) {
  if (!n->nkids) return;
  StructSig *st = struct_of_expr(c, n->kids[0]);
  if (!st || !top_decl(c, ND_STRUCT, st->name) || struct_has_member(c, st->name, n->tok))
    return;
  ERR(c, SEMA_E_NO_FIELD, n->tok, "struct `%.*s` has no field or method `%.*s`",
      st->name.len, st->name.start, n->tok.len, n->tok.start);
}

/* the leftmost token of an expression (a call's callee, a binary's lhs) */
static Token first_tok(Node *n) {
  while ((n->kind == ND_CALL || n->kind == ND_BINARY || n->kind == ND_MEMBER ||
          n->kind == ND_OPTMEMBER || n->kind == ND_INDEX || n->kind == ND_ORELSE ||
          n->kind == ND_CATCH || n->kind == ND_STRUCTLIT) &&
         n->nkids > 0)
    n = n->kids[0];
  return n->tok;
}

/* `field: T = default` inside `struct st`: constant, and of the field's type */
static void check_field_default(Ctx *c, Node *st, Node *field) {
  Node *def = value_kid(field);
  if (!def) return;
  if (!is_const_expr(c, def, 0)) {
    ERR(c, SEMA_E_FIELD_DEFAULT, first_tok(def),
        "the default value of field `%.*s` must be a constant expression "
        "(literals, operators over them, enum cases, top-level `const`s)",
        field->tok.len, field->tok.start);
    return;
  }
  for (int i = 0; i < st->nkids; i++)
    if (st->kids[i]->kind == ND_GENERICS) return; /* field types name type vars */
  if (!assignable(type_of_typenode(decl_type_node(field)), infer(c, def)))
    ERR(c, SEMA_E_ASSIGN_TYPE, first_tok(def),
        "the default value of field `%.*s` does not have the field's type",
        field->tok.len, field->tok.start);
  check_const_range(c, decl_type_node(field), def); /* `n: i8 = 200` */
}

/* Does type node `t` mention one of the type variables declared by `gens` (an
 * ND_GENERICS)? `T`, `[]T`, `List<T>`, `*T` all do. */
static int mentions_tvar(Node *t, Node *gens, int depth) {
  if (!t || !gens || depth > 16) return 0;
  if (t->kind == ND_TYPE_NAME)
    for (int i = 0; i < gens->nkids; i++)
      if (gens->kids[i]->kind == ND_GENERIC_PARAM && tok_eq(gens->kids[i]->tok, t->tok))
        return 1;
  for (int i = 0; i < t->nkids; i++)
    if (mentions_tvar(t->kids[i], gens, depth + 1)) return 1;
  return 0;
}

static Node *find_kid_kind(Node *n, NodeKind k) {
  if (!n) return NULL;
  for (int i = 0; i < n->nkids; i++)
    if (n->kids[i]->kind == k) return n->kids[i];
  return NULL;
}

/* two type nodes spell the same type (`List<i64>` and `List<i64>`) */
static int same_type_node(Node *a, Node *b, int depth) {
  if (!a || !b) return a == b;
  if (depth > 16 || a->kind != b->kind || a->nkids != b->nkids) return 0;
  if (a->kind == ND_TYPE_NAME && !tok_eq(a->tok, b->tok)) return 0;
  for (int i = 0; i < a->nkids; i++)
    if (!same_type_node(a->kids[i], b->kids[i], depth + 1)) return 0;
  return 1;
}

/* The declared struct or enum — or the `List`/`Map` — a constant default is a
 * value of: `Point{ … }`, `Color.red`, `List<i64>{}`, or a top-level const
 * bound to one. `*targs` gets the literal's type arguments, if any. A zero
 * token when the default is a plain literal (a number, string, bool, null). */
static Token default_nominal(Ctx *c, Node *n, Node **targs, int depth) {
  Token none = {0};
  *targs = NULL;
  if (!n || depth > 16) return none;
  if (n->kind == ND_STRUCTLIT && n->nkids) {
    Node *h = n->kids[0];
    if (h->kind == ND_GENERIC) *targs = find_kid_kind(h, ND_TYPE_ARGS);
    return (h->kind == ND_IDENT || h->kind == ND_GENERIC) ? h->tok : none;
  }
  if (n->kind == ND_MEMBER && n->nkids == 1 && n->kids[0]->kind == ND_IDENT &&
      enum_lookup(c, n->kids[0]->tok))
    return n->kids[0]->tok;
  if (n->kind == ND_IDENT) {
    Node *d = top_decl(c, ND_VARDECL, n->tok);
    if (!d || !(d->flags & F_CONST)) return none;
    Node *t = decl_type_node(d);
    if (t && t->kind == ND_TYPE_NAME) {
      if (!struct_lookup(c, t->tok) && !enum_lookup(c, t->tok)) return none;
      *targs = find_kid_kind(t, ND_TYPE_ARGS);
      return t->tok;
    }
    return default_nominal(c, value_kid(d), targs, depth + 1);
  }
  return none;
}

/* the type of a constant expression; a top-level const is followed to its
 * declared type, or to its value (read from the declaration, so the answer
 * does not depend on the order top-level bindings are typed in) */
static Type const_type(Ctx *c, Node *n, int depth) {
  if (n && n->kind == ND_IDENT && depth < 16) {
    Node *d = top_decl(c, ND_VARDECL, n->tok);
    if (d && (d->flags & F_CONST)) {
      Node *t = decl_type_node(d);
      return t ? type_of_typenode(t) : const_type(c, value_kid(d), depth + 1);
    }
  }
  return quiet_type(c, n);
}

/* `p: T = default` in a parameter list (§7). The default is *copied into every
 * call* that omits the argument, so — exactly as for a field default — it has
 * to mean the same thing wherever it lands: a constant expression, of the
 * parameter's type. A parameter typed by a type variable (`x: T`, `xs: []T`)
 * cannot have one: a default has a single type, and `T` stands for many — it
 * would decide `T` at a call that never mentions it. (`fn` is the function;
 * `owner` is the struct a method belongs to, whose type variables count too.)
 * The range of an integer default (`n: u8 = 300`) is checked by define_params. */
static void check_param_default(Ctx *c, Node *fn, Node *owner, Node *param) {
  Node *def = value_kid(param);
  if (!def) return;
  if (!is_const_expr(c, def, 0)) {
    ERR(c, SEMA_E_PARAM_DEFAULT, first_tok(def),
        "the default value of parameter `%.*s` must be a constant expression "
        "(literals, operators over them, enum cases, struct literals of "
        "those, top-level `const`s)",
        param->tok.len, param->tok.start);
    return;
  }
  Node *tn = decl_type_node(param);
  Node *gens[2] = {find_kid_kind(fn, ND_GENERICS), find_kid_kind(owner, ND_GENERICS)};
  for (int g = 0; g < 2; g++)
    if (mentions_tvar(tn, gens[g], 0)) {
      ERR(c, SEMA_E_PARAM_DEFAULT, first_tok(def),
          "parameter `%.*s` cannot have a default: its type names a type "
          "variable, and a default has just one type",
          param->tok.len, param->tok.start);
      return;
    }
  if (!tn) return;
  /* a struct, enum, List or Map parameter takes a default of exactly that
   * type (or `null`, when it is optional): `assignable` alone would let any
   * named type through, and an enum case where an i64 is wanted */
  Node *tt = (tn->kind == ND_TYPE_OPTIONAL && tn->nkids) ? tn->kids[0] : tn;
  Node *dargs = NULL;
  Token nom = default_nominal(c, def, &dargs, 0);
  int bad;
  if (tt->kind == ND_TYPE_NAME &&
      (struct_lookup(c, tt->tok) || enum_lookup(c, tt->tok) ||
       name_is(tt->tok, "List") || name_is(tt->tok, "Map"))) {
    if (def->kind == ND_NULLLIT)
      bad = tn->kind != ND_TYPE_OPTIONAL;
    else
      bad = !nom.len || !tok_eq(nom, tt->tok) ||
            !same_type_node(dargs, find_kid_kind(tt, ND_TYPE_ARGS), 0);
  } else if (nom.len) {
    bad = 1;
  } else if (tt->kind == ND_TYPE_NAME && is_int_name(tt->tok) && is_float_const(c, def, 0)) {
    bad = 0; /* `n: i64 = 2.5` is E0045, reported by define_params */
  } else {
    bad = !assignable(type_of_typenode(tn), const_type(c, def, 0));
  }
  if (bad)
    ERR(c, SEMA_E_ASSIGN_TYPE, first_tok(def),
        "the default value of parameter `%.*s` does not have the parameter's type",
        param->tok.len, param->tok.start);
}

/* `S{ b: m }` where `b: u8` and `m: i64` (F29). In a generic struct's literal,
 * `Box<i32>{ v: n }`, a field typed by a type variable reads through the
 * literal's type arguments. */
static void check_field_type(Ctx *c, Node *st, Node *head, Node *field, Node *val) {
  Node *gens = find_kid_kind(st, ND_GENERICS);
  Node *targs = head->kind == ND_GENERIC ? find_kid_kind(head, ND_TYPE_ARGS) : NULL;
  Node *tn = subst_tvars(decl_type_node(field), gens, targs);
  if (!tn) return;
  char what[160];
  snprintf(what, sizeof what, "field `%.*s` of `%.*s`", field->tok.len,
           field->tok.start, st->tok.len, st->tok.start);
  check_value_type(c, tn, val, what);
}

/* The field that zero-initializing a value of type `tn` here would fill
 * though this module may not name it: a non-`pub` field of another module's
 * struct, with no default of its own, reached through fields and array
 * elements (`owner` gets its struct). NULL when there is none. */
static Node *zero_private_field(Ctx *c, Node *tn, Node **owner, int depth) {
  if (!tn || depth > 8) return NULL;
  if (tn->kind == ND_TYPE_ARRAY) return zero_private_field(c, elem_tnode(c, tn), owner, depth + 1);
  if (tn->kind != ND_TYPE_NAME || is_tvar_tnode(c, tn)) return NULL;
  Node *st = top_decl(c, ND_STRUCT, tn->tok);
  for (int i = 0; st && i < st->nkids; i++) {
    Node *f = st->kids[i];
    if (f->kind != ND_FIELD || value_kid(f)) continue; /* a default decides it */
    if (hidden(c, f->file, f->flags)) {
      *owner = st;
      return f;
    }
    Node *in = zero_private_field(c, decl_type_node(f), owner, depth + 1);
    if (in) return in;
  }
  return NULL;
}

/* §17: outside its module a refinement type is built only by its own
 * constructor, so a value of it may not be zero-filled either: `var z:
 * NonZero` and `NonZero{}` made the zero that `NonZero.from` refuses. `what`
 * is the value that would be, for the message. 1 when reported. */
static int check_zero_private(Ctx *c, Token at, Node *tn, const char *what) {
  Node *owner = NULL, *f = zero_private_field(c, tn, &owner, 0);
  if (!f) return 0;
  ERR(c, SEMA_E_PRIVATE_MEMBER, at,
      "`%.*s.%.*s` is private to module `%s`, so %s cannot be zero-filled here: build "
      "it with its module's own functions (§14, §17)",
      owner->tok.len, owner->tok.start, f->tok.len, f->tok.start, f->file ? f->file : "?",
      what);
  return 1;
}

/* `Type{ … }` of a declared struct: every named field exists and is set at
 * most once; positional values come first and do not outnumber the fields.
 * (Omitted fields take their default, or zero — see fill_field_defaults.) */
static void check_structlit_fields(Ctx *c, Node *n, Node *st, Node **fields, char *set,
                                   int nf);
static void check_structlit(Ctx *c, Node *n) {
  Node *head = n->kids[0];
  if (head->kind != ND_IDENT && head->kind != ND_GENERIC && head->kind != ND_MEMBER)
    return;
  Node *st = top_decl(c, ND_STRUCT, head->tok);
  if (!st) return; /* collections, capabilities, unions, … */
  /* sized to the struct: a cap of 256 fields once skipped every check of a
   * larger struct's literal */
  Node **fields = malloc(sizeof *fields * (size_t)(st->nkids + 1));
  char *set = calloc((size_t)st->nkids + 1, 1);
  int nf = 0;
  for (int i = 0; i < st->nkids; i++)
    if (st->kids[i]->kind == ND_FIELD) fields[nf++] = st->kids[i];
  check_structlit_fields(c, n, st, fields, set, nf);
  free(fields);
  free(set);
}
static void check_structlit_fields(Ctx *c, Node *n, Node *st, Node **fields, char *set,
                                   int nf) {
  Node *head = n->kids[0];
  int pos = 0, named = 0;
  Token tn = head->tok;
  for (int i = 1; i < n->nkids; i++) {
    Node *f = n->kids[i];
    if (f->kind != ND_FIELDINIT) {
      if (named)
        ERR(c, SEMA_E_FIELD_ORDER, f->tok,
            "a positional value cannot follow a named field in a `%.*s` literal",
            tn.len, tn.start);
      else if (pos >= nf)
        ERR(c, SEMA_E_NO_FIELD, f->tok,
            "too many values in a `%.*s` literal (it has %d field%s)", tn.len,
            tn.start, nf, nf == 1 ? "" : "s");
      else {
        set[pos] = 1;
        if (hidden(c, fields[pos]->file, fields[pos]->flags))
          err_private_member(c, first_tok(f), tn, fields[pos]->tok,
                             fields[pos]->file, "field");
        check_const_range(c, decl_type_node(fields[pos]), f);
        check_field_type(c, st, head, fields[pos], f);
      }
      pos++;
      continue;
    }
    named = 1;
    int idx = -1;
    for (int j = 0; j < nf && idx < 0; j++)
      if (tok_eq(fields[j]->tok, f->tok)) idx = j;
    if (idx < 0)
      ERR(c, SEMA_E_NO_FIELD, f->tok, "struct `%.*s` has no field `%.*s`",
          tn.len, tn.start, f->tok.len, f->tok.start);
    else if (set[idx])
      ERR(c, SEMA_E_DUP_FIELD, f->tok,
          "field `%.*s` is initialized more than once in a `%.*s` literal",
          f->tok.len, f->tok.start, tn.len, tn.start);
    else {
      set[idx] = 1;
      /* §17: outside its module `NonZero{ value: 0 }` must be rejected, so the
       * refinement's `from` constructor is the only way to build one */
      if (hidden(c, fields[idx]->file, fields[idx]->flags))
        err_private_member(c, f->tok, tn, f->tok, fields[idx]->file, "field");
      /* `S{ a: 200 }` where `a: i8` */
      if (f->nkids) check_const_range(c, decl_type_node(fields[idx]), f->kids[0]);
      if (f->nkids) check_field_type(c, st, head, fields[idx], f->kids[0]);
    }
  }
  /* a field left out is its default, or zero: `NonZero{}` from another module */
  for (int j = 0; j < nf; j++) {
    if (set[j] || value_kid(fields[j])) continue;
    char what[160];
    snprintf(what, sizeof what, "field `%.*s` of this `%.*s` literal", fields[j]->tok.len,
             fields[j]->tok.start, tn.len, tn.start);
    int bad = hidden(c, fields[j]->file, fields[j]->flags);
    if (bad)
      ERR(c, SEMA_E_PRIVATE_MEMBER, first_tok(n),
          "`%.*s.%.*s` is private to module `%s`, so a literal from another module cannot "
          "leave it out (it would be zero): build one with its module's own functions "
          "(§14, §17)",
          tn.len, tn.start, fields[j]->tok.len, fields[j]->tok.start,
          fields[j]->file ? fields[j]->file : "?");
    else
      bad = check_zero_private(c, first_tok(n), decl_type_node(fields[j]), what);
    if (bad) return; /* one is enough */
  }
}

/* ---- a returned view of the function's own frame (§11d) ----------------- */

/* The binding `name` resolves to, and whether it is the function's own: a
 * local or a parameter, not a module-level binding (which outlives every
 * call). */
static Sym *frame_sym(Ctx *c, Token name) {
  for (Scope *s = c->scope; s; s = s->parent) {
    Sym *r = scope_find_local(s, name);
    if (r) return (s == c->t->module || !s->parent) ? NULL : r;
  }
  return NULL;
}

/* The storage of this call's frame that `e`, as a slice, views — an array
 * literal, a local or parameter array `[N]T` (arrays are values, §5), a range
 * of one, an array field of a local struct value, or a local slice bound to
 * one of those — or NULL when it views something that outlives the call (a
 * slice parameter, a module-level array, a pointer's pointee) or sema cannot
 * tell. In a lambda only a literal is judged: its captures are not its frame. */
static Node *frame_storage(Ctx *c, Node *e, int depth) {
  if (!e || depth > 16) return NULL;
  switch (e->kind) {
    case ND_ARRAYLIT:
      return e;
    case ND_IF: /* `if c { [k, k] } else { s }`: any branch's value */
      for (int i = 1; i < e->nkids; i++) {
        Node *v = frame_storage(c, branch_value(e->kids[i]), depth + 1);
        if (v) return v;
      }
      return NULL;
    case ND_SWITCH:
      for (int i = 1; i < e->nkids; i++) {
        Node *arm = e->kids[i];
        if (arm->kind != ND_ARM || !arm->nkids) continue;
        Node *v = frame_storage(c, branch_value(arm->kids[arm->nkids - 1]), depth + 1);
        if (v) return v;
      }
      return NULL;
    case ND_INDEX:
      if (e->nkids > 1 && e->kids[1]->kind == ND_RANGE)
        return frame_storage(c, e->kids[0], depth + 1) ? e : NULL;
      return NULL;
    case ND_IDENT: {
      if (c->in_lambda) return NULL;
      Sym *s = frame_sym(c, e->tok);
      if (!s || !s->tnode) return NULL;
      if (s->tnode->kind == ND_TYPE_ARRAY) return e;
      if (s->tnode->kind == ND_TYPE_SLICE && s->vinit)
        return frame_storage(c, s->vinit, depth + 1) ? e : NULL;
      return NULL;
    }
    case ND_MEMBER: {
      if (c->in_lambda || !e->nkids) return NULL;
      Node *ft = storage_tnode(c, e);
      if (!ft || ft->kind != ND_TYPE_ARRAY) return NULL;
      /* down to the root through struct values: a pointer on the way means
       * the array lives wherever its pointee does */
      Node *b = e->kids[0];
      while (b->kind == ND_MEMBER && b->nkids) {
        Node *bt = storage_tnode(c, b);
        if (!bt || bt->kind != ND_TYPE_NAME) return NULL;
        b = b->kids[0];
      }
      if (b->kind != ND_IDENT && b->kind != ND_SELF) return NULL;
      Sym *s = frame_sym(c, b->tok);
      return s && s->tnode && s->tnode->kind == ND_TYPE_NAME ? e : NULL;
    }
    default:
      return NULL;
  }
}

/* `return [k, k + 1]` from a `-> []i64`: a slice is a view, ptr + len (§11d),
 * and this one would view storage that dies with the call — C and native
 * printed garbage through it (a use after free, which §17 rules out). */
static void check_frame_view(Ctx *c, Node *rt, Node *v) {
  if (rt && rt->kind == ND_TYPE_OPTIONAL && rt->nkids) rt = rt->kids[0];
  if (!rt || rt->kind != ND_TYPE_SLICE) return;
  Node *at = frame_storage(c, v, 0);
  if (!at) return;
  ERR(c, SEMA_E_FRAME_VIEW, first_tok(at),
      "this returns a slice of `%.*s`'s own storage, which ends when it returns "
      "(a slice is a view, §11d): return an array `[N]T`, a `List`, or a slice "
      "of storage the caller passed in",
      c->fn_name.len, c->fn_name.start);
}

/* ---- loops, labels, and `loop` as a value (§8) -------------------------- */

static int label_same(Token a, Token b) {
  return a.len > 0 && a.len == b.len &&
         memcmp(a.start, b.start, (size_t)a.len) == 0;
}

/* Enter a loop. `c->loop_depth` is the number of open frames, so the innermost
 * is loops[loop_depth - 1]. A label may not shadow an enclosing loop's label:
 * with duplicates, `break :x` would have two readings. */
static void loop_enter(Ctx *c, Node *n) {
  if (n->label.len > 0) {
    int top = c->loop_depth < MAXLOOP ? c->loop_depth : MAXLOOP;
    for (int i = 0; i < top; i++)
      if (label_same(c->loops[i].label, n->label)) {
        ERR(c, SEMA_E_DUP_LABEL, n->label,
            "label `%.*s` is already the label of an enclosing loop",
            n->label.len, n->label.start);
        break;
      }
  }
  if (c->loop_depth < MAXLOOP) {
    LoopFrame *f = &c->loops[c->loop_depth];
    f->label = n->label;
    f->isval = (n->kind == ND_LOOP) && (n->flags & F_LOOPVAL) != 0;
    f->nbval = 0;
    f->btype = t_of(T_UNKNOWN);
  }
  c->loop_depth++;
}

/* Leave a loop. A `loop` used as a value has to produce one. */
static void loop_leave(Ctx *c, Node *n) {
  c->loop_depth--;
  if (c->loop_depth < MAXLOOP && c->loops[c->loop_depth].isval &&
      c->loops[c->loop_depth].nbval == 0)
    ERR(c, SEMA_E_LOOP_NO_VALUE, n->tok,
        "a `loop` used as a value must `break` with a value");
}

/* the frame a `break`/`continue` leaves: the innermost loop, or the one whose
 * label it names. -1 when the label matches no enclosing loop. */
static int loop_target(Ctx *c, Node *n) {
  int top = c->loop_depth < MAXLOOP ? c->loop_depth : MAXLOOP;
  if (n->label.len == 0) return top - 1;
  for (int i = top - 1; i >= 0; i--)
    if (label_same(c->loops[i].label, n->label)) return i;
  return -1;
}

static void check_loopctl(Ctx *c, Node *n) {
  const char *kw = n->kind == ND_BREAK ? "break" : "continue";
  if (c->loop_depth == 0) {
    ERR(c, SEMA_E_LOOPCTL, n->tok, "`%s` outside of a loop", kw);
    check_kids(c, n);
    return;
  }
  int ti = loop_target(c, n);
  if (n->label.len > 0 && ti < 0) {
    ERR(c, SEMA_E_NO_LABEL, n->tok, "no enclosing loop is labeled `%.*s`",
        n->label.len, n->label.start);
    check_kids(c, n);
    return;
  }
  if (n->kind == ND_CONTINUE) return; /* `continue` never carries a value */
  LoopFrame *f = (ti >= 0 && ti < MAXLOOP) ? &c->loops[ti] : NULL;
  if (n->nkids == 0) {
    /* leaving a value loop without a value would leave the result undefined */
    if (f && f->isval)
      ERR(c, SEMA_E_LOOP_NO_VALUE, n->tok,
          "`break` out of a `loop` used as a value must carry a value");
    return;
  }
  check(c, n->kids[0]);
  Type v = infer(c, n->kids[0]);
  if (!f) return;
  if (!f->isval) {
    ERR(c, SEMA_E_BREAK_VALUE, n->tok,
        "`break` with a value is only valid in a `loop` used as an expression");
    return;
  }
  if (f->nbval == 0) {
    f->btype = v;
  } else if (!assignable(f->btype, v) && !assignable(v, f->btype)) {
    ERR(c, SEMA_E_BREAK_TYPE, n->tok,
        "every `break` value of one loop must have the same type");
  } else if (f->btype.untyped && !v.untyped) {
    f->btype = v; /* a concrete type pins an earlier literal */
  }
  f->nbval++;
}

/* ---- every path returns (F34) ----------------------------------------- */

static int has_attr(Node *fn, const char *name) {
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_ATTR && name_is(fn->kids[i]->tok, name)) return 1;
  return 0;
}

/* the declared result type of a function, or NULL for `-> void`/none */
static Node *ret_tnode(Node *fn) {
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_RET && fn->kids[i]->nkids) return fn->kids[i]->kids[0];
  return NULL;
}
static int is_never_fn(Node *fn) {
  Node *t = fn ? ret_tnode(fn) : NULL;
  return t && t->kind == ND_TYPE_NAME && name_is(t->tok, "never");
}

/* Does a `break` inside `n` leave the loop declared with `label`? An
 * unlabeled one does while it is not inside a nested loop (`nested`); a
 * lambda's body is a function of its own. */
static int breaks_out(Node *n, Token label, int nested, int depth) {
  if (!n || depth > 256) return 0;
  switch (n->kind) {
    case ND_BREAK:
      return n->label.len ? label_same(n->label, label) : !nested;
    case ND_WHILE:
    case ND_FOR:
    case ND_LOOP:
      nested = 1;
      break;
    case ND_LAMBDA:
    case ND_FUNC:
      return 0;
    default:
      break;
  }
  for (int i = 0; i < n->nkids; i++)
    if (breaks_out(n->kids[i], label, nested, depth + 1)) return 1;
  return 0;
}

/* a call to a `-> never` function. A method is matched by name, and only
 * when no struct has a method of that name that does return. */
static int calls_never(Ctx *c, Node *e) {
  if (!e || e->kind != ND_CALL || !e->nkids) return 0;
  Node *callee = e->kids[0];
  if (callee->kind == ND_IDENT || callee->kind == ND_GENERIC) {
    FnSig *f = fn_lookup(c, callee->tok);
    return f && is_never_fn(f->decl);
  }
  if (callee->kind != ND_MEMBER) return 0;
  int never = 0;
  for (int i = 0; i < c->t->nstructs; i++)
    for (int m = 0; m < c->t->structs[i].nmethods; m++) {
      if (!tok_eq(c->t->structs[i].methods[m].name, callee->tok)) continue;
      if (!is_never_fn(c->t->structs[i].methods[m].decl)) return 0;
      never = 1;
    }
  return never;
}

static int stmt_exits(Ctx *c, Node *n, int depth);

/* control cannot reach the end of a block once one of its statements exits */
static int block_exits(Ctx *c, Node *b, int depth) {
  for (int i = 0; b && i < b->nkids; i++)
    if (stmt_exits(c, b->kids[i], depth + 1)) return 1;
  return 0;
}

/* Is the point just after statement `n` unreachable? `return`, `throw`,
 * `unreachable` and a call to a `-> never` function leave; so do an `if` and
 * an `else` that both leave, a `loop` (or `while true`) that no `break`
 * leaves, and a switch some arm of which always matches, every arm leaving. */
static int stmt_exits(Ctx *c, Node *n, int depth) {
  if (!n || depth > 256) return 0;
  switch (n->kind) {
    case ND_RETURN:
    case ND_THROW:
    case ND_UNREACHABLE:
      return 1;
    case ND_EXPRSTMT:
      return n->nkids && stmt_exits(c, n->kids[0], depth + 1);
    case ND_CALL:
      return calls_never(c, n);
    case ND_BLOCK:
      return block_exits(c, n, depth);
    case ND_IF:
    case ND_IFLET:
      return n->nkids > 2 && stmt_exits(c, n->kids[1], depth + 1) &&
             stmt_exits(c, n->kids[2], depth + 1);
    case ND_LOOP:
      return !breaks_out(ast_loop_body(n), n->label, 0, 0);
    case ND_WHILE:
      return n->nkids > 1 && n->kids[0]->kind == ND_BOOL &&
             name_is(n->kids[0]->tok, "true") &&
             !breaks_out(n->kids[1], n->label, 0, 0);
    case ND_SWITCH: {
      int arms = 0;
      for (int i = 1; i < n->nkids; i++) {
        Node *arm = n->kids[i];
        if (arm->kind != ND_ARM) continue;
        arms++;
        if (!arm->nkids || !stmt_exits(c, arm->kids[arm->nkids - 1], depth + 1)) return 0;
      }
      if (!arms) return 0;
      Diagnostics quiet;
      diag_init(&quiet, c->d->path);
      Diagnostics *saved = c->d;
      c->d = &quiet;
      int all = check_switch_exhaustive(c, n, 0);
      c->d = saved;
      diag_free(&quiet);
      return all;
    }
    default:
      return 0;
  }
}

/* After a function's body is checked: a function that declares a result must
 * produce it on every path — falling off the end returned whatever the
 * register held (`f(-3)` printed 8475408512 in C and 0 natively) — and a
 * `-> never` function must not reach its end at all. */
static void check_fn_end(Ctx *c, Node *fn) {
  Node *body = find_kid_kind(fn, ND_BLOCK);
  Node *rt = ret_tnode(fn);
  if (!body || !rt) return;
  if (is_never_fn(fn)) {
    if (!block_exits(c, body, 0))
      ERR(c, SEMA_E_NEVER_RETURNS, fn->tok,
          "`%.*s` is declared `-> never`, but can reach the end of its body "
          "(end every path in `throw`, a `loop` that never breaks, or a call "
          "to another `-> never` function)",
          fn->tok.len, fn->tok.start);
    return;
  }
  if (rt->kind == ND_TYPE_NAME && name_is(rt->tok, "void")) return;
  if (rt->kind == ND_TYPE_NAME && name_is(rt->tok, "type")) return; /* a type function */
  if (!block_exits(c, body, 0))
    ERR(c, SEMA_E_RET_MISSING, fn->tok,
        "`%.*s` can reach the end of its body without returning a value "
        "(§7: every path of a function with a result type ends in `return` "
        "or `throw`)",
        fn->tok.len, fn->tok.start);
}

/* A function written without a body. Only an `@extern` declaration may do
 * that: it names a symbol defined outside the program. Anything else used to
 * compile as an empty function that returned garbage. */
static void check_fn_body(Ctx *c, Node *fn, int is_method) {
  if (find_kid_kind(fn, ND_BLOCK) || (!is_method && has_attr(fn, "extern"))) return;
  if (is_method)
    ERR(c, SEMA_E_NO_BODY, fn->tok, "method `%.*s` has no body", fn->tok.len,
        fn->tok.start);
  else
    ERR(c, SEMA_E_NO_BODY, fn->tok,
        "`%.*s` has no body (give it one, or declare it `@extern func` to call "
        "a function defined outside the program)",
        fn->tok.len, fn->tok.start);
}

/* ---- bindings: `let` / `var` / `const`, local or top-level -------------- */

/* a declaration's annotation and initializer, either of which may be NULL */
static void split_vardecl(Node *n, Node **typenode, Node **init) {
  *typenode = *init = NULL;
  for (int i = 0; i < n->nkids; i++) {
    if (is_type_kind(n->kids[i]->kind)) *typenode = n->kids[i];
    else if (n->kids[i]->kind != ND_ATTR) *init = n->kids[i];
  }
}

/* The type a binding gets: its annotation, else its initializer's. A `let` or
 * `var` is a runtime binding (§3), so an untyped constant gives it the default
 * type, as both backends do: `let n = 5000000000` is an `i64`, and `takes(n)`
 * for `takes(x: i32)` is an error rather than a truncation. A `const` stays an
 * untyped constant; each use of it is range-checked where it lands. */
/* `1 << n`: a shift of an untyped constant by a count that is not one */
static int is_untyped_shift(Ctx *c, Node *n) {
  return n && n->kind == ND_BINARY && n->nkids == 2 &&
         (n->tok.kind == TOK_SHL || n->tok.kind == TOK_SHR) &&
         is_untyped_const(c, n->kids[0], 0) && !is_untyped_const(c, n->kids[1], 0);
}

static Type binding_type(Ctx *c, Node *n, Node *typenode, Node *init, Type ity) {
  if (typenode) return type_of_typenode(typenode);
  if (init && !(n->flags & F_CONST) && ity.untyped &&
      (is_untyped_const(c, init, 0) || is_untyped_shift(c, init)))
    return default_type(ity, n->tok);
  return ity;
}

static void drop_later(Ctx *c, Node *decl) {
  SemaTables *t = c->t;
  if (t->inst_depth > 0) return;
  if (t->ndrop == t->capdrop) {
    t->capdrop = t->capdrop ? t->capdrop * 2 : 8;
    t->drop = realloc(t->drop, (size_t)t->capdrop * sizeof *t->drop);
  }
  t->drop[t->ndrop++] = decl;
}

/* ---- an array literal nothing declares a type for (F49) ----------------- */

/* The constants of such a literal: each has the type its elements decided,
 * and alone they take the default, which they have to fit (`[1 << 63]`). */
static void check_lit_consts(Ctx *c, Node *lit) {
  Node *el = lit_elem_tnode(c, lit, 1, 0);
  if (el && (lit_elem_tnode(c, lit, 0, 0) || !name_is(el->tok, "i64"))) {
    /* `[n, 300]` with `n: i8`, or `[1 << 70, 2.5]` as `f64`s */
    for (int i = 0; i < lit->nkids; i++)
      if (is_untyped_const(c, lit->kids[i], 0)) check_const_range(c, el, lit->kids[i]);
    return;
  }
  for (int i = 0; i < lit->nkids; i++)
    if (is_untyped_const(c, lit->kids[i], 0)) default_fits(c, lit->kids[i], "");
}

/* Does a type node sema spelled mention a type variable of the function or
 * the generic struct being checked? */
static int tnode_has_tvar(Ctx *c, Node *tn) {
  if (mentions_tvar(tn, c->fn_gens, 0)) return 1;
  Node *st = c->self_type.len ? top_decl(c, ND_STRUCT, c->self_type) : NULL;
  return st && mentions_tvar(tn, find_kid_kind(st, ND_GENERICS), 0);
}

/* `for x in [200, 300]`, `let xs = [1, 2.5]`: the literal's type, `[N]T`, as
 * its elements decide it (lit_elem_tnode), each element checked against `T`.
 * A backend types such a literal by its first element, so a leading constant
 * that would not be a `T` there (`[1, 2.5]` read as `i64`s and printed 1 and
 * 2; `[20, n]` with `n: i8` as `i64`s that never overflow an `i8`) is written
 * back as `T(c)`. NULL when sema cannot tell. */
static Node *untyped_lit(Ctx *c, Node *lit) {
  Node *arr = lit_arr_tnode(c, lit, 1, 0);
  if (!arr) return NULL;
  Node *el = arr->kids[1];
  check_lit_elems(c, arr, lit);
  check_lit_consts(c, lit);
  Node *e0 = lit->kids[0];
  if (el->kind == ND_TYPE_NAME && !el->nkids && is_untyped_const(c, e0, 0) &&
      (is_int_name(el->tok) || is_float_name(el->tok)) &&
      !name_is(el->tok, is_float_const(c, e0, 0) ? "f64" : "i64") && c->t->inst_depth == 0)
    fold_later(c, e0, ND_CALL, 0, tok_text(el->tok));
  return arr;
}

/* The type an unannotated `let`/`var` bound to an array literal has: `let xs
 * = [200, 300]` is a `[2]i64`, so `takes8(xs[0])`, `xs[true]` and a `.len`
 * are checked as for `let xs: [2]i64` (F49). The type is written into the
 * declaration when sema is done, so the backends build what sema checked. */
static Node *binding_lit_tnode(Ctx *c, Node *n, Node *typenode, Node *init, int report) {
  if (typenode || !init || init->kind != ND_ARRAYLIT || (n->flags & F_CONST)) return NULL;
  Node *arr = report ? untyped_lit(c, init) : lit_arr_tnode(c, init, 1, 0);
  if (!arr || !report || c->t->inst_depth > 0 || tnode_has_tvar(c, arr)) return arr;
  SemaTables *t = c->t;
  for (int i = 0; i < t->nannot; i += 2)
    if (t->annot[i] == n) return arr;
  if (t->nannot + 2 > t->capannot) {
    t->capannot = t->capannot ? t->capannot * 2 : 16;
    t->annot = realloc(t->annot, (size_t)t->capannot * sizeof *t->annot);
  }
  t->annot[t->nannot++] = n;
  t->annot[t->nannot++] = clone_type(arr, 0); /* the tree's from then on */
  return arr;
}

/* An unannotated `let p = &x` is a `*T`, and so is any binding whose value
 * sema types as a pointer (`let q = p`, `let d = uart.data()`). The type is
 * written into the declaration, as for an array literal (F49), so a backend
 * declares a pointer: C declared `long long p = &x`, which clang refused. */
static void binding_ptr_annot(Ctx *c, Node *n, Node *typenode, Node *init) {
  if (typenode || !init || (n->flags & F_CONST) || c->t->inst_depth > 0) return;
  Node *pt = value_tnode(c, init, 0);
  if (!pt || (pt->kind != ND_TYPE_PTR && pt->kind != ND_TYPE_MANYPTR) || !pt->nkids ||
      tnode_has_tvar(c, pt))
    return;
  SemaTables *t = c->t;
  for (int i = 0; i < t->nannot; i += 2)
    if (t->annot[i] == n) return;
  if (t->nannot + 2 > t->capannot) {
    t->capannot = t->capannot ? t->capannot * 2 : 16;
    t->annot = realloc(t->annot, (size_t)t->capannot * sizeof *t->annot);
  }
  t->annot[t->nannot++] = n;
  t->annot[t->nannot++] = clone_type(pt, 0);
}

/* An unannotated `let q = one / three` with `one, three: f32` is an f32, as
 * sema types it, and gets `f32` written in as its annotation: both backends
 * declared it a double, so `q * three == one` multiplied in double precision
 * and answered false where f32 arithmetic gives true. */
static void binding_f32_annot(Ctx *c, Node *n, Node *typenode, Node *init, Type ity) {
  if (typenode || !init || (n->flags & F_CONST) || c->t->inst_depth > 0) return;
  if (ity.kind != T_FLOAT || ity.untyped || !name_is(ity.name, "f32")) return;
  Node *tn = type_tnode(c, ity, n->tok);
  if (!tn) return;
  SemaTables *t = c->t;
  for (int i = 0; i < t->nannot; i += 2)
    if (t->annot[i] == n) return;
  if (t->nannot + 2 > t->capannot) {
    t->capannot = t->capannot ? t->capannot * 2 : 16;
    t->annot = realloc(t->annot, (size_t)t->capannot * sizeof *t->annot);
  }
  t->annot[t->nannot++] = n;
  t->annot[t->nannot++] = clone_type(tn, 0);
}

/* An unannotated binding of an untyped constant (§3, §6). A `let`/`var` takes
 * the default type, which the value has to fit: `let big =
 * 18446744073709551615` is no `i64`, and printed -1. A `const` has no type of
 * its own; its value is written back for the backends' storage when 64 bits
 * hold it, and a wider one gets no storage at all, every use of it being a
 * literal by then (`const BIG = 1 << 100`, `BIG >> 98`). */
static void check_untyped_binding(Ctx *c, Node *n, Node *typenode, Node *init, Type ity) {
  if (typenode || !init) return;
  if (n->flags & F_CONST) {
    Num v;
    const_eval(c, init, &v, 0);
    if (v.st != NUM_OK) {
      const_error(c, init, &v);
      return;
    }
    if (v.is_float) {
      int over;
      double d = num_round(&v, 53, -1022, 1023, &over);
      if (!over) fold_float(c, init, d);
    } else if (num_fits_int(&v, 1, 64) || num_fits_int(&v, 0, 64)) {
      fold_int(c, init, &v);
    } else {
      drop_later(c, n);
    }
    return;
  }
  if (ity.untyped && is_untyped_const(c, init, 0)) {
    char hint[160];
    snprintf(hint, sizeof hint, "; to hold it, give `%.*s` a type: `%s %.*s: u64 = …`",
             n->tok.len, n->tok.start, (n->flags & F_VAR) ? "var" : "let", n->tok.len,
             n->tok.start);
    default_fits(c, init, hint);
    return;
  }
  /* `let x = 1 << n`: x is an i64, so the 1 is one */
  if (ity.untyped && is_untyped_shift(c, init)) {
    static const char i64s[] = "i64";
    Token name = n->tok;
    name.start = i64s;
    name.len = 3;
    int_fits(c, init->kids[0], name, 0, "");
    return;
  }
  /* `let a = [1 << 63, f()]`: each constant takes the default type (a literal
   * sema can type is checked whole, by binding_lit_tnode) */
  if (init->kind == ND_ARRAYLIT && !lit_arr_tnode(c, init, 1, 0)) check_lit_consts(c, init);
}

/* An initializer against the binding's annotation, `ity` being its type. */
static void check_binding_init(Ctx *c, Node *n, Node *typenode, Node *init, Type ity) {
  if (!typenode || !init) return;
  /* `let x: i32 = if c { a } else { b }`: each branch has to be an `i32` */
  char bw[160];
  snprintf(bw, sizeof bw, "`%.*s`", n->tok.len, n->tok.start);
  if (typenode->kind != ND_TYPE_FUNC && check_branch_values(c, typenode, init, bw, "is")) {
    check_const_range(c, typenode, init);
    return;
  }
  /* `let a: []i8 = [m, n]`: each element is an `i8` (F49) */
  if (check_lit_elems(c, typenode, init)) {
    check_const_range(c, typenode, init);
    return;
  }
  /* `value_fits` adds what `assignable` waves through: the payload of a `T?`
   * (`let x: u8? = n` with `n: i64`) and a struct or enum of another name (F29) */
  Node *got = typenode->kind == ND_TYPE_FUNC ? NULL : got_tnode(c, init);
  if (!assignable(type_of_typenode(typenode), ity) || !value_fits(c, typenode, ity, 0)) {
    ERR(c, SEMA_E_ASSIGN_TYPE, n->tok,
        "cannot initialize `%.*s` with a value of a different type", n->tok.len,
        n->tok.start);
  } else if (got && !tnode_fits(c, typenode, got)) {
    char want[120], have[120];
    tnode_spell(typenode, want, sizeof want, 0);
    tnode_spell(got, have, sizeof have, 0);
    ERR(c, SEMA_E_ASSIGN_TYPE, n->tok, "cannot initialize `%.*s`, a `%s`, with a `%s`",
        n->tok.len, n->tok.start, want, have);
  }
  if (typenode->kind == ND_TYPE_FUNC) {
    char what[160];
    snprintf(what, sizeof what, "`%.*s`", n->tok.len, n->tok.start);
    check_value_type(c, typenode, init, what);
  }
  /* `let c: i16 = 300`, `let a: [3]u8 = [1, 2, 300]` */
  check_const_range(c, typenode, init);
}

/* `println(18446744073709551615)`, `format("{}", 1 << 63)`: a value printed
 * or formatted has no declared type, so an untyped constant there takes its
 * default one (§6) — and printed -1 or the i64 minimum, not the number. The
 * builtins `print`/`println`/`eprint`/`eprintln`/`format`, and the console
 * methods of the same names on a value sema has no struct for (`ctx.io`). */
static void check_print_args(Ctx *c, Node *n) {
  Node *callee = n->kids[0];
  int fmt = 0;
  if (callee->kind == ND_IDENT) {
    if (is_local_name(c, callee->tok) || fn_lookup(c, callee->tok)) return;
    fmt = name_is(callee->tok, "format");
    if (!fmt && !name_is(callee->tok, "print") && !name_is(callee->tok, "println") &&
        !name_is(callee->tok, "eprint") && !name_is(callee->tok, "eprintln"))
      return;
  } else if (callee->kind == ND_MEMBER && callee->nkids) {
    if (!name_is(callee->tok, "print") && !name_is(callee->tok, "println") &&
        !name_is(callee->tok, "eprint") && !name_is(callee->tok, "eprintln"))
      return;
    Node *targs = NULL;
    if (member_owner(c, callee->kids[0], quiet_type(c, callee->kids[0]), &targs)) return;
  } else {
    return;
  }
  for (int i = 1, k = 0; i < n->nkids; i++) {
    if (n->kids[i]->kind != ND_ARG) continue;
    Node *v = arg_value(n->kids[i]);
    if (k++ == 0 && fmt) continue; /* the format string */
    if (v && is_untyped_const(c, v, 0)) default_fits(c, v, "; convert it: `u64(…)`");
  }
}

static int comp_if_declares(Node *n, Token t, int depth);
/* `u3`, `i10`: an integer of any width (§5), `i128` among them */
static int is_width_int_name(Token t) {
  if (t.len < 2 || (t.start[0] != 'u' && t.start[0] != 'i')) return 0;
  for (int i = 1; i < t.len; i++)
    if (t.start[i] < '0' || t.start[i] > '9') return 0;
  return 1;
}

/* The free functions the backends provide themselves: printing and
 * `format`, `assert`, `wrapTruncate`, §15's builtins, and the runtime's
 * counters the leak tests read. (`T(x)` converts.) */
static int is_builtin_fn(Token t) {
  static const char *const b[] = {
      "print",     "println",   "eprint",     "eprintln",   "format",     "assert",
      "wrapTruncate", "sizeOf", "alignOf",    "typeInfo",   "typeName",   "fieldCount",
      "bitCast",   "ptrFromInt", "intFromPtr", "volatileLoad", "volatileStore", "fence",
      "arcLive",   "strLive",   "collLive",   "rcOf",       "weakAlive"};
  for (size_t i = 0; i < sizeof b / sizeof b[0]; i++)
    if (name_is(t, b[i])) return 1;
  return is_int_name(t) || is_width_int_name(t) || is_float_name(t) || name_is(t, "f16") ||
         name_is(t, "bool");
}

/* `foo123(1)`: a call to a name nothing declares — no function, no binding,
 * no import, no builtin. It passed sema; clang then reported it with no
 * location, and natively it was a link error. A payload pattern (`circle(r)`
 * in a switch arm) names an enum case, not a function. */
static void check_callee_declared(Ctx *c, Node *n) {
  Node *callee = n->nkids ? n->kids[0] : NULL;
  if (!callee || callee->kind != ND_IDENT || scope_lookup(c->scope, callee->tok) ||
      is_builtin_fn(callee->tok) || comp_if_declares(c->t->root, callee->tok, 0))
    return;
  for (int i = 0; i < c->t->nenums; i++)
    if (enum_has_variant(&c->t->enums[i], callee->tok)) return;
  ERR(c, SEMA_E_UNKNOWN_FN, callee->tok,
      "`%.*s` is not declared: no function, binding, import or built-in has this name",
      callee->tok.len, callee->tok.start);
}

/* the types a program names without declaring them: the collections, `Box`,
 * and the capabilities and their test doubles (§11, §12) */
static int is_builtin_type_name(Token t);
static int is_builtin_type_value(Token t) {
  static const char *const b[] = {"List",    "Map",        "Set",       "Channel",
                                  "Box",     "Weak",       "Context",   "Console",
                                  "FileSystem", "Net",     "Clock",     "Random",
                                  "Allocator", "FakeFileSystem", "FakeConsole", "Arena",
                                  "Response", "type"};
  for (size_t i = 0; i < sizeof b / sizeof b[0]; i++)
    if (name_is(t, b[i])) return 1;
  return is_builtin_type_name(t);
}

/* `println(undefinedVar)`, `n = undefinedVar + 1`: a name nothing declares,
 * read as a value. It passed sema; clang reported it with no location, and
 * natively it was an E9001. A type's name is a value where a builtin takes
 * one (`sizeOf(i64)`), a bare enum case where a pattern names one, and
 * `result` is what an `ensures` reads. */
/* Does a top-level `comp if` (§13) declare `t` in one of its branches? Sema
 * does not choose a branch, so a name either one declares is declared. */
static int comp_if_declares(Node *n, Token t, int depth) {
  if (!n || depth > 8) return 0;
  for (int i = 0; i < n->nkids; i++) {
    Node *k = n->kids[i];
    if (k->kind == ND_IF && (k->flags & F_COMP)) {
      if (comp_if_declares(k, t, depth + 1)) return 1;
    } else if (k->kind == ND_BLOCK) {
      if (comp_if_declares(k, t, depth + 1)) return 1;
    } else if (depth > 0 && k->kind != ND_BLOCK && tok_eq(k->tok, t) &&
               (k->kind == ND_VARDECL || k->kind == ND_FUNC || k->kind == ND_STRUCT ||
                k->kind == ND_ENUM || k->kind == ND_UNION)) {
      return 1;
    }
  }
  return 0;
}

static void check_name_declared(Ctx *c, Token t) {
  if (scope_lookup(c->scope, t) || is_builtin_fn(t) || is_builtin_type_value(t) ||
      name_is(t, "_") || is_tvar_type(c, (Type){T_NAMED, 0, t}) ||
      comp_if_declares(c->t->root, t, 0))
    return;
  for (int i = 0; i < c->t->nenums; i++)
    if (enum_has_variant(&c->t->enums[i], t)) return;
  ERR(c, SEMA_E_UNKNOWN_FN, t,
      "`%.*s` is not declared: no binding, function, import or built-in has this name",
      t.len, t.start);
}

/* `let x: Foo = 3` with no `Foo`: a type name nothing declares. It passed
 * sema, and natively the binding was an integer (it printed 3). A type name
 * is a built-in one, a declared or imported one, or a type variable. What a
 * pointer points at may stay opaque (§15's `frame: *TrapFrame`). */
static void check_type_declared(Ctx *c, Node *t, int depth) {
  if (!t || depth > 16 || t->kind == ND_TYPE_PTR || t->kind == ND_TYPE_MANYPTR) return;
  if (t->kind == ND_TYPE_NAME && !scope_lookup(c->scope, t->tok) &&
      !is_width_int_name(t->tok) &&
      !is_builtin_type_value(t->tok) && !is_tvar_type(c, (Type){T_NAMED, 0, t->tok}) &&
      !comp_if_declares(c->t->root, t->tok, 0))
    ERR(c, SEMA_E_UNKNOWN_FN, t->tok, "`%.*s` is not declared: no type has this name",
        t->tok.len, t->tok.start);
  for (int i = 0; i < t->nkids; i++)
    if (is_type_kind(t->kids[i]->kind) || t->kids[i]->kind == ND_TYPE_ARGS)
      check_type_declared(c, t->kids[i], depth + 1);
}

/* `q` of `q.NonZero.from(5)`, the head of a member path: what any name read
 * as a value may be, the first name of an imported module's path, `std`
 * (`std.testing.allocator` needs no import), or `error`. An unknown module
 * alias passed sema. */
static void check_path_head(Ctx *c, Token t) {
  if (name_is(t, "error") || name_is(t, "std")) return;
  Node *root = c->t->root;
  for (int i = 0; root && i < root->nkids; i++) {
    Node *path = root->kids[i]->kind == ND_IMPORT ? find_kid_kind(root->kids[i], ND_PATH) : NULL;
    if (path && path->nkids && tok_eq(path->kids[0]->tok, t)) return;
  }
  check_name_declared(c, t);
}

/* `Color.purple`: a member of an enum's name is one of its cases, or a
 * function it or an `extend` of it declares. It passed sema, and both
 * backends refused it as an expression they did not support. */
static void check_enum_member(Ctx *c, Node *n) {
  if (!n->nkids || n->kids[0]->kind != ND_IDENT || is_local_name(c, n->kids[0]->tok)) return;
  EnumSig *e = enum_lookup(c, n->kids[0]->tok);
  if (!e || enum_has_variant(e, n->tok) || struct_has_member(c, e->name, n->tok)) return;
  for (int i = 0; i < e->decl->nkids; i++)
    if (e->decl->kids[i]->kind == ND_FUNC && tok_eq(e->decl->kids[i]->tok, n->tok)) return;
  ERR(c, SEMA_E_NO_CASE, n->tok, "enum `%.*s` has no case `%.*s`", e->name.len, e->name.start,
      n->tok.len, n->tok.start);
}

/* a name that heads a member path or a call, or that a switch pattern names:
 * its own rules judge it, so only its visibility here */
static void check_head(Ctx *c, Node *k) {
  if (k && k->kind == ND_IDENT) check_name_visible(c, k->tok);
  else check(c, k);
}

static void check(Ctx *c, Node *n) {
  if (!n) return;
  switch (n->kind) {
    case ND_IDENT:
      check_name_visible(c, n->tok);
      check_name_declared(c, n->tok);
      return;
    case ND_MEMBER:
    case ND_OPTMEMBER:
      for (int i = 0; i < n->nkids; i++) check_head(c, n->kids[i]);
      if (n->nkids && n->kids[0]->kind == ND_IDENT) check_path_head(c, n->kids[0]->tok);
      check_enum_member(c, n);
      check_member_visible(c, n);
      check_ctx_member(c, n);
      check_struct_member(c, n);
      /* `E.bad` for a case of `error E { bad }`: an error value is spelled
       * `error.bad` (§10), and the backends had no `E` to emit */
      if (n->nkids && n->kids[0]->kind == ND_IDENT &&
          !is_local_name(c, n->kids[0]->tok) &&
          top_decl(c, ND_ERRORSET, n->kids[0]->tok) &&
          !nominal_decl(c, n->kids[0]->tok))
        ERR(c, SEMA_E_ERRSET_CASE, n->kids[0]->tok,
            "`%.*s.%.*s` names a case through its error set; an error value is "
            "written `error.%.*s` (§10)",
            n->kids[0]->tok.len, n->kids[0]->tok.start, n->tok.len, n->tok.start,
            n->tok.len, n->tok.start);
      return;
    case ND_STRUCTLIT:
      /* field names/duplicates/order first, then `&x` borrows in the values */
      if (n->nkids > 0) check_structlit(c, n);
      check_mut_structlit(c, n);
      check_kids(c, n); /* `Foo{ … }` names a declared type, as any value does */
      return;
    case ND_BLOCK: {
      Scope s;
      scope_init(&s, c->scope);
      Scope *saved = c->scope;
      c->scope = &s;
      /* a `comp { … }` execution block is its own value-returning scope */
      int saved_ret = c->fn_has_ret;
      Node *saved_rtn = c->fn_ret_tnode;
      int saved_never = c->fn_never;
      if (n->flags & F_COMP) {
        c->fn_has_ret = 1;
        c->fn_ret_tnode = NULL; /* its `return` is the block's value, untyped */
        c->fn_never = 0;
      }
      for (int i = 0; i < n->nkids; i++) check_stmt(c, n->kids[i]);
      c->fn_has_ret = saved_ret;
      c->fn_ret_tnode = saved_rtn;
      c->fn_never = saved_never;
      c->scope = saved;
      scope_free(&s);
      return;
    }
    case ND_VARDECL: {
      check_kids(c, n); /* effect checks (try/throw context, array lengths) */
      Node *typenode, *init;
      split_vardecl(n, &typenode, &init);
      Type ity = init ? infer(c, init) : t_of(T_UNKNOWN);
      /* `let x = switch …` gives `x` one type, which every arm has to have */
      if (!typenode && init && (init->kind == ND_IF || init->kind == ND_SWITCH))
        ity = branches_type(c, init, 1);
      check_binding_init(c, n, typenode, init, ity);
      check_untyped_binding(c, n, typenode, init, ity);
      /* `var z: NonZero` from another module (§17) */
      if (typenode && !init) {
        char what[160];
        snprintf(what, sizeof what, "`%.*s`", n->tok.len, n->tok.start);
        check_zero_private(c, n->tok, typenode, what);
      }
      /* `let xs = [200, 300]` is a `[2]i64` (F49) */
      Node *littn = binding_lit_tnode(c, n, typenode, init, 1);
      binding_ptr_annot(c, n, typenode, init); /* `let p = &x` is a `*T` */
      binding_f32_annot(c, n, typenode, init, ity); /* `let q = one / three` */
      define_full(c, n->tok, n->flags, SEMA_E_DUP, binding_type(c, n, typenode, init, ity),
                  typenode ? typenode : littn);
      if ((n->flags & F_CONST) && init) {
        Sym *cs = scope_find_local(c->scope, n->tok);
        if (cs && !cs->cinit) cs->cinit = init;
      }
      if (init) {
        Sym *vs = scope_find_local(c->scope, n->tok);
        if (vs) vs->vinit = init;
      }
      /* `let f = (x: i32) => …`: a call `f(n)` is checked against it (F29) */
      if (!typenode && init && init->kind == ND_LAMBDA) {
        Sym *ls = scope_find_local(c->scope, n->tok);
        if (ls) ls->lambda = init;
      }
      /* an unannotated binding has the type node of its value: `var b =
       * Box<i32>{ … }` the literal's, type arguments included, so `b.set(n)`
       * reads `T` as `i32` (F29); `let s = a[0..<2]` a `[]T`, `let o =
       * f()` the `T?` that `f` returns, so `s[0]` and `o orelse 0` are `T`s */
      if (!typenode && init) {
        Sym *ls = scope_find_local(c->scope, n->tok);
        if (ls && !ls->tnode)
          ls->tnode = value_tnode(c, init, 0);
      }
      /* `var p: *T = &x` / `let p: *T = &x` needs a mutable place to point at */
      if (init) check_mut_borrow(c, typenode, init);
      return;
    }
    case ND_ASSIGN: {
      check_kids(c, n); /* effect checks on lvalue + rhs */
      Type rhs = n->nkids > 1 ? infer(c, n->kids[1]) : t_of(T_UNKNOWN);
      if (n->nkids >= 1) check_assign_target(c, n->kids[0]);
      /* `t op= v` is `t = t op v` (§6), with every rule of `op`: with `t: i32`
       * and `n: i64`, `t += n` stored a truncated sum, and `s += "b"` on a
       * string passed, to fail in clang and print garbage natively, though
       * `s = s + "b"` was E0011. The count of `<<=` and `>>=` is a bit count,
       * of any integer type, as a shift's is. */
      if (n->nkids > 1 && n->tok.kind != TOK_EQ)
        arith_type(c, n, compound_op(n->tok.kind), quiet_type(c, n->kids[0]), rhs, 0);
      /* `p = &x` where the target is a mutable `*T` place */
      if (n->nkids > 1 && n->tok.kind == TOK_EQ)
        check_mut_borrow(c, storage_tnode(c, n->kids[0]), n->kids[1]);
      /* `u = 300` / `u += 300` where `u: u8`. The right-hand side of `<<=` and
       * `>>=` is a bit count, not a value of the target's type. */
      if (n->nkids > 1 && n->tok.kind != TOK_SHLEQ && n->tok.kind != TOK_SHREQ) {
        Node *stn = storage_tnode(c, n->kids[0]);
        /* `x = 1 << 63` with `var x = 0`: x is the i64 its constant made it */
        if (!stn && n->kids[0]->kind == ND_IDENT) {
          Sym *ts = scope_lookup(c->scope, n->kids[0]->tok);
          if (ts && (ts->type.kind == T_INT || ts->type.kind == T_FLOAT) &&
              !ts->type.untyped && ts->type.name.len)
            stn = type_tnode(c, ts->type, n->kids[0]->tok);
        }
        check_const_range(c, stn, n->kids[1]);
        /* `g += 0.1` on an `f32` is `g = g + f32(0.1)` */
        if (n->tok.kind != TOK_EQ && stn && stn->kind == ND_TYPE_NAME)
          f32_operand(c, n->kids[1], stn->tok);
      }
      if (n->nkids >= 1 && n->kids[0]->kind == ND_IDENT) {
        Sym *s = scope_lookup(c->scope, n->kids[0]->tok);
        /* `x = if c { a } else { b }`: each branch against `x`'s type */
        Node *xtn = s ? (s->tnode ? s->tnode : type_tnode(c, s->type, n->kids[0]->tok)) : NULL;
        char xw[160];
        snprintf(xw, sizeof xw, "`%.*s`", n->kids[0]->tok.len, n->kids[0]->tok.start);
        if (s && n->tok.kind == TOK_EQ && n->nkids > 1 && xtn &&
            xtn->kind != ND_TYPE_FUNC && check_branch_values(c, xtn, n->kids[1], xw, "is")) {
          /* reported per branch */
        } else
        /* plain `=` to a typed binding must be type-compatible */
        if (s && n->tok.kind == TOK_EQ &&
            (!assignable(s->type, rhs) || !value_fits(c, s->tnode, rhs, 0))) {
          ERR(c, SEMA_E_ASSIGN_TYPE, n->kids[0]->tok,
              "cannot assign a value of a different type to `%.*s`",
              n->kids[0]->tok.len, n->kids[0]->tok.start);
        } else if (s && n->tok.kind == TOK_EQ && n->nkids > 1 && s->tnode &&
                   s->tnode->kind != ND_TYPE_FUNC) {
          /* `p = o` with `p: i32?` and `o: i64?`; `xs = [m, n]`, each element */
          Node *got = check_lit_elems(c, s->tnode, n->kids[1]) ? NULL
                                                               : got_tnode(c, n->kids[1]);
          if (got && !tnode_fits(c, s->tnode, got)) {
            char want[120], have[120];
            tnode_spell(s->tnode, want, sizeof want, 0);
            tnode_spell(got, have, sizeof have, 0);
            ERR(c, SEMA_E_ASSIGN_TYPE, n->kids[0]->tok,
                "cannot assign a `%s` to `%.*s`, a `%s`", have, n->kids[0]->tok.len,
                n->kids[0]->tok.start, want);
          }
        }
        /* `f = (x: i64) => x` where `f: func(i64) -> i32` */
        if (s && n->tok.kind == TOK_EQ && n->nkids > 1 && s->tnode &&
            s->tnode->kind == ND_TYPE_FUNC) {
          char what[160];
          snprintf(what, sizeof what, "`%.*s`", n->kids[0]->tok.len,
                   n->kids[0]->tok.start);
          check_value_type(c, s->tnode, n->kids[1], what);
        }
      } else if (n->nkids > 1 && n->tok.kind == TOK_EQ) {
        /* `s.b = m` / `a[i] = m`: the field's or element's declared type (F29) */
        Node *lv = n->kids[0];
        Node *tn = storage_tnode(c, lv);
        if (tn && tn->kind != ND_TYPE_FUNC) {
          char what[160];
          if (lv->kind == ND_MEMBER || lv->kind == ND_OPTMEMBER)
            snprintf(what, sizeof what, "field `%.*s`", lv->tok.len, lv->tok.start);
          else if (lv->kind == ND_INDEX)
            snprintf(what, sizeof what, "this element");
          else
            snprintf(what, sizeof what, "this pointee");
          check_value_type(c, tn, n->kids[1], what);
        }
      }
      return;
    }
    case ND_CALL:
      check_callee_declared(c, n);
      /* bind arguments to parameters first (§7): everything after it — the
       * mutation rules, the constant-range rules, the backends — then works on
       * a call whose arguments are plain and positional */
      check_call_args(c, n);
      check_mut_call(c, n);
      check_call_types(c, n); /* F29: each argument has its parameter's type */
      check_print_args(c, n);
      /* `assert(c)` (§17) takes a `bool`: no truthiness, so `assert(n)` on an
       * integer is not "n is nonzero" */
      if (n->kids[0]->kind == ND_IDENT && n->kids[0]->tok.kind == TOK_KW_ASSERT &&
          n->nkids == 2 && n->kids[1]->kind == ND_ARG)
        need_bool(c, arg_value(n->kids[1]), SEMA_E_NONBOOL_COND, "`assert` condition");
      /* a spliced-in default was checked where it is declared, in its own
       * module; read here it could only produce false errors (a private enum
       * named by a `pub` function's default, say) */
      for (int i = 0; i < n->nkids; i++) {
        if (n->kids[i]->flags & F_DEFAULTED) continue;
        if (i) check(c, n->kids[i]);
        else check_head(c, n->kids[i]); /* the callee: check_callee_declared's */
      }
      bind_generic_call(c, n); /* F7: what each type variable is, for mono */
      return;
    case ND_BREAK:
    case ND_CONTINUE:
      check_loopctl(c, n);
      return;
    case ND_IF: {
      check(c, n->kids[0]); /* effects */
      need_bool(c, n->kids[0], SEMA_E_NONBOOL_COND, "`if` condition");
      check(c, n->kids[1]);
      if (n->nkids > 2) check(c, n->kids[2]);
      return;
    }
    case ND_WHILE: {
      check(c, n->kids[0]); /* effects */
      need_bool(c, n->kids[0], SEMA_E_NONBOOL_COND, "`while` condition");
      loop_enter(c, n);
      check(c, n->kids[1]);
      loop_leave(c, n);
      return;
    }
    case ND_LOOP: {
      loop_enter(c, n);
      check_kids(c, n);
      loop_leave(c, n);
      return;
    }
    case ND_FOR: {
      Scope s;
      scope_init(&s, c->scope);
      Scope *saved = c->scope;
      c->scope = &s;
      Node *pat = n->kids[0], *iter = n->kids[1];
      /* The loop variable has the type of what it ranges over. It was untyped
       * unless it was a string's byte, so an `i64` from `lo..<hi` or a
       * `[]i64` passed silently where an `i32` is declared. */
      Type vt = t_of(T_UNKNOWN);
      Node *vtn = NULL;
      if (iter->kind == ND_RANGE && iter->nkids == 2) {
        /* `a..<b`: the bounds' type, which they share (§6); constants alone
         * make the runtime binding an `i64`, as `let i = 0` is one (§3) */
        Type a = infer(c, iter->kids[0]), b = infer(c, iter->kids[1]);
        Type r = unify_numeric(c, iter, a, b);
        if (r.kind == T_INT && !r.untyped && r.name.len) {
          if (a.untyped) check_int_fits_slack(c, iter->kids[0], r.name, 0);
          if (b.untyped)
            check_int_fits_slack(c, iter->kids[1], r.name, iter->tok.kind == TOK_RANGE_HALF);
          vt = r;
        } else if (r.untyped && is_untyped_const(c, iter->kids[0], 0) &&
                   is_untyped_const(c, iter->kids[1], 0)) {
          vt = default_type(r, pat->tok);
          if (vt.kind == T_INT) {
            check_int_fits_slack(c, iter->kids[0], vt.name, 0);
            check_int_fits_slack(c, iter->kids[1], vt.name, iter->tok.kind == TOK_RANGE_HALF);
          }
        } else if (!r.untyped) {
          vt = r;
        }
      } else if (pat->kind != ND_FORPAT) {
        /* a string yields its bytes, each a u8 (§5: a UTF-8 byte view); an
         * array, a slice, a `List<T>` or a `Channel<T>` its elements */
        if (quiet_type(c, iter).kind == T_STRING) {
          vt = named_type(T_INT, "u8", iter->tok);
        } else {
          /* `for x in [200, 300]`: the literal's elements decide (F49) */
          vtn = elem_tnode(c, iter->kind == ND_ARRAYLIT ? untyped_lit(c, iter)
                                                        : value_tnode(c, iter, 0));
          vt = tn_type(c, vtn);
        }
      }
      if (pat->kind == ND_FORPAT) {
        /* `for (i, x) in xs.enumerate()`: `x` is an element of `xs`, and `i`
         * counts as a length does, an `i64` (F40); untyped, it adapted to an
         * `i8` parameter and printed -57 for 199 */
        Node *en = NULL;
        int isenum = pat->nkids == 2 && iter->kind == ND_CALL && iter->nkids &&
                     iter->kids[0]->kind == ND_MEMBER &&
                     name_is(iter->kids[0]->tok, "enumerate") && iter->kids[0]->nkids;
        if (isenum) {
          Node *b = iter->kids[0]->kids[0];
          en = elem_tnode(c, b->kind == ND_ARRAYLIT ? untyped_lit(c, b) : value_tnode(c, b, 0));
        }
        for (int i = 0; i < pat->nkids; i++) {
          if (i == 1 && en)
            define_full(c, pat->kids[i]->tok, F_LET, SEMA_E_DUP, tn_type(c, en), en);
          else if (i == 0 && isenum)
            define_typed(c, pat->kids[i]->tok, F_LET, SEMA_E_DUP,
                         named_type(T_INT, "i64", pat->kids[i]->tok));
          else
            define(c, pat->kids[i]->tok, F_LET, SEMA_E_DUP);
        }
      } else {
        define_full(c, pat->tok, F_LET, SEMA_E_DUP, vt, vtn);
      }
      check(c, n->kids[1]); /* iterable */
      loop_enter(c, n);
      check(c, n->kids[2]); /* body */
      loop_leave(c, n);
      c->scope = saved;
      scope_free(&s);
      return;
    }
    case ND_IFLET: {
      check(c, n->kids[0]);
      infer(c, n->kids[0]); /* the optional expression */
      /* the bound name is the optional's payload: `if let v = o` with
       * `o: i64?` makes `v` an `i64` */
      Node *pt = opt_payload(value_tnode(c, n->kids[0], 0));
      Scope s;
      scope_init(&s, c->scope);
      Scope *saved = c->scope;
      c->scope = &s;
      define_full(c, n->tok, F_LET, SEMA_E_DUP, tn_type(c, pt), pt);
      check(c, n->kids[1]);                 /* then-block */
      c->scope = saved;
      scope_free(&s);
      if (n->nkids > 2) check(c, n->kids[2]); /* else */
      return;
    }
    case ND_THROW: {
      if (!c->fn_throws && !c->in_lambda)
        ERR(c, SEMA_E_THROW, n->tok,
            "`throw` is only allowed in a function marked `throws`");
      check_kids(c, n);
      return;
    }
    case ND_TRY: {
      if (!c->fn_throws && !c->in_lambda)
        ERR(c, SEMA_E_TRY, n->tok,
            "`try` is only allowed in a function marked `throws` "
            "(use `catch` to handle the error here)");
      check_kids(c, n);
      return;
    }
    case ND_RETURN: {
      if (n->nkids > 0) check_frame_view(c, c->fn_ret_tnode, n->kids[0]);
      if (c->fn_never) {
        ERR(c, SEMA_E_NEVER_RETURNS, n->tok,
            "`%.*s` is declared `-> never`, so it cannot `return` (its callers "
            "go on as if it never comes back)",
            c->fn_name.len, c->fn_name.start);
        check_kids(c, n);
        return;
      }
      /* `fn_has_ret` < 0: a lambda sema has no function type for, whose
       * result could be anything */
      if (n->nkids > 0 && !c->fn_has_ret)
        ERR(c, SEMA_E_RET_VALUE, n->tok,
            "returning a value from a function with no return type");
      if (n->nkids == 0 && c->fn_has_ret > 0)
        ERR(c, SEMA_E_RET_MISSING, n->tok, "missing return value");
      if (n->nkids > 0) {
        check(c, n->kids[0]);
        infer(c, n->kids[0]);
        /* `-> u8 { return 300 }`: the constant must fit the return type */
        check_const_range(c, c->fn_ret_tnode, n->kids[0]);
        /* `-> i32 { return n }` with `n: i64` (F29), and a lambda's `return`
         * against the function type it is held as */
        char what[160];
        snprintf(what, sizeof what, "the return type of `%.*s`", c->fn_name.len,
                 c->fn_name.start);
        if (c->lambda_what)
          check_value_type_v(c, c->fn_ret_tnode, n->kids[0], c->lambda_what,
                             "is a function returning");
        else
          check_value_type(c, c->fn_ret_tnode, n->kids[0], what);
      }
      return;
    }
    case ND_EXPRSTMT:
      check(c, n->kids[0]);  /* effect checks (try/throw context) */
      infer(c, n->kids[0]);  /* type checks (operators, args) */
      return;
    case ND_CATCH: {
      check(c, n->kids[0]);
      infer(c, n->kids[0]);
      Scope s;
      scope_init(&s, c->scope);
      Scope *saved = c->scope;
      c->scope = &s;
      int handler = 1;
      if (n->nkids == 3) { /* catch (e) ... */
        define(c, n->kids[1]->tok, F_LET, SEMA_E_DUP);
        handler = 2;
      }
      check(c, n->kids[handler]);
      c->scope = saved;
      scope_free(&s);
      return;
    }
    case ND_LAMBDA: {
      /* A lambda body is its own function, so it encloses no loop of the code
       * it is written in: `break :outer` inside one names nothing (§8). The
       * copied context also keeps its own loops out of the outer frames. */
      Scope s;
      scope_init(&s, c->scope);
      Ctx lc = *c;
      lc.scope = &s;
      lc.loop_depth = 0;
      lc.in_lambda = 1;
      lc.fn_never = 0;
      /* A lambda's `return` is its own. It declares no result type: it has
       * the one of the function type it is checked against
       * (check_lambda_body), and otherwise sema cannot tell whether it has
       * one at all — it was held to the enclosing function's, so `return v`
       * in a lambda inside a `func main()` was E0006. */
      Node *ft = c->lambda_ftn, *rt = ft ? fn_type_ret(ft) : NULL;
      lc.lambda_ftn = NULL;
      lc.lambda_what = ft ? c->lambda_what : NULL;
      lc.fn_ret_tnode = rt;
      lc.fn_has_ret = ft ? rt != NULL : -1;
      define_params(&lc, n->kids[0]);
      Node *body = n->nkids > 1 ? n->kids[1] : NULL;
      check(&lc, body);
      /* An expression body is type-checked as an expression statement is:
       * `(x: u8) => x == 300` and `(x: i32) => x + base` with `base: i64`
       * passed unreported. Its constants take the type they meet:
       * `(x: f32) => x == 0.1` compared an f64 0.1 (§6). */
      if (body && body->kind != ND_BLOCK) infer(&lc, body);
      if (body && body->kind != ND_BLOCK) {
        Node *bt = rt ? rt : value_tnode(&lc, body, 0);
        if (!bt) bt = type_tnode(&lc, quiet_type(&lc, body), n->tok);
        lam_result_later(c, n, bt);
      }
      if (rt && body && body->kind != ND_BLOCK) {
        /* `(x: i64) => x` held as a `func(i64) -> i32` */
        check_const_range(&lc, rt, body);
        check_value_type_v(&lc, rt, body, lc.lambda_what, "is a function returning");
      } else if (rt && body && !block_exits(&lc, body, 0)) {
        char want[80];
        tnode_text(rt, want, sizeof want);
        ERR(&lc, SEMA_E_RET_MISSING, n->tok,
            "this lambda can reach the end of its body without returning a "
            "value, but %s is a function returning %s",
            lc.lambda_what, want);
      }
      scope_free(&s);
      return;
    }
    case ND_FUNC:
      check_func(c, n);
      return;
    case ND_SELECTARM: {
      /* `v = <- ch => …` binds what `ch` carries; it was never declared */
      Node *e = (n->flags & F_NAMED) && n->nkids ? value_tnode(c, n->kids[0], 0) : NULL;
      Scope s;
      scope_init(&s, c->scope);
      Scope *saved = c->scope;
      c->scope = &s;
      if (n->flags & F_NAMED) define_full(c, n->tok, F_LET, SEMA_E_DUP, tn_type(c, e), e);
      check_kids(c, n);
      c->scope = saved;
      scope_free(&s);
      return;
    }
    case ND_SWITCH: /* in value position (statement switches go through check_stmt) */
      check_switch(c, n, 1);
      return;
    case ND_ARM:
      /* a payload pattern, `circle(r)` or `Shape.circle(r)`, has the shape of
       * a call but binds the case's payload: it names no function's
       * parameters, even where a function of the same name exists (§7) */
      for (int i = 0; i + 1 < n->nkids; i++) {
        Node *p = n->kids[i];
        Node *h = (p->kind == ND_CALL && p->nkids) ? p->kids[0] : NULL;
        if (h && h->kind == ND_MEMBER && h->nkids && h->kids[0]->kind == ND_IDENT &&
            enum_lookup(c, h->kids[0]->tok))
          p->flags |= F_ARGSFILLED;
        if (h && h->kind == ND_IDENT)
          for (int e = 0; e < c->t->nenums; e++)
            if (enum_has_variant(&c->t->enums[e], h->tok)) p->flags |= F_ARGSFILLED;
      }
      for (int i = 0; i < n->nkids; i++) {
        if (i + 1 < n->nkids) check_head(c, n->kids[i]); /* a pattern */
        else check(c, n->kids[i]);
      }
      return;
    case ND_DEFER:
    case ND_ERRDEFER:
      /* A `defer` is registered once and runs at function exit (§10), so in a
       * loop it would run once, after the last turn, not at the end of each.
       * For now that is an error at any depth of a loop's body; a lambda or a
       * nested function is a body of its own (loop_depth starts again at 0). */
      if (c->loop_depth > 0)
        ERR(c, SEMA_E_DEFER_LOOP, n->tok,
            "`%s` inside a loop runs once, at function exit, not once per iteration; "
            "move the loop body into a function (§10)",
            n->kind == ND_DEFER ? "defer" : "errdefer");
      for (int i = 0; i < n->nkids; i++) check_stmt(c, n->kids[i]);
      return;

    /* type nodes carry no value-expressions to analyze (array sizes excepted),
     * but the names they mention still have to be visible here (§14) */
    case ND_TYPE_NAME:
    case ND_TYPE_OPTIONAL:
    case ND_TYPE_PTR:
    case ND_TYPE_MANYPTR:
    case ND_TYPE_SLICE:
    case ND_TYPE_FUNC:
    case ND_TYPE_MEMBER:
    case ND_TYPE_ARGS:
    case ND_RET:
      check_type_visible(c, n, 0);
      check_type_declared(c, n, 0);
      return;
    case ND_TYPE_ARRAY:
      check_type_visible(c, n, 0);
      check_type_declared(c, n, 0);
      if (n->nkids > 0) check(c, n->kids[0]); /* the length expression */
      /* `var a: [w]i64` with `var w = 3`: the length of a `[N]T` is known at
       * compile time (§5). C made a field of one empty and trapped on a
       * local's first element; natively it was E9001. (A parameter may be a
       * `comp` one, and what sema cannot evaluate it leaves to the backends.) */
      if (n->nkids > 1) {
        /* a constant one is written back as its value: the backends read a
         * literal or a top-level `const`, and `[M * 2]i64` with a local
         * `const M` was an empty array in C and E9001 natively */
        Num v;
        const_eval(c, n->kids[0], &v, 0);
        if (v.st == NUM_OK && !v.is_float && !v.neg && num_fits_int(&v, 1, 64))
          fold_int(c, n->kids[0], &v);
      }
      if (n->nkids > 1 && n->kids[0]->kind == ND_IDENT) {
        Sym *ls = scope_lookup(c->scope, n->kids[0]->tok);
        if (ls && !(ls->flags & (F_CONST | S_PARAM)) && !const_value(c, n->kids[0]->tok) &&
            (ls->flags & (F_LET | F_VAR)))
          ERR(c, SEMA_E_ARRAY_LEN, n->kids[0]->tok,
              "the length of an array type is a constant (§5), but `%.*s` is a `%s`",
              n->kids[0]->tok.len, n->kids[0]->tok.start, (ls->flags & F_VAR) ? "var" : "let");
      }
      return;

    default:
      check_kids(c, n);
      return;
  }
}

/* does `n` name `result` (outside a member name)? */
static int mentions_result(Node *n) {
  if (!n) return 0;
  if (n->kind == ND_IDENT && name_is(n->tok, "result")) return 1;
  for (int i = 0; i < n->nkids; i++)
    if (mentions_result(n->kids[i])) return 1;
  return 0;
}

/* `requires c` / `ensures c` (§17): the condition is a `bool`, and in an
 * `ensures` of a function that returns a value, `result` is that value, of
 * the declared return type (it hides a parameter of the same name). A
 * `requires` runs before there is a result, and a function that returns
 * nothing has none: E0072 (the backends handed clang an undeclared `result`).
 * Anywhere else `result` is an ordinary name, so an undeclared one is E0070. */
static void check_contract(Ctx *c, Node *fn, Node *clause) {
  Node *cond = clause->nkids ? clause->kids[0] : NULL;
  if (!cond) return;
  Node *ret = find_kid_kind(fn, ND_RET);
  Node *rt = ret && ret->nkids ? ret->kids[0] : NULL;
  Scope s;
  scope_init(&s, c->scope);
  Ctx cc = *c;
  cc.scope = &s;
  if (clause->kind == ND_ENSURES && rt) {
    Token r = clause->tok;
    r.kind = TOK_IDENT;
    r.start = "result";
    r.len = 6;
    scope_add(&s, r, F_LET, type_of_typenode(rt), rt);
  } else if (mentions_result(cond) &&
             !scope_lookup(c->scope, (Token){.start = "result", .len = 6})) {
    if (clause->kind == ND_REQUIRES)
      ERR(c, SEMA_E_RESULT, clause->tok,
          "`result` is the value `%.*s` returns; a `requires` clause is checked "
          "before there is one",
          fn->tok.len, fn->tok.start);
    else
      ERR(c, SEMA_E_RESULT, clause->tok,
          "`result` is the value a function returns, and `%.*s` returns nothing",
          fn->tok.len, fn->tok.start);
    /* said once: not again as an undeclared name (E0070) */
    scope_add(&s, (Token){.kind = TOK_IDENT, .start = "result", .len = 6}, F_LET,
              t_of(T_UNKNOWN), NULL);
  }
  check(&cc, cond);
  need_bool(&cc, cond, SEMA_E_NONBOOL_COND,
            clause->kind == ND_REQUIRES ? "`requires` condition" : "`ensures` condition");
  scope_free(&s);
}

static void check_func(Ctx *c, Node *fn) {
  Scope s;
  scope_init(&s, c->scope);
  Ctx fc = *c;
  fc.scope = &s;
  fc.loop_depth = 0;
  fc.in_lambda = 0;
  fc.fn_throws = (fn->flags & F_THROWS) != 0;
  fc.fn_has_ret = 0;
  fc.fn_ret_tnode = NULL;
  fc.fn_name = fn->tok;
  fc.fn_gens = find_kid_kind(fn, ND_GENERICS);
  fc.fn_never = is_never_fn(fn);
  fc.lambda_ftn = NULL;
  fc.lambda_what = NULL;
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_RET) {
      fc.fn_has_ret = 1;
      if (fn->kids[i]->nkids) fc.fn_ret_tnode = fn->kids[i]->kids[0];
    }

  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_PARAMS) define_params(&fc, fn->kids[i]);
  type_self(c, &s, fn);

  /* a signature reaches for type names as much as a body does (§14) */
  for (int i = 0; i < fn->nkids; i++) {
    if (fn->kids[i]->kind == ND_RET) {
      check_type_visible(&fc, fn->kids[i], 0);
      check_type_declared(&fc, fn->kids[i], 0);
    }
    if (fn->kids[i]->kind != ND_PARAMS) continue;
    Node *ps = fn->kids[i];
    for (int j = 0; j < ps->nkids; j++)
      check_type_visible(&fc, decl_type_node(ps->kids[j]), 0);
  }

  /* `p: T = default` (§7). Checked in the enclosing scope, not the function's:
   * a default is a constant, so it can never mean "another parameter". */
  Node *owner = c->self_type.len ? top_decl(c, ND_STRUCT, c->self_type) : NULL;
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_PARAMS)
      for (int j = 0; j < fn->kids[i]->nkids; j++)
        if (fn->kids[i]->kids[j]->kind == ND_PARAM)
          check_param_default(c, fn, owner, fn->kids[i]->kids[j]);

  int has_body = find_kid_kind(fn, ND_BLOCK) != NULL;
  for (int i = 0; i < fn->nkids; i++) {
    NodeKind k = fn->kids[i]->kind;
    if (k == ND_REQUIRES || k == ND_ENSURES) {
      /* the backends check a clause in the body they emit; with none here (an
       * `@extern` function, a protocol requirement) it was dropped unchecked */
      if (!has_body)
        ERR(c, SEMA_E_CONTRACT_NO_BODY, fn->kids[i]->tok,
            "%s clause on `%.*s` would never be checked: a clause is checked in its "
            "function's body, and `%.*s` has none here (an `@extern` function or a "
            "protocol requirement)",
            k == ND_REQUIRES ? "a `requires`" : "an `ensures`", fn->tok.len, fn->tok.start,
            fn->tok.len, fn->tok.start);
      check_contract(&fc, fn, fn->kids[i]);
    } else if (k == ND_BLOCK) {
      check(&fc, fn->kids[i]);
    }
  }
  check_fn_end(&fc, fn);
  scope_free(&s);
}

/* ------------------------------------------------------------------ */
/* Top level                                                           */
/* ------------------------------------------------------------------ */

/* Record the module a just-defined top-level name belongs to. Called right
 * after a define*(): on a redefinition nothing was added and the first
 * declaration keeps its module. */
static void note_module(Ctx *c, Node *item, int before) {
  if (c->scope->n > before) c->scope->syms[c->scope->n - 1].file = item->file;
}

/* the §5 built-in types: a name every program already has */
static int is_builtin_type_name(Token t) {
  static const char *n[] = {"i8",  "i16",  "i32",   "i64",   "i128", "u8",
                            "u16", "u32",  "u64",   "u128",  "usize", "isize",
                            "f16", "f32",  "f64",   "bool",  "byte", "char",
                            "void", "never", "string", "type"};
  for (size_t i = 0; i < sizeof n / sizeof n[0]; i++)
    if (name_is(t, n[i])) return 1;
  return 0;
}

/* `func byte(b: i64) -> i64` passed `opo check`, and `byte(21)` printed 21 in
 * both backends: a call spelled like a type is the conversion to it, so the
 * function could never be called (F37). Any top-level name a built-in type
 * already has is refused, not just functions: a `struct i32` or a `const u8`
 * would be just as unreachable, or would quietly change what `u8` means. */
static void check_builtin_name(Ctx *c, Token name, const char *what) {
  if (!is_builtin_type_name(name)) return;
  if (!strcmp(what, "function"))
    ERR(c, SEMA_E_BUILTIN_NAME, name,
        "`%.*s` is a built-in type (§5), so a function of that name could never "
        "be called: `%.*s(…)` is the conversion to the type. Give it another name",
        name.len, name.start, name.len, name.start);
  else
    ERR(c, SEMA_E_BUILTIN_NAME, name,
        "`%.*s` is a built-in type (§5), so a %s of that name would make `%.*s` "
        "mean two things. Give it another name",
        name.len, name.start, what, name.len, name.start);
}

static void register_toplevel(Ctx *c, Node *item) {
  int before = c->scope->n;
  switch (item->kind) {
    case ND_FUNC:
    case ND_STRUCT:
    case ND_ENUM:
    case ND_UNION:
    case ND_PROTOCOL:
    case ND_ERRORSET:
      check_builtin_name(c, item->tok, decl_word(c, item->tok));
      define(c, item->tok, item->flags, SEMA_E_DUP);
      note_module(c, item, before);
      return;
    case ND_VARDECL: {
      check_builtin_name(c, item->tok, (item->flags & F_CONST) ? "const" : "binding");
      /* a module-level binding has its declared type wherever it is used, as
       * a local does (`var g: i64 = …` passed to an `i32` parameter used to
       * truncate). One without an annotation gets its initializer's type
       * once every top-level name is known (type_toplevel_bindings). The
       * annotation (`[4]i32`, `*T`, …) is kept for the mutation rules. */
      Node *typenode, *init;
      split_vardecl(item, &typenode, &init);
      define_full(c, item->tok, item->flags, SEMA_E_DUP, type_of_typenode(typenode),
                  typenode);
      note_module(c, item, before);
      Sym *s = c->scope->n > before ? &c->scope->syms[c->scope->n - 1] : NULL;
      if (s && (item->flags & F_CONST) && init) s->cinit = init;
      return;
    }
    case ND_IMPORT: {
      int named = 0, aliased = 0;
      for (int i = 0; i < item->nkids; i++) {
        Node *k = item->kids[i];
        if (k->kind == ND_IMPORT_NAME) { define(c, k->tok, 0, SEMA_E_DUP); named = 1; }
        else if (k->kind == ND_ALIAS) {
          check_builtin_name(c, k->tok, "module alias");
          define(c, k->tok, 0, SEMA_E_DUP);
          aliased = 1;
        }
      }
      if (!named && !aliased) {
        for (int i = 0; i < item->nkids; i++) {
          Node *k = item->kids[i];
          if (k->kind == ND_PATH && k->nkids > 0)
            define(c, k->kids[k->nkids - 1]->tok, 0, SEMA_E_DUP);
        }
      }
      return;
    }
    default:
      return; /* PROFILE, EXTEND, TEST, FUZZ define no reusable name */
  }
}

/* A top-level binding without an annotation has its initializer's type, by
 * the rule a local follows (binding_type). Inferred in declaration order once
 * every top-level name is registered, and quietly: the initializer itself is
 * checked, and reports, with the rest of its declaration (check_item). */
static void type_toplevel_bindings(Ctx *c, Node *root) {
  for (int i = 0; i < root->nkids; i++) {
    Node *item = root->kids[i];
    if (item->kind != ND_VARDECL) continue;
    Node *typenode, *init;
    split_vardecl(item, &typenode, &init);
    if (typenode || !init) continue;
    Sym *s = scope_find_local(c->scope, item->tok);
    if (!s || s->tnode || s->type.kind != T_UNKNOWN) continue;
    const char *saved_file = c->cur_file;
    if (item->file) c->cur_file = item->file;
    s->type = binding_type(c, item, NULL, init, quiet_type(c, init));
    s->tnode = binding_lit_tnode(c, item, NULL, init, 0);
    if (!s->tnode) s->tnode = value_tnode(c, init, 0);
    c->cur_file = saved_file;
  }
}

/* A top-level `let`/`var`/`const`: its initializer is checked against its
 * annotation exactly as a local's is (`var g: u8 = 300` was accepted). */
static void check_toplevel_binding(Ctx *c, Node *item) {
  check_kids(c, item);
  Node *typenode, *init;
  split_vardecl(item, &typenode, &init);
  if (typenode && (!init || init->kind == ND_ATTR)) { /* `var g: NonZero` (§17) */
    char what[160];
    snprintf(what, sizeof what, "`%.*s`", item->tok.len, item->tok.start);
    check_zero_private(c, item->tok, typenode, what);
  }
  if (!init) return;
  Type ity = infer(c, init);
  check_binding_init(c, item, typenode, init, ity);
  check_untyped_binding(c, item, typenode, init, ity);
  binding_lit_tnode(c, item, typenode, init, 1); /* `let xs = [200, 300]` (F49) */
  binding_ptr_annot(c, item, typenode, init);
  binding_f32_annot(c, item, typenode, init, ity);
  check_mut_borrow(c, typenode, init);
}

/* check member initializers/defaults without (re)defining module names */
/* Each `@attr` on a declaration is one §15 gives: `@bogus func f()` passed,
 * and was dropped without a word. (One the backends do not implement is
 * theirs to refuse.) */
static void check_attrs(Ctx *c, Node *decl) {
  static const char *const known[] = {"naked",    "interrupt", "export", "align",
                                      "inline",   "noreturn",  "extern", "section"};
  for (int i = 0; i < decl->nkids; i++) {
    Node *a = decl->kids[i];
    if (a->kind != ND_ATTR) continue;
    int ok = 0;
    for (size_t k = 0; k < sizeof known / sizeof known[0] && !ok; k++)
      ok = name_is(a->tok, known[k]);
    if (!ok)
      ERR(c, SEMA_E_ATTR, a->tok,
          "unknown attribute `@%.*s` (§15: the attributes are `@naked`, `@interrupt`, "
          "`@export`, `@align`, `@inline`, `@noreturn`, `@extern` and `@section`)",
          a->tok.len, a->tok.start);
  }
}

static void check_type_members(Ctx *c, Node *type) {
  for (int i = 0; i < type->nkids; i++) {
    Node *m = type->kids[i];
    check_attrs(c, m); /* a method's, a field's, a member binding's */
    /* a protocol's methods are requirements, with no body of their own */
    if (m->kind == ND_FUNC && type->kind != ND_PROTOCOL) check_fn_body(c, m, 1);
    if (m->kind == ND_FUNC) check_func(c, m);
    else if (m->kind == ND_VARDECL || m->kind == ND_FIELD) check_kids(c, m);
    if (m->kind == ND_FIELD && type->kind == ND_STRUCT) check_field_default(c, type, m);
  }
}

static void check_test(Ctx *c, Node *t) {
  Scope s;
  scope_init(&s, c->scope);
  Ctx tc = *c;
  tc.scope = &s;
  tc.loop_depth = 0;
  tc.in_lambda = 0;
  tc.fn_throws = 1; /* tests/fuzz targets may try/throw freely */
  tc.fn_has_ret = 0;
  for (int i = 0; i < t->nkids; i++) {
    if (t->kids[i]->kind == ND_PARAMS) define_params(&tc, t->kids[i]);
    else if (t->kids[i]->kind == ND_BLOCK) check(&tc, t->kids[i]);
  }
  scope_free(&s);
}

static void check_item(Ctx *c, Node *item) {
  const char *saved_file = c->cur_file;
  if (item->file) c->cur_file = item->file;
  check_item_inner(c, item);
  c->cur_file = saved_file;
}

static void check_item_inner(Ctx *c, Node *item) {
  check_attrs(c, item);
  switch (item->kind) {
    case ND_FUNC:
      check_fn_body(c, item, 0);
      check_func(c, item);
      break;
    case ND_STRUCT:
    case ND_EXTEND:
    case ND_PROTOCOL: {
      Token saved = c->self_type;
      c->self_type = item->tok;
      check_type_members(c, item);
      c->self_type = saved;
      break;
    }
    case ND_VARDECL: check_toplevel_binding(c, item); break; /* already registered */
    case ND_TEST:
    case ND_FUZZ: check_test(c, item); break;
    default: break;
  }
}

/* every untyped `const` declaration no backend can store, out of its block */
static void drop_decls(SemaTables *t, Node *n, int depth) {
  if (!n || depth > 200) return;
  int w = 0;
  for (int i = 0; i < n->nkids; i++) {
    Node *k = n->kids[i];
    int gone = 0;
    for (int j = 0; j < t->ndrop && !gone; j++) gone = t->drop[j] == k;
    if (gone) continue;
    drop_decls(t, k, depth + 1);
    n->kids[w++] = k;
  }
  n->nkids = w;
}

/* Write every constant that got a type back as its literal (§6): `1 << 63` at
 * a `u64` becomes `9223372036854775808`, a negative value `-` over one. The
 * literal keeps the place the expression had, for a backend's diagnostics. */
static void apply_folds(SemaTables *t) {
  /* an unannotated `let xs = [200, 300]` gets the type sema gave it (F49) */
  for (int i = 0; i + 1 < t->nannot; i += 2) {
    Node *d = t->annot[i], *tn = t->annot[i + 1];
    node_add(d, tn);
    if (d->nkids >= 2) { /* `name: T = init`, as the parser builds it */
      d->kids[d->nkids - 1] = d->kids[d->nkids - 2];
      d->kids[d->nkids - 2] = tn;
    }
  }
  free(t->annot);
  /* a generic call gets the type arguments sema checked it with (F7) */
  for (int i = 0; i + 1 < t->ngcall; i += 2) {
    Node *call = t->gcall[i], *callee = call->kids[0];
    if (callee->kind != ND_IDENT) { node_free(t->gcall[i + 1]); continue; }
    callee->kind = ND_GENERIC;
    node_add(callee, t->gcall[i + 1]);
  }
  free(t->gcall);
  /* an expression-bodied lambda gets its result type: [params, ret, body] */
  for (int i = 0; i + 1 < t->nlamret; i += 2) {
    Node *lam = t->lamret[i], *r = node_new(ND_RET, lam->tok);
    r->file = lam->file;
    node_add(r, t->lamret[i + 1]);
    node_add(lam, r);
    lam->kids[lam->nkids - 1] = lam->kids[lam->nkids - 2];
    lam->kids[lam->nkids - 2] = r;
  }
  free(t->lamret);
  /* a value first, then the conversion around it: a constant that becomes a
   * literal and also takes a type (`10 + 10` → `20` → `i8(20)`) */
  for (int pass = 0; pass < 2; pass++)
  for (int i = 0; i < t->nfolds; i++) {
    Fold *f = &t->folds[i];
    if ((f->kind == ND_CALL) != pass) continue;
    Node *n = f->n;
    Token lit = f->at;
    lit.start = f->text; /* owned by the tree from here on */
    lit.len = (int)strlen(f->text);
    if (f->kind == ND_CALL) { /* `1` → `u8(1)`: the type a shift's constant takes */
      Node *k = node_new(n->kind, n->tok);
      k->flags = n->flags;
      k->label = n->label;
      k->file = n->file;
      for (int j = 0; j < n->nkids; j++) node_add(k, n->kids[j]);
      lit.kind = TOK_IDENT;
      Node *callee = node_new(ND_IDENT, lit), *arg = node_new(ND_ARG, f->at);
      callee->file = arg->file = n->file;
      node_add(arg, k);
      n->nkids = 0;
      n->kind = ND_CALL;
      n->flags = F_ARGSFILLED; /* a conversion: nothing to bind */
      n->tok = f->at;
      node_add(n, callee);
      node_add(n, arg);
      continue;
    }
    n->nkids = 0;
    n->flags &= ~F_COMP;
    if (f->kind == ND_BOOL) {
      lit.kind = f->text[0] == 't' ? TOK_KW_TRUE : TOK_KW_FALSE;
      n->kind = ND_BOOL;
      n->tok = lit;
      continue;
    }
    lit.kind = f->kind == ND_INT ? TOK_INT : TOK_FLOAT;
    if (!f->neg) {
      n->kind = f->kind;
      n->tok = lit;
      continue;
    }
    Node *k = node_new(f->kind, lit);
    k->file = n->file;
    Token minus = f->at;
    minus.kind = TOK_MINUS;
    minus.start = "-";
    minus.len = 1;
    n->kind = ND_UNARY;
    n->tok = minus;
    node_add(n, k);
  }
  free(t->folds);
  if (t->ndrop) drop_decls(t, t->root, 0);
  free(t->drop);
  free(t->reported);
}

int sema_analyze(const char *path, Node *root, Diagnostics *out) {
  Scope module;
  scope_init(&module, NULL);
  SemaTables tables = {0};
  tables.root = root;
  tables.module = &module;
  Ctx c = {.d = out, .scope = &module, .t = &tables};
  tables.main_d = out;
  (void)path;

  c.cur_file = root->file;

  collect_signatures(&c, root); /* slice 3: signatures first, for cross-item flow */
  for (int i = 0; i < root->nkids; i++) register_toplevel(&c, root->kids[i]);
  type_toplevel_bindings(&c, root);
  for (int i = 0; i < root->nkids; i++) check_item(&c, root->kids[i]);
  apply_folds(&tables);

  scope_free(&module);
  for (int i = 0; i < tables.nmade; i++) node_free(tables.made[i]);
  free(tables.made);
  for (int i = 0; i < tables.nstructs; i++) {
    free(tables.structs[i].fields);
    free(tables.structs[i].methods);
  }
  free(tables.structs);
  free(tables.fns);
  free(tables.enums);
  return out->error_count;
}
