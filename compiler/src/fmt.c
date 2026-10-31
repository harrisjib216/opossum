#include "fmt.h"

#include <stdlib.h>
#include <string.h>

#include "lexer.h"
#include "token.h"

/* ------------------------------------------------------------------ */
/* Output buffer                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
  char *s;
  size_t n, cap;
} Buf;

static void breserve(Buf *b, size_t extra) {
  if (b->n + extra + 1 > b->cap) {
    while (b->n + extra + 1 > b->cap) b->cap = b->cap ? b->cap * 2 : 256;
    b->s = realloc(b->s, b->cap);
  }
}
static void emit(Buf *b, const char *s) {
  size_t l = strlen(s);
  breserve(b, l);
  memcpy(b->s + b->n, s, l);
  b->n += l;
  b->s[b->n] = '\0';
}
static void emit_tok(Buf *b, Token t) {
  breserve(b, (size_t)t.len);
  memcpy(b->s + b->n, t.start, (size_t)t.len);
  b->n += (size_t)t.len;
  b->s[b->n] = '\0';
}

/* ------------------------------------------------------------------ */
/* Trivia: comments + blank lines, recovered from the source           */
/* ------------------------------------------------------------------ */

typedef struct {
  int line;
  const char *s;
  int len;
  int own;  /* the comment is alone on its line (leading), not trailing code */
  int used;
} Cmt;

typedef struct {
  Cmt *c;
  int n;
  unsigned char *blank; /* indexed by 1-based line number */
  int maxline;
} Triv;

static Triv collect_trivia(const char *src) {
  TokenList toks = lex(src);
  size_t slen = strlen(src);
  unsigned char *lit = calloc(slen + 1, 1); /* offsets inside string/char literals */
  for (int i = 0; i < toks.count; i++) {
    Token t = toks.data[i];
    if (t.kind == TOK_STRING || t.kind == TOK_RAWSTR || t.kind == TOK_CHAR) {
      size_t off = (size_t)(t.start - src);
      for (int k = 0; k < t.len && off + (size_t)k < slen; k++) lit[off + k] = 1;
    }
  }
  int maxline = 1;
  for (size_t i = 0; i < slen; i++)
    if (src[i] == '\n') maxline++;
  unsigned char *blank = calloc((size_t)maxline + 2, 1);
  Cmt *cms = NULL;
  int cap = 0, n = 0;

  int line = 1;
  size_t i = 0;
  for (;;) {
    size_t ls = i, e = i;
    while (e < slen && src[e] != '\n') e++;
    long cstart = -1;
    int isblank = 1;
    for (size_t p = ls; p < e; p++) {
      if (src[p] == '/' && p + 1 < e && src[p + 1] == '/' && !lit[p]) {
        cstart = (long)p;
        break;
      }
      if (src[p] != ' ' && src[p] != '\t' && src[p] != '\r') isblank = 0;
    }
    if (cstart >= 0) {
      int own = 1;
      for (size_t p = ls; p < (size_t)cstart; p++)
        if (src[p] != ' ' && src[p] != '\t' && src[p] != '\r') { own = 0; break; }
      int clen = (int)(e - (size_t)cstart);
      while (clen > 0) {
        char ch = src[cstart + clen - 1];
        if (ch == ' ' || ch == '\t' || ch == '\r') clen--; else break;
      }
      if (n == cap) { cap = cap ? cap * 2 : 16; cms = realloc(cms, (size_t)cap * sizeof(Cmt)); }
      cms[n++] = (Cmt){line, src + cstart, clen, own, 0};
    } else if (isblank) {
      blank[line] = 1;
    }
    if (e >= slen) break;
    i = e + 1;
    line++;
  }
  free(lit);
  token_list_free(&toks);
  return (Triv){cms, n, blank, maxline};
}

/* ------------------------------------------------------------------ */
/* Formatter state                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
  Buf out;
  int indent;
  Triv tv;
  int last_line; /* highest source line accounted for */
  int sob;       /* suppress a blank line (just opened a block) */
} F;

static void indent(F *f) {
  for (int i = 0; i < f->indent; i++) emit(&f->out, "  ");
}
static void nl(F *f) { emit(&f->out, "\n"); }

static int ends_blank(F *f) {
  return f->out.n >= 2 && f->out.s[f->out.n - 1] == '\n' && f->out.s[f->out.n - 2] == '\n';
}
static void trim_trailing_blank(F *f) {
  while (ends_blank(f)) { f->out.n--; f->out.s[f->out.n] = '\0'; }
}

/* the source line span of a subtree (0 if it carries no positioned token) */
static void line_span(Node *n, int *lo, int *hi) {
  if (!n) return;
  if (n->tok.line > 0) {
    if (*lo == 0 || n->tok.line < *lo) *lo = n->tok.line;
    if (n->tok.line > *hi) *hi = n->tok.line;
  }
  for (int i = 0; i < n->nkids; i++) line_span(n->kids[i], lo, hi);
}
static int node_lo(Node *n) { int lo = 0, hi = 0; line_span(n, &lo, &hi); return lo; }
static int node_hi(Node *n) { int lo = 0, hi = 0; line_span(n, &lo, &hi); return hi; }

static int own_comment_at(F *f, int line) {
  for (int i = 0; i < f->tv.n; i++)
    if (!f->tv.c[i].used && f->tv.c[i].own && f->tv.c[i].line == line) return i;
  return -1;
}
static int trailing_comment_at(F *f, int line) {
  for (int i = 0; i < f->tv.n; i++)
    if (!f->tv.c[i].used && !f->tv.c[i].own && f->tv.c[i].line == line) return i;
  return -1;
}

