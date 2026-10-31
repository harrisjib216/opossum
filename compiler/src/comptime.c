/* opossum compiler — the compile-time interpreter (§13 `comp`). See comptime.h. */
#include "comptime.h"

#include <stdint.h>
#include <string.h>

#include "lexer.h"
#include "num.h"

static int name_is(Token t, const char *w) {
  size_t l = strlen(w);
  return (size_t)t.len == l && memcmp(t.start, w, l) == 0;
}
static int tok_eq(Token a, Token b) {
  return a.len == b.len && memcmp(a.start, b.start, (size_t)a.len) == 0;
}

/* an integer-literal token's 64-bit pattern, read unsigned (strtoll would
 * saturate 9223372036854775808, the operand of the i64 minimum); 0 when it is
 * wider than 64 bits */
static int ct_int(Token t, long long *out) {
  uint64_t v;
  if (!num_lit_u64(t.start, t.len, &v)) return 0;
  *out = (long long)v;
  return 1;
}
/* `target.arch` — the one target field the minimal model knows about */
static int is_target_arch(Node *n) {
  return n->kind == ND_MEMBER && name_is(n->tok, "arch") &&
         n->kids[0]->kind == ND_IDENT && name_is(n->kids[0]->tok, "target");
}

static CTVal ct_int_val(long long v) { return (CTVal){1, v, 0}; }
static CTVal ct_bool_val(int v) { return (CTVal){1, v ? 1 : 0, 1}; }

typedef struct { Token name; CTVal val; } CTBind;
typedef struct { CTBind b[64]; int n; } CTEnv;

static int ctenv_get(CTEnv *e, Token t, CTVal *out) {
  if (!e) return 0;
  for (int i = e->n - 1; i >= 0; i--) /* last binding wins (shadowing) */
    if (tok_eq(e->b[i].name, t)) { *out = e->b[i].val; return 1; }
  return 0;
}
static int ctenv_set(CTEnv *e, Token t, CTVal v) {
  for (int i = e->n - 1; i >= 0; i--)
    if (tok_eq(e->b[i].name, t)) { e->b[i].val = v; return 1; }
  if (e->n == 64) return 0; /* out of room: not a value, rather than a lost one */
  e->b[e->n].name = t;
  e->b[e->n].val = v;
  e->n++;
  return 1;
}

/* the init expression of a top-level `const NAME = …`, or NULL */
static Node *ct_find_const(Node *root, Token name) {
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind != ND_VARDECL || !tok_eq(it->tok, name)) continue;
    for (int j = 0; j < it->nkids; j++) {
      NodeKind k = it->kids[j]->kind;
      if (k != ND_TYPE_NAME && k != ND_TYPE_OPTIONAL && k != ND_TYPE_PTR)
        return it->kids[j]; /* the initializer */
    }
  }
  return NULL;
}
static Node *ct_find_func(Node *root, Token name) {
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && tok_eq(root->kids[i]->tok, name))
      return root->kids[i];
  return NULL;
}

static CTVal ct_expr(Node *root, Node *n, CTEnv *env, int *budget);
static int ct_call(Node *root, Node *fn, CTVal *args, int nargs, int *budget, CTVal *out);

/* `cur op r` as the runtime does it in an i64: an overflow, a zero divisor or
 * MIN / -1 has no value (0), rather than a wrapped one */
static int ct_arith(TokenKind op, long long a, long long b, long long *out) {
  switch (op) {
    case TOK_PLUS: return !__builtin_add_overflow(a, b, out);
    case TOK_MINUS: return !__builtin_sub_overflow(a, b, out);
    case TOK_STAR: return !__builtin_mul_overflow(a, b, out);
    case TOK_SLASH:
      if (b == 0) return 0;
      if (b == -1) return !__builtin_sub_overflow(0LL, a, out);
      *out = a / b;
      return 1;
    case TOK_PERCENT:
      if (b == 0) return 0;
      *out = b == -1 ? 0 : a % b;
      return 1;
    default: return 0;
  }
}

