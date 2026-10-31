#include "parser.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Parser state                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
  TokenList toks;
  int pos;
  const char *path;
  int error_count;
  int no_struct_lit; /* when set, `{` after a primary is NOT a struct literal */
  int lex_echo;      /* parse errors at a lexer-error token (already reported) */
  int quiet;         /* > 0 while parsing speculatively: count errors, print none */
  int half_gt;       /* index of a `>>` whose left `>` has been consumed, or -1 */
} P;

static Token cur(P *p) { return p->toks.data[p->pos]; }
static Token peek(P *p, int n) {
  int i = p->pos + n;
  if (i >= p->toks.count) i = p->toks.count - 1;
  return p->toks.data[i];
}
static int at(P *p, TokenKind k) { return cur(p).kind == k; }
static int at_end(P *p) { return at(p, TOK_EOF_); }
static Token advance(P *p) {
  Token t = cur(p);
  if (!at_end(p)) p->pos++;
  return t;
}
static int match(P *p, TokenKind k) {
  if (at(p, k)) {
    advance(p);
    return 1;
  }
  return 0;
}
static int tok_is(Token t, const char *word) {
  size_t n = strlen(word);
  return (size_t)t.len == n && memcmp(t.start, word, n) == 0;
}
/* contextual keyword (a plain identifier used in keyword position) */
static int match_word(P *p, const char *word) {
  if (at(p, TOK_IDENT) && tok_is(cur(p), word)) {
    advance(p);
    return 1;
  }
  return 0;
}

static void error_at(P *p, Token t, const char *msg) {
  if (p->quiet) { /* a speculative parse that will backtrack */
    p->error_count++;
    return;
  }
  if (t.kind == TOK_ERROR) { /* the lexer error was reported up front */
    p->error_count++;
    p->lex_echo++;
    return;
  }
  fprintf(stderr, "%s:%d:%d: error: %s (near '%.*s')\n", p->path, t.line, t.col,
          msg, t.len ? t.len : 1, t.len ? t.start : "?");
  p->error_count++;
}

static int expect(P *p, TokenKind k, const char *msg) {
  if (at(p, k)) {
    advance(p);
    return 1;
  }
  error_at(p, cur(p), msg);
  return 0;
}

/* `List<List<i64>>` closes two type-argument lists with one `>>`, which the
 * lexer must read as a shift — it cannot know. So the parser consumes `>>` in
 * halves: the inner close takes the left `>` and leaves the token in place, the
 * outer close takes the right one and moves on. `half_gt` records which token
 * is half-consumed, and a rewind drops it, so a speculative parse that
 * backtracks leaves `a >> b` a shift. */
static int at_gt(P *p) { return at(p, TOK_GT) || at(p, TOK_SHR); }
static int eat_gt(P *p, const char *msg) {
  if (at(p, TOK_SHR)) {
    if (p->half_gt == p->pos) { p->half_gt = -1; advance(p); }
    else p->half_gt = p->pos;
    return 1;
  }
  return expect(p, TOK_GT, msg);
}
/* rewind a speculative parse, forgetting any half-consumed `>>` inside it */
static void rewind_to(P *p, int save) {
  p->pos = save;
  if (p->half_gt >= save) p->half_gt = -1;
}

/* Skip ahead to a plausible recovery point after an error. */
static void synchronize(P *p) {
  while (!at_end(p)) {
    switch (cur(p).kind) {
      case TOK_KW_FUNC: case TOK_KW_STRUCT: case TOK_KW_ENUM:
      case TOK_KW_UNION: case TOK_KW_PROTOCOL: case TOK_KW_EXTEND:
      case TOK_KW_IMPORT: case TOK_KW_PUB: case TOK_KW_TEST:
      case TOK_KW_FUZZ: case TOK_KW_CONST: case TOK_KW_PROFILE:
      case TOK_AT: case TOK_RBRACE:
        return;
      default: advance(p);
    }
  }
}

/* ------------------------------------------------------------------ */
/* Forward decls                                                       */
/* ------------------------------------------------------------------ */

static Node *parse_type(P *p);
static Node *parse_expr(P *p);
static Node *parse_block(P *p);
static Node *parse_stmt(P *p);
static Node *parse_item(P *p);
static Node *parse_member(P *p);

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

/* `<` T (, T)* `>` — only valid in type position. */
static Node *parse_type_args(P *p) {
  Node *args = node_new(ND_TYPE_ARGS, cur(p));
  advance(p); /* '<' */
  if (!at_gt(p)) {
    do {
      node_add(args, parse_type(p));
    } while (match(p, TOK_COMMA));
  }
  eat_gt(p, "expected '>' to close type arguments");
  return args;
}

static Node *parse_core_type(P *p) {
  Token t = cur(p);

  if (match(p, TOK_STAR)) {
    Node *n = node_new(ND_TYPE_PTR, t);
    if (match(p, TOK_KW_CONST)) n->flags |= F_PTRCONST;
    if (match(p, TOK_KW_VOLATILE)) n->flags |= F_VOLATILE;
    node_add(n, parse_core_type(p));
    return n;
  }
  if (match(p, TOK_LBRACKET)) {
    if (match(p, TOK_STAR)) { /* [*]T many-item pointer */
      expect(p, TOK_RBRACKET, "expected ']' after '[*'");
      Node *n = node_new(ND_TYPE_MANYPTR, t);
      node_add(n, parse_core_type(p));
      return n;
    }
    if (match(p, TOK_RBRACKET)) { /* []T slice */
      Node *n = node_new(ND_TYPE_SLICE, t);
      if (match(p, TOK_KW_CONST)) n->flags |= F_SLICECONST;
      node_add(n, parse_core_type(p));
      return n;
    }
    Node *n = node_new(ND_TYPE_ARRAY, t); /* [N]T */
    node_add(n, parse_expr(p));
    expect(p, TOK_RBRACKET, "expected ']' after array length");
    node_add(n, parse_core_type(p));
    return n;
  }
  if (match(p, TOK_KW_FUNC)) {
    Node *n = node_new(ND_TYPE_FUNC, t);
    expect(p, TOK_LPAREN, "expected '(' in function type");
    if (!at(p, TOK_RPAREN)) {
      do {
        node_add(n, parse_type(p));
      } while (match(p, TOK_COMMA));
    }
    expect(p, TOK_RPAREN, "expected ')' in function type");
    if (match(p, TOK_ARROW)) {
      Node *ret = node_new(ND_RET, cur(p));
      node_add(ret, parse_type(p));
      node_add(n, ret);
    }
    return n;
  }
  if (at(p, TOK_IDENT) || at(p, TOK_KW_SELF) || at(p, TOK_KW_TYPE)) {
    /* `type` is the type-of-types — usable as a type name (comp T: type). */
    Node *n = node_new(ND_TYPE_NAME, advance(p));
    if (at(p, TOK_LT)) node_add(n, parse_type_args(p));
    /* dotted path: a.b.C */
    while (at(p, TOK_DOT) && peek(p, 1).kind == TOK_IDENT) {
      advance(p); /* '.' */
      Node *m = node_new(ND_TYPE_MEMBER, advance(p));
      node_add(m, n);
      if (at(p, TOK_LT)) node_add(m, parse_type_args(p));
      n = m;
    }
    return n;
  }

  error_at(p, t, "expected a type");
  advance(p);
  return node_new(ND_TYPE_NAME, t);
}