/* flush blank lines and own-line comments that sit before `target` */
static void emit_pre(F *f, int target) {
  if (target <= 0) return;
  for (int L = f->last_line + 1; L < target; L++) {
    int ci = own_comment_at(f, L);
    if (ci >= 0) {
      indent(f);
      breserve(&f->out, (size_t)f->tv.c[ci].len);
      memcpy(f->out.s + f->out.n, f->tv.c[ci].s, (size_t)f->tv.c[ci].len);
      f->out.n += (size_t)f->tv.c[ci].len;
      f->out.s[f->out.n] = '\0';
      nl(f);
      f->tv.c[ci].used = 1;
      f->sob = 0;
    } else if (L <= f->tv.maxline && f->tv.blank[L]) {
      if (!f->sob && !ends_blank(f) && f->out.n > 0) nl(f);
    }
  }
  if (target - 1 > f->last_line) f->last_line = target - 1;
}

/* append a trailing comment that sits on `line`, if any */
static void emit_trailing(F *f, int line) {
  int ci = trailing_comment_at(f, line);
  if (ci < 0) return;
  emit(&f->out, "  ");
  breserve(&f->out, (size_t)f->tv.c[ci].len);
  memcpy(f->out.s + f->out.n, f->tv.c[ci].s, (size_t)f->tv.c[ci].len);
  f->out.n += (size_t)f->tv.c[ci].len;
  f->out.s[f->out.n] = '\0';
  f->tv.c[ci].used = 1;
}

/* ------------------------------------------------------------------ */
/* Forward decls                                                       */
/* ------------------------------------------------------------------ */

static void fmt_type(F *f, Node *n);
static void fmt_expr(F *f, Node *n);
static void fmt_stmt(F *f, Node *n);
static void fmt_stmt_inline(F *f, Node *n);
static void fmt_block(F *f, Node *blk);
static void fmt_decl(F *f, Node *n);
static void fmt_field(F *f, Node *n);
static void fmt_switch(F *f, Node *n);
static void fmt_if(F *f, Node *n);
static void fmt_iflet(F *f, Node *n);

static Node *kid_kind(Node *n, NodeKind k) {
  for (int i = 0; i < n->nkids; i++)
    if (n->kids[i]->kind == k) return n->kids[i];
  return NULL;
}

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