/* execute a statement/block; returns 1 if it hit a `return` (value in *ret),
 * 0 on normal completion, -1 on an un-foldable construct or budget/overflow. */
static int ct_exec(Node *root, Node *n, CTEnv *env, int *budget, CTVal *ret) {
  if (!n) return 0;
  if ((*budget)-- <= 0) return -1;
  switch (n->kind) {
    case ND_BLOCK:
      for (int i = 0; i < n->nkids; i++) {
        int s = ct_exec(root, n->kids[i], env, budget, ret);
        if (s != 0) return s;
      }
      return 0;
    case ND_RETURN: {
      if (n->nkids == 0) return -1; /* bare return in an int fn — give up */
      CTVal v = ct_expr(root, n->kids[0], env, budget);
      if (!v.ok) return -1;
      *ret = v;
      return 1;
    }
    case ND_VARDECL: {
      Node *init = NULL;
      for (int j = 0; j < n->nkids; j++) {
        NodeKind k = n->kids[j]->kind;
        if (k != ND_TYPE_NAME && k != ND_TYPE_OPTIONAL && k != ND_TYPE_PTR) init = n->kids[j];
      }
      if (!init) return -1;
      CTVal v = ct_expr(root, init, env, budget);
      if (!v.ok || !ctenv_set(env, n->tok, v)) return -1;
      return 0;
    }
    case ND_ASSIGN: {
      if (n->nkids < 2 || n->kids[0]->kind != ND_IDENT) return -1;
      CTVal r = ct_expr(root, n->kids[1], env, budget);
      if (!r.ok) return -1;
      CTVal cur = {0, 0, 0};
      TokenKind op = n->tok.kind;
      if (op != TOK_EQ && !ctenv_get(env, n->kids[0]->tok, &cur)) return -1;
      CTVal nv = r;
      switch (op) {
        case TOK_EQ: break;
        case TOK_PLUSEQ: case TOK_MINUSEQ: case TOK_STAREQ: case TOK_SLASHEQ:
        case TOK_PERCENTEQ: {
          TokenKind bop = op == TOK_PLUSEQ ? TOK_PLUS : op == TOK_MINUSEQ ? TOK_MINUS
                        : op == TOK_STAREQ ? TOK_STAR : op == TOK_SLASHEQ ? TOK_SLASH
                        : TOK_PERCENT;
          long long v;
          /* `x += 1` past the i64 maximum wrapped silently here */
          if (!ct_arith(bop, cur.v, r.v, &v)) return -1;
          nv = ct_int_val(v);
          break;
        }
        default: return -1;
      }
      if (!ctenv_set(env, n->kids[0]->tok, nv)) return -1;
      return 0;
    }
    case ND_IF: {
      CTVal c = ct_expr(root, n->kids[0], env, budget);
      if (!c.ok) return -1;
      if (c.v) return ct_exec(root, n->kids[1], env, budget, ret);
      if (n->nkids >= 3) return ct_exec(root, n->kids[2], env, budget, ret); /* else */
      return 0;
    }
    case ND_WHILE: {
      for (;;) {
        if ((*budget)-- <= 0) return -1;
        CTVal c = ct_expr(root, n->kids[0], env, budget);
        if (!c.ok) return -1;
        if (!c.v) return 0;
        int s = ct_exec(root, n->kids[1], env, budget, ret);
        if (s != 0) return s;
      }
    }
    default:
      return -1; /* an un-foldable statement kind */
  }
}

