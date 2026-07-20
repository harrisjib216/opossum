#include "aarch64.h"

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

static void bput(Buf *b, const char *s) {
  size_t l = strlen(s);
  if (b->n + l + 1 > b->cap) {
    while (b->n + l + 1 > b->cap) b->cap = b->cap ? b->cap * 2 : 1024;
    b->s = realloc(b->s, b->cap);
  }
  memcpy(b->s + b->n, s, l);
  b->n += l;
  b->s[b->n] = '\0';
}
static void bfmt(Buf *b, const char *fmt, ...) {
  char tmp[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(tmp, sizeof(tmp), fmt, ap);
  va_end(ap);
  bput(b, tmp);
}

/* ------------------------------------------------------------------ */
/* Generator state                                                     */
/* ------------------------------------------------------------------ */

#define MAXLOCAL 128
#define MAXSTR 256

typedef struct {
  Token name;
  Token vars[64];
  long long vals[64];
  int nv;
} EnumI;

typedef struct {
  Token name;
  Token fields[32];
  int nf;
} StructI;

typedef struct {
  Buf text;   /* .text section (code) */
  Buf cstr;   /* __cstring section (string literals) */
  Diagnostics *d;
  EnumI enums[32];
  int nenum;
  StructI structs[32];
  int nstruct;
  Token fnames[128]; /* free-function names + whether they return a string */
  int fret_str[128];
  int nfn;
  /* locals of the function currently being emitted */
  Token names[MAXLOCAL];
  int offs[MAXLOCAL];
  Token lstruct[MAXLOCAL]; /* struct type of the local ({0} if scalar) */
  int lptr[MAXLOCAL];      /* 1 if the slot holds a pointer to the struct */
  int nlocals;
  int cursor;     /* next free frame offset (bytes); starts at 16 */
  int frame;      /* frame size in bytes (16-aligned) */
  int label;      /* label counter */
  int nstr;       /* number of emitted string literals */
  const char *ret_label; /* epilogue label of the current function */
  int had_error;
} Asm;

static int name_is(Token t, const char *w) {
  size_t l = strlen(w);
  return (size_t)t.len == l && memcmp(t.start, w, l) == 0;
}
/* a token whose text is a static literal (safe: literals live forever) */
static Token tok_lit(const char *s) {
  Token t = (Token){0};
  t.kind = TOK_IDENT;
  t.start = s;
  t.len = (int)strlen(s);
  return t;
}
static int tok_eq(Token a, Token b) {
  return a.len == b.len && a.len > 0 && memcmp(a.start, b.start, (size_t)a.len) == 0;
}

static void unsupported(Asm *a, Token at, const char *what) {
  a->had_error = 1;
  diag_add(a->d, DIAG_ERROR, 9001, at,
           "native backend does not support %s yet", what);
}

/* the index of a local, or -1 */
static int local_idx(Asm *a, Token name) {
  for (int i = 0; i < a->nlocals; i++)
    if (tok_eq(a->names[i], name)) return i;
  return -1;
}
static int local_off(Asm *a, Token name) {
  int i = local_idx(a, name);
  return i < 0 ? -1 : a->offs[i];
}
/* allocate `slots` 8-byte words; `stype` is the struct type ({0} if scalar),
 * `isptr` marks a slot that holds a pointer to a struct. */
static int local_add_full(Asm *a, Token name, int slots, Token stype, int isptr) {
  int off = local_off(a, name);
  if (off >= 0) return off;
  if (a->nlocals >= MAXLOCAL) return 16;
  off = a->cursor;
  a->cursor += slots * 8;
  a->names[a->nlocals] = name;
  a->offs[a->nlocals] = off;
  a->lstruct[a->nlocals] = stype;
  a->lptr[a->nlocals] = isptr;
  a->nlocals++;
  return off;
}
static int local_add(Asm *a, Token name) {
  return local_add_full(a, name, 1, (Token){0}, 0);
}

static StructI *struct_find(Asm *a, Token name) {
  for (int i = 0; i < a->nstruct; i++)
    if (tok_eq(a->structs[i].name, name)) return &a->structs[i];
  return NULL;
}
static int field_index(StructI *s, Token field) {
  for (int i = 0; i < s->nf; i++)
    if (tok_eq(s->fields[i], field)) return i;
  return -1;
}
/* the struct type of a struct-typed expression (a local var or `self`), or {0} */
static Token expr_struct(Asm *a, Node *n) {
  int i = -1;
  if (n->kind == ND_SELF) i = local_idx(a, tok_lit("self"));
  else if (n->kind == ND_IDENT) i = local_idx(a, n->tok);
  return i >= 0 ? a->lstruct[i] : (Token){0};
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static Node *find_kid(Node *n, NodeKind k) {
  for (int i = 0; i < n->nkids; i++)
    if (n->kids[i]->kind == k) return n->kids[i];
  return NULL;
}
static Node *vardecl_init(Node *n);

/* the value expression of a `=>` arm body (block → its last expr) */
static Node *block_value(Node *n) {
  if (n->kind != ND_BLOCK || n->nkids == 0) return n;
  Node *last = n->kids[n->nkids - 1];
  if (last->kind == ND_EXPRSTMT) return last->kids[0];
  return last;
}

/* record a plain enum's variant → integer value mapping */
static void record_enum(Asm *a, Node *en) {
  if (a->nenum >= 32) return;
  EnumI *e = &a->enums[a->nenum++];
  e->name = en->tok;
  e->nv = 0;
  long long next = 0;
  for (int i = 0; i < en->nkids; i++) {
    Node *v = en->kids[i];
    if (v->kind != ND_VARIANT || e->nv >= 64) continue;
    long long val = next;
    for (int j = 0; j < v->nkids; j++) /* explicit `= N` value? */
      if (v->kids[j]->kind == ND_INT) { val = strtoll(v->kids[j]->tok.start, NULL, 0); break; }
    e->vars[e->nv] = v->tok;
    e->vals[e->nv] = val;
    e->nv++;
    next = val + 1;
  }
}

static void record_struct(Asm *a, Node *st) {
  if (a->nstruct >= 32) return;
  StructI *s = &a->structs[a->nstruct++];
  s->name = st->tok;
  s->nf = 0;
  for (int i = 0; i < st->nkids; i++)
    if (st->kids[i]->kind == ND_FIELD && s->nf < 32) s->fields[s->nf++] = st->kids[i]->tok;
}

/* if `Type.variant` names a known enum value, return 1 and set *out */
static int enum_value(Asm *a, Node *member, long long *out) {
  if (member->kind != ND_MEMBER || member->kids[0]->kind != ND_IDENT) return 0;
  for (int i = 0; i < a->nenum; i++) {
    if (!tok_eq(a->enums[i].name, member->kids[0]->tok)) continue;
    for (int j = 0; j < a->enums[i].nv; j++)
      if (tok_eq(a->enums[i].vars[j], member->tok)) { *out = a->enums[i].vals[j]; return 1; }
  }
  return 0;
}

/* load a 64-bit immediate into a register */
static void mov_imm(Asm *a, const char *reg, long long v) {
  if (v >= 0 && v < 65536) {
    bfmt(&a->text, "\tmov\t%s, #%lld\n", reg, v);
    return;
  }
  unsigned long long u = (unsigned long long)v;
  bfmt(&a->text, "\tmovz\t%s, #%llu\n", reg, u & 0xffff);
  if ((u >> 16) & 0xffff) bfmt(&a->text, "\tmovk\t%s, #%llu, lsl #16\n", reg, (u >> 16) & 0xffff);
  if ((u >> 32) & 0xffff) bfmt(&a->text, "\tmovk\t%s, #%llu, lsl #32\n", reg, (u >> 32) & 0xffff);
  if ((u >> 48) & 0xffff) bfmt(&a->text, "\tmovk\t%s, #%llu, lsl #48\n", reg, (u >> 48) & 0xffff);
}

/* parse an opossum integer-literal token to a long long */
static long long int_value(Token t) {
  char buf[32];
  int j = 0;
  for (int i = 0; i < t.len && j < 31; i++)
    if (t.start[i] != '_') buf[j++] = t.start[i];
  buf[j] = '\0';
  return strtoll(buf, NULL, 0);
}

/* emit a string literal into __cstring, return its label number */
static int emit_string(Asm *a, Token t) {
  /* t includes the surrounding quotes; decode simple escapes */
  int id = a->nstr++;
  bfmt(&a->cstr, "Lstr%d:\n\t.byte ", id);
  int first = 1;
  for (int i = 1; i + 1 < t.len; i++) {
    unsigned char c = (unsigned char)t.start[i];
    if (c == '\\' && i + 2 < t.len) {
      char e = t.start[i + 1];
      if (e == 'n') { c = '\n'; i++; }
      else if (e == 't') { c = '\t'; i++; }
      else if (e == '\\') { c = '\\'; i++; }
      else if (e == '"') { c = '"'; i++; }
      else if (e == '0') { c = '\0'; i++; }
    }
    if (!first) bput(&a->cstr, ", ");
    bfmt(&a->cstr, "%u", c);
    first = 0;
  }
  if (!first) bput(&a->cstr, ", ");
  bput(&a->cstr, "0\n");
  return id;
}

/* ------------------------------------------------------------------ */
/* Expressions — result in x0                                          */
/* ------------------------------------------------------------------ */

static void gen_expr(Asm *a, Node *n);

/* does a free function return a string? */
static int func_returns_string(Asm *a, Token name) {
  for (int i = 0; i < a->nfn; i++)
    if (tok_eq(a->fnames[i], name)) return a->fret_str[i];
  return 0;
}

/* is an expression string-typed (a literal or a string-returning call)? */
static int is_str_expr(Asm *a, Node *n) {
  if (n->kind == ND_STRING) return 1;
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT)
    return func_returns_string(a, n->kids[0]->tok);
  return 0;
}

static void push_x0(Asm *a) { bput(&a->text, "\tstr\tx0, [sp, #-16]!\n"); }

/* put the base address of a struct-typed local (or `self`) into x0 */
static void load_struct_addr(Asm *a, Node *n) {
  int i = n->kind == ND_SELF ? local_idx(a, tok_lit("self"))
        : n->kind == ND_IDENT ? local_idx(a, n->tok) : -1;
  if (i < 0) { unsupported(a, n->tok, "address of this value"); return; }
  if (a->lptr[i]) bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", a->offs[i]); /* slot holds a pointer */
  else bfmt(&a->text, "\tadd\tx0, x29, #%d\n", a->offs[i]);            /* struct is inline */
}

/* compare `subj` against a scalar `val`; leaves the flags set (cmp x0, x1) */
static void gen_cmp(Asm *a, Node *subj, Node *val) {
  gen_expr(a, subj);
  push_x0(a);
  gen_expr(a, val);
  bput(&a->text, "\tmov\tx1, x0\n\tldr\tx0, [sp], #16\n\tcmp\tx0, x1\n");
}

/* a `switch` used as an expression: result (int or string address) in x0 */
static void gen_switch_expr(Asm *a, Node *sw) {
  Node *subj = sw->kids[0];
  Node *arms[64], *elsearm = NULL;
  int na = 0;
  for (int i = 1; i < sw->nkids; i++) {
    Node *arm = sw->kids[i];
    if (arm->kind != ND_ARM) continue;
    if (arm->flags & F_ELSE) elsearm = arm;
    else if (na < 64) arms[na++] = arm;
  }
  int nconds;
  Node *fallback;
  if (elsearm) { nconds = na; fallback = block_value(elsearm->kids[elsearm->nkids - 1]); }
  else if (na > 0) { nconds = na - 1; fallback = block_value(arms[na - 1]->kids[arms[na - 1]->nkids - 1]); }
  else { unsupported(a, sw->tok, "empty switch"); return; }

  int end = a->label++;
  for (int k = 0; k < nconds; k++) {
    Node *arm = arms[k];
    int npat = arm->nkids - 1;
    int hit = a->label++, next = a->label++;
    for (int p = 0; p < npat; p++) {
      Node *pat = arm->kids[p];
      if (pat->kind == ND_RANGE) {
        int skip = a->label++;
        gen_cmp(a, subj, pat->kids[0]);
        bfmt(&a->text, "\tb.lt\tLsw%d\n", skip);
        gen_cmp(a, subj, pat->kids[1]);
        bfmt(&a->text, "\tb%s\tLsw%d\n", pat->tok.kind == TOK_RANGE_CLOSED ? ".gt" : ".ge", skip);
        bfmt(&a->text, "\tb\tLsw%d\n", hit);
        bfmt(&a->text, "Lsw%d:\n", skip);
      } else {
        gen_cmp(a, subj, pat);
        bfmt(&a->text, "\tb.eq\tLsw%d\n", hit);
      }
    }
    bfmt(&a->text, "\tb\tLsw%d\n", next);
    bfmt(&a->text, "Lsw%d:\n", hit);
    gen_expr(a, block_value(arm->kids[arm->nkids - 1]));
    bfmt(&a->text, "\tb\tLsw%d\n", end);
    bfmt(&a->text, "Lsw%d:\n", next);
  }
  gen_expr(a, fallback);
  bfmt(&a->text, "Lsw%d:\n", end);
}

/* load the address of string literal `id` into x0 */
static void load_str_addr(Asm *a, int id) {
  bfmt(&a->text, "\tadrp\tx0, Lstr%d@PAGE\n", id);
  bfmt(&a->text, "\tadd\tx0, x0, Lstr%d@PAGEOFF\n", id);
}

/* printf(fmt, val): fmt address in x0, the (single) variadic value on the
 * stack — Apple's arm64 ABI passes variadic args on the stack. */
static void call_printf(Asm *a, int fmt_id) {
  bput(&a->text, "\tmov\tx8, x0\n");         /* save the value */
  bput(&a->text, "\tsub\tsp, sp, #16\n");
  bput(&a->text, "\tstr\tx8, [sp]\n");
  bfmt(&a->text, "\tadrp\tx0, Lfmt%d@PAGE\n", fmt_id);
  bfmt(&a->text, "\tadd\tx0, x0, Lfmt%d@PAGEOFF\n", fmt_id);
  bput(&a->text, "\tbl\t_printf\n");
  bput(&a->text, "\tadd\tsp, sp, #16\n");
}

static const char *cmp_cond(TokenKind k) {
  switch (k) {
    case TOK_LT: return "lt";
    case TOK_LE: return "le";
    case TOK_GT: return "gt";
    case TOK_GE: return "ge";
    case TOK_EQEQ: return "eq";
    case TOK_BANGEQ: return "ne";
    default: return NULL;
  }
}

/* a print/println call on a capability receiver, e.g. ctx.io.println(x) */
static int gen_print(Asm *a, Node *call) {
  Node *callee = call->kids[0];
  if (callee->kind != ND_MEMBER) return 0;
  int nl, err = 0;
  if (name_is(callee->tok, "println")) nl = 1;
  else if (name_is(callee->tok, "print")) nl = 0;
  else if (name_is(callee->tok, "eprintln")) { nl = 1; err = 1; }
  else if (name_is(callee->tok, "eprint")) { nl = 0; err = 1; }
  else return 0;
  (void)err;
  Node *arg = NULL;
  for (int i = 1; i < call->nkids; i++)
    if (call->kids[i]->kind == ND_ARG) { arg = call->kids[i]->kids[call->kids[i]->nkids - 1]; break; }
  int is_str = arg && is_str_expr(a, arg);
  if (arg) gen_expr(a, arg); else { mov_imm(a, "x0", 0); is_str = 0; }
  /* choose the printf format literal id (see emit of Lfmt0..3) */
  int fmt = is_str ? (nl ? 3 : 2) : (nl ? 1 : 0);
  call_printf(a, fmt);
  return 1;
}

/* a call to a free function: f(args...) */
static void gen_call_func(Asm *a, Node *call) {
  Node *callee = call->kids[0];
  /* evaluate args left-to-right onto the stack, then pop into x0..xN */
  int nargs = 0;
  for (int i = 1; i < call->nkids; i++) {
    if (call->kids[i]->kind != ND_ARG) continue;
    Node *v = call->kids[i]->kids[call->kids[i]->nkids - 1];
    gen_expr(a, v);
    bput(&a->text, "\tstr\tx0, [sp, #-16]!\n");
    nargs++;
  }
  for (int i = nargs - 1; i >= 0; i--)
    bfmt(&a->text, "\tldr\tx%d, [sp], #16\n", i);
  bfmt(&a->text, "\tbl\t_%.*s\n", callee->tok.len, callee->tok.start);
}

/* a method call: recv.method(args) — self address passed in x0 */
static void gen_method_call(Asm *a, Node *call) {
  Node *callee = call->kids[0];
  Node *recv = callee->kids[0];
  Token st = expr_struct(a, recv);
  load_struct_addr(a, recv);
  push_x0(a); /* self */
  int total = 1;
  for (int i = 1; i < call->nkids; i++) {
    if (call->kids[i]->kind != ND_ARG) continue;
    gen_expr(a, call->kids[i]->kids[call->kids[i]->nkids - 1]);
    push_x0(a);
    total++;
  }
  for (int i = total - 1; i >= 0; i--) bfmt(&a->text, "\tldr\tx%d, [sp], #16\n", i);
  bfmt(&a->text, "\tbl\t_%.*s_%.*s\n", st.len, st.start, callee->tok.len, callee->tok.start);
}

static void gen_expr(Asm *a, Node *n) {
  switch (n->kind) {
    case ND_INT:
      mov_imm(a, "x0", int_value(n->tok));
      return;
    case ND_BOOL:
      mov_imm(a, "x0", name_is(n->tok, "true") ? 1 : 0);
      return;
    case ND_STRING: {
      int id = emit_string(a, n->tok);
      load_str_addr(a, id);
      return;
    }
    case ND_IDENT: {
      int off = local_off(a, n->tok);
      if (off < 0) { unsupported(a, n->tok, "this variable"); return; }
      bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", off);
      return;
    }
    case ND_UNARY:
      gen_expr(a, n->kids[0]);
      if (n->tok.kind == TOK_MINUS) bput(&a->text, "\tneg\tx0, x0\n");
      else if (n->tok.kind == TOK_BANG) bput(&a->text, "\tcmp\tx0, #0\n\tcset\tx0, eq\n");
      else unsupported(a, n->tok, "this unary operator");
      return;
    case ND_BINARY: {
      gen_expr(a, n->kids[0]);
      bput(&a->text, "\tstr\tx0, [sp, #-16]!\n"); /* push left */
      gen_expr(a, n->kids[1]);
      bput(&a->text, "\tmov\tx1, x0\n");           /* right -> x1 */
      bput(&a->text, "\tldr\tx0, [sp], #16\n");    /* pop left -> x0 */
      const char *cc = cmp_cond(n->tok.kind);
      if (cc) { bfmt(&a->text, "\tcmp\tx0, x1\n\tcset\tx0, %s\n", cc); return; }
      switch (n->tok.kind) {
        case TOK_PLUS: case TOK_PLUSPCT: bput(&a->text, "\tadd\tx0, x0, x1\n"); return;
        case TOK_MINUS: case TOK_MINUSPCT: bput(&a->text, "\tsub\tx0, x0, x1\n"); return;
        case TOK_STAR: case TOK_STARPCT: bput(&a->text, "\tmul\tx0, x0, x1\n"); return;
        case TOK_SLASH: bput(&a->text, "\tsdiv\tx0, x0, x1\n"); return;
        case TOK_PERCENT:
          bput(&a->text, "\tsdiv\tx2, x0, x1\n\tmsub\tx0, x2, x1, x0\n"); return;
        case TOK_AMPAMP: bput(&a->text, "\tand\tx0, x0, x1\n"); return;
        case TOK_PIPEPIPE: bput(&a->text, "\torr\tx0, x0, x1\n"); return;
        default: unsupported(a, n->tok, "this operator"); return;
      }
    }
    case ND_MEMBER: {
      long long ev;
      if (enum_value(a, n, &ev)) { mov_imm(a, "x0", ev); return; }
      /* struct field read: base address in x0, then load the field */
      Token st = expr_struct(a, n->kids[0]);
      StructI *s = st.len ? struct_find(a, st) : NULL;
      int fi = s ? field_index(s, n->tok) : -1;
      if (fi >= 0) {
        load_struct_addr(a, n->kids[0]);
        bfmt(&a->text, "\tldr\tx0, [x0, #%d]\n", fi * 8);
        return;
      }
      unsupported(a, n->tok, "this field/member access");
      return;
    }
    case ND_SWITCH:
      gen_switch_expr(a, n);
      return;
    case ND_CALL:
      if (gen_print(a, n)) return;
      if (n->kids[0]->kind == ND_IDENT) { gen_call_func(a, n); return; }
      if (n->kids[0]->kind == ND_MEMBER && expr_struct(a, n->kids[0]->kids[0]).len) {
        gen_method_call(a, n);
        return;
      }
      unsupported(a, n->tok, "this call");
      return;
    default:
      unsupported(a, n->tok, "this expression");
      return;
  }
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

static void gen_stmt(Asm *a, Node *n);

static void gen_block(Asm *a, Node *b) {
  if (b->kind == ND_BLOCK)
    for (int i = 0; i < b->nkids; i++) gen_stmt(a, b->kids[i]);
  else
    gen_stmt(a, b);
}

static void gen_stmt(Asm *a, Node *n) {
  switch (n->kind) {
    case ND_BLOCK:
      for (int i = 0; i < n->nkids; i++) gen_stmt(a, n->kids[i]);
      return;
    case ND_VARDECL: {
      Node *init = vardecl_init(n);
      /* struct literal: store each field into the local's inline region */
      StructI *s = (init && init->kind == ND_STRUCTLIT) ? struct_find(a, init->kids[0]->tok) : NULL;
      if (s) {
        int off = local_add_full(a, n->tok, s->nf, s->name, 0);
        int pos = 0;
        for (int i = 1; i < init->nkids; i++) {
          Node *f = init->kids[i];
          Node *val = f->kind == ND_FIELDINIT ? f->kids[0] : f;
          int idx = f->kind == ND_FIELDINIT ? field_index(s, f->tok) : pos;
          gen_expr(a, val);
          bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off + idx * 8);
          pos++;
        }
        return;
      }
      int off = local_add(a, n->tok);
      if (init) gen_expr(a, init); else mov_imm(a, "x0", 0);
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off);
      return;
    }
    case ND_ASSIGN: {
      /* struct field assignment: self.width = ... (simple `=` only) */
      if (n->kids[0]->kind == ND_MEMBER) {
        Node *mem = n->kids[0];
        Token st = expr_struct(a, mem->kids[0]);
        StructI *s = st.len ? struct_find(a, st) : NULL;
        int fi = s ? field_index(s, mem->tok) : -1;
        if (fi >= 0 && n->tok.kind == TOK_EQ) {
          gen_expr(a, n->kids[1]);
          push_x0(a);                       /* save value */
          load_struct_addr(a, mem->kids[0]); /* base -> x0 */
          bput(&a->text, "\tmov\tx1, x0\n\tldr\tx0, [sp], #16\n"); /* x1=base, x0=value */
          bfmt(&a->text, "\tstr\tx0, [x1, #%d]\n", fi * 8);
          return;
        }
        unsupported(a, n->tok, "this assignment target");
        return;
      }
      if (n->kids[0]->kind != ND_IDENT) { unsupported(a, n->tok, "this assignment target"); return; }
      int off = local_off(a, n->kids[0]->tok);
      if (off < 0) { unsupported(a, n->kids[0]->tok, "assignment to unknown variable"); return; }
      if (n->tok.kind == TOK_EQ) {
        gen_expr(a, n->kids[1]);
      } else {
        /* compound: load, op, store */
        gen_expr(a, n->kids[1]);
        bput(&a->text, "\tmov\tx1, x0\n");
        bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", off);
        switch (n->tok.kind) {
          case TOK_PLUSEQ: bput(&a->text, "\tadd\tx0, x0, x1\n"); break;
          case TOK_MINUSEQ: bput(&a->text, "\tsub\tx0, x0, x1\n"); break;
          case TOK_STAREQ: bput(&a->text, "\tmul\tx0, x0, x1\n"); break;
          default: unsupported(a, n->tok, "this compound assignment"); return;
        }
      }
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off);
      return;
    }
    case ND_EXPRSTMT:
      gen_expr(a, n->kids[0]);
      return;
    case ND_RETURN:
      if (n->nkids > 0) gen_expr(a, n->kids[0]);
      bfmt(&a->text, "\tb\t%s\n", a->ret_label);
      return;
    case ND_IF: {
      int e = a->label++, d = a->label++;
      gen_expr(a, n->kids[0]);
      bfmt(&a->text, "\tcbz\tx0, Lelse%d\n", e);
      gen_block(a, n->kids[1]);
      bfmt(&a->text, "\tb\tLend%d\n", d);
      bfmt(&a->text, "Lelse%d:\n", e);
      if (n->nkids > 2) gen_block(a, n->kids[2]);
      bfmt(&a->text, "Lend%d:\n", d);
      return;
    }
    case ND_WHILE: {
      int s = a->label++, e = a->label++;
      bfmt(&a->text, "Lws%d:\n", s);
      gen_expr(a, n->kids[0]);
      bfmt(&a->text, "\tcbz\tx0, Lwe%d\n", e);
      gen_block(a, n->kids[1]);
      bfmt(&a->text, "\tb\tLws%d\n", s);
      bfmt(&a->text, "Lwe%d:\n", e);
      return;
    }
    case ND_LOOP: {
      int s = a->label++;
      bfmt(&a->text, "Llp%d:\n", s);
      gen_block(a, n->kids[0]);
      bfmt(&a->text, "\tb\tLlp%d\n", s);
      return;
    }
    case ND_FOR: {
      Node *pat = n->kids[0], *iter = n->kids[1], *body = n->kids[2];
      if (pat->kind != ND_IDENT || iter->kind != ND_RANGE) {
        unsupported(a, n->tok, "for-loops that aren't over an integer range");
        return;
      }
      int off = local_add(a, pat->tok);
      int s = a->label++, e = a->label++;
      /* i = lo */
      gen_expr(a, iter->kids[0]);
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off);
      bfmt(&a->text, "Lfs%d:\n", s);
      /* i < hi (or <= for closed) */
      bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", off);
      bput(&a->text, "\tstr\tx0, [sp, #-16]!\n");
      gen_expr(a, iter->kids[1]);
      bput(&a->text, "\tmov\tx1, x0\n\tldr\tx0, [sp], #16\n\tcmp\tx0, x1\n");
      bfmt(&a->text, "\tb%s\tLfe%d\n", iter->tok.kind == TOK_RANGE_CLOSED ? "gt" : "ge", e);
      gen_block(a, body);
      /* i++ */
      bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tadd\tx0, x0, #1\n\tstr\tx0, [x29, #%d]\n", off, off);
      bfmt(&a->text, "\tb\tLfs%d\n", s);
      bfmt(&a->text, "Lfe%d:\n", e);
      return;
    }
    case ND_BREAK: unsupported(a, n->tok, "break"); return;
    case ND_CONTINUE: unsupported(a, n->tok, "continue"); return;
    default:
      unsupported(a, n->tok, "this statement");
      return;
  }
}

