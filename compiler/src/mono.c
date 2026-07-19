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
  Generic gens[64];
  int ngen;
  Token allparams[128]; /* every type-parameter name in the program */
  int nallparams;
  char *done[256];      /* mangled names already materialized */
  int ndone;
  Node *monos[256];     /* generated specialized decls */
  int nmono;
} Mono;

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

/* "Box" + <i32,string> -> "Box_i32_string" (owned token). `args` is TYPE_ARGS */
static Token mangle(Token base, Node *args) {
  char buf[256];
  int n = 0;
  n += snprintf(buf + n, sizeof(buf) - n, "%.*s", base.len, base.start);
  for (int i = 0; i < args->nkids; i++) {
    Token a = args->kids[i]->tok;
    n += snprintf(buf + n, sizeof(buf) - n, "_%.*s", a.len, a.start);
  }
  return tok_owned(buf, n);
}

/* ------------------------------------------------------------------ */
/* substitution: param name -> concrete type token                     */
/* ------------------------------------------------------------------ */

typedef struct { Token param, concrete; } Bind;

/* replace, in place, every TYPE_NAME/IDENT/GENERIC token that names a bound
 * parameter with its concrete type token */
static void subst(Node *n, Bind *b, int nb) {
  if (!n) return;
  if (n->kind == ND_TYPE_NAME || n->kind == ND_IDENT || n->kind == ND_GENERIC) {
    for (int i = 0; i < nb; i++)
      if (tok_eq(n->tok, b[i].param)) { n->tok = b[i].concrete; break; }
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

/* ------------------------------------------------------------------ */
/* driver                                                              */
/* ------------------------------------------------------------------ */

void monomorphize(Node *root) {
  Mono *m = calloc(1, sizeof(Mono));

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
  if (m->ngen == 0) { free(m); return; }

  /* 2. materialize every concrete instantiation (worklist to fixpoint) */
  for (int i = 0; i < root->nkids; i++) collect(m, root->kids[i]);

  /* 3. rewrite all instantiation sites (original code + specializations) */
  for (int i = 0; i < root->nkids; i++) rewrite(m, root->kids[i]);
  for (int i = 0; i < m->nmono; i++) rewrite(m, m->monos[i]);

  /* 4. drop the generic declarations, keep everything else */
  int w = 0;
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    int is_generic_decl =
        (it->kind == ND_STRUCT || it->kind == ND_FUNC) &&
        find_child(it, ND_GENERICS) != NULL;
    if (!is_generic_decl) root->kids[w++] = it;
  }
  root->nkids = w;

  /* 5. append the specializations */
  for (int i = 0; i < m->nmono; i++) node_add(root, m->monos[i]);

  free(m);
}