/* bind args to params in a fresh scope and run the function body */
static int ct_call(Node *root, Node *fn, CTVal *args, int nargs, int *budget, CTVal *out) {
  if ((*budget)-- <= 0) return 0;
  CTEnv env = {0};
  Node *params = NULL, *body = NULL;
  for (int i = 0; i < fn->nkids; i++) {
    if (fn->kids[i]->kind == ND_PARAMS) params = fn->kids[i];
    else if (fn->kids[i]->kind == ND_BLOCK) body = fn->kids[i];
  }
  if (!body) return 0;
  int np = params ? params->nkids : 0;
  if (nargs != np) return 0; /* only exact-arity pure calls fold */
  for (int i = 0; i < np; i++)
    if (!ctenv_set(&env, params->kids[i]->tok, args[i])) return 0;
  /* §17: a call folds only when its contract holds — each `requires` for
   * these arguments, each `ensures` for the value computed, with `result`
   * bound to it. `comp half(7)` folded to 3 past `ensures result * 2 == a`,
   * and `comp clampTo(5, 10, 0)` past `requires lo <= hi`. A clause that
   * fails, or that this interpreter cannot decide, leaves the call unfolded:
   * at run time its check traps on it (a top-level `const` is then E9001). */
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_REQUIRES) {
      CTVal c = ct_expr(root, fn->kids[i]->kids[0], &env, budget);
      if (!c.ok || !c.v) return 0;
    }
  CTVal ret = {0, 0, 0};
  int s = ct_exec(root, body, &env, budget, &ret);
  if (s != 1) return 0; /* must have returned a value */
  CTEnv post = {0}; /* the parameters as passed (the body may shadow them) */
  for (int i = 0; i < np; i++)
    if (!ctenv_set(&post, params->kids[i]->tok, args[i])) return 0;
  Token rt = fn->tok;
  rt.start = "result";
  rt.len = 6;
  if (!ctenv_set(&post, rt, ret)) return 0;
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_ENSURES) {
      CTVal c = ct_expr(root, fn->kids[i]->kids[0], &post, budget);
      if (!c.ok || !c.v) return 0;
    }
  *out = ret;
  return 1;
}