/* ------------------------------------------------------------------ */
/* Functions                                                           */
/* ------------------------------------------------------------------ */

/* the initializer child of a VARDECL (the non-type child), or NULL */
static Node *vardecl_init(Node *n) {
  Node *init = NULL;
  for (int i = 0; i < n->nkids; i++) {
    NodeKind k = n->kids[i]->kind;
    if (k != ND_TYPE_NAME && k != ND_TYPE_PTR && k != ND_TYPE_OPTIONAL &&
        k != ND_TYPE_SLICE && k != ND_TYPE_ARRAY)
      init = n->kids[i];
  }
  return init;
}

/* pre-scan the body to size the frame (params + all locals) */
static void collect_locals(Asm *a, Node *n) {
  if (!n) return;
  if (n->kind == ND_VARDECL) {
    Node *init = vardecl_init(n);
    StructI *s = (init && init->kind == ND_STRUCTLIT) ? struct_find(a, init->kids[0]->tok) : NULL;
    if (s) local_add_full(a, n->tok, s->nf, s->name, 0);
    else local_add(a, n->tok);
  }
  if (n->kind == ND_FOR && n->kids[0]->kind == ND_IDENT) local_add(a, n->kids[0]->tok);
  for (int i = 0; i < n->nkids; i++) collect_locals(a, n->kids[i]);
}