static void fmt_type(F *f, Node *n) {
  if (!n) return;
  switch (n->kind) {
    case ND_TYPE_NAME: {
      emit_tok(&f->out, n->tok);
      Node *args = kid_kind(n, ND_TYPE_ARGS); /* generic type: Map<K, V> */
      if (args) {
        emit(&f->out, "<");
        for (int i = 0; i < args->nkids; i++) {
          if (i) emit(&f->out, ", ");
          fmt_type(f, args->kids[i]);
        }
        emit(&f->out, ">");
      }
      return;
    }
    case ND_TYPE_OPTIONAL: fmt_type(f, n->kids[0]); emit(&f->out, "?"); return;
    case ND_TYPE_PTR:
      emit(&f->out, "*");
      if (n->flags & F_VOLATILE) emit(&f->out, "volatile ");
      if (n->flags & F_PTRCONST) emit(&f->out, "const ");
      fmt_type(f, n->kids[0]);
      return;
    case ND_TYPE_MANYPTR:
      emit(&f->out, "[*]");
      if (n->flags & F_PTRCONST) emit(&f->out, "const ");
      fmt_type(f, n->kids[0]);
      return;
    case ND_TYPE_SLICE:
      emit(&f->out, "[]");
      if (n->flags & F_SLICECONST) emit(&f->out, "const ");
      fmt_type(f, n->kids[0]);
      return;
    case ND_TYPE_ARRAY:
      emit(&f->out, "[");
      if (n->nkids > 1) fmt_expr(f, n->kids[0]); /* length */
      emit(&f->out, "]");
      fmt_type(f, n->kids[n->nkids - 1]);
      return;
    case ND_TYPE_FUNC: {
      emit(&f->out, "func(");
      int printed = 0;
      for (int i = 0; i < n->nkids - 1; i++) {
        if (printed++) emit(&f->out, ", ");
        fmt_type(f, n->kids[i]);
      }
      emit(&f->out, ")");
      if (n->nkids > 0) { emit(&f->out, " -> "); fmt_type(f, n->kids[n->nkids - 1]); }
      return;
    }
    case ND_TYPE_MEMBER:
      fmt_type(f, n->kids[0]);
      emit(&f->out, ".");
      emit_tok(&f->out, n->tok);
      return;
    case ND_GENERIC: {
      emit_tok(&f->out, n->tok);
      Node *args = kid_kind(n, ND_TYPE_ARGS);
      if (args) {
        emit(&f->out, "<");
        for (int i = 0; i < args->nkids; i++) {
          if (i) emit(&f->out, ", ");
          fmt_type(f, args->kids[i]);
        }
        emit(&f->out, ">");
      }
      return;
    }
    default:
      /* a type position holding an expression (e.g. array length) */
      fmt_expr(f, n);
      return;
  }
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static int expr_prec(Node *n) {
  switch (n->kind) {
    case ND_CATCH: return 0;
    case ND_ORELSE: return 1;
    case ND_RANGE: return 6;
    case ND_BINARY: {
      switch (n->tok.kind) {
        case TOK_PIPEPIPE: return 2;
        case TOK_AMPAMP: return 3;
        case TOK_EQEQ: case TOK_BANGEQ: return 4;
        case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: return 5;
        case TOK_PIPE: return 7;
        case TOK_CARET: return 8;
        case TOK_AMP: return 9;
        case TOK_SHL: case TOK_SHR: return 10;
        case TOK_PLUS: case TOK_MINUS: case TOK_PLUSPCT: case TOK_MINUSPCT: return 11;
        case TOK_STAR: case TOK_SLASH: case TOK_PERCENT: case TOK_STARPCT: return 12;
        default: return 1; /* e.g. channel send `<-` */
      }
    }
    case ND_UNARY: case ND_TRY: case ND_THROW: return 13;
    default: return 100; /* atomic / postfix */
  }
}

/* emit a child, parenthesizing only when precedence requires it */
static void fmt_child(F *f, Node *c, int parent_prec, int is_right) {
  int pc = expr_prec(c);
  int need = pc < parent_prec || (is_right && pc == parent_prec && parent_prec > 0);
  if (need) { emit(&f->out, "("); fmt_expr(f, c); emit(&f->out, ")"); }
  else fmt_expr(f, c);
}

/* base of a postfix operator (call/member/index): parenthesize non-atoms */
static void fmt_postfix_base(F *f, Node *c) {
  if (expr_prec(c) < 100) { emit(&f->out, "("); fmt_expr(f, c); emit(&f->out, ")"); }
  else fmt_expr(f, c);
}

static void fmt_args(F *f, Node *n) {
  emit(&f->out, "(");
  int printed = 0;
  for (int i = 0; i < n->nkids; i++) {
    Node *a = n->kids[i];
    if (a->kind != ND_ARG) continue;
    if (printed++) emit(&f->out, ", ");
    if (a->flags & F_NAMED) { emit_tok(&f->out, a->tok); emit(&f->out, ": "); }
    fmt_expr(f, a->kids[a->nkids - 1]);
  }
  emit(&f->out, ")");
}

static void fmt_structlit(F *f, Node *n) {
  if (n->kids[0]->kind == ND_GENERIC) fmt_type(f, n->kids[0]);
  else emit_tok(&f->out, n->kids[0]->tok);
  int fields = n->nkids - 1;
  if (fields <= 0) { emit(&f->out, "{}"); return; }
  emit(&f->out, "{ ");
  for (int i = 1; i < n->nkids; i++) {
    if (i > 1) emit(&f->out, ", ");
    Node *fi = n->kids[i];
    if (fi->kind == ND_FIELDINIT) {
      emit_tok(&f->out, fi->tok);
      emit(&f->out, ": ");
      fmt_expr(f, fi->kids[0]);
    } else {
      fmt_expr(f, fi);
    }
  }
  emit(&f->out, " }");
}

static void fmt_expr(F *f, Node *n) {
  if (!n) return;
  if ((n->flags & F_COMP) && n->kind != ND_IF) emit(&f->out, "comp ");
  /* a `comp { … }` execution block in value position */
  if (n->kind == ND_BLOCK) { fmt_block(f, n); return; }
  switch (n->kind) {
    case ND_INT: case ND_FLOAT: case ND_STRING: case ND_RAWSTRING:
    case ND_CHAR: case ND_BOOL: case ND_IDENT:
      emit_tok(&f->out, n->tok);
      return;
    case ND_NULLLIT: emit(&f->out, "null"); return;
    case ND_UNREACHABLE: emit(&f->out, "unreachable"); return;
    case ND_SELF: emit(&f->out, "self"); return;
    case ND_GENERIC: fmt_type(f, n); return;
    case ND_BINARY: {
      int p = expr_prec(n);
      fmt_child(f, n->kids[0], p, 0);
      emit(&f->out, " ");
      emit_tok(&f->out, n->tok);
      emit(&f->out, " ");
      fmt_child(f, n->kids[1], p, 1);
      return;
    }
    case ND_RANGE:
      fmt_child(f, n->kids[0], 6, 0);
      emit_tok(&f->out, n->tok);
      fmt_child(f, n->kids[1], 6, 1);
      return;
    case ND_UNARY: {
      int recv = n->tok.kind == TOK_CHANARROW;
      emit_tok(&f->out, n->tok);
      if (recv) emit(&f->out, " ");
      fmt_child(f, n->kids[0], 13, 1);
      return;
    }
    case ND_TRY: emit(&f->out, "try "); fmt_child(f, n->kids[0], 13, 1); return;
    case ND_THROW: emit(&f->out, "throw "); fmt_child(f, n->kids[0], 13, 1); return;
    case ND_ORELSE:
      fmt_child(f, n->kids[0], 1, 0);
      emit(&f->out, " orelse ");
      fmt_child(f, n->kids[1], 1, 1);
      return;
    case ND_CATCH: {
      fmt_child(f, n->kids[0], 0, 0);
      emit(&f->out, " catch ");
      int handler = 1;
      if (n->nkids == 3) {
        emit(&f->out, "(");
        emit_tok(&f->out, n->kids[1]->tok);
        emit(&f->out, ") ");
        handler = 2;
      }
      if (n->kids[handler]->kind == ND_BLOCK) fmt_block(f, n->kids[handler]);
      else fmt_expr(f, n->kids[handler]);
      return;
    }
    case ND_CALL:
      fmt_postfix_base(f, n->kids[0]);
      fmt_args(f, n);
      return;
    case ND_INDEX:
      fmt_postfix_base(f, n->kids[0]);
      emit(&f->out, "[");
      fmt_expr(f, n->kids[1]);
      emit(&f->out, "]");
      return;
    case ND_MEMBER:
      fmt_postfix_base(f, n->kids[0]);
      emit(&f->out, ".");
      emit_tok(&f->out, n->tok);
      return;
    case ND_OPTMEMBER:
      fmt_postfix_base(f, n->kids[0]);
      emit(&f->out, "?.");
      emit_tok(&f->out, n->tok);
      return;
    case ND_STRUCTLIT: fmt_structlit(f, n); return;
    case ND_STRUCT: { /* anonymous struct *type* as a value (types-as-values) */
      emit(&f->out, "struct { ");
      int p = 0;
      for (int i = 0; i < n->nkids; i++) {
        if (n->kids[i]->kind == ND_GENERICS || n->kids[i]->kind == ND_CONFORMS) continue;
        if (p++) emit(&f->out, "  ");
        fmt_field(f, n->kids[i]);
      }
      emit(&f->out, " }");
      return;
    }
    case ND_SWITCH: fmt_switch(f, n); return;
    case ND_IF: fmt_if(f, n); return;       /* if is also an expression */
    case ND_LOOP:                           /* ...and so is `loop` (§8) */
      if (n->label.len > 0) { emit_tok(&f->out, n->label); emit(&f->out, ": "); }
      emit(&f->out, "loop ");
      fmt_block(f, n->kids[0]);
      return;
    case ND_IFLET: fmt_iflet(f, n); return;
    case ND_ARRAYLIT:
      emit(&f->out, "[");
      for (int i = 0; i < n->nkids; i++) {
        if (i) emit(&f->out, ", ");
        fmt_expr(f, n->kids[i]);
      }
      emit(&f->out, "]");
      return;
    case ND_TUPLE:
      emit(&f->out, "(");
      for (int i = 0; i < n->nkids; i++) {
        if (i) emit(&f->out, ", ");
        fmt_expr(f, n->kids[i]);
      }
      emit(&f->out, ")");
      return;
    case ND_LAMBDA: {
      Node *params = n->kids[0];
      emit(&f->out, "(");
      for (int i = 0; i < params->nkids; i++) {
        if (i) emit(&f->out, ", ");
        emit_tok(&f->out, params->kids[i]->tok);
        Node *ty = NULL;
        for (int j = 0; j < params->kids[i]->nkids; j++) {
          NodeKind k = params->kids[i]->kids[j]->kind;
          if (k != ND_BLOCK) ty = params->kids[i]->kids[j];
        }
        if (ty) { emit(&f->out, ": "); fmt_type(f, ty); }
      }
      emit(&f->out, ") => ");
      if (n->kids[1]->kind == ND_BLOCK) fmt_block(f, n->kids[1]);
      else fmt_expr(f, n->kids[1]);
      return;
    }
    default:
      if (n->tok.len > 0) emit_tok(&f->out, n->tok);
      return;
  }
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

/* emit a sequence of statements/members inside an open brace */
static void fmt_body(F *f, Node *container, void (*one)(F *, Node *)) {
  f->indent++;
  f->sob = 1;
  for (int i = 0; i < container->nkids; i++) {
    Node *k = container->kids[i];
    emit_pre(f, node_lo(k));
    f->sob = 0;
    one(f, k);
    if (node_hi(k) > f->last_line) f->last_line = node_hi(k);
  }
  /* flush comments (not blanks) before the closing brace */
  int close = node_hi(container);
  for (int L = f->last_line + 1; L <= close; L++) {
    int ci = own_comment_at(f, L);
    if (ci >= 0) {
      indent(f);
      breserve(&f->out, (size_t)f->tv.c[ci].len);
      memcpy(f->out.s + f->out.n, f->tv.c[ci].s, (size_t)f->tv.c[ci].len);
      f->out.n += (size_t)f->tv.c[ci].len;
      f->out.s[f->out.n] = '\0';
      nl(f);
      f->tv.c[ci].used = 1;
    }
  }
  if (close > f->last_line) f->last_line = close;
  f->indent--;
  trim_trailing_blank(f);
}

static void fmt_block(F *f, Node *blk) {
  if (blk->nkids == 0 && node_lo(blk) == node_hi(blk)) { emit(&f->out, "{}"); return; }
  emit(&f->out, "{");
  nl(f);
  fmt_body(f, blk, fmt_stmt);
  indent(f);
  emit(&f->out, "}");
}

/* a single statement, already at the right indent via emit_pre's caller */
static void fmt_stmt(F *f, Node *n) {
  indent(f);
  int lo = node_lo(n), hi = node_hi(n);
  switch (n->kind) {
    case ND_VARDECL: fmt_decl(f, n); break;
    case ND_EXPRSTMT: fmt_expr(f, n->kids[0]); break;
    case ND_ASSIGN:
      fmt_expr(f, n->kids[0]);
      emit(&f->out, " ");
      emit_tok(&f->out, n->tok);
      emit(&f->out, " ");
      fmt_expr(f, n->kids[1]);
      break;
    case ND_RETURN:
      emit(&f->out, "return");
      if (n->nkids > 0) { emit(&f->out, " "); fmt_expr(f, n->kids[0]); }
      break;
    case ND_BREAK:
      emit(&f->out, "break");
      if (n->label.len > 0) { emit(&f->out, " :"); emit_tok(&f->out, n->label); }
      if (n->nkids > 0) { emit(&f->out, " "); fmt_expr(f, n->kids[0]); }
      break;
    case ND_CONTINUE:
      emit(&f->out, "continue");
      if (n->label.len > 0) { emit(&f->out, " :"); emit_tok(&f->out, n->label); }
      break;
    case ND_THROW: emit(&f->out, "throw "); fmt_expr(f, n->kids[0]); break;
    case ND_GO: emit(&f->out, "go "); fmt_expr(f, n->kids[0]); break;
    case ND_DEFER:
    case ND_ERRDEFER:
      emit(&f->out, n->kind == ND_DEFER ? "defer " : "errdefer ");
      if (n->kids[0]->kind == ND_BLOCK) fmt_block(f, n->kids[0]);
      else fmt_stmt_inline(f, n->kids[0]);
      break;
    case ND_IF: fmt_if(f, n); break;
    case ND_IFLET: fmt_iflet(f, n); break;
    case ND_WHILE:
      if (n->label.len > 0) { emit_tok(&f->out, n->label); emit(&f->out, ": "); }
      emit(&f->out, "while ");
      fmt_expr(f, n->kids[0]);
      emit(&f->out, " ");
      fmt_block(f, n->kids[1]);
      break;
    case ND_LOOP:
      if (n->label.len > 0) { emit_tok(&f->out, n->label); emit(&f->out, ": "); }
      emit(&f->out, "loop ");
      fmt_block(f, n->kids[0]);
      break;
    case ND_FOR: {
      if (n->label.len > 0) { emit_tok(&f->out, n->label); emit(&f->out, ": "); }
      emit(&f->out, "for ");
      Node *pat = n->kids[0];
      if (pat->kind == ND_FORPAT) {
        emit(&f->out, "(");
        for (int i = 0; i < pat->nkids; i++) {
          if (i) emit(&f->out, ", ");
          emit_tok(&f->out, pat->kids[i]->tok);
        }
        emit(&f->out, ")");
      } else {
        emit_tok(&f->out, pat->tok);
      }
      emit(&f->out, " in ");
      fmt_expr(f, n->kids[1]);
      emit(&f->out, " ");
      fmt_block(f, n->kids[2]);
      break;
    }
    case ND_SWITCH: fmt_expr(f, n); break; /* switch-as-statement reuses expr form */
    case ND_SELECT: {
      emit(&f->out, "select {");
      nl(f);
      f->indent++;
      f->sob = 1;
      for (int i = 0; i < n->nkids; i++) {
        Node *arm = n->kids[i];
        emit_pre(f, node_lo(arm));
        f->sob = 0;
        indent(f);
        if (arm->flags & F_ELSE) {
          emit(&f->out, "else");
        } else {
          if (arm->flags & F_NAMED) { emit_tok(&f->out, arm->tok); emit(&f->out, " = "); }
          fmt_expr(f, arm->kids[0]);
        }
        emit(&f->out, " => ");
        Node *body = arm->kids[arm->nkids - 1];
        if (body->kind == ND_BLOCK) fmt_block(f, body);
        else fmt_expr(f, body);
        nl(f);
        if (node_hi(arm) > f->last_line) f->last_line = node_hi(arm);
      }
      f->indent--;
      trim_trailing_blank(f);
      indent(f);
      emit(&f->out, "}");
      break;
    }
    case ND_ASM: {
      emit(&f->out, "asm");
      if (n->flags & F_VOLATILE) emit(&f->out, " volatile");
      int multiline = n->nkids > 0 && n->kids[0]->tok.len >= 2 &&
                      n->kids[0]->tok.start[0] == '\\' && n->kids[0]->tok.start[1] == '\\';
      emit(&f->out, " (");
      if (multiline) {
        nl(f);
        f->indent++;
        for (int i = 0; i < n->nkids; i++) {
          indent(f);
          emit_tok(&f->out, n->kids[i]->tok);
          nl(f);
        }
        f->indent--;
        indent(f);
      } else {
        for (int i = 0; i < n->nkids; i++) {
          if (i) emit(&f->out, ", ");
          emit_tok(&f->out, n->kids[i]->tok);
        }
      }
      emit(&f->out, ")");
      break;
    }
    case ND_BLOCK: fmt_block(f, n); break;
    default: fmt_expr(f, n); break;
  }
  emit_trailing(f, hi);
  (void)lo;
  nl(f);
}

/* an if / if-else chain, bare (no leading indent or trailing newline) so it
 * works both as a statement and as an expression (`let x = if c { ... }`). */
static void fmt_if(F *f, Node *n) {
  emit(&f->out, "if ");
  fmt_expr(f, n->kids[0]);
  emit(&f->out, " ");
  fmt_block(f, n->kids[1]);
  if (n->nkids > 2) {
    emit(&f->out, " else ");
    if (n->kids[2]->kind == ND_IF) fmt_if(f, n->kids[2]);
    else if (n->kids[2]->kind == ND_IFLET) fmt_iflet(f, n->kids[2]);
    else fmt_block(f, n->kids[2]);
  }
}
static void fmt_iflet(F *f, Node *n) {
  emit(&f->out, "if let ");
  emit_tok(&f->out, n->tok);
  emit(&f->out, " = ");
  fmt_expr(f, n->kids[0]);
  emit(&f->out, " ");
  fmt_block(f, n->kids[1]);
  if (n->nkids > 2) {
    emit(&f->out, " else ");
    if (n->kids[2]->kind == ND_IF) fmt_if(f, n->kids[2]);
    else if (n->kids[2]->kind == ND_IFLET) fmt_iflet(f, n->kids[2]);
    else fmt_block(f, n->kids[2]);
  }
}

/* a deferred single statement, inline (no indent/newline) */
static void fmt_stmt_inline(F *f, Node *n) {
  size_t mark = f->out.n;
  fmt_stmt(f, n);
  size_t lead = (size_t)f->indent * 2;
  if (f->out.n > mark + lead) {
    memmove(f->out.s + mark, f->out.s + mark + lead, f->out.n - mark - lead);
    f->out.n -= lead;
    f->out.s[f->out.n] = '\0';
  }
  if (f->out.n > 0 && f->out.s[f->out.n - 1] == '\n') { f->out.n--; f->out.s[f->out.n] = '\0'; }
}

/* ------------------------------------------------------------------ */
/* switch (expression or statement form share this layout)             */
/* ------------------------------------------------------------------ */

static void fmt_switch(F *f, Node *n) {
  emit(&f->out, "switch ");
  fmt_expr(f, n->kids[0]);
  emit(&f->out, " {");
  nl(f);
  f->indent++;
  f->sob = 1;
  for (int i = 1; i < n->nkids; i++) {
    Node *arm = n->kids[i];
    if (arm->kind != ND_ARM) continue;
    emit_pre(f, node_lo(arm));
    f->sob = 0;
    indent(f);
    int npat = arm->nkids - 1;
    if (arm->flags & F_ELSE) {
      emit(&f->out, "else");
    } else {
      for (int p = 0; p < npat; p++) {
        if (p) emit(&f->out, ", ");
        fmt_expr(f, arm->kids[p]);
      }
    }
    emit(&f->out, " => ");
    Node *body = arm->kids[arm->nkids - 1];
    if (body->kind == ND_BLOCK) fmt_block(f, body);
    else if (body->kind == ND_BREAK || body->kind == ND_CONTINUE)
      fmt_stmt_inline(f, body);
    else fmt_expr(f, body);
    nl(f);
    if (node_hi(arm) > f->last_line) f->last_line = node_hi(arm);
  }
  f->indent--;
  trim_trailing_blank(f);
  indent(f);
  emit(&f->out, "}");
}

/* ------------------------------------------------------------------ */
/* Declarations & members                                              */
/* ------------------------------------------------------------------ */

static void emit_visibility(F *f, int flags) {
  if (flags & F_PUB) emit(&f->out, "pub ");
}

static void fmt_attr(F *f, Node *a) {
  emit(&f->out, "@");
  emit_tok(&f->out, a->tok);
  if (a->nkids > 0) {
    emit(&f->out, "(");
    for (int i = 0; i < a->nkids; i++) {
      if (i) emit(&f->out, ", ");
      if (a->kids[i]->kind == ND_RAW) emit_tok(&f->out, a->kids[i]->tok);
      else fmt_expr(f, a->kids[i]);
    }
    emit(&f->out, ")");
  }
}

static void fmt_params(F *f, Node *params) {
  emit(&f->out, "(");
  int printed = 0;
  for (int i = 0; i < params->nkids; i++) {
    Node *p = params->kids[i];
    if (printed++) emit(&f->out, ", ");
    if (p->flags & F_COMP) emit(&f->out, "comp "); /* comptime parameter */
    emit_tok(&f->out, p->tok);
    Node *ty = NULL, *def = NULL;
    for (int j = 0; j < p->nkids; j++) {
      NodeKind k = p->kids[j]->kind;
      if (k == ND_TYPE_NAME || k == ND_TYPE_OPTIONAL || k == ND_TYPE_PTR ||
          k == ND_TYPE_MANYPTR || k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY ||
          k == ND_TYPE_FUNC || k == ND_TYPE_MEMBER || k == ND_GENERIC)
        ty = p->kids[j];
      else
        def = p->kids[j];
    }
    if (ty) { emit(&f->out, ": "); fmt_type(f, ty); }
    if (def) { emit(&f->out, " = "); fmt_expr(f, def); }
  }
  emit(&f->out, ")");
}

static void fmt_generics(F *f, Node *g) {
  emit(&f->out, "<");
  for (int i = 0; i < g->nkids; i++) {
    Node *gp = g->kids[i];
    if (i) emit(&f->out, ", ");
    emit_tok(&f->out, gp->tok);
    if (gp->nkids > 0) { emit(&f->out, ": "); fmt_type(f, gp->kids[0]); }
  }
  emit(&f->out, ">");
}

static void fmt_func(F *f, Node *n) {
  emit_visibility(f, n->flags);
  emit(&f->out, "func ");
  emit_tok(&f->out, n->tok);
  Node *g = kid_kind(n, ND_GENERICS);
  if (g) fmt_generics(f, g);
  Node *params = kid_kind(n, ND_PARAMS);
  if (params) fmt_params(f, params);
  else emit(&f->out, "()");
  if (n->flags & F_THROWS) emit(&f->out, " throws");
  Node *ret = kid_kind(n, ND_RET);
  if (ret) { emit(&f->out, " -> "); fmt_type(f, ret->kids[0]); }
  /* requires / ensures contracts */
  for (int i = 0; i < n->nkids; i++) {
    if (n->kids[i]->kind == ND_REQUIRES) {
      nl(f); indent(f); emit(&f->out, "  requires ");
      fmt_expr(f, n->kids[i]->kids[0]);
    } else if (n->kids[i]->kind == ND_ENSURES) {
      nl(f); indent(f); emit(&f->out, "  ensures ");
      fmt_expr(f, n->kids[i]->kids[0]);
    }
  }
  Node *body = kid_kind(n, ND_BLOCK);
  if (body) { emit(&f->out, " "); fmt_block(f, body); }
}

/* members of a struct/enum/protocol/extend/errorset: indent + decl + nl */
static void fmt_member(F *f, Node *k) {
  indent(f);
  fmt_decl(f, k);
  emit_trailing(f, node_hi(k));
  nl(f);
}

static void fmt_type_decl(F *f, Node *n, const char *kw) {
  emit_visibility(f, n->flags);
  if (n->flags & F_PACKED) emit(&f->out, "packed ");
  emit(&f->out, kw);
  emit(&f->out, " ");
  emit_tok(&f->out, n->tok);
  Node *g = kid_kind(n, ND_GENERICS);
  if (g) fmt_generics(f, g);
  /* conformances: `: A, B` */
  int nconf = 0;
  for (int i = 0; i < n->nkids; i++) if (n->kids[i]->kind == ND_CONFORMS) nconf++;
  if (nconf) {
    emit(&f->out, ": ");
    int p = 0;
    for (int i = 0; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_CONFORMS) {
        if (p++) emit(&f->out, ", ");
        emit_tok(&f->out, n->kids[i]->tok);
      }
  }
  /* backing type for enums: `enum E: u8` (a TYPE_NAME directly under enum) */
  if (n->kind == ND_ENUM) {
    for (int i = 0; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_TYPE_NAME) {
        emit(&f->out, ": ");
        fmt_type(f, n->kids[i]);
        break;
      }
  }
  emit(&f->out, " {");
  nl(f);
  /* body: members are the non-(generics/conforms/backing-type) kids */
  f->indent++;
  f->sob = 1;
  for (int i = 0; i < n->nkids; i++) {
    Node *k = n->kids[i];
    if (k->kind == ND_GENERICS || k->kind == ND_CONFORMS) continue;
    if (n->kind == ND_ENUM && k->kind == ND_TYPE_NAME) continue;
    emit_pre(f, node_lo(k));
    f->sob = 0;
    fmt_member(f, k);
    if (node_hi(k) > f->last_line) f->last_line = node_hi(k);
  }
  int close = node_hi(n);
  for (int L = f->last_line + 1; L <= close; L++) {
    int ci = own_comment_at(f, L);
    if (ci >= 0) {
      indent(f);
      breserve(&f->out, (size_t)f->tv.c[ci].len);
      memcpy(f->out.s + f->out.n, f->tv.c[ci].s, (size_t)f->tv.c[ci].len);
      f->out.n += (size_t)f->tv.c[ci].len;
      f->out.s[f->out.n] = '\0';
      nl(f);
      f->tv.c[ci].used = 1;
    }
  }
  if (close > f->last_line) f->last_line = close;
  f->indent--;
  trim_trailing_blank(f);
  indent(f);
  emit(&f->out, "}");
}

static void fmt_field(F *f, Node *n) {
  emit_visibility(f, n->flags);
  emit_tok(&f->out, n->tok);
  /* a field is `name: Type [= default]` */
  Node *ty = NULL, *def = NULL;
  for (int j = 0; j < n->nkids; j++) {
    NodeKind k = n->kids[j]->kind;
    if (k == ND_TYPE_NAME || k == ND_TYPE_OPTIONAL || k == ND_TYPE_PTR ||
        k == ND_TYPE_MANYPTR || k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY ||
        k == ND_TYPE_FUNC || k == ND_TYPE_MEMBER || k == ND_GENERIC)
      ty = n->kids[j];
    else
      def = n->kids[j];
  }
  if (ty) { emit(&f->out, ": "); fmt_type(f, ty); }
  if (def) { emit(&f->out, " = "); fmt_expr(f, def); }
}

static void fmt_variant(F *f, Node *n) {
  emit_tok(&f->out, n->tok);
  /* payload types in parens; a trailing expr is an explicit value */
  int ntype = 0;
  Node *value = NULL;
  for (int j = 0; j < n->nkids; j++) {
    NodeKind k = n->kids[j]->kind;
    if (k == ND_TYPE_NAME || k == ND_TYPE_OPTIONAL || k == ND_TYPE_PTR ||
        k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY || k == ND_GENERIC)
      ntype++;
    else
      value = n->kids[j];
  }
  if (ntype) {
    emit(&f->out, "(");
    int p = 0;
    for (int j = 0; j < n->nkids; j++) {
      Node *k = n->kids[j];
      if (k == value) continue;
      if (p++) emit(&f->out, ", ");
      if (k->label.len) { /* `rect(w: f64, h: f64)`: the label is part of it */
        emit_tok(&f->out, k->label);
        emit(&f->out, ": ");
      }
      fmt_type(f, k);
    }
    emit(&f->out, ")");
  }
  if (value) { emit(&f->out, " = "); fmt_expr(f, value); }
}

static void fmt_import(F *f, Node *n) {
  int nname = 0;
  for (int i = 0; i < n->nkids; i++)
    if (n->kids[i]->kind == ND_IMPORT_NAME) nname++;
  Node *path = kid_kind(n, ND_PATH);
  Node *alias = kid_kind(n, ND_ALIAS);
  emit_visibility(f, n->flags); /* `pub import { … } from a.b` re-exports (§14) */
  emit(&f->out, "import ");
  if (nname) {
    emit(&f->out, "{ ");
    int p = 0;
    for (int i = 0; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_IMPORT_NAME) {
        if (p++) emit(&f->out, ", ");
        emit_tok(&f->out, n->kids[i]->tok);
      }
    emit(&f->out, " } from ");
  }
  if (path) {
    for (int i = 0; i < path->nkids; i++) {
      if (i) emit(&f->out, ".");
      emit_tok(&f->out, path->kids[i]->tok);
    }
  }
  if (alias) { emit(&f->out, " as "); emit_tok(&f->out, alias->tok); }
}

static void fmt_vardecl(F *f, Node *n) {
  emit_visibility(f, n->flags);
  if (n->flags & F_CONST) emit(&f->out, "const ");
  else if (n->flags & F_VAR) emit(&f->out, "var ");
  else emit(&f->out, "let ");
  emit_tok(&f->out, n->tok);
  Node *ty = NULL, *init = NULL;
  for (int i = 0; i < n->nkids; i++) {
    NodeKind k = n->kids[i]->kind;
    if (k == ND_TYPE_NAME || k == ND_TYPE_OPTIONAL || k == ND_TYPE_PTR ||
        k == ND_TYPE_MANYPTR || k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY ||
        k == ND_TYPE_FUNC || k == ND_TYPE_MEMBER || k == ND_GENERIC)
      ty = n->kids[i];
    else
      init = n->kids[i];
  }
  if (ty) { emit(&f->out, ": "); fmt_type(f, ty); }
  if (init) { emit(&f->out, " = "); fmt_expr(f, init); }
}

static void fmt_decl(F *f, Node *n) {
  /* a declaration's attributes are its leading children (the parser puts
   * them first, on a top-level item and on a member alike): each on its own
   * line, then the declaration as if it had none. They were printed for a
   * function only, so `@align(16) var g` lost its `@align`, `@bogus struct S`
   * became a field named `bogus`, and an attribute on a binding with no
   * value was printed as its value. */
  int na = 0;
  while (na < n->nkids && n->kids[na]->kind == ND_ATTR) {
    fmt_attr(f, n->kids[na++]);
    nl(f);
    indent(f);
  }
  if (na) {
    Node bare = *n;
    bare.kids += na;
    bare.nkids -= na;
    fmt_decl(f, &bare);
    return;
  }
  /* top-level `comp if` conditional compilation */
  if (n->kind == ND_IF && (n->flags & F_COMP)) {
    emit(&f->out, "comp ");
    fmt_if(f, n);
    return;
  }
  switch (n->kind) {
    case ND_PROFILE: emit(&f->out, "profile "); emit_tok(&f->out, n->tok); break;
    case ND_IMPORT: fmt_import(f, n); break;
    case ND_VARDECL: fmt_vardecl(f, n); break;
    case ND_FUNC: fmt_func(f, n); break;
    case ND_STRUCT: fmt_type_decl(f, n, "struct"); break;
    case ND_ENUM: fmt_type_decl(f, n, "enum"); break;
    case ND_UNION: fmt_type_decl(f, n, "union"); break;
    case ND_PROTOCOL: fmt_type_decl(f, n, "protocol"); break;
    case ND_EXTEND: fmt_type_decl(f, n, "extend"); break;
    case ND_ERRORSET: fmt_type_decl(f, n, "error"); break;
    case ND_FIELD: fmt_field(f, n); break;
    case ND_VARIANT: fmt_variant(f, n); break;
    case ND_ERRVARIANT: emit_tok(&f->out, n->tok); break;
    case ND_TEST:
      emit(&f->out, "test ");
      emit_tok(&f->out, n->tok);
      emit(&f->out, " ");
      fmt_block(f, kid_kind(n, ND_BLOCK));
      break;
    case ND_FUZZ:
      emit(&f->out, "fuzz ");
      emit_tok(&f->out, n->tok);
      { Node *p = kid_kind(n, ND_PARAMS); if (p) fmt_params(f, p); }
      emit(&f->out, " ");
      fmt_block(f, kid_kind(n, ND_BLOCK));
      break;
    default:
      if (n->nkids > 0) fmt_stmt(f, n);
      else if (n->tok.len > 0) emit_tok(&f->out, n->tok);
      break;
  }
}

/* ------------------------------------------------------------------ */
/* Driver                                                              */
/* ------------------------------------------------------------------ */

char *fmt_source(const char *src, Node *root) {
  F f = {0};
  f.tv = collect_trivia(src);

  for (int i = 0; i < root->nkids; i++) {
    Node *item = root->kids[i];
    emit_pre(&f, node_lo(item));
    fmt_decl(&f, item);
    emit_trailing(&f, node_hi(item));
    nl(&f);
    if (node_hi(item) > f.last_line) f.last_line = node_hi(item);
  }
  /* trailing file comments */
  for (int L = f.last_line + 1; L <= f.tv.maxline; L++) {
    int ci = own_comment_at(&f, L);
    if (ci >= 0) {
      breserve(&f.out, (size_t)f.tv.c[ci].len);
      memcpy(f.out.s + f.out.n, f.tv.c[ci].s, (size_t)f.tv.c[ci].len);
      f.out.n += (size_t)f.tv.c[ci].len;
      f.out.s[f.out.n] = '\0';
      nl(&f);
      f.tv.c[ci].used = 1;
    }
  }
  trim_trailing_blank(&f);

  free(f.tv.c);
  free(f.tv.blank);
  if (!f.out.s) { f.out.s = malloc(1); f.out.s[0] = '\0'; }
  return f.out.s;
}