static CTVal ct_expr(Node *root, Node *n, CTEnv *env, int *budget) {
  CTVal bad = {0, 0, 0};
  if (!n || (*budget)-- <= 0) return bad;
  switch (n->kind) {
    case ND_INT: {
      long long v;
      return ct_int(n->tok, &v) ? ct_int_val(v) : bad;
    }
    case ND_CHAR: return ct_int_val((long long)lex_char_value(n->tok));
    case ND_BOOL: return ct_bool_val(name_is(n->tok, "true"));
    case ND_IDENT: {
      CTVal v;
      if (ctenv_get(env, n->tok, &v)) return v;
      Node *cinit = ct_find_const(root, n->tok); /* a top-level const */
      if (cinit) return ct_expr(root, cinit, NULL, budget);
      return bad;
    }
    case ND_CALL: {
      Node *callee = n->kids[0];
      if (callee->kind != ND_IDENT) return bad;
      /* reflection intrinsic foldable to an int: fieldCount(T) */
      if (name_is(callee->tok, "fieldCount")) {
        Node *a = NULL;
        for (int i = 1; i < n->nkids; i++)
          if (n->kids[i]->kind == ND_ARG) { a = n->kids[i]->nkids ? n->kids[i]->kids[0] : n->kids[i]; break; }
        if (a && a->kind == ND_IDENT)
          for (int i = 0; i < root->nkids; i++) {
            Node *it = root->kids[i];
            if (it->kind != ND_STRUCT || !tok_eq(it->tok, a->tok)) continue;
            int nf = 0;
            for (int j = 0; j < it->nkids; j++) if (it->kids[j]->kind == ND_FIELD) nf++;
            return ct_int_val(nf);
          }
        return bad;
      }
      Node *fn = ct_find_func(root, callee->tok);
      if (!fn) return bad;
      CTVal args[16];
      int na = 0;
      for (int i = 1; i < n->nkids; i++) {
        if (n->kids[i]->kind != ND_ARG) continue;
        if (na == 16) return bad; /* more than it can hold: no value, not a wrong one */
        CTVal a = ct_expr(root, n->kids[i]->nkids ? n->kids[i]->kids[0] : n->kids[i], env, budget);
        if (!a.ok) return bad;
        args[na++] = a;
      }
      CTVal out;
      if (ct_call(root, fn, args, na, budget, &out)) return out;
      return bad;
    }
    case ND_UNARY: {
      CTVal a = ct_expr(root, n->kids[0], env, budget);
      if (!a.ok) return bad;
      if (n->tok.kind == TOK_MINUS) {
        /* `-<literal>` is a value (the i64 minimum is spelled that way); any
         * other negation that leaves i64 is not folded */
        if (n->kids[0]->kind == ND_INT) return ct_int_val((long long)(0ULL - (uint64_t)a.v));
        long long r;
        if (__builtin_sub_overflow(0LL, a.v, &r)) return bad;
        return ct_int_val(r);
      }
      if (n->tok.kind == TOK_BANG) return ct_bool_val(!a.v);
      if (n->tok.kind == TOK_TILDE) return ct_int_val(~a.v);
      return bad;
    }
    case ND_BINARY: {
      /* target model: `target.arch == .aarch64` (we target aarch64) */
      if (n->tok.kind == TOK_EQEQ || n->tok.kind == TOK_BANGEQ) {
        Node *a = n->kids[0], *b = n->kids[1];
        int a_is_arch = is_target_arch(a), b_is_arch = is_target_arch(b);
        Node *lit = a_is_arch ? b : b_is_arch ? a : NULL;
        if (lit && lit->kind == ND_IDENT) {
          int eq = name_is(lit->tok, "aarch64"); /* our sole target */
          return ct_bool_val(n->tok.kind == TOK_EQEQ ? eq : !eq);
        }
      }
      CTVal a = ct_expr(root, n->kids[0], env, budget), b = ct_expr(root, n->kids[1], env, budget);
      if (!a.ok || !b.ok) return bad;
      long long r;
      switch (n->tok.kind) {
        /* an overflowing fold is not a value: leave it unfolded so the emitted
         * code runs and traps, which is what the same expression does at run
         * time in either backend (SYNTAX.md 6). The `%` forms fold wrapping. */
        case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH: case TOK_PERCENT:
          return ct_arith(n->tok.kind, a.v, b.v, &r) ? ct_int_val(r) : bad;
        case TOK_PLUSPCT: return ct_int_val((long long)((uint64_t)a.v + (uint64_t)b.v));
        case TOK_MINUSPCT: return ct_int_val((long long)((uint64_t)a.v - (uint64_t)b.v));
        case TOK_STARPCT: return ct_int_val((long long)((uint64_t)a.v * (uint64_t)b.v));
        case TOK_EQEQ: return ct_bool_val(a.v == b.v);
        case TOK_BANGEQ: return ct_bool_val(a.v != b.v);
        case TOK_LT: return ct_bool_val(a.v < b.v);
        case TOK_LE: return ct_bool_val(a.v <= b.v);
        case TOK_GT: return ct_bool_val(a.v > b.v);
        case TOK_GE: return ct_bool_val(a.v >= b.v);
        case TOK_AMPAMP: return ct_bool_val(a.v && b.v);
        case TOK_PIPEPIPE: return ct_bool_val(a.v || b.v);
        case TOK_AMP: return ct_int_val(a.v & b.v);
        case TOK_PIPE: return ct_int_val(a.v | b.v);
        case TOK_CARET: return ct_int_val(a.v ^ b.v);
        /* a count at or past 64 has no answer in an i64: not folded, so the
         * runtime shift-count trap reports it */
        case TOK_SHL:
          return (b.v >= 0 && b.v < 64) ? ct_int_val((long long)((uint64_t)a.v << b.v)) : bad;
        case TOK_SHR:
          return (b.v >= 0 && b.v < 64) ? ct_int_val(a.v >> b.v) : bad;
        default: return bad;
      }
    }
    default: return bad;
  }
}

CTVal comptime_eval(Node *root, Node *n) {
  int budget = 2000000; /* generous cap; bounds runaway comptime */
  if (n && n->kind == ND_BLOCK) {
    CTEnv env = {0};
    CTVal ret = {0, 0, 0};
    return ct_exec(root, n, &env, &budget, &ret) == 1 ? ret : (CTVal){0, 0, 0};
  }
  return ct_expr(root, n, NULL, &budget);
}