/* emit a function (free function if `sname` is empty, else a method
 * `_Struct_method` with `self` bound as a pointer to the struct) */
static void gen_function(Asm *a, Node *fn, Token sname) {
  int is_main = !sname.len && name_is(fn->tok, "main");
  a->nlocals = 0;
  a->cursor = 16;

  Node *params = find_kid(fn, ND_PARAMS);
  int nparams = params ? params->nkids : 0;
  for (int i = 0; i < nparams; i++) {
    Node *p = params->kids[i];
    if (sname.len && i == 0 && name_is(p->tok, "self"))
      local_add_full(a, p->tok, 1, sname, 1); /* self: pointer to the struct */
    else
      local_add(a, p->tok);
  }
  Node *body = find_kid(fn, ND_BLOCK);
  collect_locals(a, body);

  int frame = (a->cursor + 15) & ~15; /* 16-align */
  if (frame < 16) frame = 16;
  a->frame = frame;

  char label[160];
  if (sname.len)
    snprintf(label, sizeof(label), "%.*s_%.*s", sname.len, sname.start, fn->tok.len, fn->tok.start);
  else
    snprintf(label, sizeof(label), "%.*s", fn->tok.len, fn->tok.start);
  char retlbl[176];
  snprintf(retlbl, sizeof(retlbl), "Lret_%s", label);
  a->ret_label = retlbl;

  bput(&a->text, "\t.p2align 2\n");
  bfmt(&a->text, "\t.globl\t_%s\n", label);
  bfmt(&a->text, "_%s:\n", label);
  /* prologue */
  bfmt(&a->text, "\tstp\tx29, x30, [sp, #-%d]!\n", frame);
  bput(&a->text, "\tmov\tx29, sp\n");
  /* spill incoming register params to their slots */
  for (int i = 0; i < nparams && i < 8; i++)
    bfmt(&a->text, "\tstr\tx%d, [x29, #%d]\n", i, local_off(a, params->kids[i]->tok));

  if (body) gen_block(a, body);

  /* epilogue */
  bfmt(&a->text, "%s:\n", retlbl);
  if (is_main) bput(&a->text, "\tmov\tw0, #0\n"); /* exit code */
  bput(&a->text, "\tmov\tsp, x29\n");
  bfmt(&a->text, "\tldp\tx29, x30, [sp], #%d\n", frame);
  bput(&a->text, "\tret\n\n");
}

