#include "sema.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Scopes                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
  Token name;
  int flags; /* binding flags: F_VAR means mutable; otherwise immutable */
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
static void scope_add(Scope *s, Token t, int flags) {
  if (s->n == s->cap) {
    s->cap = s->cap ? s->cap * 2 : 8;
    s->syms = realloc(s->syms, (size_t)s->cap * sizeof(Sym));
  }
  s->syms[s->n].name = t;
  s->syms[s->n].flags = flags;
  s->n++;
}

/* ------------------------------------------------------------------ */
/* Analysis context                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
  Diagnostics *d;
  Scope *scope;
  int loop_depth;
  int fn_throws;  /* may the current function emit errors? */
  int fn_has_ret; /* does it declare a `-> T` return type? */
  int in_lambda;  /* inside a lambda body (relax throw/try checks) */
} Ctx;

#define ERR(c, code, tok, ...)                                                  \
  diag_add((c)->d, DIAG_ERROR, (code), (tok), __VA_ARGS__)

static void define(Ctx *c, Token t, int flags, int dup_code) {
  if (scope_find_local(c->scope, t)) {
    ERR(c, dup_code, t, "redefinition of `%.*s`", t.len, t.start);
    return;
  }
  scope_add(c->scope, t, flags);
}

/* ------------------------------------------------------------------ */
/* Walk                                                                */
/* ------------------------------------------------------------------ */

static void check(Ctx *c, Node *n);
static void check_func(Ctx *c, Node *fn);

static void check_kids(Ctx *c, Node *n) {
  for (int i = 0; i < n->nkids; i++) check(c, n->kids[i]);
}

/* define each parameter in a PARAMS node, and check any default exprs */
static void define_params(Ctx *c, Node *params) {
  for (int j = 0; j < params->nkids; j++) {
    Node *p = params->kids[j];
    define(c, p->tok, F_LET, SEMA_E_DUP_PARAM);
    for (int q = 0; q < p->nkids; q++) check(c, p->kids[q]); /* default expr */
  }
}

static void check(Ctx *c, Node *n) {
  if (!n) return;
  switch (n->kind) {
    case ND_BLOCK: {
      Scope s;
      scope_init(&s, c->scope);
      Scope *saved = c->scope;
      c->scope = &s;
      check_kids(c, n);
      c->scope = saved;
      scope_free(&s);
      return;
    }
    case ND_VARDECL: {
      check_kids(c, n); /* type node is a no-op; init expr is checked */
      define(c, n->tok, n->flags, SEMA_E_DUP);
      return;
    }
    case ND_ASSIGN: {
      check_kids(c, n);
      if (n->nkids >= 1 && n->kids[0]->kind == ND_IDENT) {
        Sym *s = scope_lookup(c->scope, n->kids[0]->tok);
        if (s && !(s->flags & F_VAR)) {
          Token t = n->kids[0]->tok;
          ERR(c, SEMA_E_IMMUTABLE, t,
              "cannot assign to immutable binding `%.*s` (declare it with `var`)",
              t.len, t.start);
        }
      }
      return;
    }
    case ND_BREAK:
    case ND_CONTINUE: {
      if (c->loop_depth == 0)
        ERR(c, SEMA_E_LOOPCTL, n->tok, "`%s` outside of a loop",
            n->kind == ND_BREAK ? "break" : "continue");
      check_kids(c, n);
      return;
    }
    case ND_WHILE: {
      check(c, n->kids[0]);
      c->loop_depth++;
      check(c, n->kids[1]);
      c->loop_depth--;
      return;
    }
    case ND_LOOP: {
      c->loop_depth++;
      check_kids(c, n);
      c->loop_depth--;
      return;
    }
    case ND_FOR: {
      Scope s;
      scope_init(&s, c->scope);
      Scope *saved = c->scope;
      c->scope = &s;
      Node *pat = n->kids[0];
      if (pat->kind == ND_FORPAT) {
        for (int i = 0; i < pat->nkids; i++)
          define(c, pat->kids[i]->tok, F_LET, SEMA_E_DUP);
      } else {
        define(c, pat->tok, F_LET, SEMA_E_DUP);
      }
      check(c, n->kids[1]); /* iterable */
      c->loop_depth++;
      check(c, n->kids[2]); /* body */
      c->loop_depth--;
      c->scope = saved;
      scope_free(&s);
      return;
    }
    case ND_IFLET: {
      check(c, n->kids[0]); /* the optional expression */
      Scope s;
      scope_init(&s, c->scope);
      Scope *saved = c->scope;
      c->scope = &s;
      define(c, n->tok, F_LET, SEMA_E_DUP); /* the bound name */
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
      if (n->nkids > 0 && !c->fn_has_ret)
        ERR(c, SEMA_E_RET_VALUE, n->tok,
            "returning a value from a function with no return type");
      if (n->nkids == 0 && c->fn_has_ret)
        ERR(c, SEMA_E_RET_MISSING, n->tok, "missing return value");
      check_kids(c, n);
      return;
    }
    case ND_CATCH: {
      check(c, n->kids[0]);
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
      Scope s;
      scope_init(&s, c->scope);
      Scope *saved = c->scope;
      c->scope = &s;
      define_params(c, n->kids[0]);
      int was = c->in_lambda;
      c->in_lambda = 1;
      check(c, n->kids[1]); /* body */
      c->in_lambda = was;
      c->scope = saved;
      scope_free(&s);
      return;
    }
    case ND_FUNC:
      check_func(c, n);
      return;

    /* type nodes carry no value-expressions to analyze (array sizes excepted) */
    case ND_TYPE_NAME:
    case ND_TYPE_OPTIONAL:
    case ND_TYPE_PTR:
    case ND_TYPE_MANYPTR:
    case ND_TYPE_SLICE:
    case ND_TYPE_FUNC:
    case ND_TYPE_MEMBER:
    case ND_TYPE_ARGS:
    case ND_RET:
      return;
    case ND_TYPE_ARRAY:
      if (n->nkids > 0) check(c, n->kids[0]); /* the length expression */
      return;

    default:
      check_kids(c, n);
      return;
  }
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
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_RET) fc.fn_has_ret = 1;

  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_PARAMS) define_params(&fc, fn->kids[i]);

  for (int i = 0; i < fn->nkids; i++) {
    NodeKind k = fn->kids[i]->kind;
    if (k == ND_REQUIRES || k == ND_ENSURES || k == ND_BLOCK)
      check(&fc, fn->kids[i]);
  }
  scope_free(&s);
}