static Node *parse_type(P *p) {
  Node *t = parse_core_type(p);
  while (at(p, TOK_QUESTION)) { /* postfix ? binds outermost: *Node? = (*Node)? */
    Node *opt = node_new(ND_TYPE_OPTIONAL, advance(p));
    node_add(opt, t);
    t = opt;
  }
  return t;
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static int infix_prec(TokenKind k) {
  switch (k) {
    case TOK_KW_ORELSE: return 1;
    case TOK_PIPEPIPE: return 2;
    case TOK_AMPAMP: return 3;
    case TOK_EQEQ: case TOK_BANGEQ: return 4;
    case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: return 5;
    case TOK_RANGE_HALF: case TOK_RANGE_CLOSED: return 6;
    case TOK_PIPE: return 7;
    case TOK_CARET: return 8;
    case TOK_AMP: return 9;
    case TOK_SHL: case TOK_SHR: return 10;
    case TOK_PLUS: case TOK_MINUS: case TOK_PLUSPCT: case TOK_MINUSPCT:
      return 11;
    case TOK_STAR: case TOK_SLASH: case TOK_PERCENT: case TOK_STARPCT:
      return 12;
    default: return 0;
  }
}

static Node *parse_unary(P *p);

/* `Ident < TypeArgs >` followed by `(`, `{`, or `.` → generic instantiation.
 * Otherwise `<` is a comparison; backtrack. */
static Node *try_generic(P *p) {
  int save = p->pos;
  Token name = advance(p); /* ident */
  advance(p);              /* '<' */
  /* parse a comma-separated type list, bailing on anything unexpected */
  for (;;) {
    /* a type starts with one of these; keep it permissive */
    if (!(at(p, TOK_IDENT) || at(p, TOK_STAR) || at(p, TOK_LBRACKET) ||
          at(p, TOK_KW_FUNC) || at(p, TOK_KW_SELF))) {
      rewind_to(p, save);
      return NULL;
    }
    int before = p->error_count;
    p->quiet++; /* `a < b, c <= d` is not a type list: fail silently */
    parse_type(p);
    p->quiet--;
    if (p->error_count != before) { rewind_to(p, save); p->error_count = before; return NULL; }
    if (match(p, TOK_COMMA)) continue;
    break;
  }
  if (!at_gt(p)) { rewind_to(p, save); return NULL; }
  eat_gt(p, "expected '>' to close type arguments");
  if (!(at(p, TOK_LPAREN) || at(p, TOK_LBRACE) || at(p, TOK_DOT))) {
    rewind_to(p, save);
    return NULL;
  }
  /* commit: re-parse the args cleanly into the node */
  rewind_to(p, save);
  Node *g = node_new(ND_GENERIC, name);
  advance(p); /* ident */
  node_add(g, parse_type_args(p));
  (void)name;
  return g;
}

/* `(params) =>` is a lambda; otherwise grouping/tuple. Returns NULL if not a
 * lambda (caller backtracks). */
static Node *try_lambda(P *p) {
  int save = p->pos;
  Token lp = cur(p);
  advance(p); /* '(' */
  Node *params = node_new(ND_PARAMS, lp);
  if (!at(p, TOK_RPAREN)) {
    do {
      if (!(at(p, TOK_IDENT) || at(p, TOK_KW_SELF))) { rewind_to(p, save); node_free(params); return NULL; }
      Node *param = node_new(ND_PARAM, advance(p));
      if (match(p, TOK_COLON)) node_add(param, parse_type(p));
      node_add(params, param);
    } while (match(p, TOK_COMMA));
  }
  if (!match(p, TOK_RPAREN) || !at(p, TOK_FATARROW)) {
    p->pos = save;
    node_free(params);
    return NULL;
  }
  advance(p); /* '=>' */
  Node *lam = node_new(ND_LAMBDA, lp);
  node_add(lam, params);
  node_add(lam, at(p, TOK_LBRACE) ? parse_block(p) : parse_expr(p));
  return lam;
}

static Node *parse_if(P *p);
static Node *parse_switch(P *p);

static Node *parse_primary(P *p) {
  Token t = cur(p);
  switch (t.kind) {
    case TOK_INT: advance(p); return node_new(ND_INT, t);
    case TOK_FLOAT: advance(p); return node_new(ND_FLOAT, t);
    case TOK_STRING: advance(p); return node_new(ND_STRING, t);
    case TOK_RAWSTR: advance(p); return node_new(ND_RAWSTRING, t);
    case TOK_CHAR: advance(p); return node_new(ND_CHAR, t);
    case TOK_KW_TRUE: case TOK_KW_FALSE: advance(p); return node_new(ND_BOOL, t);
    case TOK_KW_NULL: advance(p); return node_new(ND_NULLLIT, t);
    case TOK_KW_UNREACHABLE: advance(p); return node_new(ND_UNREACHABLE, t);
    case TOK_KW_SELF: advance(p); return node_new(ND_SELF, t);
    /* `assert` is a keyword but used call-style: assert(cond). Treat the name
     * as an identifier so postfix `(...)` forms the call. */
    case TOK_KW_ASSERT: advance(p); return node_new(ND_IDENT, t);
    /* `error.Foo` is an error value; treat `error` as a name here. */
    case TOK_KW_ERROR: advance(p); return node_new(ND_IDENT, t);
    case TOK_KW_IF: return parse_if(p);
    case TOK_KW_SWITCH: return parse_switch(p);
    /* `loop { ... break v ... }` in value position (§8) */
    case TOK_KW_LOOP: {
      advance(p);
      Node *n = node_new(ND_LOOP, t);
      n->flags |= F_LOOPVAL;
      node_add(n, parse_block(p));
      return n;
    }
    case TOK_KW_STRUCT: { /* an anonymous struct *type* as a value (types-as-values) */
      advance(p); /* 'struct' */
      Node *s = node_new(ND_STRUCT, t);
      expect(p, TOK_LBRACE, "expected '{' to open struct type");
      while (!at(p, TOK_RBRACE) && !at_end(p)) {
        node_add(s, parse_member(p));
        match(p, TOK_COMMA);
      }
      expect(p, TOK_RBRACE, "expected '}' to close struct type");
      return s;
    }
    case TOK_DOT: { /* leading-dot enum shorthand: `.aarch64` */
      advance(p);
      Token name = cur(p);
      expect(p, TOK_IDENT, "expected a name after '.'");
      return node_new(ND_IDENT, name);
    }
    case TOK_IDENT:
      /* `outer: loop { ... }` — a labeled loop in value position, so a nested
       * loop can `break :outer v` out to it. Only `loop` produces a value, so
       * only `loop` is accepted here; `for`/`while` labels are statements. */
      if (peek(p, 1).kind == TOK_COLON && peek(p, 2).kind == TOK_KW_LOOP) {
        Token lbl = advance(p); /* the label name */
        advance(p);             /* ':' */
        Node *n = parse_primary(p);
        n->label = lbl;
        return n;
      }
      if (peek(p, 1).kind == TOK_LT) {
        Node *g = try_generic(p);
        if (g) return g;
      }
      advance(p);
      return node_new(ND_IDENT, t);
    case TOK_LPAREN: {
      Node *lam = try_lambda(p);
      if (lam) return lam;
      advance(p); /* '(' */
      Node *e = parse_expr(p);
      if (at(p, TOK_COMMA)) { /* tuple */
        Node *tup = node_new(ND_TUPLE, t);
        node_add(tup, e);
        while (match(p, TOK_COMMA) && !at(p, TOK_RPAREN))
          node_add(tup, parse_expr(p));
        e = tup;
      }
      expect(p, TOK_RPAREN, "expected ')'");
      return e;
    }
    case TOK_LBRACKET: { /* array literal */
      Node *arr = node_new(ND_ARRAYLIT, t);
      advance(p);
      if (!at(p, TOK_RBRACKET)) {
        do {
          if (at(p, TOK_RBRACKET)) break; /* trailing comma */
          node_add(arr, parse_expr(p));
        } while (match(p, TOK_COMMA));
      }
      expect(p, TOK_RBRACKET, "expected ']' to close array literal");
      return arr;
    }
    default:
      error_at(p, t, "expected an expression");
      advance(p);
      return node_new(ND_IDENT, t);
  }
}

/* struct literal: `Type { field: expr, ... }` */
static Node *parse_struct_lit(P *p, Node *type) {
  Node *lit = node_new(ND_STRUCTLIT, cur(p));
  node_add(lit, type);
  advance(p); /* '{' */
  while (!at(p, TOK_RBRACE) && !at_end(p)) {
    if (at(p, TOK_IDENT) && peek(p, 1).kind == TOK_COLON) {
      Node *fi = node_new(ND_FIELDINIT, advance(p));
      advance(p); /* ':' */
      node_add(fi, parse_expr(p));
      node_add(lit, fi);
    } else {
      node_add(lit, parse_expr(p)); /* positional */
    }
    if (!match(p, TOK_COMMA)) break;
  }
  expect(p, TOK_RBRACE, "expected '}' to close struct literal");
  return lit;
}

static int is_type_like(NodeKind k) {
  return k == ND_IDENT || k == ND_GENERIC || k == ND_MEMBER;
}

static Node *parse_call_args(P *p, Node *callee) {
  Node *call = node_new(ND_CALL, cur(p));
  node_add(call, callee);
  advance(p); /* '(' */
  if (!at(p, TOK_RPAREN)) {
    do {
      if (at(p, TOK_RPAREN)) break; /* trailing comma */
      Node *arg = node_new(ND_ARG, cur(p));
      if (at(p, TOK_IDENT) && peek(p, 1).kind == TOK_COLON) {
        arg->tok = advance(p); /* name */
        arg->flags |= F_NAMED;
        advance(p); /* ':' */
      }
      node_add(arg, parse_expr(p));
      node_add(call, arg);
    } while (match(p, TOK_COMMA));
  }
  expect(p, TOK_RPAREN, "expected ')' to close call");
  return call;
}

/* every argument of a call is a bare identifier (a plausible type name) —
 * used to recognize `Name(T, U){…}` call-style generic instantiation. */
static int all_type_args(Node *call) {
  for (int i = 1; i < call->nkids; i++) {
    Node *arg = call->kids[i];
    Node *val = (arg->kind == ND_ARG && arg->nkids > 0) ? arg->kids[0] : arg;
    if (val->kind != ND_IDENT) return 0;
  }
  return call->nkids >= 2;
}

static Node *parse_postfix(P *p) {
  Node *e = parse_primary(p);
  for (;;) {
    if (at(p, TOK_LPAREN)) {
      e = parse_call_args(p, e);
    } else if (at(p, TOK_LBRACKET)) {
      Node *idx = node_new(ND_INDEX, cur(p));
      advance(p);
      node_add(idx, e);
      node_add(idx, parse_expr(p));
      expect(p, TOK_RBRACKET, "expected ']' to close index");
      e = idx;
    } else if (at(p, TOK_DOT)) {
      advance(p);
      Node *m = node_new(ND_MEMBER, cur(p));
      expect(p, TOK_IDENT, "expected field name after '.'");
      node_add(m, e);
      e = m;
    } else if (at(p, TOK_QUESTIONDOT)) {
      advance(p);
      Node *m = node_new(ND_OPTMEMBER, cur(p));
      expect(p, TOK_IDENT, "expected field name after '?.'");
      node_add(m, e);
      e = m;
    } else if (at(p, TOK_LBRACE) && !p->no_struct_lit && is_type_like(e->kind)) {
      e = parse_struct_lit(p, e);
    } else if (at(p, TOK_LBRACE) && !p->no_struct_lit && e->kind == ND_CALL &&
               e->nkids >= 2 && e->kids[0]->kind == ND_IDENT &&
               all_type_args(e)) {
      /* Name(T, …){ … } — call-style generic instantiation (types-as-values):
       * rewrite to the same GENERIC struct-literal shape as Name<T, …>{ … }. */
      Node *gen = node_new(ND_GENERIC, e->kids[0]->tok);
      Node *targs = node_new(ND_TYPE_ARGS, e->kids[0]->tok);
      for (int i = 1; i < e->nkids; i++) {
        Node *arg = e->kids[i];
        Node *val = (arg->kind == ND_ARG && arg->nkids > 0) ? arg->kids[0] : arg;
        node_add(targs, node_new(ND_TYPE_NAME, val->tok));
      }
      node_add(gen, targs);
      e = parse_struct_lit(p, gen);
    } else {
      break;
    }
  }
  return e;
}

static Node *parse_unary(P *p) {
  Token t = cur(p);
  if (t.kind == TOK_KW_TRY) {
    advance(p);
    Node *n = node_new(ND_TRY, t);
    node_add(n, parse_unary(p));
    return n;
  }
  if (t.kind == TOK_KW_THROW) { /* `throw x` is usable as an expression (e.g. orelse throw) */
    advance(p);
    Node *n = node_new(ND_THROW, t);
    node_add(n, parse_unary(p));
    return n;
  }
  if (t.kind == TOK_BANG || t.kind == TOK_MINUS || t.kind == TOK_TILDE ||
      t.kind == TOK_AMP || t.kind == TOK_STAR || t.kind == TOK_CHANARROW) {
    advance(p);
    Node *n = node_new(ND_UNARY, t); /* <- is the channel-receive prefix */
    node_add(n, parse_unary(p));
    return n;
  }
  return parse_postfix(p);
}

static Node *parse_binary(P *p, int min_prec) {
  Node *left = parse_unary(p);
  for (;;) {
    Token op = cur(p);
    int prec = infix_prec(op.kind);
    if (prec == 0 || prec < min_prec) break;
    /* "A newline ends a statement" (SYNTAX.md §2). An operator that starts a
       new line is not a continuation — it begins the next statement. Without
       this, `*p = 9` on the line after an expression reads as a multiply. */
    if (p->pos > 0 && op.line > p->toks.data[p->pos - 1].line) break;
    advance(p);
    Node *right = parse_binary(p, prec + 1);
    NodeKind k = ND_BINARY;
    if (op.kind == TOK_KW_ORELSE) k = ND_ORELSE;
    else if (op.kind == TOK_RANGE_HALF || op.kind == TOK_RANGE_CLOSED) k = ND_RANGE;
    Node *n = node_new(k, op);
    node_add(n, left);
    node_add(n, right);
    left = n;
  }
  return left;
}

static Node *parse_expr(P *p) {
  /* `comp <expr>` — a compile-time-evaluated expression (folded to a literal).
   * `comp { … }` — a compile-time execution block that folds to its returned value. */
  if (at(p, TOK_KW_COMP)) {
    advance(p);
    if (at(p, TOK_LBRACE)) {
      Node *b = parse_block(p);
      if (b) b->flags |= F_COMP;
      return b;
    }
    Node *e = parse_expr(p);
    if (e) e->flags |= F_COMP;
    return e;
  }
  Node *left = parse_binary(p, 1);
  while (at(p, TOK_KW_CATCH)) {
    Token c = advance(p);
    Node *n = node_new(ND_CATCH, c);
    node_add(n, left);
    if (match(p, TOK_LPAREN)) { /* catch (e) */
      Node *cap = node_new(ND_IDENT, cur(p));
      expect(p, TOK_IDENT, "expected capture name in catch");
      node_add(n, cap);
      expect(p, TOK_RPAREN, "expected ')' after catch capture");
    }
    node_add(n, at(p, TOK_LBRACE) ? parse_block(p) : parse_expr(p));
    left = n;
  }
  return left;
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

/* parse an expression in a "header" position where a following `{` opens a
 * block, not a struct literal */
static Node *parse_header_expr(P *p) {
  int saved = p->no_struct_lit;
  p->no_struct_lit = 1;
  Node *e = parse_expr(p);
  p->no_struct_lit = saved;
  return e;
}

static Node *parse_if(P *p) {
  Token t = advance(p); /* 'if' */
  Node *n;
  if (match(p, TOK_KW_LET)) {
    n = node_new(ND_IFLET, advance(p)); /* tok = bound name */
    expect(p, TOK_EQ, "expected '=' in if-let");
    node_add(n, parse_header_expr(p));
  } else {
    n = node_new(ND_IF, t);
    node_add(n, parse_header_expr(p));
  }
  node_add(n, parse_block(p));
  if (match(p, TOK_KW_ELSE)) {
    node_add(n, at(p, TOK_KW_IF) ? parse_if(p) : parse_block(p));
  }
  return n;
}

static Node *parse_switch(P *p) {
  Token t = advance(p); /* 'switch' */
  Node *n = node_new(ND_SWITCH, t);
  node_add(n, parse_header_expr(p));
  expect(p, TOK_LBRACE, "expected '{' to open switch");
  while (!at(p, TOK_RBRACE) && !at_end(p)) {
    Node *arm = node_new(ND_ARM, cur(p));
    if (match(p, TOK_KW_ELSE)) {
      arm->flags |= F_ELSE;
    } else {
      do {
        node_add(arm, parse_header_expr(p));
      } while (match(p, TOK_COMMA));
    }
    expect(p, TOK_FATARROW, "expected '=>' in switch arm");
    /* an arm's body is an expression, a block, or — inside a loop — a bare
     * `break`/`continue`, labeled or not (§8) */
    node_add(arm, at(p, TOK_LBRACE) ? parse_block(p)
                  : (at(p, TOK_KW_BREAK) || at(p, TOK_KW_CONTINUE))
                        ? parse_stmt(p)
                        : parse_expr(p));
    node_add(n, arm);
    match(p, TOK_COMMA); /* optional separator */
  }
  expect(p, TOK_RBRACE, "expected '}' to close switch");
  return n;
}

static Node *parse_select(P *p) {
  Token t = advance(p); /* 'select' */
  Node *n = node_new(ND_SELECT, t);
  expect(p, TOK_LBRACE, "expected '{' to open select");
  while (!at(p, TOK_RBRACE) && !at_end(p)) {
    int pos_before = p->pos;
    Node *arm = node_new(ND_SELECTARM, cur(p));
    if (match(p, TOK_KW_ELSE)) {
      arm->flags |= F_ELSE;
    } else {
      if (at(p, TOK_IDENT) && peek(p, 1).kind == TOK_EQ) {
        arm->tok = advance(p); /* bound name */
        advance(p);            /* '=' */
        arm->flags |= F_NAMED;
      }
      node_add(arm, parse_expr(p)); /* the comm op, e.g. `<- jobs` */
    }
    expect(p, TOK_FATARROW, "expected '=>' in select arm");
    node_add(arm, parse_stmt(p)); /* body: stmt/block/return */
    node_add(n, arm);
    match(p, TOK_COMMA);
    if (p->pos == pos_before) advance(p); /* guarantee progress */
  }
  expect(p, TOK_RBRACE, "expected '}' to close select");
  return n;
}

/* a balanced `( ... )` captured loosely as RAW leaves (used for asm) */
static void capture_balanced(P *p, Node *into) {
  expect(p, TOK_LPAREN, "expected '('");
  int depth = 1;
  while (!at_end(p) && depth > 0) {
    if (at(p, TOK_LPAREN)) depth++;
    else if (at(p, TOK_RPAREN)) {
      depth--;
      if (depth == 0) { advance(p); break; }
    }
    node_add(into, node_new(ND_RAW, advance(p)));
  }
}

static Node *parse_var(P *p, int flags) {
  Node *n = node_new(ND_VARDECL, peek(p, 1)); /* name follows the keyword */
  advance(p);                                  /* let/var/const */
  n->flags |= flags;
  n->tok = cur(p);
  expect(p, TOK_IDENT, "expected variable name");
  if (match(p, TOK_COLON)) node_add(n, parse_type(p));
  if (match(p, TOK_EQ)) node_add(n, parse_expr(p));
  return n;
}

static Node *parse_for_pattern(P *p) {
  if (at(p, TOK_LPAREN)) {
    Node *pat = node_new(ND_FORPAT, cur(p));
    advance(p);
    do {
      Node *id = node_new(ND_IDENT, cur(p));
      expect(p, TOK_IDENT, "expected name in for-pattern");
      node_add(pat, id);
    } while (match(p, TOK_COMMA));
    expect(p, TOK_RPAREN, "expected ')' in for-pattern");
    return pat;
  }
  Node *id = node_new(ND_IDENT, cur(p));
  expect(p, TOK_IDENT, "expected loop variable");
  return id;
}

static Node *parse_stmt(P *p) {
  Token t = cur(p);
  /* `outer: for ...` / `outer: while ...` / `outer: loop ...` (§8) — a loop
   * label. The three-token lookahead keeps it clear of every other use of
   * `name :`: struct-literal fields and named call arguments consume their own
   * `name :` before an expression is parsed. */
  if (t.kind == TOK_IDENT && peek(p, 1).kind == TOK_COLON) {
    TokenKind k = peek(p, 2).kind;
    if (k == TOK_KW_FOR || k == TOK_KW_WHILE || k == TOK_KW_LOOP) {
      Token lbl = advance(p); /* the label name */
      advance(p);             /* ':' */
      Node *loop = parse_stmt(p);
      loop->label = lbl;
      return loop;
    }
  }
  switch (t.kind) {
    case TOK_KW_LET: return parse_var(p, F_LET);
    case TOK_KW_VAR: return parse_var(p, F_VAR);
    case TOK_KW_CONST: return parse_var(p, F_CONST);
    case TOK_LBRACE: return parse_block(p);

    case TOK_KW_RETURN: {
      advance(p);
      Node *n = node_new(ND_RETURN, t);
      if (!at(p, TOK_RBRACE) && !at(p, TOK_SEMI)) node_add(n, parse_expr(p));
      return n;
    }
    case TOK_KW_IF: return parse_if(p);
    case TOK_KW_SWITCH: return parse_switch(p);
    case TOK_KW_SELECT: return parse_select(p);
    case TOK_KW_WHILE: {
      advance(p);
      Node *n = node_new(ND_WHILE, t);
      node_add(n, parse_header_expr(p));
      node_add(n, parse_block(p));
      return n;
    }
    case TOK_KW_FOR: {
      advance(p);
      Node *n = node_new(ND_FOR, t);
      node_add(n, parse_for_pattern(p));
      expect(p, TOK_KW_IN, "expected 'in' in for-loop");
      node_add(n, parse_header_expr(p));
      node_add(n, parse_block(p));
      return n;
    }
    case TOK_KW_LOOP: {
      advance(p);
      Node *n = node_new(ND_LOOP, t);
      node_add(n, parse_block(p));
      return n;
    }
    case TOK_KW_BREAK: {
      advance(p);
      Node *n = node_new(ND_BREAK, t);
      if (match(p, TOK_COLON)) { /* break :label */
        n->label = cur(p);
        expect(p, TOK_IDENT, "expected label after ':'");
      }
      /* `break value` — but only when the value starts on the same line, so a
       * bare `break` followed by the next statement stays a bare `break`. */
      if (!at(p, TOK_RBRACE) && !at(p, TOK_SEMI) && !at_end(p) &&
          cur(p).line == t.line)
        node_add(n, parse_expr(p));
      return n;
    }
    case TOK_KW_CONTINUE: {
      advance(p);
      Node *n = node_new(ND_CONTINUE, t);
      if (match(p, TOK_COLON)) { /* continue :label */
        n->label = cur(p);
        expect(p, TOK_IDENT, "expected label after ':'");
      }
      return n;
    }
    case TOK_KW_DEFER: case TOK_KW_ERRDEFER: {
      advance(p);
      Node *n = node_new(t.kind == TOK_KW_DEFER ? ND_DEFER : ND_ERRDEFER, t);
      node_add(n, at(p, TOK_LBRACE) ? parse_block(p) : parse_stmt(p));
      return n;
    }
    case TOK_KW_THROW: {
      advance(p);
      Node *n = node_new(ND_THROW, t);
      node_add(n, parse_expr(p));
      return n;
    }
    case TOK_KW_GO: {
      advance(p);
      Node *n = node_new(ND_GO, t);
      node_add(n, parse_expr(p));
      return n;
    }
    case TOK_KW_ASM: {
      advance(p);
      Node *n = node_new(ND_ASM, t);
      if (match(p, TOK_KW_VOLATILE)) n->flags |= F_VOLATILE;
      capture_balanced(p, n);
      return n;
    }
    default: {
      /* expression statement or assignment */
      Node *e = parse_expr(p);
      TokenKind k = cur(p).kind;
      if (k == TOK_EQ || k == TOK_PLUSEQ || k == TOK_MINUSEQ ||
          k == TOK_STAREQ || k == TOK_SLASHEQ || k == TOK_PERCENTEQ ||
          k == TOK_AMPEQ || k == TOK_PIPEEQ || k == TOK_CARETEQ ||
          k == TOK_SHLEQ || k == TOK_SHREQ) {
        Node *n = node_new(ND_ASSIGN, advance(p));
        node_add(n, e);
        node_add(n, parse_expr(p));
        return n;
      }
      if (k == TOK_CHANARROW) { /* channel send: ch <- value */
        Node *n = node_new(ND_BINARY, advance(p));
        node_add(n, e);
        node_add(n, parse_expr(p));
        Node *stmt = node_new(ND_EXPRSTMT, t);
        node_add(stmt, n);
        return stmt;
      }
      Node *stmt = node_new(ND_EXPRSTMT, t);
      node_add(stmt, e);
      return stmt;
    }
  }
}

static Node *parse_block(P *p) {
  Token t = cur(p);
  Node *n = node_new(ND_BLOCK, t);
  expect(p, TOK_LBRACE, "expected '{'");
  while (!at(p, TOK_RBRACE) && !at_end(p)) {
    int pos_before = p->pos;
    node_add(n, parse_stmt(p));
    match(p, TOK_SEMI);
    if (p->pos == pos_before) advance(p); /* never stall */
  }
  expect(p, TOK_RBRACE, "expected '}' to close block");
  return n;
}

/* ------------------------------------------------------------------ */
/* Declarations                                                        */
/* ------------------------------------------------------------------ */

static Node *parse_params(P *p) {
  Node *params = node_new(ND_PARAMS, cur(p));
  expect(p, TOK_LPAREN, "expected '(' for parameter list");
  if (!at(p, TOK_RPAREN)) {
    do {
      if (at(p, TOK_RPAREN)) break;
      Node *param = node_new(ND_PARAM, cur(p));
      if (match(p, TOK_KW_COMP)) param->flags |= F_COMP;
      if (at(p, TOK_KW_SELF)) param->tok = advance(p);
      else {
        param->tok = cur(p);
        expect(p, TOK_IDENT, "expected parameter name");
      }
      if (match(p, TOK_COLON)) node_add(param, parse_type(p));
      if (match(p, TOK_EQ)) node_add(param, parse_expr(p));
      node_add(params, param);
    } while (match(p, TOK_COMMA));
  }
  expect(p, TOK_RPAREN, "expected ')' to close parameter list");
  return params;
}

static Node *parse_generics(P *p) {
  Node *g = node_new(ND_GENERICS, cur(p));
  advance(p); /* '<' */
  do {
    Node *gp = node_new(ND_GENERIC_PARAM, cur(p));
    expect(p, TOK_IDENT, "expected generic parameter name");
    if (match(p, TOK_COLON)) node_add(gp, parse_type(p)); /* constraint */
    node_add(g, gp);
  } while (match(p, TOK_COMMA));
  eat_gt(p, "expected '>' to close generics");
  return g;
}

static Node *parse_func(P *p, int flags) {
  advance(p); /* 'func' */
  Node *n = node_new(ND_FUNC, cur(p));
  n->flags |= flags;
  expect(p, TOK_IDENT, "expected function name");
  if (at(p, TOK_LT)) node_add(n, parse_generics(p));
  node_add(n, parse_params(p));
  if (match(p, TOK_KW_THROWS)) n->flags |= F_THROWS;
  if (match(p, TOK_ARROW)) {
    Node *ret = node_new(ND_RET, cur(p));
    node_add(ret, parse_type(p));
    node_add(n, ret);
  }
  while (at(p, TOK_KW_REQUIRES) || at(p, TOK_KW_ENSURES)) {
    Node *c = node_new(at(p, TOK_KW_REQUIRES) ? ND_REQUIRES : ND_ENSURES, cur(p));
    advance(p);
    node_add(c, parse_header_expr(p)); /* a following `{` is the body, not a struct literal */
    node_add(n, c);
  }
  if (at(p, TOK_LBRACE)) node_add(n, parse_block(p)); /* body optional (extern/protocol) */
  return n;
}

/* one member inside a struct/extend body */
/* `attrs` in front of `n`'s children, where a top-level item keeps them */
static Node *with_attrs(Node *n, Node **attrs, int nattrs) {
  if (!nattrs) return n;
  Node **k = malloc((size_t)(n->nkids + nattrs) * sizeof(Node *));
  for (int i = 0; i < nattrs; i++) k[i] = attrs[i];
  for (int i = 0; i < n->nkids; i++) k[nattrs + i] = n->kids[i];
  free(n->kids);
  n->kids = k;
  n->nkids += nattrs;
  n->kid_cap = n->nkids;
  return n;
}

static Node *parse_member(P *p) {
  int flags = 0;
  Node *attrs[16];
  int nattrs = 0;
  while (at(p, TOK_AT)) {
    Node *a = node_new(ND_ATTR, peek(p, 1));
    advance(p);
    expect(p, TOK_IDENT, "expected attribute name");
    if (at(p, TOK_LPAREN)) capture_balanced(p, a);
    if (nattrs < 16) attrs[nattrs++] = a;
    else node_free(a);
  }
  if (match(p, TOK_KW_PUB)) flags |= F_PUB;
  if (match(p, TOK_KW_WEAK)) flags |= F_WEAK;

  /* a member keeps its attributes as leading children, as a top-level item
   * does, so sema can tell `@inline` from `@bogus` and a backend can refuse
   * one it does not lower: a field's or a member binding's were dropped */
  if (at(p, TOK_KW_FUNC)) return with_attrs(parse_func(p, flags), attrs, nattrs);
  if (at(p, TOK_KW_CONST)) return with_attrs(parse_var(p, F_CONST | flags), attrs, nattrs);
  if (at(p, TOK_KW_LET)) return with_attrs(parse_var(p, F_LET | flags), attrs, nattrs);
  if (at(p, TOK_KW_VAR)) return with_attrs(parse_var(p, F_VAR | flags), attrs, nattrs);

  /* field: name : type [= default] */
  Node *f = node_new(ND_FIELD, cur(p));
  f->flags |= flags;
  expect(p, TOK_IDENT, "expected field name");
  expect(p, TOK_COLON, "expected ':' after field name");
  node_add(f, parse_type(p));
  if (match(p, TOK_EQ)) node_add(f, parse_expr(p));
  return with_attrs(f, attrs, nattrs);
}

static void parse_conformances(P *p, Node *into) {
  if (match(p, TOK_COLON)) {
    do {
      Node *c = node_new(ND_CONFORMS, cur(p));
      expect(p, TOK_IDENT, "expected protocol name");
      node_add(into, c);
    } while (match(p, TOK_COMMA));
  }
}

static Node *parse_struct(P *p, int flags) {
  advance(p); /* 'struct' */
  Node *n = node_new(ND_STRUCT, cur(p));
  n->flags |= flags;
  expect(p, TOK_IDENT, "expected struct name");
  if (at(p, TOK_LT)) node_add(n, parse_generics(p));
  parse_conformances(p, n);
  expect(p, TOK_LBRACE, "expected '{' to open struct body");
  while (!at(p, TOK_RBRACE) && !at_end(p)) {
    node_add(n, parse_member(p));
    match(p, TOK_COMMA);
  }
  expect(p, TOK_RBRACE, "expected '}' to close struct");
  return n;
}

static Node *parse_enum(P *p, int flags) {
  advance(p); /* 'enum' */
  Node *n = node_new(ND_ENUM, cur(p));
  n->flags |= flags;
  expect(p, TOK_IDENT, "expected enum name");
  if (match(p, TOK_COLON)) node_add(n, parse_type(p)); /* backing type */
  expect(p, TOK_LBRACE, "expected '{' to open enum body");
  while (!at(p, TOK_RBRACE) && !at_end(p)) {
    Node *v = node_new(ND_VARIANT, cur(p));
    expect(p, TOK_IDENT, "expected variant name");
    if (match(p, TOK_LPAREN)) { /* payload */
      do {
        Token label = {0};
        if (at(p, TOK_IDENT) && peek(p, 1).kind == TOK_COLON) {
          label = advance(p);
          advance(p); /* ':' */
        }
        /* the label rides on the payload's type node: `rect(w: f64, h: f64)`
         * binds `Shape.rect(h: 4.0, w: 3.0)` by it (F31) */
        Node *ty = parse_type(p);
        if (ty) ty->label = label;
        node_add(v, ty);
      } while (match(p, TOK_COMMA));
      expect(p, TOK_RPAREN, "expected ')' after payload");
    }
    if (match(p, TOK_EQ)) node_add(v, parse_expr(p)); /* explicit value */
    node_add(n, v);
    match(p, TOK_COMMA);
  }
  expect(p, TOK_RBRACE, "expected '}' to close enum");
  return n;
}

static Node *parse_union(P *p, int flags) {
  advance(p);
  Node *n = node_new(ND_UNION, cur(p));
  n->flags |= flags;
  expect(p, TOK_IDENT, "expected union name");
  expect(p, TOK_LBRACE, "expected '{' to open union body");
  while (!at(p, TOK_RBRACE) && !at_end(p)) {
    Node *f = node_new(ND_FIELD, cur(p));
    expect(p, TOK_IDENT, "expected field name");
    expect(p, TOK_COLON, "expected ':'");
    node_add(f, parse_type(p));
    node_add(n, f);
    match(p, TOK_COMMA);
  }
  expect(p, TOK_RBRACE, "expected '}' to close union");
  return n;
}

static Node *parse_protocol(P *p, int flags) {
  advance(p);
  Node *n = node_new(ND_PROTOCOL, cur(p));
  n->flags |= flags;
  expect(p, TOK_IDENT, "expected protocol name");
  expect(p, TOK_LBRACE, "expected '{' to open protocol body");
  while (!at(p, TOK_RBRACE) && !at_end(p)) {
    if (at(p, TOK_KW_FUNC)) node_add(n, parse_func(p, 0));
    else { error_at(p, cur(p), "expected method signature"); advance(p); }
    match(p, TOK_COMMA);
  }
  expect(p, TOK_RBRACE, "expected '}' to close protocol");
  return n;
}

static Node *parse_extend(P *p, int flags) {
  advance(p);
  Node *n = node_new(ND_EXTEND, cur(p));
  n->flags |= flags;
  expect(p, TOK_IDENT, "expected type name to extend");
  parse_conformances(p, n);
  expect(p, TOK_LBRACE, "expected '{' to open extend body");
  while (!at(p, TOK_RBRACE) && !at_end(p)) {
    node_add(n, parse_member(p));
    match(p, TOK_COMMA);
  }
  expect(p, TOK_RBRACE, "expected '}' to close extend");
  return n;
}

static Node *parse_errorset(P *p, int flags) {
  advance(p); /* 'error' */
  Node *n = node_new(ND_ERRORSET, cur(p));
  n->flags |= flags;
  expect(p, TOK_IDENT, "expected error set name");
  expect(p, TOK_LBRACE, "expected '{' to open error set");
  while (!at(p, TOK_RBRACE) && !at_end(p)) {
    Node *v = node_new(ND_ERRVARIANT, cur(p));
    expect(p, TOK_IDENT, "expected error name");
    node_add(n, v);
    match(p, TOK_COMMA);
  }
  expect(p, TOK_RBRACE, "expected '}' to close error set");
  return n;
}

static Node *parse_import(P *p, int flags) {
  advance(p); /* 'import' */
  Node *n = node_new(ND_IMPORT, cur(p));
  n->flags |= flags;
  if (match(p, TOK_LBRACE)) { /* import { a, b } from path */
    do {
      Node *name = node_new(ND_IMPORT_NAME, cur(p));
      expect(p, TOK_IDENT, "expected imported name");
      node_add(n, name);
    } while (match(p, TOK_COMMA));
    expect(p, TOK_RBRACE, "expected '}'");
    if (!match_word(p, "from")) error_at(p, cur(p), "expected 'from'");
  }
  /* dotted module path */
  Node *path = node_new(ND_PATH, cur(p));
  do {
    Node *seg = node_new(ND_IDENT, cur(p));
    expect(p, TOK_IDENT, "expected module path segment");
    node_add(path, seg);
  } while (match(p, TOK_DOT));
  node_add(n, path);
  if (match_word(p, "as")) { /* alias */
    Node *al = node_new(ND_ALIAS, cur(p));
    expect(p, TOK_IDENT, "expected alias name");
    node_add(n, al);
  }
  return n;
}

static Node *parse_test(P *p) {
  advance(p); /* 'test' */
  Node *n = node_new(ND_TEST, cur(p));
  expect(p, TOK_STRING, "expected test name string");
  if (match_word(p, "forall")) {
    n->flags |= F_FORALL;
    node_add(n, parse_params(p));
  }
  node_add(n, parse_block(p));
  return n;
}

static Node *parse_fuzz(P *p) {
  advance(p); /* 'fuzz' */
  Node *n = node_new(ND_FUZZ, cur(p));
  expect(p, TOK_STRING, "expected fuzz name string");
  node_add(n, parse_params(p));
  node_add(n, parse_block(p));
  return n;
}

/* a declaration, possibly preceded by @attributes and `pub` */
static Node *parse_item(P *p) {
  Node *attrs[16];
  int nattrs = 0;
  while (at(p, TOK_AT) && nattrs < 16) {
    advance(p); /* '@' */
    Node *a = node_new(ND_ATTR, cur(p));
    expect(p, TOK_IDENT, "expected attribute name");
    if (at(p, TOK_LPAREN)) capture_balanced(p, a);
    attrs[nattrs++] = a;
  }

  int flags = 0;
  if (match(p, TOK_KW_PUB)) flags |= F_PUB;
  if (match(p, TOK_KW_PACKED)) flags |= F_PACKED;

  Node *item;
  switch (cur(p).kind) {
    case TOK_KW_COMP: { /* comp if <cond> { items } [else { items }] */
      Token c = advance(p); /* comp */
      expect(p, TOK_KW_IF, "expected `if` after top-level `comp`");
      Node *cif = node_new(ND_IF, c);
      cif->flags |= F_COMP;
      int saved = p->no_struct_lit;
      p->no_struct_lit = 1;              /* `{` after the cond starts the block */
      node_add(cif, parse_expr(p));
      p->no_struct_lit = saved;
      Node *thn = node_new(ND_BLOCK, cur(p));
      expect(p, TOK_LBRACE, "expected `{`");
      while (!at(p, TOK_RBRACE) && !at(p, TOK_EOF_)) node_add(thn, parse_item(p));
      expect(p, TOK_RBRACE, "expected `}`");
      node_add(cif, thn);
      if (match(p, TOK_KW_ELSE)) {
        Node *els = node_new(ND_BLOCK, cur(p));
        expect(p, TOK_LBRACE, "expected `{`");
        while (!at(p, TOK_RBRACE) && !at(p, TOK_EOF_)) node_add(els, parse_item(p));
        expect(p, TOK_RBRACE, "expected `}`");
        node_add(cif, els);
      }
      item = cif;
      break;
    }
    case TOK_KW_PROFILE: {
      advance(p);
      item = node_new(ND_PROFILE, cur(p));
      advance(p); /* core / app */
      break;
    }
    case TOK_KW_IMPORT: item = parse_import(p, flags); break;
    case TOK_KW_FUNC: item = parse_func(p, flags); break;
    case TOK_KW_STRUCT: item = parse_struct(p, flags); break;
    case TOK_KW_ENUM: item = parse_enum(p, flags); break;
    case TOK_KW_UNION: item = parse_union(p, flags); break;
    case TOK_KW_PROTOCOL: item = parse_protocol(p, flags); break;
    case TOK_KW_EXTEND: item = parse_extend(p, flags); break;
    case TOK_KW_ERROR: item = parse_errorset(p, flags); break;
    case TOK_KW_TEST: item = parse_test(p); break;
    case TOK_KW_FUZZ: item = parse_fuzz(p); break;
    case TOK_KW_CONST: item = parse_var(p, F_CONST | flags); break;
    case TOK_KW_LET: item = parse_var(p, F_LET | flags); break;
    case TOK_KW_VAR: item = parse_var(p, F_VAR | flags); break;
    default:
      error_at(p, cur(p), "expected a top-level declaration");
      synchronize(p);
      item = NULL;
  }

  /* prepend attributes as leading children */
  if (item && nattrs > 0) {
    Node *wrapped = node_new(item->kind, item->tok);
    wrapped->flags = item->flags;
    for (int i = 0; i < nattrs; i++) node_add(wrapped, attrs[i]);
    for (int i = 0; i < item->nkids; i++) node_add(wrapped, item->kids[i]);
    /* steal kids without recursively freeing them */
    item->nkids = 0;
    node_free(item);
    item = wrapped;
  } else {
    for (int i = 0; i < nattrs; i++) node_free(attrs[i]);
  }
  return item;
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

ParseResult parse(const char *path, const char *src) {
  P p = {0};
  p.toks = lex(src);
  p.path = path;
  node_set_file(path); /* every node remembers the module it came from (§14) */
  p.half_gt = -1;
  /* lexer errors (bad escapes, malformed literals, stray characters) first,
   * each with its own code and the column of the offending part */
  for (int i = 0; i < p.toks.count; i++) {
    Token t = p.toks.data[i];
    if (t.kind != TOK_ERROR) continue;
    int col, code;
    const char *msg = lex_error_message(t, &col, &code);
    fprintf(stderr, "%s:%d:%d: error[E%04d]: %s\n", path, t.line, col, code, msg);
    p.error_count++;
  }

  Node *root = node_new(ND_SOURCE, p.toks.data[0]);
  while (!at_end(&p)) {
    int before = p.error_count;
    int pos_before = p.pos;
    Node *item = parse_item(&p);
    if (item) node_add(root, item);
    if (p.error_count > before) synchronize(&p);
    if (p.pos == pos_before) advance(&p); /* guarantee progress on stray tokens */
  }

  ParseResult r = {.root = root, .error_count = p.error_count - p.lex_echo};
  token_list_free(&p.toks);
  return r;
}