/* ------------------------------------------------------------------ */
/* Driver                                                              */
/* ------------------------------------------------------------------ */

char *codegen_asm(Node *root, Diagnostics *out) {
  Asm *a = calloc(1, sizeof(Asm));
  a->d = out;

  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_ENUM) record_enum(a, root->kids[i]);
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_STRUCT) record_struct(a, root->kids[i]);

  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind != ND_FUNC || a->nfn >= 128) continue;
    Node *ret = find_kid(it, ND_RET);
    a->fnames[a->nfn] = it->tok;
    a->fret_str[a->nfn] = ret && ret->kids[0]->kind == ND_TYPE_NAME &&
                          name_is(ret->kids[0]->tok, "string");
    a->nfn++;
  }

  bput(&a->text, "\t.text\n");
  /* struct methods */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind != ND_STRUCT) continue;
    for (int j = 0; j < it->nkids; j++)
      if (it->kids[j]->kind == ND_FUNC) gen_function(a, it->kids[j], it->tok);
  }
  /* free functions, main last */
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && !name_is(root->kids[i]->tok, "main"))
      gen_function(a, root->kids[i], (Token){0});
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && name_is(root->kids[i]->tok, "main"))
      gen_function(a, root->kids[i], (Token){0});

  /* rodata: printf format strings + collected string literals */
  Buf out_buf = {0};
  bput(&out_buf, a->text.s ? a->text.s : "");
  bput(&out_buf, "\t.section __TEXT,__cstring,cstring_literals\n");
  bput(&out_buf, "Lfmt0:\n\t.asciz \"%lld\"\n");
  bput(&out_buf, "Lfmt1:\n\t.asciz \"%lld\\n\"\n");
  bput(&out_buf, "Lfmt2:\n\t.asciz \"%s\"\n");
  bput(&out_buf, "Lfmt3:\n\t.asciz \"%s\\n\"\n");
  if (a->cstr.s) bput(&out_buf, a->cstr.s);

  int had = a->had_error || out->error_count > 0;
  free(a->text.s);
  free(a->cstr.s);
  free(a);
  if (had) { free(out_buf.s); return NULL; }
  return out_buf.s;
}