/* ------------------------------------------------------------------ */
/* Top level                                                           */
/* ------------------------------------------------------------------ */

static void register_toplevel(Ctx *c, Node *item) {
  switch (item->kind) {
    case ND_FUNC:
    case ND_STRUCT:
    case ND_ENUM:
    case ND_UNION:
    case ND_PROTOCOL:
    case ND_ERRORSET:
    case ND_VARDECL:
      define(c, item->tok, item->flags, SEMA_E_DUP);
      return;
    case ND_IMPORT: {
      int named = 0, aliased = 0;
      for (int i = 0; i < item->nkids; i++) {
        Node *k = item->kids[i];
        if (k->kind == ND_IMPORT_NAME) { define(c, k->tok, 0, SEMA_E_DUP); named = 1; }
        else if (k->kind == ND_ALIAS) { define(c, k->tok, 0, SEMA_E_DUP); aliased = 1; }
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

/* check member initializers/defaults without (re)defining module names */
static void check_type_members(Ctx *c, Node *type) {
  for (int i = 0; i < type->nkids; i++) {
    Node *m = type->kids[i];
    if (m->kind == ND_FUNC) check_func(c, m);
    else if (m->kind == ND_VARDECL || m->kind == ND_FIELD) check_kids(c, m);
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
  switch (item->kind) {
    case ND_FUNC: check_func(c, item); break;
    case ND_STRUCT:
    case ND_EXTEND:
    case ND_PROTOCOL: check_type_members(c, item); break;
    case ND_VARDECL: check_kids(c, item); break; /* init only; already registered */
    case ND_TEST:
    case ND_FUZZ: check_test(c, item); break;
    default: break;
  }
}

int sema_analyze(const char *path, Node *root, Diagnostics *out) {
  Scope module;
  scope_init(&module, NULL);
  Ctx c = {.d = out, .scope = &module};
  (void)path;

  for (int i = 0; i < root->nkids; i++) register_toplevel(&c, root->kids[i]);
  for (int i = 0; i < root->nkids; i++) check_item(&c, root->kids[i]);

  scope_free(&module);
  return out->error_count;
}
