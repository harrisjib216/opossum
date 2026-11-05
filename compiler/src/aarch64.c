#include "aarch64.h"
#include "codegen.h"
#include "comptime.h"
#include "lexer.h"
#include "mono.h"
#include "num.h"

/* freestanding (bare-metal) mode: emit a _start entry + UART output instead of
 * a libc main + printf. Set by `opo elf`. */
static int g_freestanding = 0;
void codegen_set_freestanding(int on) { g_freestanding = on; }
/* test mode (`opo test --native`): a runner `main` over the file's `test` and
 * `fuzz` blocks, in place of the program's own */
static int g_asm_test = 0;
void codegen_asm_set_test_mode(int on) { g_asm_test = on; }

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
/* a line longer than tmp (a long function name) is written whole: cut short,
 * a label lost its colon or a call its target */
static void bfmt(Buf *b, const char *fmt, ...) {
  char tmp[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if ((size_t)n < sizeof(tmp)) { bput(b, tmp); return; }
  char *big = malloc((size_t)n + 1);
  va_start(ap, fmt);
  vsnprintf(big, (size_t)n + 1, fmt, ap);
  va_end(ap);
  bput(b, big);
  free(big);
}
/* a formatted string of any length, on the heap */
static char *afmt(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  char *s = malloc(n > 0 ? (size_t)n + 1 : 1);
  s[0] = 0;
  if (n > 0) {
    va_start(ap, fmt);
    vsnprintf(s, (size_t)n + 1, fmt, ap);
    va_end(ap);
  }
  return s;
}

/* ------------------------------------------------------------------ */
/* Generator state                                                     */
/* ------------------------------------------------------------------ */

#define MAXLOCAL 1024 /* each fresh string has a slot of its own (ARC) */
#define MAXSTR 256

typedef struct {
  Token name;
  Token vars[64];
  long long vals[64];
  int nv;
} EnumI;

typedef enum { T_INT, T_FLOAT } Ty; /* scalar class: x-registers vs d-registers */

typedef struct {
  Token name;
  Token variants[16];
  int vnf[16];              /* payload field count per variant */
  unsigned char vff[16][4]; /* payload field float flags */
  unsigned char vfs[16][4]; /* payload field string flags */
  unsigned char vfb[16][4]; /* payload field bool flags */
  Token vfn[16][4];         /* payload field sized numeric type ({0} if none) */
  int nv;
  int payload_slots;        /* max payload fields across variants */
} TaggedI;

#define MAXFIELDS 256 /* the C backend's limit too */
typedef struct {
  Token name;
  Token fields[MAXFIELDS];
  int ffloat[MAXFIELDS]; /* 1 if the field is f32/f64 */
  int fstr[MAXFIELDS];   /* 1 if the field is a string */
  Node *ftype[MAXFIELDS]; /* the field's declared type node (NULL if none) */
  int nf;
  /* Layout, in 8-byte words (struct_words): a scalar, a string or a pointer
   * field is one word, a nested struct its own words, inline, and a `[N]T`
   * field N times T's. Before, every field was one word, so a nested struct
   * field had no storage of its own. */
  int foff[MAXFIELDS]; /* the field's offset, in words */
  int words;      /* the struct's size, in words */
  int laid;       /* 0: not laid out yet, 1: in progress, 2: done */
  Token methods[256];
  int mret_float[256]; /* method returns f32/f64 */
  int mret_str[256];   /* method returns string */
  int mret_bool[256];  /* method returns bool */
  Token mret_nty[256]; /* method's sized numeric return type ({0} if none) */
  int mret_opt[256];   /* method returns an optional T? (has in x0, val in x1) */
  Token mret_optn[256]; /* ...and T's sized numeric type ({0} if none) */
  Node *mret_optt[256]; /* ...and T's type node (NULL if none) */
  Node *mret_type[256]; /* the declared return type node (NULL if none) */
  int mnp[256];              /* param count (incl. self) */
  unsigned char mpf[256][8]; /* per-param: 1 if float */
  unsigned char mself[256];  /* its first parameter is `self` */
  int nm;
  /* only the methods of an `extend` on an enum: no struct by that name, so
   * struct_find skips it and methods_find finds it */
  int ext_only;
} StructI;

/* A lambda bound by `let`/`var` (§7), hoisted into a function of its own,
 * `__opo_lamN`, emitted after the function it is written in. What it
 * captures (C's rule: an integer or bool local of the enclosing body) is
 * copied into the local's slots when the lambda is made, and passed ahead of
 * the arguments at each call: captures are by value, as in C. */
typedef struct {
  Node *lam;     /* the ND_LAMBDA */
  Node *fn;      /* the function made of it: (captures…, params…) -> R */
  Node *ftype;   /* its type as the program sees it: func(params…) -> R */
  Token caps[8]; /* the captured locals, in order */
  int ncap;
} LamI;

typedef struct {
  Buf text;   /* .text section (code) */
  Buf cstr;   /* __cstring section (string literals) */
  Buf cold;   /* the current function's bounds-trap stubs, placed after its ret */
  Diagnostics *d;
  EnumI enums[32];
  int nenum;
  StructI structs[64];
  int nstruct;
  TaggedI tagged[16];
  int ntagged;
  Token fnames[128]; /* free-function names + whether they return a string/float */
  int fret_str[128];
  int fret_float[128];
  int fret_bool[128];
  int fret_opt[128]; /* returns an optional T? */
  Node *fret_type[128]; /* the declared return type node (NULL if none) */
  Token fret_nty[128]; /* sized numeric return type ({0} if none) */
  Token fret_optn[128]; /* ...or, for a `T?`, T's ({0} if none) */
  int fnp[128];              /* param count */
  unsigned char fpf[128][8]; /* per-param: 1 if float */
  int nfn;
  int cur_ret_float; /* the function currently being emitted returns a float */
  Token cur_ret_nty; /* ...its sized numeric return type ({0} if none) */
  int cur_ret_opt;   /* ...returns an optional (has in x0, val in x1) */
  Node *cur_ret_type; /* ...its declared return type node (NULL if none) */
  long long cur_sret; /* ...N when it returns `[N]T` into the caller's storage */
  StructI *cur_sret_s; /* ...the struct it returns into the caller's storage */
  int cur_sret_opt;    /* ...as an `S?`: the struct there when x0 (presence) is 1 */
  Node *cur_fn;       /* ...and its declaration */
  int cur_throws;    /* ...is a throwing fn (returns err in x0, value in x1) */
  Node *defers[64];  /* deferred statements registered in the current function */
  int defer_err[64]; /* 1 if the corresponding entry is an errdefer */
  int *defer_vis[64];    /* the names in scope where each defer was written */
  int defer_nvis[64];
  int ndefer;
  /* enclosing loops of the function being emitted — labels and `loop` as a
   * value (§8). `break`/`continue` branch to the frame's own labels, so
   * leaving several levels at once is one branch. */
  struct {
    Token label; /* the loop's declared label (len 0 if unlabeled) */
    int brk;     /* label id just past the loop */
    int cont;    /* label id at its next-iteration point */
    int isval;   /* a `loop` in value position: `break v` stores to `off` */
    int off;     /* frame offset of the slot holding its value */
    int isf;     /* that value is an f64, so it travels in d0 */
    int own;     /* ...a string the slot owns (ARC): `break v` hands one over */
  } loops[32];
  int nloops;
  int used_format;   /* format() used → emit the shared snprintf buffer */
  int used_bool;     /* a bool was rendered by name outside format() */
  int used_bare_int;   /* bare metal printed an integer → emit the decimal routines */
  int used_strcmp;     /* strings were compared → bare metal needs its own strcmp */
  int used_bare_float; /* bare metal printed a float → emit the %g routine */
  int used_bounds;     /* an index or sub-slice was checked → emit the reporters */
  int used_g;          /* hosted: a float was printed or formatted → emit _opo_g */
  int addr_in_agg;     /* the program takes `&` of a field or an element (F2) */
  int used_collrt;     /* the string library / collection runtime is called */
  int used_coll;       /* a List or Map is allocated → the live count (collLive) */
  int uses_args;       /* ctx.args is read → main keeps argc and argv */
  Token errs[64];    /* error variant names; code = index + 1 */
  int nerr;
  int used_errname;  /* an error was rendered → emit the name table */
  /* locals of the function currently being emitted */
  Token names[MAXLOCAL];
  int offs[MAXLOCAL];
  Token lstruct[MAXLOCAL]; /* struct type of the local ({0} if scalar) */
  int lptr[MAXLOCAL];      /* 1 if the slot holds a pointer to the struct */
  int lfloat[MAXLOCAL];    /* 1 if the local is a float scalar */
  int lstr[MAXLOCAL];      /* 1 if the local is a string (const char*) */
  int lbool[MAXLOCAL];     /* 1 if the local is a bool (renders true/false) */
  int lopt[MAXLOCAL];      /* 1 if the local is an optional (2 slots: has, val) */
  int lerr[MAXLOCAL];      /* 1 if the local is a caught error code */
  int lslice[MAXLOCAL];    /* 1 if the local is a slice ({ptr,len}, 2 slots) */
  int lelemf[MAXLOCAL];    /* 1 if the slice's element is a float */
  int lelems[MAXLOCAL];    /* 1 if the slice's element is a string */
  int lelemb[MAXLOCAL];    /* 1 if the slice's element is a bool */
  Token lnty[MAXLOCAL];    /* the local's sized numeric type ({0} if untyped) */
  Token lenum[MAXLOCAL];   /* the plain enum a local holds a case of ({0} if none) */
  /* A function value (§7): a `func(A) -> R` parameter or local, or a local
   * bound to a lambda. lfnt is its function type, as ND_TYPE_FUNC (param
   * types, then ND_RET); llam is 1 + the index of its lambda in `lams`. */
  Node *lfnt[MAXLOCAL];
  int llam[MAXLOCAL];
  Token lelemn[MAXLOCAL];  /* the slice element's sized numeric type */
  /* ...and its struct type ({0} if not a struct): an element is then the
   * struct's words, inline, and a slice of them strides by that many */
  Token lelemst[MAXLOCAL];
  int larrbase[MAXLOCAL];  /* OWN_ARRAY: the elements' byte offset in the slot */
  Token loptn[MAXLOCAL];   /* an optional local's payload numeric type */
  /* an `S?` local, S a struct: {has, S's words inline}; the payload's strings
   * (OWN_OPTSTRUCT) are its own, and zero while it is absent */
  Token loptst[MAXLOCAL];
  Node *loptt[MAXLOCAL];   /* ...and its payload type node (NULL if unknown) */
  long long larr[MAXLOCAL]; /* N when the local holds a `[N]T` value (an array,
                             * not a slice view): a copy copies its elements */
  Node *ldecl[MAXLOCAL];   /* the node that declares the local (one slot each) */
  Node *lptrt[MAXLOCAL];   /* the `*T` / `[*]T` type when the local holds a pointer
                            * (a `*Struct` also sets lstruct and lptr, so its
                            * fields read through it) */
  int laddr[MAXLOCAL];     /* `&` is taken of it: a store through the pointer
                            * writes only the pointee's width (F2) */
  /* a List<T> local is the C backend's OpoList by value, 3 words {p, len,
   * cap}: llist is T's type node (NULL for anything else); a Map<string,
   * string> is the same header over {key, value} pairs, lmap = 1. lfree:
   * a fresh, non-escaping collection the C backend frees at each exit it is
   * in scope at (collect_free_colls / emit_coll_frees) */
  Node *llist[MAXLOCAL];
  int lmap[MAXLOCAL];
  int lfree[MAXLOCAL];
  int larena[MAXLOCAL]; /* an Arena (§11c): one word, its chain of blocks */
  int nlocals;
  LamI lams[64]; /* the lambdas, in the order they are met */
  int nlam;
  int lam_done;  /* how many of them are emitted */
  /* Lexical scope (F32): every declaration owns a frame slot, and a name
   * resolves to the innermost declaration in scope. `vis` is the stack of
   * locals in scope, innermost last; a block, loop, arm or binding construct
   * saves its depth and restores it on the way out. collect_locals and the
   * generator walk the same scopes in the same order. Before this a name had
   * one slot per function, so an inner `let x` overwrote the outer `x`. */
  int vis[MAXLOCAL];
  int nvis;
  int cursor;     /* next free frame offset (bytes); starts at 16 */
  int frame;      /* frame size in bytes (16-aligned) */
  int label;      /* label counter */
  int nstr;       /* number of emitted string literals */
  const char *ret_label; /* epilogue label of the current function */
  int had_error;
  Node *root; /* the program root — for folding a `[N]T` length written as a const */
  /* --- ARC for strings (§11a), hosted `profile app` only ---
   * A string slot that owns its string holds +1 or NULL: every frame slot that
   * owns one is zeroed on entry, a store into it releases what it held, and
   * the epilogue releases them all. smode says what the consumer of the next
   * gen_expr needs (see the C backend's): SM_OWN a reference of its own (a
   * borrowed value is retained), SM_BORROW only the value (a fresh string is
   * parked in its own slot), SM_RAW the bare value. */
  int arc;
  int smode;
  int arm_sown;   /* the arm values being emitted belong to a string value */
  int used_strrt; /* the string runtime routines are needed */
  Buf sdata;      /* string literals with headers (__data) */
  int lown[MAXLOCAL]; /* OWN_STR: the slot; OWN_OPTSTR: {has, val}; OWN_STRUCT:
                       * its string fields */
  /* Top-level `let`/`var`/`const` (§3) live in __data, at `Lglob_<name>`, laid
   * out as a local of their type is (an array: {ptr, len}, then its
   * elements). Each function sees them as locals of its own, declared before
   * its parameters (so any name of the function hides one), whose storage is
   * that label rather than a frame slot: `lglob`. Their values are written
   * into the data at compile time, as C's static initializers are. */
  int lglob[MAXLOCAL];
  int glob_mode;   /* collect_vardecl is classifying a top-level declaration */
  Node *globs[256]; /* the top-level declarations, in order */
  int nglob;
  Buf gdata;       /* their storage and values (__data) */
  /* the string slots a statement parked into so far (statement temporaries):
   * the statement releases them at its end, as the C backend's opo_str_tmp_end
   * does, rather than at the function's return */
  int pend[MAXLOCAL];
  int npend;
} Asm;
enum { SM_OWN, SM_BORROW, SM_RAW };
/* a global's "frame offset": out of reach of any real one, so an access that
 * forgot to ask lglob fails to assemble instead of touching the frame */
#define GLOB_OFF (-0x40000000)
/* OWN_ARRAY: `larr` elements of struct `lelemst`, at `larrbase`, each owning
 * its strings (a `[N]string`'s elements are never released, as before) */
enum { OWN_NONE, OWN_STR, OWN_OPTSTR, OWN_STRUCT, OWN_ARRAY, OWN_OPTSTRUCT };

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

/* a compiler-made name (`loop#3:5`, `for#7:3`): unique per node, so it is
 * found anywhere in the function, scope or not */
static int name_is_synthetic(Token name) {
  return memchr(name.start, '#', (size_t)name.len) != NULL;
}
/* the index of the local `name` resolves to here (innermost in scope), or -1 */
static int local_idx(Asm *a, Token name) {
  if (name.len > 0 && name_is_synthetic(name)) {
    for (int i = 0; i < a->nlocals; i++)
      if (tok_eq(a->names[i], name)) return i;
    return -1;
  }
  for (int k = a->nvis - 1; k >= 0; k--)
    if (tok_eq(a->names[a->vis[k]], name)) return a->vis[k];
  return -1;
}
/* bring local `li` into scope */
static void vis_push(Asm *a, int li) {
  if (li >= 0 && a->nvis < MAXLOCAL) a->vis[a->nvis++] = li;
}
/* the local `decl` declares as `name` (made by collect_locals), or -1 */
static int decl_find(Asm *a, Node *decl, Token name) {
  for (int i = 0; i < a->nlocals; i++)
    if (a->ldecl[i] == decl && tok_eq(a->names[i], name)) return i;
  return -1;
}
static int local_off(Asm *a, Token name) {
  int i = local_idx(a, name);
  return i < 0 ? -1 : a->offs[i];
}
static void unsupported(Asm *a, Token at, const char *what);
/* allocate `slots` 8-byte words for the local `decl` declares as `name`;
 * `stype` is the struct type ({0} if scalar), `isptr` marks a slot that holds
 * a pointer to a struct. Each declaration gets its own slots, but asking again
 * for the same (decl, name) returns the first. Returns the local's index; it
 * is not in scope until vis_push. */
static int decl_add(Asm *a, Node *decl, Token name, int slots, Token stype, int isptr) {
  int have = decl_find(a, decl, name);
  if (have >= 0) return have;
  if (a->nlocals >= MAXLOCAL) { /* sharing a slot would alias two locals */
    unsupported(a, name, "this many locals in one function");
    return -1;
  }
  int off = a->cursor;
  if (a->glob_mode) off = GLOB_OFF; /* in __data, not the frame */
  else a->cursor += slots * 8;
  a->lglob[a->nlocals] = a->glob_mode;
  a->names[a->nlocals] = name;
  a->offs[a->nlocals] = off;
  a->lstruct[a->nlocals] = stype;
  a->lptr[a->nlocals] = isptr;
  a->lfloat[a->nlocals] = 0;
  a->lstr[a->nlocals] = 0;
  a->lbool[a->nlocals] = 0;
  a->lopt[a->nlocals] = 0;
  a->lerr[a->nlocals] = 0;
  a->lslice[a->nlocals] = 0;
  a->lelemf[a->nlocals] = 0;
  a->lelems[a->nlocals] = 0;
  a->lelemb[a->nlocals] = 0;
  a->lnty[a->nlocals] = (Token){0};
  a->lenum[a->nlocals] = (Token){0};
  a->lfnt[a->nlocals] = NULL;
  a->llam[a->nlocals] = 0;
  a->lelemn[a->nlocals] = (Token){0};
  a->lelemst[a->nlocals] = (Token){0};
  a->larrbase[a->nlocals] = 0;
  a->loptn[a->nlocals] = (Token){0};
  a->loptst[a->nlocals] = (Token){0};
  a->loptt[a->nlocals] = NULL;
  a->ldecl[a->nlocals] = decl;
  a->lptrt[a->nlocals] = NULL;
  a->laddr[a->nlocals] = 0;
  a->larr[a->nlocals] = 0;
  a->lown[a->nlocals] = OWN_NONE;
  a->llist[a->nlocals] = NULL;
  a->lmap[a->nlocals] = 0;
  a->lfree[a->nlocals] = 0;
  a->larena[a->nlocals] = 0;
  return a->nlocals++;
}
/* the frame offset of local `li` (a slot no code reads when li < 0, after the
 * diagnostic that made it) */
static int loff(Asm *a, int li) { return li >= 0 ? a->offs[li] : 16; }
/* the address of local `li`'s storage, into `reg`: its frame slot, or the
 * label of a top-level declaration */
static void emit_local_addr(Asm *a, int li, const char *reg) {
  if (li >= 0 && a->lglob[li]) {
    Token g = a->names[li];
    bfmt(&a->text, "\tadrp\t%s, Lglob_%.*s@PAGE\n\tadd\t%s, %s, Lglob_%.*s@PAGEOFF\n", reg,
         g.len, g.start, reg, reg, g.len, g.start);
  } else {
    bfmt(&a->text, "\tadd\t%s, x29, #%d\n", reg, loff(a, li));
  }
}
/* `op reg, [<local li's storage> + extra]` (a global's through x16) */
static void emit_local_ldst(Asm *a, const char *op, const char *reg, int li, int extra) {
  if (li >= 0 && a->lglob[li]) {
    emit_local_addr(a, li, "x16");
    bfmt(&a->text, "\t%s\t%s, [x16, #%d]\n", op, reg, extra);
  } else {
    bfmt(&a->text, "\t%s\t%s, [x29, #%d]\n", op, reg, loff(a, li) + extra);
  }
}
/* the hidden cursor slot of a `for c in string` loop: a name no identifier can
 * spell, unique per loop (by source position) */
static Token str_cursor_name(Node *forn) {
  char buf[48];
  snprintf(buf, sizeof(buf), "for#%d:%d", forn->tok.line, forn->tok.col);
  Token t = forn->tok;
  size_t len = strlen(buf);
  char *text = malloc(len + 1); /* compared by text; lives for the compile */
  memcpy(text, buf, len + 1);
  t.start = text;
  t.len = (int)len;
  return t;
}

/* the hidden local a range `for` keeps its upper bound in, read once */
static Token range_hi_name(Node *forn) {
  char buf[48];
  snprintf(buf, sizeof(buf), "forhi#%d:%d", forn->tok.line, forn->tok.col);
  Token t = forn->tok;
  size_t len = strlen(buf);
  char *text = malloc(len + 1); /* compared by text; lives for the compile */
  memcpy(text, buf, len + 1);
  t.start = text;
  t.len = (int)len;
  return t;
}

/* the hidden local a value-producing `loop` leaves its result in (§8) */
static Token loop_slot_name(Node *loopn) {
  char buf[48];
  snprintf(buf, sizeof(buf), "loop#%d:%d", loopn->tok.line, loopn->tok.col);
  Token t = loopn->tok;
  size_t len = strlen(buf);
  char *text = malloc(len + 1); /* compared by text; lives for the compile */
  memcpy(text, buf, len + 1);
  t.start = text;
  t.len = (int)len;
  return t;
}


static StructI *struct_find(Asm *a, Token name) {
  for (int i = 0; i < a->nstruct; i++)
    if (!a->structs[i].ext_only && tok_eq(a->structs[i].name, name)) return &a->structs[i];
  return NULL;
}
/* the method table of a type: a struct's, or that of an `extend` on an enum */
static StructI *methods_find(Asm *a, Token name) {
  for (int i = 0; name.len && i < a->nstruct; i++)
    if (tok_eq(a->structs[i].name, name)) return &a->structs[i];
  return NULL;
}
static int field_index(StructI *s, Token field) {
  for (int i = 0; i < s->nf; i++)
    if (tok_eq(s->fields[i], field)) return i;
  return -1;
}
static Token ptr_struct_of(Asm *a, Node *n);
static Token value_struct(Asm *a, Node *n);
/* the struct type of a struct-typed expression, or {0}: a local (or `self`)
 * of a struct or tagged-union type; a pointer to a struct, whose fields read
 * through it (§6: `.` auto-derefs), so `p.x`, `head.next.v` and `(*p).x` name
 * the struct `p` points at; and a struct by value that is not a name */
static Node *list_elem(Asm *a, Node *e);
static Token expr_struct(Asm *a, Node *n) {
  int i = -1;
  if (n->kind == ND_SELF) i = local_idx(a, tok_lit("self"));
  else if (n->kind == ND_IDENT) i = local_idx(a, n->tok);
  else if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind != ND_RANGE &&
           list_elem(a, n->kids[0])) {
    /* an element of a List<S> is an S, in place in the List's storage */
    Node *et = list_elem(a, n->kids[0]);
    return et && et->kind == ND_TYPE_NAME && !et->nkids && struct_find(a, et->tok)
               ? et->tok : (Token){0};
  }
  if (i >= 0) return a->lstruct[i];
  Token pt = ptr_struct_of(a, n);
  if (pt.len || n->kind == ND_SELF || n->kind == ND_IDENT) return pt;
  return value_struct(a, n); /* a field, an element, a call, a literal */
}
static Token recv_type(Asm *a, Node *n); /* the type a method call dispatches on */
static int is_reflect_call(Node *call);
static int top_const_value(Asm *a, Node *id, CTVal *out);

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static Node *find_kid(Node *n, NodeKind k) {
  for (int i = 0; i < n->nkids; i++)
    if (n->kids[i]->kind == k) return n->kids[i];
  return NULL;
}
static Node *vardecl_init(Node *n);

/* the type node of a field/param (its non-name child), or NULL */
static Node *decl_type(Node *d) {
  for (int i = 0; i < d->nkids; i++) {
    NodeKind k = d->kids[i]->kind;
    if (k == ND_TYPE_NAME || k == ND_TYPE_PTR || k == ND_TYPE_OPTIONAL ||
        k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY || k == ND_TYPE_MANYPTR)
      return d->kids[i];
  }
  return NULL;
}
/* the ND_TYPE_FUNC a declaration is typed with (`f: func(i64) -> i64`), or NULL */
static Node *fn_type_kid(Node *d) {
  for (int i = 0; d && i < d->nkids; i++)
    if (d->kids[i]->kind == ND_TYPE_FUNC) return d->kids[i];
  return NULL;
}
static int type_is_float(Node *t) {
  return t && t->kind == ND_TYPE_NAME && (name_is(t->tok, "f32") || name_is(t->tok, "f64"));
}
static int type_is_string(Node *t) {
  return t && t->kind == ND_TYPE_NAME && name_is(t->tok, "string");
}
static int type_is_bool(Node *t) {
  return t && t->kind == ND_TYPE_NAME && name_is(t->tok, "bool");
}
static int type_is_optional(Node *t) { return t && t->kind == ND_TYPE_OPTIONAL; }
/* `f32?` / `f64?`: the payload word holds a double's bits, and it travels
 * through the float registers wherever it is not an optional any more */
static int type_is_float_opt(Node *t) {
  return type_is_optional(t) && t->nkids && type_is_float(t->kids[0]);
}
static int type_is_slice(Node *t) {
  return t && (t->kind == ND_TYPE_SLICE || t->kind == ND_TYPE_ARRAY);
}
/* the element type node of a slice/array type, or NULL. `[]T` holds only T, but
 * `[N]T` holds the length first — taking kids[0] there read the length
 * expression as the element type, so a `[2]f32` parameter lost its float flag
 * and its elements came back as the integers their bit patterns spell. */
static Node *slice_elem_type(Node *t) {
  if (!type_is_slice(t) || t->nkids == 0) return NULL;
  return t->kids[t->nkids - 1];
}
/* is a primitive numeric type name a float? (for T(x) conversions) */
static int fname_is_float(Token t) {
  return name_is(t, "f32") || name_is(t, "f64");
}
static int fname_is_num(Token t) {
  const char *n[] = {"i8","i16","i32","i64","u8","u16","u32","u64","usize","isize","byte","char","f32","f64"};
  for (size_t i = 0; i < sizeof(n)/sizeof(n[0]); i++) if (name_is(t, n[i])) return 1;
  return 0;
}

/* ------------------------------------------------------------------ */
/* Sized numeric types: width and signedness (F3)                      */
/* ------------------------------------------------------------------ */
/* The backend computes in 64-bit x-registers, so every value of a narrower
 * type is held in its canonical form: sign-extended when signed, zero-extended
 * when unsigned. Producers (loads, literals, operators, conversions, stores)
 * narrow back to the width, which makes an x-register comparison, division and
 * printing agree with the C backend's `int8_t`/`uint64_t`/... arithmetic. */
typedef struct {
  const char *name; /* canonical opossum spelling */
  int bits;
  int is_signed;
  int is_float;
} NumK;

static const NumK NUMKS[] = {
    {"i8", 8, 1, 0},    {"i16", 16, 1, 0}, {"i32", 32, 1, 0},
    {"i64", 64, 1, 0},  {"isize", 64, 1, 0},
    {"u8", 8, 0, 0},    {"u16", 16, 0, 0}, {"u32", 32, 0, 0},
    {"u64", 64, 0, 0},  {"usize", 64, 0, 0}, {"char", 32, 0, 0},
    {"f32", 32, 1, 1},  {"f64", 64, 1, 1},
};

/* the NumK of a numeric type name (`byte` is `u8`), or NULL */
static const NumK *numk(Token t) {
  if (!t.len) return NULL;
  if (name_is(t, "byte")) return &NUMKS[5];
  for (size_t i = 0; i < sizeof(NUMKS) / sizeof(NUMKS[0]); i++)
    if (name_is(t, NUMKS[i].name)) return &NUMKS[i];
  return NULL;
}
/* only the integer types: the float paths use d-registers, not widths */
static const NumK *int_k(Token t) {
  const NumK *k = numk(t);
  return (k && !k->is_float) ? k : NULL;
}
/* the canonical numeric-type token for a type name, or len 0 */
static Token nty_of_name(Token t) {
  const NumK *k = numk(t);
  return k ? tok_lit(k->name) : (Token){0};
}
/* the canonical numeric-type token of a type node, or len 0 */
static Token type_nty(Node *t) {
  return (t && t->kind == ND_TYPE_NAME) ? nty_of_name(t->tok) : (Token){0};
}
/* the payload's numeric type of an optional type node `T?` ({0} otherwise) */
static Token opt_payload_nty(Node *t) {
  return (t && t->kind == ND_TYPE_OPTIONAL && t->nkids) ? type_nty(t->kids[0]) : (Token){0};
}

/* the value expression of a `=>` arm body (block → its last expr) */
static Node *block_value(Node *n) {
  if (n->kind != ND_BLOCK || n->nkids == 0) return n;
  Node *last = n->kids[n->nkids - 1];
  if (last->kind == ND_EXPRSTMT) return last->kids[0];
  return last;
}
/* a statement that leaves the enclosing code instead of finishing it */
static int stmt_diverts(Node *n) {
  return n->kind == ND_RETURN || n->kind == ND_THROW || n->kind == ND_BREAK ||
         n->kind == ND_CONTINUE;
}
/* does a block end in a value — an expression, or an `if`/`switch` that
 * produces one — or leave instead of finishing? */
static int block_yields_or_diverts(Node *b) {
  if (b->kind != ND_BLOCK || b->nkids == 0) return 0;
  Node *last = b->kids[b->nkids - 1];
  return last->kind == ND_EXPRSTMT || last->kind == ND_SWITCH ||
         (last->kind == ND_IF && last->nkids > 2) || stmt_diverts(last);
}
/* does a block end by leaving (return, throw, break, continue)? */
static int block_stmts_divert(Node *b) {
  return b->kind == ND_BLOCK && b->nkids > 0 && stmt_diverts(b->kids[b->nkids - 1]);
}
/* Bring an arm's own names into scope — its payload bindings and, for a block
 * arm, the block's declarations — so the value it yields can be classified
 * from outside the arm (a switch's type is asked before any arm runs).
 * Returns the depth to restore. */
static void block_scope_push(Asm *a, Node *body) {
  if (body->kind == ND_BLOCK)
    for (int i = 0; i < body->nkids; i++)
      if (body->kids[i]->kind == ND_VARDECL)
        vis_push(a, decl_find(a, body->kids[i], body->kids[i]->tok));
}
static void arm_payload_push(Asm *a, Node *arm) {
  Node *pat = arm->kids[0];
  if (pat->kind == ND_CALL)
    for (int j = 1; j < pat->nkids; j++) {
      if (pat->kids[j]->kind != ND_ARG) continue;
      Node *bind = pat->kids[j]->kids[pat->kids[j]->nkids - 1];
      vis_push(a, decl_find(a, bind, bind->tok));
    }
}
static int arm_scope_enter(Asm *a, Node *arm) {
  int sv = a->nvis;
  arm_payload_push(a, arm);
  block_scope_push(a, arm->kids[arm->nkids - 1]);
  return sv;
}
/* ...and an `if` expression's branch (`kids[1]` or `kids[2]`), the same way */
static int branch_scope_enter(Asm *a, Node *branch) {
  int sv = a->nvis;
  block_scope_push(a, branch);
  return sv;
}
/* ...and a loop body's names in scope at one of its `break` values (see
 * ast_scope_path): a loop's class is asked before its body runs, and typed
 * against the names outside it, `let x = 2.5` then `break x` under an outer
 * `x: i64` made the loop an integer 2. Only names collect_locals has made
 * resolve. */
static int path_scope_enter(Asm *a, Node *root, Node *target) {
  int sv = a->nvis;
  Node *path[256];
  int np = ast_scope_path(root, target, path, 256);
  for (int i = 0; i < np; i++) {
    Node *d = path[i];
    switch (d->kind) {
      case ND_VARDECL: case ND_IFLET: vis_push(a, decl_find(a, d, d->tok)); break;
      case ND_CATCH: vis_push(a, decl_find(a, d, d->kids[1]->tok)); break;
      case ND_FOR:
        if (d->kids[0]->kind == ND_IDENT) vis_push(a, decl_find(a, d, d->kids[0]->tok));
        break;
      case ND_ARM: arm_payload_push(a, d); break;
      default: break;
    }
  }
  return sv;
}
/* the hidden local a value `loop` leaves its result in (collect_locals makes
 * it, classed by its `break` value), or -1 */
static int loop_slot_idx(Asm *a, Node *loopn) {
  for (int i = 0; i < a->nlocals; i++)
    if (a->ldecl[i] == loopn && name_is_synthetic(a->names[i]) &&
        !name_is(a->names[i], "strtmp#")) /* not the string slot ARC parks in */
      return i;
  return -1;
}

/* a tagged union = an enum whose variants carry payload types */
static int is_tagged_enum(Node *en) {
  for (int i = 0; i < en->nkids; i++)
    if (en->kids[i]->kind == ND_VARIANT)
      for (int j = 0; j < en->kids[i]->nkids; j++)
        if (en->kids[i]->kids[j]->kind == ND_TYPE_NAME) return 1;
  return 0;
}
static void record_tagged(Asm *a, Node *en) {
  if (a->ntagged >= 16) return;
  TaggedI *t = &a->tagged[a->ntagged++];
  t->name = en->tok;
  t->nv = 0;
  t->payload_slots = 0;
  for (int i = 0; i < en->nkids; i++) {
    Node *v = en->kids[i];
    if (v->kind != ND_VARIANT || t->nv >= 16) continue;
    int nf = 0;
    for (int j = 0; j < v->nkids && nf < 4; j++)
      if (v->kids[j]->kind == ND_TYPE_NAME) {
        t->vff[t->nv][nf] = type_is_float(v->kids[j]);
        t->vfs[t->nv][nf] = type_is_string(v->kids[j]);
        t->vfb[t->nv][nf] = type_is_bool(v->kids[j]);
        t->vfn[t->nv][nf] = type_nty(v->kids[j]);
        nf++;
      }
    t->vnf[t->nv] = nf;
    if (nf > t->payload_slots) t->payload_slots = nf;
    t->variants[t->nv++] = v->tok;
  }
}
static TaggedI *tagged_find(Asm *a, Token name) {
  for (int i = 0; i < a->ntagged; i++)
    if (tok_eq(a->tagged[i].name, name)) return &a->tagged[i];
  return NULL;
}
static int tagged_variant_idx(TaggedI *t, Token v) {
  for (int i = 0; i < t->nv; i++)
    if (tok_eq(t->variants[i], v)) return i;
  return -1;
}
/* a struct or tagged-union type name — an aggregate passed by pointer */
static int is_agg_type(Asm *a, Token t) {
  return t.len && (struct_find(a, t) || tagged_find(a, t));
}
/* if `call` is a tagged-union constructor Enum.variant(...), return the tagged
 * type and set *vidx; else NULL */
static TaggedI *tagged_ctor(Asm *a, Node *call, int *vidx) {
  if (call->kind != ND_CALL || call->kids[0]->kind != ND_MEMBER ||
      call->kids[0]->kids[0]->kind != ND_IDENT)
    return NULL;
  TaggedI *t = tagged_find(a, call->kids[0]->kids[0]->tok);
  if (!t) return NULL;
  int vi = tagged_variant_idx(t, call->kids[0]->tok);
  if (vi < 0) return NULL;
  *vidx = vi;
  return t;
}

static long long int_value(Token t);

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
      if (v->kids[j]->kind == ND_INT) { val = int_value(v->kids[j]->tok); break; }
    e->vars[e->nv] = v->tok;
    e->vals[e->nv] = val;
    e->nv++;
    next = val + 1;
  }
}

/* a method's return and parameter classes, into its type's table. A method
 * past the 24th went unrecorded, so its float result was read as an integer
 * (`m.half()` printed 5 for 2.5); a table that is full refuses the method. */
static void record_method(Asm *a, StructI *s, Node *m) {
  if (s->nm >= 256) {
    unsupported(a, m->tok, "more than 256 methods on one type");
    return;
  }
  Node *ret = find_kid(m, ND_RET);
  s->mret_float[s->nm] = ret && type_is_float(ret->kids[0]);
  s->mret_str[s->nm] = ret && type_is_string(ret->kids[0]);
  s->mret_bool[s->nm] = ret && type_is_bool(ret->kids[0]);
  s->mret_nty[s->nm] = ret ? type_nty(ret->kids[0]) : (Token){0};
  s->mret_opt[s->nm] = ret && type_is_optional(ret->kids[0]);
  s->mret_optn[s->nm] = ret ? opt_payload_nty(ret->kids[0]) : (Token){0};
  s->mret_optt[s->nm] = (ret && type_is_optional(ret->kids[0]) && ret->kids[0]->nkids)
                            ? ret->kids[0]->kids[0] : NULL;
  s->mret_type[s->nm] = ret ? ret->kids[0] : NULL;
  Node *ps = find_kid(m, ND_PARAMS);
  int np = ps ? ps->nkids : 0;
  s->mnp[s->nm] = np;
  s->mself[s->nm] = np > 0 && name_is(ps->kids[0]->tok, "self");
  for (int k = 0; k < np && k < 8; k++)
    s->mpf[s->nm][k] = type_is_float(decl_type(ps->kids[k])) || /* self → 0 */
                       type_is_float_opt(decl_type(ps->kids[k]));
  s->methods[s->nm++] = m->tok;
}

static void unsupported(Asm *a, Token at, const char *what);
/* A table that is full says so: a struct past the limit, or its fields',
 * was dropped (record_method refuses a method past its table) */
static void record_struct(Asm *a, Node *st) {
  if (a->nstruct >= 64) { unsupported(a, st->tok, "this many struct types"); return; }
  StructI *s = &a->structs[a->nstruct++];
  s->name = st->tok;
  s->nf = s->nm = 0;
  for (int i = 0; i < st->nkids; i++) {
    Node *m = st->kids[i];
    if (m->kind == ND_FIELD && s->nf >= MAXFIELDS) {
      unsupported(a, m->tok, "a struct with this many fields");
      return; /* once, at the first one past the limit */
    }
    if (m->kind == ND_FIELD) {
      s->ffloat[s->nf] = type_is_float(decl_type(m));
      s->fstr[s->nf] = type_is_string(decl_type(m));
      s->ftype[s->nf] = decl_type(m);
      s->fields[s->nf++] = m->tok;
    } else if (m->kind == ND_FUNC) {
      record_method(a, s, m);
    }
  }
}

static EnumI *enum_find(Asm *a, Token name) {
  for (int i = 0; name.len && i < a->nenum; i++)
    if (tok_eq(a->enums[i].name, name)) return &a->enums[i];
  return NULL;
}
/* Can this backend give `extend T` methods? A struct (local or imported) and
 * an enum, plain or tagged, can; a builtin type like `i64` cannot (neither
 * can the C backend call one), so its methods are never emitted. */
static int extend_target_ok(Asm *a, Token t) {
  return struct_find(a, t) || enum_find(a, t) || tagged_find(a, t);
}
/* `extend T { … }` (§9): its methods join T's table — a struct's own, or a
 * table of their own for an enum. They were never emitted, so a call to one
 * failed to link (`_P_sum` undefined). */
static void record_extend(Asm *a, Node *ext) {
  if (!extend_target_ok(a, ext->tok)) return;
  StructI *s = methods_find(a, ext->tok);
  if (!s) {
    if (a->nstruct >= 64) {
      unsupported(a, ext->tok, "this many struct and extended enum types");
      return;
    }
    s = &a->structs[a->nstruct++];
    s->name = ext->tok;
    s->nf = s->nm = 0;
    s->ext_only = 1;
  }
  for (int i = 0; i < ext->nkids; i++)
    if (ext->kids[i]->kind == ND_FUNC) record_method(a, s, ext->kids[i]);
}

/* ---- struct layout, in 8-byte words ------------------------------------- */
static long long array_decl_len(Asm *a, Node *t);
static int struct_words(Asm *a, StructI *s);
/* the struct a type node names (a plain name, generics already expanded), or NULL */
static StructI *type_struct(Asm *a, Node *t) {
  return (t && t->kind == ND_TYPE_NAME && t->nkids == 0) ? struct_find(a, t->tok) : NULL;
}
static Node *list_type_elem(Node *t);
static int map_type(Node *t);
/* the words a value of type `t` occupies inline: a struct its own, a `[N]T`
 * N times T's, a `[]T` view two ({ptr, len}), a List or a Map its header
 * ({p, len, cap}, three), anything else one */
static int type_words(Asm *a, Node *t) {
  if (!t) return 1;
  if (t->kind == ND_TYPE_SLICE) return 2;
  if (list_type_elem(t) || map_type(t)) return 3;
  if (t->kind == ND_TYPE_ARRAY) {
    long long n = array_decl_len(a, t);
    long long w = n * type_words(a, slice_elem_type(t));
    return n > 0 && w <= (1 << 22) ? (int)w : 1; /* an unfolded length is refused at use */
  }
  StructI *s = type_struct(a, t);
  return s ? struct_words(a, s) : 1;
}
static int struct_words(Asm *a, StructI *s) {
  if (s->laid == 2) return s->words;
  if (s->laid == 1) return 1; /* a struct that holds itself by value: sema refuses it */
  s->laid = 1;
  int w = 0;
  for (int i = 0; i < s->nf; i++) {
    s->foff[i] = w;
    w += type_words(a, s->ftype[i]);
  }
  s->words = w > 0 ? w : 1; /* an empty struct still has an address of its own */
  s->laid = 2;
  return s->words;
}
/* the field's offset in bytes */
static int field_byte_off(Asm *a, StructI *s, int fi) {
  struct_words(a, s);
  return s->foff[fi] * 8;
}
/* The word offsets, from the struct's start, of the strings a value of struct
 * `s` owns under ARC (§11a): its string fields and those of its nested struct
 * fields, appended to out[n..max). An array field's elements are not among
 * them: an array never releases what it holds. Returns the new count. */
#define MAXSTRW 512
static int struct_str_words(Asm *a, StructI *s, int base, int *out, int n, int depth) {
  struct_words(a, s);
  for (int i = 0; i < s->nf && depth < 16; i++) {
    if (s->fstr[i]) {
      if (n < MAXSTRW) out[n++] = base + s->foff[i];
      continue;
    }
    StructI *fs = type_struct(a, s->ftype[i]);
    if (fs) n = struct_str_words(a, fs, base + s->foff[i], out, n, depth + 1);
  }
  return n;
}
/* ...and the strings a copy of one takes references of its own to: those,
 * and every string in its array fields. A struct never releases those (an
 * array never releases what it holds), but each copy holding its own means a
 * write through one copy's element (`g.rows[0].name = s` releases the old
 * name) never frees what another copy still reads. More than MAXSTRW comes
 * back as MAXSTRW + 1; the caller refuses the copy. */
static int struct_copy_words(Asm *a, StructI *s, int base, int *out, int n, int depth) {
  struct_words(a, s);
  for (int i = 0; i < s->nf && depth < 16 && n <= MAXSTRW; i++) {
    Node *ft = s->ftype[i];
    int fo = base + s->foff[i];
    if (s->fstr[i]) {
      if (n < MAXSTRW) out[n++] = fo; else return MAXSTRW + 1;
    } else if (type_struct(a, ft)) {
      n = struct_copy_words(a, type_struct(a, ft), fo, out, n, depth + 1);
    } else if (ft && ft->kind == ND_TYPE_ARRAY) {
      Node *et = slice_elem_type(ft);
      StructI *es = type_struct(a, et);
      long long cnt = array_decl_len(a, ft);
      for (long long k = 0; k < cnt && n <= MAXSTRW; k++) {
        if (es) n = struct_copy_words(a, es, fo + (int)k * struct_words(a, es), out, n, depth + 1);
        else if (type_is_string(et)) {
          if (n < MAXSTRW) out[n++] = fo + (int)k; else return MAXSTRW + 1;
        }
      }
    }
  }
  return n;
}
/* does a value of struct `s` own any string (so a copy retains, and a slot of
 * it is zeroed on entry and released on return)? */
static int struct_owns_strings(Asm *a, StructI *s) {
  int w[MAXSTRW];
  return s && a->arc && struct_copy_words(a, s, 0, w, 0, 0) > 0;
}
/* the struct type of a struct value that is not a name (expr_struct handles
 * those): a struct literal, or a field of struct type */
static StructI *call_ret_struct(Asm *a, Node *call);
static StructI *opt_struct(Asm *a, Node *n);
static StructI *slice_elem_struct(Asm *a, Node *n);
static Token value_struct(Asm *a, Node *n) {
  if (n->kind == ND_STRUCTLIT && n->nkids > 0 && struct_find(a, n->kids[0]->tok))
    return n->kids[0]->tok;
  if (n->kind == ND_CALL) {
    StructI *cs = call_ret_struct(a, n);
    return cs ? cs->name : (Token){0};
  }
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind != ND_RANGE) {
    StructI *es = slice_elem_struct(a, n->kids[0]); /* an element of a slice of structs */
    return es ? es->name : (Token){0};
  }
  if ((n->kind == ND_TRY || n->kind == ND_CATCH) && n->nkids) { /* `try mk()`, `mk() catch …` */
    StructI *cs = call_ret_struct(a, n->kids[0]);
    return cs ? cs->name : (Token){0};
  }
  if (n->kind == ND_ORELSE && n->nkids) { /* `f() orelse S{…}` on an `S?` */
    StructI *os = opt_struct(a, n->kids[0]);
    return os ? os->name : (Token){0};
  }
  if (n->kind == ND_MEMBER) {
    StructI *bs = struct_find(a, expr_struct(a, n->kids[0]));
    int fi = bs ? field_index(bs, n->tok) : -1;
    StructI *fs = fi >= 0 ? type_struct(a, bs->ftype[fi]) : NULL;
    if (fs) return fs->name;
  }
  return (Token){0};
}

static void record_errorset(Asm *a, Node *es) {
  for (int i = 0; i < es->nkids; i++)
    if (es->kids[i]->kind == ND_ERRVARIANT && a->nerr < 64)
      a->errs[a->nerr++] = es->kids[i]->tok;
}
/* the 1-based code of an error variant, or 0 if unknown */
static int err_code(Asm *a, Token name) {
  for (int i = 0; i < a->nerr; i++)
    if (tok_eq(a->errs[i], name)) return i + 1;
  return 0;
}
/* is this `error.X`? */
static int is_error_ref(Node *n) {
  return n->kind == ND_MEMBER && n->kids[0]->kind == ND_IDENT &&
         name_is(n->kids[0]->tok, "error");
}
/* every `error.X` in the program needs a code: a variant that never appeared in
 * a declared `error { ... }` set used to get code 0, and 0 means "no error", so
 * `throw error.Neg` returned success and the caller's catch never ran */
static void collect_error_refs(Asm *a, Node *n) {
  if (!n) return;
  if (is_error_ref(n) && !err_code(a, n->tok) && a->nerr < 64) a->errs[a->nerr++] = n->tok;
  for (int i = 0; i < n->nkids; i++) collect_error_refs(a, n->kids[i]);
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

/* `op reg, [base, #off]`, an 8-byte access at any offset: the immediate form
 * reaches 32760; past that the address is formed in x17. (An x29 offset is
 * left to legalize_frame_offsets, which rewrites it.) */
static void emit_mem(Asm *a, const char *op, const char *reg, const char *base, long off) {
  if (!strcmp(base, "x29") || (off >= 0 && off <= 32760 && off % 8 == 0)) {
    bfmt(&a->text, "\t%s\t%s, [%s, #%ld]\n", op, reg, base, off);
    return;
  }
  mov_imm(a, "x17", off);
  bfmt(&a->text, "\tadd\tx17, %s, x17\n\t%s\t%s, [x17]\n", base, op, reg);
}
/* reg += off (bytes, 0 <= off < 16 MB) */
static void emit_add_off(Asm *a, const char *reg, long off) {
  if (off >> 12) bfmt(&a->text, "\tadd\t%s, %s, #%ld, lsl #12\n", reg, reg, off >> 12);
  if (off & 0xfff) bfmt(&a->text, "\tadd\t%s, %s, #%ld\n", reg, reg, off & 0xfff);
}
/* copy n words from [x0] to [x1]; clobbers x2, x4, x5 */
static void emit_words_copy(Asm *a, long n) {
  if (n <= 8) {
    for (long i = 0; i < n; i++)
      bfmt(&a->text, "\tldr\tx2, [x0, #%ld]\n\tstr\tx2, [x1, #%ld]\n", i * 8, i * 8);
    return;
  }
  int top = a->label++, done = a->label++;
  mov_imm(a, "x2", n);
  bfmt(&a->text, "\tmov\tx4, #0\nLwc%d:\n\tcmp\tx4, x2\n\tb.ge\tLwc%d\n", top, done);
  bput(&a->text, "\tldr\tx5, [x0, x4, lsl #3]\n\tstr\tx5, [x1, x4, lsl #3]\n");
  bfmt(&a->text, "\tadd\tx4, x4, #1\n\tb\tLwc%d\nLwc%d:\n", top, done);
}
/* Copy a value of struct `s` from the address in x0 to the one in x1 (§5: a
 * struct is a value, so a copy is its own). Under ARC the destination takes a
 * reference of its own to each string it now holds, and when `release_old` it
 * first gives up the ones it held: the new ones are retained before the old
 * ones go, so `p = p` keeps its strings. Clobbers the caller-saved registers. */
static void emit_struct_copy(Asm *a, StructI *s, int release_old) {
  int cw[MAXSTRW + 1], sw[MAXSTRW];
  int nc = a->arc ? struct_copy_words(a, s, 0, cw, 0, 0) : 0;
  int ns = a->arc ? struct_str_words(a, s, 0, sw, 0, 0) : 0;
  if (nc > MAXSTRW) {
    unsupported(a, s->name, "copying a struct that holds this many strings");
    return;
  }
  if (nc) {
    a->used_strrt = 1;
    bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n"); /* [sp] = from, [sp, #8] = to */
    for (int k = 0; k < nc; k++) {
      bput(&a->text, "\tldr\tx9, [sp]\n");
      emit_mem(a, "ldr", "x0", "x9", (long)cw[k] * 8);
      bput(&a->text, "\tbl\t_opo_str_retain\n");
    }
    for (int k = 0; release_old && k < ns; k++) {
      bput(&a->text, "\tldr\tx9, [sp, #8]\n");
      emit_mem(a, "ldr", "x0", "x9", (long)sw[k] * 8);
      bput(&a->text, "\tbl\t_opo_str_release\n");
    }
    bput(&a->text, "\tldp\tx0, x1, [sp], #16\n");
  }
  emit_words_copy(a, struct_words(a, s));
}
/* give up the strings a value of struct `s` at the address in x0 owns
 * (clobbers the caller-saved registers) */
static void emit_struct_release(Asm *a, StructI *s) {
  int sw[MAXSTRW];
  int ns = a->arc ? struct_str_words(a, s, 0, sw, 0, 0) : 0;
  if (!ns) return;
  a->used_strrt = 1;
  bput(&a->text, "\tstr\tx0, [sp, #-16]!\n");
  for (int k = 0; k < ns; k++) { /* zeroed, so a second release finds nothing */
    bput(&a->text, "\tldr\tx9, [sp]\n");
    emit_mem(a, "ldr", "x0", "x9", (long)sw[k] * 8);
    emit_mem(a, "str", "xzr", "x9", (long)sw[k] * 8);
    bput(&a->text, "\tbl\t_opo_str_release\n");
  }
  bput(&a->text, "\tadd\tsp, sp, #16\n");
}

/* parse an opossum integer-literal token to its 64-bit pattern: any length,
   `_` separators, and the 0x / 0o / 0b prefixes (strtoll's base-0 mode reads
   0o and 0b as a plain 0, and a fixed buffer read a long literal short, F43).
   A literal wider than 64 bits has no pattern; gen_expr refuses it. */
static long long int_value(Token t) {
  uint64_t v = 0;
  return num_lit_u64(t.start, t.len, &v) ? (long long)v : 0;
}

/* fold a `[N]T` length to a positive constant: an integer literal, or a
 * top-level `const N = <literal>` it names. Returns 0 when it does not fold —
 * the caller must then report the declaration rather than guess a length. */
static long long const_int_of(Asm *a, Node *e, int depth) {
  if (!e || depth > 4) return 0;
  if (e->kind == ND_INT) return int_value(e->tok);
  if (e->kind == ND_IDENT && a->root) {
    for (int i = 0; i < a->root->nkids; i++) {
      Node *it = a->root->kids[i];
      if (it->kind != ND_VARDECL || !tok_eq(it->tok, e->tok)) continue;
      return const_int_of(a, vardecl_init(it), depth + 1);
    }
  }
  return 0;
}
/* the element count of a fixed-size array type, or 0 if `t` is not one (or its
 * length does not fold). A `[]T` slice has no inline storage and returns 0. */
static long long array_decl_len(Asm *a, Node *t) {
  if (!t || t->kind != ND_TYPE_ARRAY || t->nkids < 2) return 0;
  long long v = const_int_of(a, t->kids[0], 0);
  return v > 0 ? v : 0;
}

/* emit a string literal into __cstring, return its label number */
/* A string literal used as a value. Under ARC it is an immortal string: in
 * __data, after a header like a heap string's (count, length, magic, and a
 * flag that makes retain and release leave it alone), so the runtime can read
 * the header of any string. (__cstring would let the linker split and merge
 * the bytes around the zeros in the header.) */
#define OPO_STR_MAGIC 0x0957A11EULL
static int emit_string(Asm *a, Token t) {
  /* escapes decoded (\u{X} → UTF-8) by the shared lexer helper */
  int id = a->nstr++;
  int n;
  char *bytes = lex_string_bytes(t, &n);
  Buf *b = a->arc ? &a->sdata : &a->cstr;
  if (a->arc) {
    unsigned char h[24] = {0};
    for (int i = 0; i < 8; i++) h[8 + i] = (unsigned char)((unsigned long long)n >> (8 * i));
    for (int i = 0; i < 4; i++) h[16 + i] = (unsigned char)(OPO_STR_MAGIC >> (8 * i));
    h[20] = 1; /* immortal */
    bput(b, "\t.p2align 3\n\t.byte ");
    for (int i = 0; i < 24; i++) bfmt(b, i ? ", %u" : "%u", h[i]);
    bput(b, "\n");
  }
  bfmt(b, "Lstr%d:\n\t.byte ", id);
  for (int i = 0; i < n; i++) bfmt(b, "%u, ", (unsigned char)bytes[i]);
  bput(b, "0\n");
  free(bytes);
  return id;
}

/* ------------------------------------------------------------------ */
/* Expressions — result in x0                                          */
/* ------------------------------------------------------------------ */

static void gen_expr(Asm *a, Node *n);
/* loop frames — labels and `loop` as a value (§8) */
static int loop_open(Asm *a, Node *n, int off, int isf);
static int loop_value_scalar(Asm *a, Node *bv);
static void loop_close(Asm *a, int fi);
static void gen_call_func(Asm *a, Node *call);
static void gen_block(Asm *a, Node *b);

/* does a free function return a string? */
static int func_returns_string(Asm *a, Token name) {
  for (int i = 0; i < a->nfn; i++)
    if (tok_eq(a->fnames[i], name)) return a->fret_str[i];
  return 0;
}

static int func_returns_float(Asm *a, Token name) {
  for (int i = 0; i < a->nfn; i++)
    if (tok_eq(a->fnames[i], name)) return a->fret_float[i];
  return 0;
}
static int func_returns_bool(Asm *a, Token name) {
  for (int i = 0; i < a->nfn; i++)
    if (tok_eq(a->fnames[i], name)) return a->fret_bool[i];
  return 0;
}
/* find a method's return flags on struct `st` */
static void method_ret(Asm *a, Token st, Token m, int *isfloat, int *isstr) {
  *isfloat = *isstr = 0;
  StructI *s = methods_find(a, st);
  if (!s) return;
  for (int i = 0; i < s->nm; i++)
    if (tok_eq(s->methods[i], m)) { *isfloat = s->mret_float[i]; *isstr = s->mret_str[i]; return; }
}
static int method_returns_bool(Asm *a, Token st, Token m) {
  StructI *s = methods_find(a, st);
  if (!s) return 0;
  for (int i = 0; i < s->nm; i++)
    if (tok_eq(s->methods[i], m)) return s->mret_bool[i];
  return 0;
}
static int local_float(Asm *a, Token name) {
  int i = local_idx(a, name);
  return i >= 0 ? a->lfloat[i] : 0;
}
static int local_str(Asm *a, Token name) {
  int i = local_idx(a, name);
  return i >= 0 ? a->lstr[i] : 0;
}
static int func_returns_string(Asm *a, Token name);
static long long array_decl_len(Asm *a, Node *t);
/* A call whose callee is a local — a function value or a lambda (§7)? Sets
 * *ret to its result type (NULL for none), which a function of the same name
 * must not decide. */
static int local_call(Asm *a, Node *call, Node **ret) {
  *ret = NULL;
  if (call->kind != ND_CALL || call->kids[0]->kind != ND_IDENT) return 0;
  int li = local_idx(a, call->kids[0]->tok);
  if (li < 0) return 0;
  Node *ft = a->lfnt[li];
  for (int k = 0; ft && k < ft->nkids; k++)
    if (ft->kids[k]->kind == ND_RET && ft->kids[k]->nkids) *ret = ft->kids[k]->kids[0];
  return 1;
}
/* the declared return type of a direct call to a known function, or NULL */
static Node *func_ret_type(Asm *a, Node *call) {
  if (call->kind != ND_CALL || call->kids[0]->kind != ND_IDENT) return NULL;
  Node *lr;
  if (local_call(a, call, &lr)) return lr; /* a local hides it */
  for (int i = 0; i < a->nfn; i++)
    if (tok_eq(a->fnames[i], call->kids[0]->tok)) return a->fret_type[i];
  return NULL;
}
/* The N of an expression that denotes a `[N]T` value — an array local or
 * parameter, an array literal, a call returning `[N]T` — or 0 for a slice (a
 * view) and anything else. An array is a value type (§5): a copy of one
 * copies its elements, where a copy of a slice shares them. */
static long long call_sret_len(Asm *a, Node *call);
static Node *member_field_type(Asm *a, Node *n);
static long long array_value_len(Asm *a, Node *e) {
  if (!e) return 0;
  if (e->kind == ND_IDENT) {
    int i = local_idx(a, e->tok);
    return i >= 0 && a->lslice[i] ? a->larr[i] : 0;
  }
  if (e->kind == ND_ARRAYLIT) return e->nkids;
  if (e->kind == ND_CALL) return call_sret_len(a, e);
  if (e->kind == ND_MEMBER) { /* a `[N]T` field is a value too: `var ys = b.v` copies */
    Node *ft = member_field_type(a, e);
    return ft && ft->kind == ND_TYPE_ARRAY ? array_decl_len(a, ft) : 0;
  }
  return 0;
}
/* A `[N]T` result is written into storage the caller provides, its address
 * passed in x8 (the AAPCS64 indirect result register): each call site owns N
 * frame slots, reserved by collect_locals under the synthetic name below, so
 * returning an array allocates nothing. A view of a local array would point
 * into the frame being popped; the heap copy it used to be was never freed. */
static Token sret_name(void) { return tok_lit("sret#"); }
static void gen_method_call(Asm *a, Node *call);
static Node *method_ret_type(Asm *a, Node *call) {
  if (call->kind != ND_CALL || call->kids[0]->kind != ND_MEMBER) return NULL;
  StructI *s = methods_find(a, recv_type(a, call->kids[0]->kids[0]));
  if (!s) return NULL;
  for (int i = 0; i < s->nm; i++)
    if (tok_eq(s->methods[i], call->kids[0]->tok)) return s->mret_type[i];
  return NULL;
}
/* The plain enum an expression holds a case of, or {0}: an enum-typed local,
 * parameter or `self`, `Enum.case`, or a call declared to return one. */
static EnumI *enum_find(Asm *a, Token name);
static Token expr_enum(Asm *a, Node *n) {
  Token none = {0};
  if (n->kind == ND_IDENT || n->kind == ND_SELF) {
    int i = local_idx(a, n->kind == ND_SELF ? tok_lit("self") : n->tok);
    return i >= 0 ? a->lenum[i] : none;
  }
  if (n->kind == ND_MEMBER && n->kids[0]->kind == ND_IDENT &&
      local_idx(a, n->kids[0]->tok) < 0) {
    long long v;
    return enum_value(a, n, &v) ? n->kids[0]->tok : none;
  }
  if (n->kind == ND_CALL) {
    Node *rt = n->kids[0]->kind == ND_IDENT ? func_ret_type(a, n) : method_ret_type(a, n);
    return rt && rt->kind == ND_TYPE_NAME && !rt->nkids && enum_find(a, rt->tok) ? rt->tok
                                                                                 : none;
  }
  return none;
}
/* The type whose method `n.m(…)` calls: a struct or tagged-union local or
 * `self` (its address is passed), a plain enum value (passed by value), or a
 * type name itself (`P.origin()`, a method without `self`). */
static Token recv_type(Asm *a, Node *n) {
  Token t = expr_struct(a, n);
  if (t.len) return t;
  t = expr_enum(a, n);
  if (t.len) return t;
  if (n->kind == ND_IDENT && local_idx(a, n->tok) < 0 && methods_find(a, n->tok))
    return n->tok;
  return (Token){0};
}

/* N when `call` returns `[N]T` through x8, else 0 */
static long long call_sret_len(Asm *a, Node *call) {
  if (!call || call->kind != ND_CALL) return 0;
  Node *rt = call->kids[0]->kind == ND_IDENT ? func_ret_type(a, call) : method_ret_type(a, call);
  return rt && rt->kind == ND_TYPE_ARRAY ? array_decl_len(a, rt) : 0;
}
/* ---- pointers (§11d, F2) -------------------------------------------------
 * A pointer is an address in one word. What it points at decides how `*p`,
 * `volatileLoad(p)` and a store through it access memory: at the pointee's own
 * width, as C does, so a `*volatile u32` is one 32-bit load or store, never
 * folded with another (nothing here folds anything). Every local is a slot of
 * its own, so `&x` is its frame address and stays valid for the whole call.
 * A local, a field and an element are 8-byte slots here: a narrower access
 * through a pointer touches the slot's low bytes (little-endian), which is the
 * value itself for an unsigned type, a bool, a 64-bit type or a pointer. */
static int type_is_ptr(Node *t) {
  return t && (t->kind == ND_TYPE_PTR || t->kind == ND_TYPE_MANYPTR) && t->nkids > 0;
}
/* a type node naming `t`, made once per spelling and kept for the compile */
static Node *tok_tnode(Token t) {
  static Node *made[64];
  static int nmade;
  for (int i = 0; i < nmade; i++)
    if (tok_eq(made[i]->tok, t)) return made[i];
  Node *n = node_new(ND_TYPE_NAME, t);
  if (nmade < 64) made[nmade++] = n;
  return n;
}
/* `*T` around a type node (for `&x`), made once per pointee */
static Node *ptr_tnode_of(Node *inner) {
  static Node *made[64];
  static int nmade;
  for (int i = 0; i < nmade; i++)
    if (made[i]->kids[0] == inner) return made[i];
  Node *n = node_new(ND_TYPE_PTR, inner->tok);
  node_add(n, inner);
  if (nmade < 64) made[nmade++] = n;
  return n;
}
/* the type of local `li`, or NULL when it has none a pointer can point at */
static Node *local_tnode(Asm *a, int li) {
  if (li < 0) return NULL;
  if (a->lptrt[li]) return a->lptrt[li];
  Node *d = a->ldecl[li];
  Node *dt = (d && (d->kind == ND_VARDECL || d->kind == ND_PARAM)) ? decl_type(d) : NULL;
  if (dt) return dt;
  if (a->lstruct[li].len) return tok_tnode(a->lstruct[li]);
  if (a->lslice[li] || a->lopt[li] || a->lerr[li]) return NULL;
  if (a->lnty[li].len) return tok_tnode(a->lnty[li]);
  if (a->lfloat[li]) return tok_tnode(tok_lit("f64"));
  if (a->lstr[li]) return tok_tnode(tok_lit("string"));
  if (a->lbool[li]) return tok_tnode(tok_lit("bool"));
  return tok_tnode(tok_lit("i64"));
}
static Node *ptr_tnode(Asm *a, Node *p);
static int is_slice_expr(Asm *a, Node *n, int *elemf, int *elems);
/* the declared type of a place — a local, a field, an element, `*p` — or NULL */
static Node *place_tnode(Asm *a, Node *e) {
  switch (e->kind) {
    case ND_IDENT: return local_tnode(a, local_idx(a, e->tok));
    case ND_SELF: return local_tnode(a, local_idx(a, tok_lit("self")));
    case ND_MEMBER: {
      StructI *s = struct_find(a, expr_struct(a, e->kids[0]));
      int fi = s ? field_index(s, e->tok) : -1;
      return fi >= 0 ? s->ftype[fi] : NULL;
    }
    case ND_INDEX: {
      if (e->nkids < 2 || e->kids[1]->kind == ND_RANGE) return NULL;
      Node *pt = ptr_tnode(a, e->kids[0]); /* `m[i]` of a `[*]T` */
      if (pt) return pt->kind == ND_TYPE_MANYPTR ? pt->kids[0] : NULL;
      if (list_elem(a, e->kids[0])) return list_elem(a, e->kids[0]); /* `xs[i]` of a List */
      Node *b = e->kids[0];
      int li = b->kind == ND_IDENT ? local_idx(a, b->tok) : -1;
      if (li < 0 || !a->lslice[li]) return NULL;
      Node *d = a->ldecl[li];
      Node *dt = (d && (d->kind == ND_VARDECL || d->kind == ND_PARAM)) ? decl_type(d) : NULL;
      if (slice_elem_type(dt)) return slice_elem_type(dt);
      if (a->lelemn[li].len) return tok_tnode(a->lelemn[li]);
      if (a->lelemf[li]) return tok_tnode(tok_lit("f64"));
      if (a->lelems[li]) return tok_tnode(tok_lit("string"));
      if (a->lelemb[li]) return tok_tnode(tok_lit("bool"));
      return tok_tnode(tok_lit("i64"));
    }
    case ND_UNARY: {
      if (e->tok.kind != TOK_STAR || !e->nkids) return NULL;
      Node *pt = ptr_tnode(a, e->kids[0]);
      return pt ? pt->kids[0] : NULL;
    }
    default: return NULL;
  }
}
static Node *top_ptr_const(Asm *a, Token name, Node **init);
/* the `*T` / `[*]T` type of a pointer-valued expression, or NULL (not a
 * pointer, or an untyped `ptrFromInt(n)`) */
static Node *ptr_tnode(Asm *a, Node *p) {
  Node *t = NULL;
  switch (p->kind) {
    case ND_IDENT: {
      int li = local_idx(a, p->tok);
      t = li >= 0 ? a->lptrt[li] : top_ptr_const(a, p->tok, NULL);
      break;
    }
    case ND_MEMBER: case ND_INDEX: t = place_tnode(a, p); break;
    case ND_CALL:
      t = p->kids[0]->kind == ND_IDENT ? func_ret_type(a, p) : method_ret_type(a, p);
      break;
    case ND_UNARY:
      if (p->tok.kind == TOK_STAR) t = place_tnode(a, p);
      else if (p->tok.kind == TOK_AMP && p->nkids) {
        Node *in = place_tnode(a, p->kids[0]);
        t = in ? ptr_tnode_of(in) : NULL;
      }
      break;
    default: break;
  }
  return type_is_ptr(t) ? t : NULL;
}
/* the pointer `*p` and `volatileLoad(p)` read through, or NULL */
static Node *deref_operand(Node *n) {
  if (n->kind == ND_UNARY && n->tok.kind == TOK_STAR && n->nkids) return n->kids[0];
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT &&
      name_is(n->kids[0]->tok, "volatileLoad") && n->nkids > 1 &&
      n->kids[1]->kind == ND_ARG)
    return n->kids[1]->kids[n->kids[1]->nkids - 1];
  return NULL;
}
/* the type a dereference reads (NULL when the pointer's pointee is unknown):
 * `*p`, `volatileLoad(p)`, and `m[i]` through a `[*]T` */
static Node *deref_tnode(Asm *a, Node *n) {
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind != ND_RANGE) {
    Node *t = ptr_tnode(a, n->kids[0]);
    return t && t->kind == ND_TYPE_MANYPTR ? t->kids[0] : NULL;
  }
  Node *p = deref_operand(n);
  Node *t = p ? ptr_tnode(a, p) : NULL;
  return t ? t->kids[0] : NULL;
}
static Token ptr_struct_of(Asm *a, Node *n) {
  Node *t = NULL;
  if (n->kind == ND_UNARY && n->tok.kind == TOK_STAR) t = place_tnode(a, n); /* `(*p).x` */
  else {
    Node *pt = ptr_tnode(a, n);
    if (pt && pt->kind == ND_TYPE_PTR) t = pt->kids[0];
  }
  if (t && t->kind == ND_TYPE_NAME && !t->nkids &&
      (struct_find(a, t->tok) || tagged_find(a, t->tok)))
    return t->tok;
  return (Token){0};
}
/* how a pointee is read and written: its C width, signedness and class */
typedef struct {
  int ok;    /* a type an access through a pointer handles */
  int size;  /* bytes: 1, 2, 4 or 8 (0 for a struct) */
  int sign, isf, isstr, isbool;
  Token nty; /* its sized numeric type ({0} if none) */
  Token st;  /* a struct pointee's name */
} PtK;
static PtK ptee_kind(Asm *a, Node *t) {
  PtK k = {0};
  if (!t) return k;
  if (type_is_ptr(t)) { k.ok = 1; k.size = 8; return k; }
  if (t->kind != ND_TYPE_NAME || t->nkids) return k;
  const NumK *nk = numk(t->tok);
  if (nk) {
    k.ok = 1; k.size = nk->bits / 8; k.sign = nk->is_signed; k.isf = nk->is_float;
    k.nty = nty_of_name(t->tok);
    return k;
  }
  if (name_is(t->tok, "bool")) { k.ok = 1; k.size = 1; k.isbool = 1; return k; }
  if (name_is(t->tok, "string")) { k.ok = 1; k.size = 8; k.isstr = 1; return k; }
  if (struct_find(a, t->tok)) { k.ok = 1; k.st = t->tok; return k; }
  return k;
}
/* x0 holds an address: load the pointee into x0 (d0 for a float) */
static void emit_ptee_load(Asm *a, PtK k) {
  if (k.isf) {
    bput(&a->text, k.size == 4 ? "\tldr\ts0, [x0]\n\tfcvt\td0, s0\n" : "\tldr\td0, [x0]\n");
    return;
  }
  switch (k.size) {
    case 1: bput(&a->text, k.sign ? "\tldrb\tw0, [x0]\n\tsxtb\tx0, w0\n" : "\tldrb\tw0, [x0]\n"); break;
    case 2: bput(&a->text, k.sign ? "\tldrh\tw0, [x0]\n\tsxth\tx0, w0\n" : "\tldrh\tw0, [x0]\n"); break;
    case 4: bput(&a->text, k.sign ? "\tldr\tw0, [x0]\n\tsxtw\tx0, w0\n" : "\tldr\tw0, [x0]\n"); break;
    default: bput(&a->text, "\tldr\tx0, [x0]\n"); break;
  }
}
/* store x0 (d0 for a float) at the address in x1, in the pointee's width */
static void emit_ptee_store(Asm *a, PtK k) {
  if (k.isf) {
    bput(&a->text, k.size == 4 ? "\tfcvt\ts0, d0\n\tstr\ts0, [x1]\n" : "\tstr\td0, [x1]\n");
    return;
  }
  switch (k.size) {
    case 1: bput(&a->text, "\tstrb\tw0, [x1]\n"); break;
    case 2: bput(&a->text, "\tstrh\tw0, [x1]\n"); break;
    case 4: bput(&a->text, "\tstr\tw0, [x1]\n"); break;
    default: bput(&a->text, "\tstr\tx0, [x1]\n"); break;
  }
}

/* The struct a call returns, or NULL. A struct result goes the way a `[N]T`
 * one does: into the call site's own frame slots (named sret_name()), their
 * address passed in x8. The callee writes every word, the strings with
 * references of their own, and returns the address in x0; the slots own those
 * strings until the call runs again (call_sret_release) or the caller
 * returns. */
static StructI *call_ret_struct(Asm *a, Node *call) {
  if (!call || call->kind != ND_CALL) return NULL;
  return type_struct(a, call->kids[0]->kind == ND_IDENT ? func_ret_type(a, call)
                                                        : method_ret_type(a, call));
}
/* S when type `t` is `S?`, S a struct; NULL for anything else */
static StructI *opt_struct_type(Asm *a, Node *t) {
  return type_is_optional(t) && t->nkids ? type_struct(a, t->kids[0]) : NULL;
}
/* The struct a call returns as an `S?`, or NULL. Its result goes the way a
 * struct result does, into the call site's slots (their address in x8), and
 * x0 says whether it is there: the callee writes the struct and returns 1, or
 * returns 0 (null) and writes nothing. */
static StructI *call_opt_struct(Asm *a, Node *call) {
  if (!call || call->kind != ND_CALL) return NULL;
  return opt_struct_type(a, call->kids[0]->kind == ND_IDENT ? func_ret_type(a, call)
                                                            : method_ret_type(a, call));
}
/* the struct of an `S?`-valued expression — an `S?` local, a call returning
 * one — or NULL. gen_optional gives it as x0 = present, x1 = the address of
 * the struct (the local's payload words, the call site's slots). */
static StructI *opt_struct(Asm *a, Node *n) {
  if (!n) return NULL;
  if (n->kind == ND_IDENT) {
    int i = local_idx(a, n->tok);
    return i >= 0 && a->lopt[i] ? struct_find(a, a->loptst[i]) : NULL;
  }
  return call_opt_struct(a, n);
}
/* `o?.f` (§10) on an `S?`: an optional of field f — present when o is, with
 * o's field — for a field of one word (a number, a bool, a string, a plain
 * enum); the struct and the field's index, or NULL */
static int word_type(Asm *a, Node *t);
static StructI *optmember_struct(Asm *a, Node *n, int *fi) {
  if (!n || n->kind != ND_OPTMEMBER || !n->nkids) return NULL;
  StructI *os = opt_struct(a, n->kids[0]);
  int k = os ? field_index(os, n->tok) : -1;
  if (k < 0 || !word_type(a, os->ftype[k])) return NULL;
  *fi = k;
  return os;
}
/* point x8 at the call site's result storage (just before the `bl`) */
static void emit_sret_x8(Asm *a, Node *call) {
  if (!call_sret_len(a, call) && !call_ret_struct(a, call) && !call_opt_struct(a, call)) return;
  int li = decl_find(a, call, sret_name());
  if (li < 0) { /* no slots of its own: x8 would point at some other local's */
    unsupported(a, call->tok, "this call here (its result has no storage)");
    return;
  }
  bfmt(&a->text, "\tadd\tx8, x29, #%d\n", loff(a, li));
}
static void emit_struct_release(Asm *a, StructI *s);
static void emit_local_release(Asm *a, int li);
/* before a call that returns a struct (or an array of structs that own
 * strings) runs again: its slots give up the strings the last result held */
static void call_sret_release(Asm *a, Node *call) {
  StructI *rs = call_ret_struct(a, call);
  if (!rs) rs = call_opt_struct(a, call); /* null left the slots zero */
  int li = (rs || call_sret_len(a, call)) ? decl_find(a, call, sret_name()) : -1;
  if (li < 0 || a->lown[li] == OWN_NONE) return;
  if (a->lown[li] == OWN_ARRAY) { emit_local_release(a, li); return; }
  bfmt(&a->text, "\tadd\tx0, x29, #%d\n", a->offs[li]);
  emit_struct_release(a, rs);
}

/* ---- arrays and slices of structs ---------------------------------------- */
/* the declared type of a field a member expression names, or NULL */
static Node *member_field_type(Asm *a, Node *n) {
  if (n->kind != ND_MEMBER) return NULL;
  StructI *bs = struct_find(a, expr_struct(a, n->kids[0]));
  int fi = bs ? field_index(bs, n->tok) : -1;
  return fi >= 0 ? bs->ftype[fi] : NULL;
}
/* the struct a slice or array value's elements are, or NULL: an element is
 * then the struct's words, inline, and the elements stride by that many */
static StructI *slice_elem_struct(Asm *a, Node *n) {
  Node *t = NULL;
  switch (n->kind) {
    case ND_IDENT: {
      int i = local_idx(a, n->tok);
      return i >= 0 && a->lslice[i] ? struct_find(a, a->lelemst[i]) : NULL;
    }
    case ND_ARRAYLIT:
      return n->nkids ? struct_find(a, expr_struct(a, n->kids[0])) : NULL;
    case ND_INDEX:
      return n->nkids > 1 && n->kids[1]->kind == ND_RANGE ? slice_elem_struct(a, n->kids[0]) : NULL;
    case ND_MEMBER: t = member_field_type(a, n); break;
    case ND_CALL:
      t = n->kids[0]->kind == ND_IDENT ? func_ret_type(a, n) : method_ret_type(a, n);
      break;
    default: return NULL;
  }
  return type_is_slice(t) ? type_struct(a, slice_elem_type(t)) : NULL;
}
/* the words one element of a slice-valued expression takes */
static int slice_stride(Asm *a, Node *n) {
  StructI *es = slice_elem_struct(a, n);
  return es ? struct_words(a, es) : 1;
}
/* Over x1 elements of struct `es` from x0: retain (or, `release`, release
 * and zero) every string each one owns. The loop's state lives on the stack,
 * so the runtime calls may clobber any register. */
static void emit_elems_strings(Asm *a, StructI *es, int release) {
  int sw[MAXSTRW + 1];
  int ns = !a->arc ? 0 : release ? struct_str_words(a, es, 0, sw, 0, 0)
                                 : struct_copy_words(a, es, 0, sw, 0, 0);
  if (ns > MAXSTRW) { unsupported(a, es->name, "copying a struct that holds this many strings"); return; }
  if (!ns) return;
  a->used_strrt = 1;
  int top = a->label++, done = a->label++;
  bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n"); /* [sp] = element, [sp, #8] = left */
  bfmt(&a->text, "Lel%d:\n\tldr\tx1, [sp, #8]\n\tcbz\tx1, Lel%d\n", top, done);
  for (int k = 0; k < ns; k++) {
    bput(&a->text, "\tldr\tx9, [sp]\n");
    emit_mem(a, "ldr", "x0", "x9", (long)sw[k] * 8);
    if (release) emit_mem(a, "str", "xzr", "x9", (long)sw[k] * 8);
    bfmt(&a->text, "\tbl\t_opo_str_%s\n", release ? "release" : "retain");
  }
  bput(&a->text, "\tldr\tx0, [sp]\n");
  emit_add_off(a, "x0", (long)struct_words(a, es) * 8);
  bput(&a->text, "\tldr\tx1, [sp, #8]\n\tsub\tx1, x1, #1\n\tstp\tx0, x1, [sp]\n");
  bfmt(&a->text, "\tb\tLel%d\nLel%d:\n\tadd\tsp, sp, #16\n", top, done);
}
/* copy x1 elements of `ew` words each from x0 to x3 */
static void emit_elems_raw_copy(Asm *a, int ew) {
  int top = a->label++, done = a->label++;
  if (ew != 1) {
    mov_imm(a, "x2", ew);
    bput(&a->text, "\tmul\tx1, x1, x2\n");
  }
  bfmt(&a->text, "\tmov\tx4, #0\nLec%d:\n\tcmp\tx4, x1\n\tb.ge\tLec%d\n", top, done);
  bput(&a->text, "\tldr\tx5, [x0, x4, lsl #3]\n\tstr\tx5, [x3, x4, lsl #3]\n");
  bfmt(&a->text, "\tadd\tx4, x4, #1\n\tb\tLec%d\nLec%d:\n", top, done);
}
/* Copy a `[N]T` value's elements, T a struct: x0 = source, x1 = its length,
 * x3 = destination; min(len, N) elements move. `mode` says whose strings
 * they are: 0 borrowed (a parameter's copy), 1 the copy's own (retained;
 * the destination held none), 2 an assignment (the new ones retained, then
 * the N the destination held released). A non-struct element is one word,
 * and goes as before (emit_array_copy). */
static void emit_array_copy(Asm *a, long long n);
static void emit_array_copy_s(Asm *a, long long n, StructI *es, int mode) {
  if (!es) { emit_array_copy(a, n); return; }
  int owns = struct_owns_strings(a, es);
  mov_imm(a, "x2", n);
  bput(&a->text, "\tcmp\tx1, x2\n\tcsel\tx1, x1, x2, lt\n");
  bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n\tstr\tx3, [sp, #-16]!\n"); /* to, from, count */
  if (owns && mode == 2) {
    bput(&a->text, "\tldr\tx0, [sp, #16]\n\tldr\tx1, [sp, #24]\n");
    emit_elems_strings(a, es, 0);
    bput(&a->text, "\tldr\tx0, [sp]\n");
    mov_imm(a, "x1", n);
    emit_elems_strings(a, es, 1);
  }
  bput(&a->text, "\tldr\tx0, [sp, #16]\n\tldr\tx1, [sp, #24]\n\tldr\tx3, [sp]\n");
  emit_elems_raw_copy(a, struct_words(a, es));
  if (owns && mode == 1) {
    bput(&a->text, "\tldr\tx0, [sp]\n\tldr\tx1, [sp, #24]\n");
    emit_elems_strings(a, es, 0);
  }
  bput(&a->text, "\tadd\tsp, sp, #32\n");
}
/* local `li` gives up the strings it owns (a struct, or an array of structs),
 * zeroing them, so a second release finds nothing */
static void emit_local_release(Asm *a, int li) {
  if (li < 0 || a->lglob[li]) return;
  if (a->lown[li] == OWN_ARRAY) {
    bfmt(&a->text, "\tadd\tx0, x29, #%d\n", a->offs[li] + a->larrbase[li]);
    mov_imm(a, "x1", a->larr[li]);
    emit_elems_strings(a, struct_find(a, a->lelemst[li]), 1);
  } else if (a->lown[li] == OWN_STRUCT) {
    bfmt(&a->text, "\tadd\tx0, x29, #%d\n", a->offs[li]);
    emit_struct_release(a, struct_find(a, a->lstruct[li]));
  }
}
static Ty expr_type(Asm *a, Node *n);
static int is_str_expr(Asm *a, Node *n);
/* ---- List<T> and Map<string, string> (F27, F8) ------------------------- */
/* A List is the C backend's OpoList by value: three words {p, len, cap}, its
 * elements end to end at p (a copy of a List shares them, as a copy of an
 * OpoList does). A Map<string, string> is the same header over 16-byte
 * {key, value} pairs, searched in order, as opo_map_put/get do. */
/* T of a `List<T>` type node, or NULL */
static Node *list_type_elem(Node *t) {
  if (!t || t->kind != ND_TYPE_NAME || !name_is(t->tok, "List")) return NULL;
  Node *ta = find_kid(t, ND_TYPE_ARGS);
  return ta && ta->nkids == 1 ? ta->kids[0] : NULL;
}
static int map_type(Node *t) {
  return t && t->kind == ND_TYPE_NAME && name_is(t->tok, "Map");
}
/* T of a `List<T>{}` literal, or NULL */
static Node *list_lit_elem(Node *n) {
  if (!n || n->kind != ND_STRUCTLIT || n->kids[0]->kind != ND_GENERIC ||
      !name_is(n->kids[0]->tok, "List"))
    return NULL;
  Node *ta = find_kid(n->kids[0], ND_TYPE_ARGS);
  return ta && ta->nkids == 1 ? ta->kids[0] : NULL;
}
static int map_lit(Node *n) {
  return n && n->kind == ND_STRUCTLIT && n->kids[0]->kind == ND_GENERIC &&
         name_is(n->kids[0]->tok, "Map");
}
/* the element type of a List-valued expression — a List local or parameter,
 * a literal, a call returning one, an element of a List<List<T>> — or NULL */
static Node *list_elem(Asm *a, Node *e) {
  if (!e) return NULL;
  switch (e->kind) {
    case ND_IDENT: {
      int i = local_idx(a, e->tok);
      return i >= 0 ? a->llist[i] : NULL;
    }
    case ND_STRUCTLIT: return list_lit_elem(e);
    case ND_CALL:
      return list_type_elem(e->kids[0]->kind == ND_IDENT ? func_ret_type(a, e)
                                                          : method_ret_type(a, e));
    case ND_INDEX:
      if (e->nkids > 1 && e->kids[1]->kind != ND_RANGE)
        return list_type_elem(list_elem(a, e->kids[0]));
      return NULL;
    case ND_MEMBER: return list_type_elem(member_field_type(a, e)); /* a List field */
    default: return NULL;
  }
}
/* a Map-valued expression: a Map local or parameter, a Map field, or a literal */
static int is_map_expr(Asm *a, Node *e) {
  if (!e) return 0;
  if (e->kind == ND_IDENT) {
    int i = local_idx(a, e->tok);
    return i >= 0 && a->lmap[i];
  }
  if (e->kind == ND_MEMBER) return map_type(member_field_type(a, e));
  if (e->kind == ND_CALL)
    return map_type(e->kids[0]->kind == ND_IDENT ? func_ret_type(a, e) : method_ret_type(a, e));
  return map_lit(e);
}
static int is_plain_enum(Asm *a, Token t) {
  for (int i = 0; i < a->nenum; i++)
    if (tok_eq(a->enums[i].name, t)) return 1;
  return 0;
}
/* a value this backend keeps in one word: an integer, a float's bits, a
 * bool, a string, a plain enum */
static int word_type(Asm *a, Node *t) {
  return t && t->kind == ND_TYPE_NAME && !t->nkids &&
         (numk(t->tok) || type_is_bool(t) || type_is_string(t) || is_plain_enum(a, t->tok));
}
/* the byte size of a List element of type `t`: a word, a struct of word
 * fields inline (as a struct local is laid out), or a List<U> header; 0 for
 * an element this backend does not hold yet */
static int list_esz(Asm *a, Node *t) {
  if (!t || t->kind != ND_TYPE_NAME) return 0;
  Node *inner = list_type_elem(t);
  if (inner) return list_esz(a, inner) ? 24 : 0;
  if (word_type(a, t)) return 8;
  StructI *s = t->nkids ? NULL : struct_find(a, t->tok);
  if (!s || !s->nf) return 0;
  for (int i = 0; i < s->nf; i++)
    if (!word_type(a, s->ftype[i])) return 0;
  return struct_words(a, s) * 8; /* ndata's layout: a word field is one word */
}
/* the struct a List's elements are, or NULL */
static StructI *list_elem_struct(Asm *a, Node *t) {
  return t && t->kind == ND_TYPE_NAME && !t->nkids ? struct_find(a, t->tok) : NULL;
}
static int list_of_strings(Asm *a, Node *n) { return type_is_string(list_elem(a, n)); }
static void gen_list(Asm *a, Node *e);
static void gen_map_call(Asm *a, Node *call);
static int enum_slice(Asm *a, Node *forn);

/* ---- capabilities (§12): ctx.fs, ctx.io, ctx.args ----------------------- */
/* Natively there is one console and one file system, so a capability value
 * (`ctx.fs` passed on, a `FileSystem` or `Console` parameter) is a word that
 * nothing reads; what matters is which methods a call names. */
static int ident_typed(Asm *a, Node *e, const char *tn) {
  int li = e && e->kind == ND_IDENT ? local_idx(a, e->tok) : -1;
  Node *t = li >= 0 && a->ldecl[li] ? decl_type(a->ldecl[li]) : NULL;
  return t && t->kind == ND_TYPE_NAME && name_is(t->tok, tn) &&
         !struct_find(a, t->tok); /* a struct of the program's own, of that name */
}
/* `ctx.<member>`, or a local declared a `tn` */
static int is_cap(Asm *a, Node *e, const char *member, const char *tn) {
  if (ident_typed(a, e, tn)) return 1;
  return e && e->kind == ND_MEMBER && name_is(e->tok, member) &&
         ident_typed(a, e->kids[0], "Context");
}
/* `fs.readAll(path)`: throwing, the file's bytes as a fresh string */
static int is_fs_read(Asm *a, Node *call) {
  return call && call->kind == ND_CALL && call->kids[0]->kind == ND_MEMBER &&
         name_is(call->kids[0]->tok, "readAll") &&
         is_cap(a, call->kids[0]->kids[0], "fs", "FileSystem");
}
/* `ctx.args.get(i)`: a string? of the program's i-th argument */
static int is_args_get(Asm *a, Node *call) {
  return call && call->kind == ND_CALL && call->kids[0]->kind == ND_MEMBER &&
         name_is(call->kids[0]->tok, "get") &&
         is_cap(a, call->kids[0]->kids[0], "args", "Args");
}

/* ---- arenas (§11c): Arena.init(parent), a.alloc(T, n), a.deinit() ------- */
static int call_argc(Node *n);
static Node *call_arg_n(Node *n, int i);
/* An Arena is one word, the head of its chain of blocks: alloc takes a
 * zeroed block for n elements (a word each here, as a slice's are) and
 * chains it; deinit frees the whole chain at once. */
static int is_arena_init(Asm *a, Node *e) {
  return e && e->kind == ND_CALL && e->kids[0]->kind == ND_MEMBER &&
         name_is(e->kids[0]->tok, "init") && e->kids[0]->kids[0]->kind == ND_IDENT &&
         name_is(e->kids[0]->kids[0]->tok, "Arena") &&
         local_idx(a, e->kids[0]->kids[0]->tok) < 0 && !struct_find(a, e->kids[0]->kids[0]->tok);
}
/* `arena.<m>(…)` on an Arena local: its local's index, else -1 */
static int arena_call(Asm *a, Node *call, const char *m) {
  if (!call || call->kind != ND_CALL || call->kids[0]->kind != ND_MEMBER ||
      !name_is(call->kids[0]->tok, m) || call->kids[0]->kids[0]->kind != ND_IDENT)
    return -1;
  int li = local_idx(a, call->kids[0]->kids[0]->tok);
  return li >= 0 && a->larena[li] ? li : -1;
}
/* the element type `arena.alloc(T, n)` names (its first argument), or NULL */
static Node *arena_alloc_elem(Asm *a, Node *call) {
  if (arena_call(a, call, "alloc") < 0 || call_argc(call) != 2) return NULL;
  Node *t = call_arg_n(call, 0);
  if (!t || t->kind != ND_IDENT) return NULL;
  static Node tn[8];
  static int k;
  Node *r = &tn[k++ % 8];
  r->kind = ND_TYPE_NAME;
  r->tok = t->tok;
  r->nkids = 0;
  return r;
}

/* ---- the string library (F16): `s.trim()`, `s.split(",")` … ------------- */
/* What each method of a string gives back, as the C backend's smap has it:
 * a fresh string, a bool, an `i64?` {has, val}, a slice of fresh strings
 * {ptr, len}, or a throwing {err, val} (toFloat's value in d0). */
enum { SR_STR, SR_BOOL, SR_OPT, SR_SLICE, SR_THROW_INT, SR_THROW_F64 };
static const struct { const char *m, *fn; int argc, res; } k_str_methods[] = {
    {"trim", "_opo_str_trim", 0, SR_STR},
    {"trimStart", "_opo_str_trim_start", 0, SR_STR},
    {"trimEnd", "_opo_str_trim_end", 0, SR_STR},
    {"startsWith", "_opo_str_starts", 1, SR_BOOL},
    {"endsWith", "_opo_str_ends", 1, SR_BOOL},
    {"contains", "_opo_str_contains", 1, SR_BOOL},
    {"indexOf", "_opo_str_index", 1, SR_OPT},
    {"lastIndexOf", "_opo_str_last_index", 1, SR_OPT},
    {"replace", "_opo_str_replace", 2, SR_STR},
    {"toUpper", "_opo_str_upper", 0, SR_STR},
    {"toLower", "_opo_str_lower", 0, SR_STR},
    {"repeat", "_opo_str_repeat", 1, SR_STR},
    {"dropPrefix", "_opo_str_drop_prefix", 1, SR_STR},
    {"split", "_opo_str_split", 1, SR_SLICE},
    {"splitLines", "_opo_str_split_lines", 0, SR_SLICE},
    {"toInt", "_opo_str_toInt", 0, SR_THROW_INT},
    {"toFloat", "_opo_str_toFloat", 0, SR_THROW_F64},
};
static int is_str_expr(Asm *a, Node *n);
static int is_slice_expr(Asm *a, Node *n, int *elemf, int *elems);
static void gen_str_method(Asm *a, Node *call);
/* the k_str_methods entry `recv.m(...)` calls when recv is a string, or -1 */
static int str_method(Asm *a, Node *call) {
  if (!call || call->kind != ND_CALL || call->kids[0]->kind != ND_MEMBER) return -1;
  Node *recv = call->kids[0]->kids[0];
  int k = -1;
  for (int i = 0; i < (int)(sizeof(k_str_methods) / sizeof(k_str_methods[0])); i++)
    if (name_is(call->kids[0]->tok, k_str_methods[i].m)) k = i;
  if (k < 0 || !is_str_expr(a, recv) || is_slice_expr(a, recv, NULL, NULL)) return -1;
  return k;
}
static int str_method_res(Asm *a, Node *call) {
  int k = str_method(a, call);
  return k < 0 ? -1 : k_str_methods[k].res;
}
/* `string.fromBytesLossy(bytes)`: a fresh string of the bytes, as C's
 * opo_str_from_bytes copies them (a `[]byte` here holds one byte per word) */
static int is_from_bytes(Asm *a, Node *call) {
  return call && call->kind == ND_CALL && call->kids[0]->kind == ND_MEMBER &&
         name_is(call->kids[0]->tok, "fromBytesLossy") &&
         call->kids[0]->kids[0]->kind == ND_IDENT && name_is(call->kids[0]->kids[0]->tok, "string") &&
         local_idx(a, call->kids[0]->kids[0]->tok) < 0 && call_argc(call) == 1;
}
/* `xs.join(sep)` over strings: a []string / [N]string, or a List<string> */
static int is_str_join(Asm *a, Node *call) {
  if (!call || call->kind != ND_CALL || call->kids[0]->kind != ND_MEMBER ||
      !name_is(call->kids[0]->tok, "join"))
    return 0;
  Node *recv = call->kids[0]->kids[0];
  int es = 0;
  return (is_slice_expr(a, recv, NULL, &es) && es) || list_of_strings(a, recv);
}

/* is `n` a slice-valued expression? a slice local/param, an array literal, or
 * string.split(...) — and its element class via elemf, elems out-params */
static int is_slice_expr(Asm *a, Node *n, int *elemf, int *elems) {
  if (elemf) *elemf = 0;
  if (elems) *elems = 0;
  if (n->kind == ND_IDENT) {
    int i = local_idx(a, n->tok);
    if (i >= 0 && a->lslice[i]) { if (elemf) *elemf = a->lelemf[i]; if (elems) *elems = a->lelems[i]; return 1; }
    return 0;
  }
  if (n->kind == ND_ARRAYLIT) { /* an untyped literal has its elements' type (F49) */
    for (int i = 0; elemf && i < n->nkids; i++)
      if (expr_type(a, n->kids[i]) == T_FLOAT) *elemf = 1;
    if (elems && n->nkids) *elems = is_str_expr(a, n->kids[0]);
    return 1;
  }
  if (n->kind == ND_MEMBER) { /* a `[N]T` or `[]T` field */
    Node *ft = member_field_type(a, n);
    if (!type_is_slice(ft)) return 0;
    if (elemf) *elemf = type_is_float(slice_elem_type(ft));
    if (elems) *elems = type_is_string(slice_elem_type(ft));
    return 1;
  }
  /* xs[lo..<hi] — a sub-slice of a slice keeps the element class, and so
   * does one of a List of words (a slice's elements are words here) */
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind == ND_RANGE) {
    Node *le = list_elem(a, n->kids[0]);
    if (le) {
      if (!word_type(a, le)) return 0;
      if (elemf) *elemf = type_is_float(le);
      if (elems) *elems = type_is_string(le);
      return 1;
    }
    return is_slice_expr(a, n->kids[0], elemf, elems);
  }
  if (str_method_res(a, n) == SR_SLICE) { if (elems) *elems = 1; return 1; }
  if (arena_alloc_elem(a, n)) { /* arena.alloc(T, n): a []T of fresh zeroes */
    Node *et = arena_alloc_elem(a, n);
    if (elemf) *elemf = type_is_float(et);
    if (elems) *elems = type_is_string(et);
    return 1;
  }
  /* a call to a function or method returning `[]T` / `[N]T`: {ptr,len} in x0/x1 */
  Node *rt = n->kind != ND_CALL ? NULL
           : n->kids[0]->kind == ND_IDENT ? func_ret_type(a, n) : method_ret_type(a, n);
  if (type_is_slice(rt)) {
    Node *et = slice_elem_type(rt);
    if (elemf) *elemf = type_is_float(et);
    if (elems) *elems = type_is_string(et);
    return 1;
  }
  return 0;
}
static Token expr_struct(Asm *a, Node *n); /* fwd */

/* the scalar class (int/float) an expression evaluates to */
static Token opt_nty(Asm *a, Node *n);
/* is a numeric type token f32 or f64? */
static int nty_is_float(Token t) {
  const NumK *k = numk(t);
  return k && k->is_float;
}
static Node *deref_tnode(Asm *a, Node *n);
static Node *bitcast_type(Node *n);
static Ty expr_type(Asm *a, Node *n) {
  if (n->kind == ND_UNARY || n->kind == ND_CALL || n->kind == ND_INDEX) { /* `*p`: its pointee's class */
    Node *t = n->kind == ND_CALL ? bitcast_type(n) : NULL;
    if (!t) t = deref_tnode(a, n);
    if (t) return type_is_float(t) ? T_FLOAT : T_INT;
  }
  switch (n->kind) {
    case ND_FLOAT: return T_FLOAT;
    case ND_INT: case ND_BOOL: case ND_STRING: return T_INT;
    case ND_IDENT: return local_float(a, n->tok) ? T_FLOAT : T_INT;
    case ND_UNARY: /* `&x` is an address, whatever `x` holds */
      return n->tok.kind == TOK_BANG || n->tok.kind == TOK_AMP ? T_INT : expr_type(a, n->kids[0]);
    case ND_BINARY: {
      switch (n->tok.kind) {
        case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE:
        case TOK_EQEQ: case TOK_BANGEQ: case TOK_AMPAMP: case TOK_PIPEPIPE:
          return T_INT;
        default:
          return (expr_type(a, n->kids[0]) == T_FLOAT || expr_type(a, n->kids[1]) == T_FLOAT)
                     ? T_FLOAT : T_INT;
      }
    }
    case ND_MEMBER: {
      long long ev;
      /* enum values are ints; struct fields carry their declared class */
      Token st = expr_struct(a, n->kids[0]);
      StructI *s = st.len ? struct_find(a, st) : NULL;
      if (s) for (int i = 0; i < s->nf; i++)
        if (tok_eq(s->fields[i], n->tok)) return s->ffloat[i] ? T_FLOAT : T_INT;
      (void)ev;
      return T_INT;
    }
    case ND_CALL: {
      Node *callee = n->kids[0];
      if (callee->kind == ND_IDENT) {
        if (fname_is_float(callee->tok)) return T_FLOAT;  /* f32(x)/f64(x) */
        if (fname_is_num(callee->tok)) return T_INT;      /* other T(x) */
        if (name_is(callee->tok, "wrapTruncate")) return T_INT; /* §6 */
        Node *lr;
        if (local_call(a, n, &lr)) return type_is_float(lr) ? T_FLOAT : T_INT;
        return func_returns_float(a, callee->tok) ? T_FLOAT : T_INT;
      }
      if (callee->kind == ND_MEMBER) {
        if (str_method_res(a, n) == SR_THROW_F64) return T_FLOAT; /* s.toFloat() */
        int isf, iss; method_ret(a, recv_type(a, callee->kids[0]), callee->tok, &isf, &iss);
        return isf ? T_FLOAT : T_INT;
      }
      return T_INT;
    }
    case ND_INDEX: {
      int elemf = 0;
      if (n->nkids > 1 && n->kids[1]->kind == ND_RANGE) return T_INT; /* sub-slice */
      if (list_elem(a, n->kids[0])) return type_is_float(list_elem(a, n->kids[0])) ? T_FLOAT : T_INT;
      is_slice_expr(a, n->kids[0], &elemf, NULL);
      return elemf ? T_FLOAT : T_INT;
    }
    case ND_SWITCH:
      /* all arms share a type (sema checks it), but one may not be classifiable
       * on its own — a payload binding, a block arm — so any float arm decides */
      for (int i = 1; i < n->nkids; i++) {
        if (n->kids[i]->kind != ND_ARM) continue;
        int sv = arm_scope_enter(a, n->kids[i]);
        Ty t = expr_type(a, block_value(n->kids[i]->kids[n->kids[i]->nkids - 1]));
        a->nvis = sv;
        if (t == T_FLOAT) return T_FLOAT;
      }
      return T_INT;
    case ND_IF: /* an `if` used as a value: any float branch decides, as above */
      for (int i = 1; i < n->nkids && i < 3; i++) {
        int sv = branch_scope_enter(a, n->kids[i]);
        Ty t = expr_type(a, block_value(n->kids[i]));
        a->nvis = sv;
        if (t == T_FLOAT) return T_FLOAT;
      }
      return T_INT;
    case ND_LOOP: { /* a `loop` used as a value has its break value's class */
      int li = loop_slot_idx(a, n);
      if (li >= 0) return a->lfloat[li] ? T_FLOAT : T_INT;
      Node *bv = ast_loop_break_value(n);
      if (!bv) return T_INT;
      int sv = path_scope_enter(a, ast_loop_body(n), bv);
      Ty t = expr_type(a, bv);
      a->nvis = sv;
      return t;
    }
    case ND_ORELSE: { /* the payload's class: `v orelse 0.25` on an f64? is a float */
      Token e = opt_nty(a, n->kids[0]);
      if (e.len) return nty_is_float(e) ? T_FLOAT : T_INT;
      return expr_type(a, n->kids[1]);
    }
    case ND_TRY:   /* `try f()` has the guarded call's class... */
    case ND_CATCH: /* ...and so does `f() catch v`, else the fallback's */
      if (expr_type(a, n->kids[0]) == T_FLOAT) return T_FLOAT;
      if (n->kind == ND_CATCH && n->kids[n->nkids - 1]->kind != ND_BLOCK)
        return expr_type(a, n->kids[n->nkids - 1]);
      return T_INT;
    default: return T_INT;
  }
}

/* does any arm of a switch expression produce a value `pred` accepts? Every
 * arm has the same type, so one recognisable arm types the whole switch. */
static int switch_arm_any(Asm *a, Node *sw, int (*pred)(Asm *, Node *)) {
  for (int i = 1; i < sw->nkids; i++) {
    if (sw->kids[i]->kind != ND_ARM) continue;
    int sv = arm_scope_enter(a, sw->kids[i]);
    int hit = pred(a, block_value(sw->kids[i]->kids[sw->kids[i]->nkids - 1]));
    a->nvis = sv;
    if (hit) return 1;
  }
  return 0;
}

/* ...and does either branch of an `if` expression? */
static int if_branch_any(Asm *a, Node *n, int (*pred)(Asm *, Node *)) {
  for (int i = 1; i < n->nkids && i < 3; i++) {
    int sv = branch_scope_enter(a, n->kids[i]);
    int hit = pred(a, block_value(n->kids[i]));
    a->nvis = sv;
    if (hit) return 1;
  }
  return 0;
}

/* is an expression string-typed? (literal, string local/param, string field,
 * format(), or a string-returning free function / method) */
static Node *opt_payload_type(Asm *a, Node *n);
static int is_str_expr(Asm *a, Node *n) {
  if (n->kind == ND_STRING) return 1;
  if (n->kind == ND_UNARY || n->kind == ND_CALL || n->kind == ND_INDEX) { /* `*p`, p: *string */
    Node *t = deref_tnode(a, n);
    if (t) return type_is_string(t);
  }
  if (n->kind == ND_ORELSE) { /* a string? payload, else the default's class */
    Node *pt = opt_payload_type(a, n->kids[0]);
    return pt ? type_is_string(pt) : is_str_expr(a, n->kids[1]);
  }
  if (n->kind == ND_SWITCH) return switch_arm_any(a, n, is_str_expr);
  if (n->kind == ND_IF) return if_branch_any(a, n, is_str_expr);
  if (n->kind == ND_LOOP) { /* a `loop` used as a value (§8) */
    int li = loop_slot_idx(a, n);
    if (li >= 0) return a->lstr[li];
    Node *bv = ast_loop_break_value(n);
    if (!bv) return 0;
    int sv = path_scope_enter(a, ast_loop_body(n), bv);
    int r = is_str_expr(a, bv);
    a->nvis = sv;
    return r;
  }
  if (n->kind == ND_IDENT) return local_str(a, n->tok);
  if (n->kind == ND_INDEX) {
    if (n->nkids > 1 && n->kids[1]->kind == ND_RANGE) /* a sub-slice, or a string's */
      return !is_slice_expr(a, n->kids[0], NULL, NULL) && is_str_expr(a, n->kids[0]);
    if (list_elem(a, n->kids[0])) return list_of_strings(a, n->kids[0]);
    int es = 0; is_slice_expr(a, n->kids[0], NULL, &es); return es;
  }
  if (str_method_res(a, n) == SR_STR || is_str_join(a, n) || is_fs_read(a, n) ||
      is_from_bytes(a, n))
    return 1;
  if (n->kind == ND_MEMBER) {
    Token st = expr_struct(a, n->kids[0]);
    StructI *s = st.len ? struct_find(a, st) : NULL;
    if (s) for (int i = 0; i < s->nf; i++)
      if (tok_eq(s->fields[i], n->tok)) return s->fstr[i];
    return 0;
  }
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT) {
    Node *lr;
    if (local_call(a, n, &lr)) return type_is_string(lr);
    if (name_is(n->kids[0]->tok, "format")) return 1;
    if (name_is(n->kids[0]->tok, "typeName") && is_reflect_call(n)) return 1;
    return func_returns_string(a, n->kids[0]->tok);
  }
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_MEMBER) {
    int isf, iss;
    method_ret(a, recv_type(a, n->kids[0]->kids[0]), n->kids[0]->tok, &isf, &iss);
    return iss;
  }
  /* `try f()` / `f() catch v` over a string-returning function is a string */
  if (n->kind == ND_TRY || n->kind == ND_CATCH) {
    if (is_str_expr(a, n->kids[0])) return 1;
    return n->kind == ND_CATCH && n->kids[n->nkids - 1]->kind != ND_BLOCK &&
           is_str_expr(a, n->kids[n->nkids - 1]);
  }
  return 0;
}

/* are a slice/array expression's elements bools (F21)? An element read, a
 * `for` variable over it and a value built from one then print true/false;
 * they printed 1/0. */
static int is_bool_expr(Asm *a, Node *n);
static int slice_elem_bool(Asm *a, Node *n) {
  if (list_elem(a, n)) return type_is_bool(list_elem(a, n));
  if (n->kind == ND_IDENT) {
    int i = local_idx(a, n->tok);
    return i >= 0 && a->lslice[i] && a->lelemb[i];
  }
  if (n->kind == ND_ARRAYLIT) return n->nkids > 0 && is_bool_expr(a, n->kids[0]);
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind == ND_RANGE)
    return slice_elem_bool(a, n->kids[0]);
  if (n->kind == ND_MEMBER) {
    Node *ft = member_field_type(a, n);
    return type_is_slice(ft) && type_is_bool(slice_elem_type(ft));
  }
  if (n->kind == ND_CALL) {
    Node *rt = n->kids[0]->kind == ND_IDENT ? func_ret_type(a, n) : method_ret_type(a, n);
    return type_is_slice(rt) && type_is_bool(slice_elem_type(rt));
  }
  return 0;
}
/* the sized numeric type of a slice/array expression's elements, or len 0 */
static Token num_ty(Asm *a, Node *n);
static Token slice_elem_nty(Asm *a, Node *n) {
  if (list_elem(a, n)) return type_nty(list_elem(a, n));
  if (n->kind == ND_IDENT) {
    int i = local_idx(a, n->tok);
    return (i >= 0 && a->lslice[i]) ? a->lelemn[i] : (Token){0};
  }
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind == ND_RANGE)
    return slice_elem_nty(a, n->kids[0]);
  if (n->kind == ND_ARRAYLIT) /* the first element with a sized type (F49) */
    for (int i = 0; i < n->nkids; i++) {
      Token t = num_ty(a, n->kids[i]);
      if (t.len) return t;
    }
  Node *t = n->kind == ND_MEMBER ? member_field_type(a, n)
          : n->kind != ND_CALL ? NULL
          : n->kids[0]->kind == ND_IDENT ? func_ret_type(a, n) : method_ret_type(a, n);
  return type_is_slice(t) ? type_nty(slice_elem_type(t)) : (Token){0};
}
static Token func_ret_nty(Asm *a, Token name) {
  for (int i = 0; i < a->nfn; i++)
    if (tok_eq(a->fnames[i], name)) return a->fret_nty[i];
  return (Token){0};
}
static Token method_ret_nty(Asm *a, Token st, Token m) {
  StructI *s = methods_find(a, st);
  if (!s) return (Token){0};
  for (int i = 0; i < s->nm; i++)
    if (tok_eq(s->methods[i], m)) return s->mret_nty[i];
  return (Token){0};
}
static int call_argc(Node *n) {
  int c = 0;
  for (int i = 1; i < n->nkids; i++)
    if (n->kids[i]->kind == ND_ARG) c++;
  return c;
}
/* the value of the `i`th ND_ARG of a call, or NULL */
static Node *call_arg_n(Node *n, int i) {
  int k = 0;
  for (int j = 1; j < n->nkids; j++)
    if (n->kids[j]->kind == ND_ARG && k++ == i)
      return n->kids[j]->kids[n->kids[j]->nkids - 1];
  return NULL;
}
static Node *block_value(Node *n); /* fwd */

/* The sized numeric type an expression evaluates to, or len 0 when it is
 * untyped (an integer literal, `.len`, an enum value …), which keeps the
 * historical signed 64-bit behaviour. Mirrors num_ty() in the C backend so the
 * two agree on which operand type an operator computes in. */
/* the payload's numeric type of an optional-valued expression — the forms
 * gen_optional lowers: an optional local, a call of a function returning `T?` */
static StructI *method_opt_ret(Asm *a, Node *call, int *mi); /* fwd */
static int is_str_expr(Asm *a, Node *n);
static int is_opt_expr(Asm *a, Node *n);
/* `f() catch null` (§10): an optional, present with the call's value and
 * absent when it threw — natively for a result of one integer or bool word
 * (`raw.toInt() catch null`, lib/ini.opo), whose value comes back in x1 */
static int is_catch_null(Asm *a, Node *n) {
  if (!n || n->kind != ND_CATCH || n->kids[n->nkids - 1]->kind != ND_NULLLIT) return 0;
  Node *c = n->kids[0];
  return c->kind == ND_CALL && expr_type(a, c) == T_INT && !is_str_expr(a, c) &&
         !is_slice_expr(a, c, NULL, NULL) && !expr_struct(a, c).len && !list_elem(a, c) &&
         !is_map_expr(a, c) && !is_opt_expr(a, c);
}
static StructI *optmember_struct(Asm *a, Node *n, int *fi);
static Token opt_nty(Asm *a, Node *n) {
  if (is_catch_null(a, n)) return num_ty(a, n->kids[0]);
  int ofi;
  StructI *oms = optmember_struct(a, n, &ofi);
  if (oms) return type_nty(oms->ftype[ofi]);
  if (n->kind == ND_IDENT) {
    int i = local_idx(a, n->tok);
    return (i >= 0 && a->lopt[i]) ? a->loptn[i] : (Token){0};
  }
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT && local_idx(a, n->kids[0]->tok) < 0)
    for (int i = 0; i < a->nfn; i++)
      if (tok_eq(a->fnames[i], n->kids[0]->tok)) return a->fret_optn[i];
  if (str_method_res(a, n) == SR_OPT) return tok_lit("i64"); /* s.indexOf(p) */
  int mi;
  StructI *s = method_opt_ret(a, n, &mi);
  if (s) return s->mret_optn[mi];
  return (Token){0};
}
/* ...and its payload's type node, for the classes opt_nty does not name: a
 * string or bool payload (NULL when unknown) */
static Node *func_ret_type(Asm *a, Node *call);
static int is_map_get(Asm *a, Node *n);
static int is_args_get(Asm *a, Node *call);
static Node *opt_payload_type(Asm *a, Node *n) {
  int ofi;
  StructI *oms = optmember_struct(a, n, &ofi);
  if (oms) return oms->ftype[ofi];
  if (is_catch_null(a, n)) {
    Node *c = n->kids[0];
    return c->kids[0]->kind == ND_IDENT ? func_ret_type(a, c) : method_ret_type(a, c);
  }
  if (is_map_get(a, n) || is_args_get(a, n)) { /* a Map<string, string>'s value, an argument */
    static Node str_t;
    str_t.kind = ND_TYPE_NAME;
    str_t.tok = tok_lit("string");
    return &str_t;
  }
  if (n->kind == ND_IDENT) {
    int i = local_idx(a, n->tok);
    return (i >= 0 && a->lopt[i]) ? a->loptt[i] : NULL;
  }
  Node *rt = func_ret_type(a, n);
  if (rt) return (type_is_optional(rt) && rt->nkids) ? rt->kids[0] : NULL;
  int mi;
  StructI *s = method_opt_ret(a, n, &mi);
  return s ? s->mret_optt[mi] : NULL;
}
static Token num_ty(Asm *a, Node *n) {
  if (!n) return (Token){0};
  if (n->kind == ND_UNARY || n->kind == ND_CALL || n->kind == ND_INDEX) { /* `*p`: its width */
    Node *t = n->kind == ND_CALL ? bitcast_type(n) : NULL;
    if (!t) t = deref_tnode(a, n);
    if (t) return type_nty(t);
  }
  switch (n->kind) {
    case ND_IDENT: {
      int i = local_idx(a, n->tok);
      return i >= 0 ? a->lnty[i] : (Token){0};
    }
    case ND_BINARY:
      switch (n->tok.kind) {
        case TOK_SHL: case TOK_SHR: /* a shift has the type of what is shifted */
          return num_ty(a, n->kids[0]);
        case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH:
        case TOK_PERCENT: case TOK_PLUSPCT: case TOK_MINUSPCT: case TOK_STARPCT:
        case TOK_AMP: case TOK_PIPE: case TOK_CARET: {
          Token t = num_ty(a, n->kids[0]);
          return t.len ? t : num_ty(a, n->kids[1]);
        }
        default: return (Token){0};
      }
    case ND_UNARY:
      if (n->tok.kind == TOK_MINUS || n->tok.kind == TOK_TILDE)
        return num_ty(a, n->kids[0]);
      return (Token){0};
    case ND_CALL: {
      Node *callee = n->kids[0];
      if (callee->kind == ND_IDENT) {
        /* an explicit conversion T(x) has type T */
        if (call_argc(n) == 1 && numk(callee->tok)) return nty_of_name(callee->tok);
        /* and so does `wrapTruncate(T, x)` (§6) */
        if (name_is(callee->tok, "wrapTruncate") && call_argc(n) == 2) {
          Node *t = call_arg_n(n, 0);
          if (t && t->kind == ND_IDENT && numk(t->tok)) return nty_of_name(t->tok);
        }
        Node *lr;
        if (local_call(a, n, &lr)) return type_nty(lr);
        return func_ret_nty(a, callee->tok);
      }
      if (callee->kind == ND_MEMBER)
        return method_ret_nty(a, recv_type(a, callee->kids[0]), callee->tok);
      return (Token){0};
    }
    case ND_MEMBER: { /* a struct field's declared type */
      Token st = expr_struct(a, n->kids[0]);
      StructI *s = st.len ? struct_find(a, st) : NULL;
      int fi = s ? field_index(s, n->tok) : -1;
      return fi >= 0 ? type_nty(s->ftype[fi]) : (Token){0};
    }
    case ND_INDEX:
      if (n->nkids > 1 && n->kids[1]->kind == ND_RANGE) return (Token){0};
      if (is_str_expr(a, n->kids[0])) return (Token){0};
      return slice_elem_nty(a, n->kids[0]);
    case ND_IF: /* the first branch with a sized type decides, as for a switch */
      for (int i = 1; i < n->nkids && i < 3; i++) {
        int sv = branch_scope_enter(a, n->kids[i]);
        Token t = num_ty(a, block_value(n->kids[i]));
        a->nvis = sv;
        if (t.len) return t;
      }
      return (Token){0};
    case ND_SWITCH: /* an untyped literal arm (`0 => 0`) says nothing: the
                       first arm with a sized type decides */
      for (int i = 1; i < n->nkids; i++)
        if (n->kids[i]->kind == ND_ARM) {
          int sv = arm_scope_enter(a, n->kids[i]);
          Token t = num_ty(a, block_value(n->kids[i]->kids[n->kids[i]->nkids - 1]));
          a->nvis = sv;
          if (t.len) return t;
        }
      return (Token){0};
    case ND_TRY: case ND_CATCH: /* `f() catch v` has the call's success type */
      return n->kids[0]->kind == ND_CALL ? num_ty(a, n->kids[0]) : (Token){0};
    case ND_LOOP: { /* a `loop` value has its `break` value's sized type */
      int li = loop_slot_idx(a, n);
      return li >= 0 ? a->lnty[li] : (Token){0};
    }
    case ND_ORELSE: {
      /* the optional's payload type first, as in the C backend: `o orelse 0`
       * on a `u64?` is a u64, whatever the untyped default says */
      Token e = opt_nty(a, n->kids[0]);
      return e.len ? e : num_ty(a, n->kids[1]);
    }
    default:
      return (Token){0};
  }
}
/* the integer NumK of an expression's type, or NULL when untyped / float */
static const NumK *num_of(Asm *a, Node *n) { return int_k(num_ty(a, n)); }

/* is this an f32 (single-precision) type? */
static int is_f32(Token nty) {
  const NumK *k = numk(nty);
  return k && k->is_float && k->bits == 32;
}
/* The precision a float-classed expression computes in: 32 for an f32, 64 for
 * anything else — an untyped float literal is a double. One that meets an f32
 * never reaches here as a bare literal: sema writes it back as `f32(c)` (§6),
 * so `f * 0.1` is single-precision. An int-classed expression returns 0: it
 * converts to whatever the other operand is and does not force double. */
static int float_bits(Asm *a, Node *n) {
  if (expr_type(a, n) != T_FLOAT) return 0;
  return is_f32(num_ty(a, n)) ? 32 : 64;
}
/* does `l op r` produce a single-precision result? C's rule: float op float (or
 * float op int) is a float, and anything mixed with a double is a double. */
static int binop_f32(Asm *a, Node *l, Node *r) {
  int lw = float_bits(a, l), rw = float_bits(a, r);
  return (lw == 32 || rw == 32) && lw != 64 && rw != 64;
}

/* §6: a float literal that meets an f32 operand is an f32. Sema writes one
 * back as `f32(c)`, but not in a generic body, which it checks per binding on
 * a copy: in an f32 instance (`a == 0.1`, `a * 0.1`, `a += 0.1` with `a: T`,
 * T = f32) the literal arrives bare, a double. It becomes that conversion
 * here, to its f32 value exactly — see codegen.c's f32_literal_meets. */
static void f32_literal_meets(Asm *a, Node *lit, Node *other) {
  Node *f = lit;
  if (f && f->kind == ND_UNARY && f->tok.kind == TOK_MINUS && f->nkids == 1) f = f->kids[0];
  if (!f || f->kind != ND_FLOAT || !other || !is_f32(num_ty(a, other))) return;
  char buf[48];
  num_float_text(num_lit_f32(f->tok.start, f->tok.len), buf, sizeof buf);
  ast_f32_literal(lit, strdup(buf));
}
static int f32_meet_op(TokenKind k) {
  switch (k) {
    case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH:
    case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: case TOK_EQEQ: case TOK_BANGEQ:
    case TOK_PLUSEQ: case TOK_MINUSEQ: case TOK_STAREQ: case TOK_SLASHEQ:
      return 1;
    default: return 0;
  }
}

static void push_x0(Asm *a) { bput(&a->text, "\tstr\tx0, [sp, #-16]!\n"); }
static void push_d0(Asm *a) { bput(&a->text, "\tstr\td0, [sp, #-16]!\n"); }

/* parse a float-literal token (underscores allowed, any length) to a double */
static double float_value(Token t) { return num_lit_f64(t.start, t.len); }

/* load a double constant into d0 (via its bit pattern in a scratch x-reg) */
static void load_float_lit(Asm *a, double dv) {
  unsigned long long bits;
  memcpy(&bits, &dv, 8);
  mov_imm(a, "x9", (long long)bits);
  bput(&a->text, "\tfmov\td0, x9\n");
}

/* generate `n`, then coerce its natural class to `want` (int<->float) */
static void gen_as(Asm *a, Node *n, Ty want) {
  Ty have = expr_type(a, n);
  gen_expr(a, n);
  if (have == want) return;
  if (want == T_FLOAT) bput(&a->text, "\tscvtf\td0, x0\n");  /* int -> double */
  else bput(&a->text, "\tfcvtzs\tx0, d0\n");                 /* double -> int */
}

/* the frame slots a struct literal used as a value is built in */
static Token slit_name(void) { return tok_lit("slit#"); }
static void gen_struct_build(Asm *a, StructI *s, Node *lit);
static void gen_slice(Asm *a, Node *n);
static void emit_index_check(Asm *a, const char *ireg, const char *lreg, Token at);
static void gen_struct_try(Asm *a, Node *n);
/* Put the address of a struct value in x0: a local or `self` (inline, or the
 * pointer its slot holds), a field of struct type (its base's address plus
 * the field's offset), or a struct literal, built in frame slots of its own
 * (the strings it held from the last time it ran released first). */
static void list_elem_addr(Asm *a, Node *n);
/* an `orelse` default that leaves instead of giving a value (`throw`,
 * `unreachable`): it runs as a statement where the optional is absent, as C's
 * does */
static void gen_optional(Asm *a, Node *n);
static int orelse_diverts(Node *def) {
  return def->kind == ND_THROW || def->kind == ND_UNREACHABLE || def->kind == ND_RETURN;
}
static void gen_stmt(Asm *a, Node *n);
static void gen_divert(Asm *a, Node *def) {
  if (def->kind == ND_UNREACHABLE) gen_expr(a, def); /* its trap */
  else gen_stmt(a, def);
}
static void load_struct_addr(Asm *a, Node *n) {
  if (n->kind == ND_ORELSE && opt_struct(a, n->kids[0])) {
    /* `f() orelse S{…}`: the payload's address when it is there, else the
     * default's (a literal built in slots of its own); the user copies it */
    StructI *os = opt_struct(a, n->kids[0]);
    Node *def = n->kids[1];
    int dl = a->label++, end = a->label++;
    if (!orelse_diverts(def) && struct_find(a, expr_struct(a, def)) != os) {
      unsupported(a, def->tok, "this `orelse` value for a struct");
      return;
    }
    gen_optional(a, n->kids[0]); /* x0 = has, x1 = &S */
    bfmt(&a->text, "\tcbz\tx0, Lor%d\n\tmov\tx0, x1\n\tb\tLor%d\nLor%d:\n", dl, end, dl);
    if (orelse_diverts(def)) gen_divert(a, def);
    else load_struct_addr(a, def);
    bfmt(&a->text, "Lor%d:\n", end);
    return;
  }
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind != ND_RANGE &&
      list_elem(a, n->kids[0]) && expr_struct(a, n).len) { /* in a List<S>'s storage */
    list_elem_addr(a, n);
    return;
  }
  if (n->kind == ND_SELF || n->kind == ND_IDENT) {
    int i = n->kind == ND_SELF ? local_idx(a, tok_lit("self")) : local_idx(a, n->tok);
    if (i < 0 && ptr_struct_of(a, n).len) { gen_expr(a, n); return; } /* a pointer constant */
    if (i < 0) { unsupported(a, n->tok, "address of this value"); return; }
    if (a->lptr[i]) bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", a->offs[i]); /* slot holds a pointer */
    else emit_local_addr(a, i, "x0");                                    /* struct is inline */
    return;
  }
  if (ptr_struct_of(a, n).len) { /* through a pointer: its value is the address */
    if (n->kind == ND_UNARY && n->tok.kind == TOK_STAR) gen_expr(a, n->kids[0]); /* (*p).x */
    else gen_expr(a, n);
    return;
  }
  if (n->kind == ND_MEMBER) {
    StructI *bs = struct_find(a, expr_struct(a, n->kids[0]));
    int fi = bs ? field_index(bs, n->tok) : -1;
    if (fi >= 0 && type_struct(a, bs->ftype[fi])) {
      load_struct_addr(a, n->kids[0]);
      emit_add_off(a, "x0", field_byte_off(a, bs, fi));
      return;
    }
  }
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind != ND_RANGE &&
      slice_elem_struct(a, n->kids[0])) { /* an element: ptr + i * its words, checked */
    long ew = struct_words(a, slice_elem_struct(a, n->kids[0]));
    gen_slice(a, n->kids[0]);
    bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n");
    gen_expr(a, n->kids[1]);
    bput(&a->text, "\tmov\tx2, x0\n\tldp\tx0, x1, [sp], #16\n");
    emit_index_check(a, "x2", "x1", n->tok);
    mov_imm(a, "x9", ew * 8);
    bput(&a->text, "\tmul\tx2, x2, x9\n\tadd\tx0, x0, x2\n");
    return;
  }
  if ((n->kind == ND_TRY || n->kind == ND_CATCH) && call_ret_struct(a, n->kids[0]) &&
      n->kids[0]->kids[0]->kind == ND_IDENT && decl_find(a, n->kids[0], sret_name()) >= 0) {
    gen_struct_try(a, n); /* a throwing call's struct: x0 = its address, or the error goes */
    return;
  }
  if (n->kind == ND_CALL && call_ret_struct(a, n) && decl_find(a, n, sret_name()) >= 0) {
    if (n->kids[0]->kind == ND_IDENT) gen_call_func(a, n);
    else gen_method_call(a, n);
    bfmt(&a->text, "\tadd\tx0, x29, #%d\n", a->offs[decl_find(a, n, sret_name())]);
    return;
  }
  if (n->kind == ND_STRUCTLIT) {
    StructI *s = struct_find(a, value_struct(a, n));
    int li = decl_find(a, n, slit_name());
    if (s && li >= 0) {
      if (a->lown[li]) {
        bfmt(&a->text, "\tadd\tx0, x29, #%d\n", a->offs[li]);
        emit_struct_release(a, s);
      }
      bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tstr\tx0, [sp, #-16]!\n", a->offs[li]);
      gen_struct_build(a, s, n);
      bput(&a->text, "\tldr\tx0, [sp], #16\n");
      return;
    }
  }
  unsupported(a, n->tok, "address of this value");
}

static void gen_borrow(Asm *a, Node *n);
static void nstr_arg(Asm *a, Node *v);

/* abort with `msg` (a newline is appended). Hosted: report on stderr, then
 * abort. Freestanding: report over the UART, then halt. Clobbers x0-x2, which
 * is safe because control never comes back. */
static void emit_trap_msg(Asm *a, const char *msg) {
  int len = (int)strlen(msg);
  int id = a->nstr++;
  bput(&a->cstr, "Lstr");
  { char b[16]; snprintf(b, sizeof(b), "%d", id); bput(&a->cstr, b); }
  bput(&a->cstr, ":\n\t.asciz \"");
  for (const char *p = msg; *p; p++) { /* the path can hold a quote or a backslash */
    char s[2] = {*p, 0};
    if (*p == '"' || *p == '\\') bput(&a->cstr, "\\");
    bput(&a->cstr, s);
  }
  bput(&a->cstr, "\\n\"\n");
  bfmt(&a->text, "\tadrp\tx%d, Lstr%d@PAGE\n\tadd\tx%d, x%d, Lstr%d@PAGEOFF\n",
       g_freestanding ? 0 : 1, id, g_freestanding ? 0 : 1, g_freestanding ? 0 : 1, id);
  if (g_freestanding) {
    bput(&a->text, "\tbl\t_opo_uart_puts\n\tb\tLopo_halt\n");
  } else {
    bput(&a->text, "\tmov\tx0, #2\n");
    mov_imm(a, "x2", len + 1); /* the message and its newline */
    bput(&a->text, "\tbl\t_write\n\tbl\t_abort\n");
  }
}
/* "<file>:<line>:<col>" — the opossum source location a trap reports */
static void trap_loc(Asm *a, Token at, char *out, size_t n) {
  const char *f = diag_file_of(at.start); /* an imported module names its own file */
  snprintf(out, n, "%s:%d:%d", f ? f : (a->d && a->d->path) ? a->d->path : "<input>",
           at.line, at.col);
}
/* the trap a switch expression runs when no arm matched. Sema rejects a
 * switch expression that can fall through, so this is defence in depth: never
 * fall into the last arm. */
static void emit_switch_trap(Asm *a, Node *sw) {
  char loc[512];
  trap_loc(a, sw->tok, loc, sizeof(loc));
  char *msg = afmt("opossum: no switch arm matched at %s", loc);
  emit_trap_msg(a, msg);
  free(msg);
}

/* a `=>` arm body in value position: a block runs its statements, then
 * yields its last expression. Taking only the last expression skipped the
 * statements before it, so a local they declare was read uninitialized. */
static void gen_stmt(Asm *a, Node *n);
static void nstr_own(Asm *a, Node *e);
static void emit_defers(Asm *a, int on_error);
static void gen_arm_value(Asm *a, Node *body) {
  int sown = a->arm_sown; /* a string value's arm hands over a reference */
  a->arm_sown = 0;
  int sv = a->nvis; /* a block arm is a scope */
  if (body->kind == ND_BLOCK)
    for (int i = 0; i + 1 < body->nkids; i++) gen_stmt(a, body->kids[i]);
  if (sown) nstr_own(a, block_value(body)); else gen_expr(a, block_value(body));
  a->nvis = sv;
  a->arm_sown = sown;
}

/* an `if` branch in value position: a block runs its statements, in order,
 * then yields its last expression, in the class the whole `if` has */
static void gen_branch_value(Asm *a, Node *body, Ty want) {
  int sown = a->arm_sown; /* a string value's branch hands over a reference */
  a->arm_sown = 0;
  int sv = a->nvis; /* a block branch is a scope */
  if (body->kind == ND_BLOCK)
    for (int i = 0; i + 1 < body->nkids; i++) gen_stmt(a, body->kids[i]);
  if (sown) nstr_own(a, block_value(body)); else gen_as(a, block_value(body), want);
  a->nvis = sv;
  a->arm_sown = sown;
}
/* An `if` value travels in one register, like a `loop` value: a branch that
 * yields a struct, slice, optional or tagged value is refused, not truncated. */
static int if_value_scalar(Asm *a, Node *n) {
  for (int i = 1; i < n->nkids && i < 3; i++) {
    int sv = branch_scope_enter(a, n->kids[i]);
    Node *v = block_value(n->kids[i]);
    int vidx;
    int ok = loop_value_scalar(a, v) && !tagged_ctor(a, v, &vidx);
    a->nvis = sv;
    if (!ok) return 0;
  }
  return 1;
}

/* The subject of a switch is evaluated once, into a hidden slot of its own,
 * before any arm is tested: each pattern used to evaluate it again, so
 * `switch next() { 5 => … 6 => … }` called next() once per arm (a range
 * pattern twice) and each test saw another value. */
static Token sw_subj_name(void) { return tok_lit("switch#"); }
/* the subject's class: a float compares with fcmp, a string by contents, an
 * unsigned integer's range with the unsigned conditions */
enum { SWS_INT, SWS_UINT, SWS_FLOAT, SWS_STR };
static int sw_subj_class(Asm *a, Node *subj) {
  if (is_str_expr(a, subj)) return SWS_STR;
  if (expr_type(a, subj) == T_FLOAT) return SWS_FLOAT;
  const NumK *k = num_of(a, subj);
  return (k && !k->is_signed) ? SWS_UINT : SWS_INT;
}
/* evaluate the subject into its slot; returns the slot's offset */
static int sw_subj_store(Asm *a, Node *sw, int cls) {
  int off = loff(a, decl_find(a, sw, sw_subj_name()));
  if (cls == SWS_FLOAT) {
    gen_as(a, sw->kids[0], T_FLOAT);
    bfmt(&a->text, "\tstr\td0, [x29, #%d]\n", off);
  } else {
    gen_borrow(a, sw->kids[0]); /* a fresh string waits in its own slot */
    bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off);
  }
  return off;
}
/* compare the subject in its slot with `val`: the flags hold subject vs val
 * (for a string, strcmp's result vs 0) */
static const char *str_cmp_fn(Asm *a);
static void sw_subj_cmp(Asm *a, int off, int cls, Node *val) {
  if (cls == SWS_FLOAT) {
    gen_as(a, val, T_FLOAT);
    bfmt(&a->text, "\tfmov\td1, d0\n\tldr\td0, [x29, #%d]\n\tfcmp\td0, d1\n", off);
    return;
  }
  gen_borrow(a, val);
  bfmt(&a->text, "\tmov\tx1, x0\n\tldr\tx0, [x29, #%d]\n", off);
  if (cls == SWS_STR) {
    /* a string pattern matches by contents, as `==` does (F46): comparing
     * the addresses missed every subject that was not that very literal.
     * strcmp's int result goes up to bit 63 first (see `==`). */
    bfmt(&a->text, "\tbl\t%s\n\tmov\tx1, #32\n\tlsl\tx0, x0, x1\n\tcmp\tx0, #0\n", str_cmp_fn(a));
  } else {
    bput(&a->text, "\tcmp\tx0, x1\n");
  }
}
/* branch to Lsw<hit> when one of the arm's patterns matches the subject */
static void sw_arm_tests(Asm *a, Node *arm, int off, int cls, int hit) {
  int npat = arm->nkids - 1;
  for (int p = 0; p < npat; p++) {
    Node *pat = arm->kids[p];
    if (pat->kind == ND_RANGE) {
      int skip = a->label++;
      int u = cls == SWS_UINT;
      sw_subj_cmp(a, off, cls, pat->kids[0]);
      bfmt(&a->text, "\tb.%s\tLsw%d\n", u ? "lo" : "lt", skip);
      sw_subj_cmp(a, off, cls, pat->kids[1]);
      if (pat->tok.kind == TOK_RANGE_CLOSED) bfmt(&a->text, "\tb.%s\tLsw%d\n", u ? "hi" : "gt", skip);
      else bfmt(&a->text, "\tb.%s\tLsw%d\n", u ? "hs" : "ge", skip);
      bfmt(&a->text, "\tb\tLsw%d\n", hit);
      bfmt(&a->text, "Lsw%d:\n", skip);
    } else {
      sw_subj_cmp(a, off, cls, pat);
      bfmt(&a->text, "\tb.eq\tLsw%d\n", hit);
    }
  }
}
/* an arm body in statement position: its value, if any, is not kept */
static void gen_arm_stmt(Asm *a, Node *body) {
  int sv = a->nvis;
  if (body->kind == ND_BLOCK || body->kind == ND_BREAK || body->kind == ND_CONTINUE)
    gen_block(a, body);
  else
    gen_borrow(a, body);
  a->nvis = sv;
}

/* a `switch` used as an expression (result in x0/d0), or as a statement
 * (`stmt`: each arm's body runs and leaves nothing) */
static void gen_switch_k(Asm *a, Node *sw, int stmt) {
  Node *arms[64], *elsearm = NULL;
  int na = 0;
  for (int i = 1; i < sw->nkids; i++) {
    Node *arm = sw->kids[i];
    if (arm->kind != ND_ARM) continue;
    if (arm->flags & F_ELSE) elsearm = arm;
    else if (na < 64) arms[na++] = arm;
  }
  for (int i = 0; i < na; i++) /* `0.1 =>` over an f32 in a generic body */
    for (int p = 0; p + 1 < arms[i]->nkids; p++) {
      Node *pat = arms[i]->kids[p];
      if (pat->kind == ND_RANGE)
        for (int k = 0; k < pat->nkids; k++) f32_literal_meets(a, pat->kids[k], sw->kids[0]);
      else
        f32_literal_meets(a, pat, sw->kids[0]);
    }
  /* without an `else` every arm is tested; a subject no arm names traps in a
   * switch expression and does nothing in a switch statement */
  Node *fallback = elsearm ? elsearm->kids[elsearm->nkids - 1] : NULL;
  if (!na && !fallback) { unsupported(a, sw->tok, "empty switch"); return; }

  int cls = sw_subj_class(a, sw->kids[0]);
  int off = sw_subj_store(a, sw, cls);
  int end = a->label++;
  for (int k = 0; k < na; k++) {
    Node *arm = arms[k];
    int hit = a->label++, next = a->label++;
    sw_arm_tests(a, arm, off, cls, hit);
    bfmt(&a->text, "\tb\tLsw%d\n", next);
    bfmt(&a->text, "Lsw%d:\n", hit);
    if (stmt) gen_arm_stmt(a, arm->kids[arm->nkids - 1]);
    else gen_arm_value(a, arm->kids[arm->nkids - 1]);
    bfmt(&a->text, "\tb\tLsw%d\n", end);
    bfmt(&a->text, "Lsw%d:\n", next);
  }
  if (fallback) {
    if (stmt) gen_arm_stmt(a, fallback); else gen_arm_value(a, fallback);
  } else if (!stmt) {
    emit_switch_trap(a, sw);
  }
  bfmt(&a->text, "Lsw%d:\n", end);
}
static void gen_switch_expr(Asm *a, Node *sw) { gen_switch_k(a, sw, 0); }

/* load the address of string literal `id` into x0 */
static void load_str_addr(Asm *a, int id) {
  bfmt(&a->text, "\tadrp\tx0, Lstr%d@PAGE\n", id);
  bfmt(&a->text, "\tadd\tx0, x0, Lstr%d@PAGEOFF\n", id);
}

/* printf(fmt, val): fmt address in x0, the (single) variadic value on the
 * stack — Apple's arm64 ABI passes variadic args on the stack. */
static void call_printf(Asm *a, int fmt_id, int isfloat) {
  if (isfloat) {
    bput(&a->text, "\tsub\tsp, sp, #16\n\tstr\td0, [sp]\n"); /* variadic double on stack */
  } else {
    bput(&a->text, "\tmov\tx8, x0\n");         /* save value before x0 is reused */
    bput(&a->text, "\tsub\tsp, sp, #16\n\tstr\tx8, [sp]\n");
  }
  bfmt(&a->text, "\tadrp\tx0, Lfmt%d@PAGE\n", fmt_id);
  bfmt(&a->text, "\tadd\tx0, x0, Lfmt%d@PAGEOFF\n", fmt_id);
  bput(&a->text, "\tbl\t_printf\n");
  bput(&a->text, "\tadd\tsp, sp, #16\n");
}

/* the same to stderr: dprintf(2, fmt, x0), unbuffered as C's stderr is */
static void call_dprintf_err(Asm *a, int fmt_id) {
  bput(&a->text, "\tmov\tx8, x0\n");
  bput(&a->text, "\tsub\tsp, sp, #16\n\tstr\tx8, [sp]\n"); /* the variadic value */
  bput(&a->text, "\tmov\tx0, #2\n");
  bfmt(&a->text, "\tadrp\tx1, Lfmt%d@PAGE\n", fmt_id);
  bfmt(&a->text, "\tadd\tx1, x1, Lfmt%d@PAGEOFF\n", fmt_id);
  bput(&a->text, "\tbl\t_dprintf\n");
  bput(&a->text, "\tadd\tsp, sp, #16\n");
}

/* what string `==`, ordering and a string switch call: _opo_str_cmp, which
 * compares every byte of each (a 0 byte inside one included: strcmp stopped
 * there, so "a\0b" == "a\0c" was true), or on bare metal, where no string
 * holds one, our own strcmp. Either answers <0, 0 or >0 in w0/x0. */
static const char *str_cmp_fn(Asm *a) {
  a->used_strcmp = 1;
  if (g_freestanding) return "_strcmp";
  a->used_strrt = 1;
  return "_opo_str_cmp";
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
/* the same comparisons on an unsigned type: lo/ls/hi/hs, not lt/le/gt/ge */
static const char *cmp_cond_u(TokenKind k) {
  switch (k) {
    case TOK_LT: return "lo";
    case TOK_LE: return "ls";
    case TOK_GT: return "hi";
    case TOK_GE: return "hs";
    case TOK_EQEQ: return "eq";
    case TOK_BANGEQ: return "ne";
    default: return NULL;
  }
}

/* bring x<r> back into `k`'s width: sign-extend a signed type, mask an
 * unsigned one. A no-op for 64-bit types, floats and untyped values. */
static void emit_narrow_reg(Asm *a, const NumK *k, int r) {
  if (!k || k->is_float || k->bits >= 64) return;
  if (k->is_signed)
    bfmt(&a->text, "\t%s\tx%d, w%d\n",
         k->bits == 8 ? "sxtb" : k->bits == 16 ? "sxth" : "sxtw", r, r);
  else
    bfmt(&a->text, "\tand\tx%d, x%d, #0x%llx\n", r, r,
         k->bits == 8 ? 0xffULL : k->bits == 16 ? 0xffffULL : 0xffffffffULL);
}
static void emit_narrow(Asm *a, Token nty) { emit_narrow_reg(a, int_k(nty), 0); }

/* Round d<r> through single precision. The backend computes floats in
 * d-registers, so an f32 is held as the double a C `float` promotes to: every
 * f32 result and every store into an f32 location rounds. That is what makes
 * an f32 1e20 squared inf rather than 1e40 (and `let a: f32 = 0.1; a == 0.1`
 * true, the constant having met an f32: sema wrote it `f32(0.1)`, §6).
 * Rounding a double result to single is equivalent to computing in single for
 * + - * / (53 bits ≥ 2×24 + 2), so no operation loses or gains precision
 * against C's `float`. */
static void emit_round_f32_reg(Asm *a, int r) {
  bfmt(&a->text, "\tfcvt\ts%d, d%d\n\tfcvt\td%d, s%d\n", r, r, r, r);
}
static void emit_round_f32(Asm *a, Token nty) {
  if (is_f32(nty)) emit_round_f32_reg(a, 0);
}

/* trap unless the flags satisfy `cond`; control continues only when they do */
static void emit_trap_unless(Asm *a, const char *cond, const char *msg) {
  int ok = a->label++;
  bfmt(&a->text, "\tb.%s\tL%d\n", cond, ok);
  emit_trap_msg(a, msg);
  bfmt(&a->text, "L%d:\n", ok);
}

/* F20: bounds checks, with the C backend's text and exit (opo_idx_chk,
 * opo_slice_chk):
 *   opossum: index 5 out of bounds for length 3 at f.opo:4:12
 *   opossum: slice [1..99] out of bounds for length 3 at f.opo:4:12
 * At the access a check is one compare and a branch that is not taken. The
 * branch goes to a stub after the function's `ret` (a->cold), which puts the
 * values and the `.opo` location in registers and jumps to a shared reporter
 * (k_bounds_rt_*). A negative index or bound is a huge unsigned one, so
 * unsigned compares cover both ends. */
static int cstr_loc(Asm *a, Token at) {
  char loc[512];
  trap_loc(a, at, loc, sizeof(loc));
  int id = a->nstr++;
  bfmt(&a->cstr, "Lstr%d:\n\t.asciz \"", id);
  for (const char *p = loc; *p; p++) { /* the path can hold a quote or a backslash */
    char c[2] = {*p, 0};
    if (*p == '"' || *p == '\\') bput(&a->cstr, "\\");
    bput(&a->cstr, c);
  }
  bput(&a->cstr, "\"\n");
  return id;
}
/* trap unless 0 <= ireg < lreg (signed values) */
static void emit_index_check(Asm *a, const char *ireg, const char *lreg, Token at) {
  int k = a->label++, id = cstr_loc(a, at);
  a->used_bounds = 1;
  bfmt(&a->text, "\tcmp\t%s, %s\n\tb.hs\tLbnd%d\n", ireg, lreg, k);
  bfmt(&a->cold, "Lbnd%d:\n\tmov\tx9, %s\n\tmov\tx1, %s\n\tmov\tx0, x9\n", k, ireg, lreg);
  bfmt(&a->cold, "\tadrp\tx2, Lstr%d@PAGE\n\tadd\tx2, x2, Lstr%d@PAGEOFF\n\tb\tLopo_trap_index\n",
       id, id);
}
/* trap unless 0 <= lo <= hi <= len: hi <= len and lo <= hi, both unsigned */
static void emit_slice_check(Asm *a, const char *lo, const char *hi, const char *len, Token at) {
  int k = a->label++, id = cstr_loc(a, at);
  a->used_bounds = 1;
  bfmt(&a->text, "\tcmp\t%s, %s\n\tb.hi\tLbnd%d\n", hi, len, k);
  bfmt(&a->text, "\tcmp\t%s, %s\n\tb.hi\tLbnd%d\n", lo, hi, k);
  bfmt(&a->cold, "Lbnd%d:\n\tmov\tx9, %s\n\tmov\tx10, %s\n\tmov\tx2, %s\n", k, lo, hi, len);
  bfmt(&a->cold, "\tmov\tx0, x9\n\tmov\tx1, x10\n"
                 "\tadrp\tx3, Lstr%d@PAGE\n\tadd\tx3, x3, Lstr%d@PAGEOFF\n\tb\tLopo_trap_slice\n",
       id, id);
}

/* Can no value of the source integer type fail to convert? Mirrors
 * codegen.c's conv_lossless, so both backends make the same conversions free. */
static int conv_lossless(int sbits, int ssigned, int tbits, int tsigned) {
  if (ssigned == tsigned) return tbits >= sbits;
  return !ssigned && tsigned && tbits > sbits;
}
/* an integer literal, possibly negated: sema has range-checked it against T
 * (error[E0044]), so it is not checked again — see codegen.c's conv_literal */
static int conv_literal(Node *n) {
  if (n && n->kind == ND_UNARY && n->tok.kind == TOK_MINUS && n->nkids == 1) n = n->kids[0];
  return n && n->kind == ND_INT;
}

/* `T(x)` between integer types is checked (SYNTAX.md §6): x0 holds the source
 * in canonical form (sign-extended when signed, zero-extended when unsigned),
 * and the value must be representable in `tk` or the program traps.
 *
 * Two tests cover every pair. A round trip through the target's width catches
 * a value that loses bits — narrow a copy and compare — but it is blind where
 * the width does not change, so a conversion that only changes signedness at
 * 64 bits (and a u64 source, whose canonical form is not its signed value)
 * also asks that the sign bit is clear. `wrapTruncate(T, x)` skips both. */
static void emit_conv_check(Asm *a, const NumK *tk, Token sty, Token at) {
  const NumK *sk = int_k(sty);
  int sb = sk ? sk->bits : 64, ss = sk ? sk->is_signed : 1;
  if (conv_lossless(sb, ss, tk->bits, tk->is_signed)) return;
  char loc[512], msg[640];
  trap_loc(a, at, loc, sizeof(loc));
  snprintf(msg, sizeof(msg), "opossum: value does not fit in %s at %s", tk->name, loc);
  if ((ss && !tk->is_signed) || (!ss && sb >= 64 && tk->is_signed)) {
    bput(&a->text, "\tcmp\tx0, #0\n");
    emit_trap_unless(a, "ge", msg);
  }
  if (tk->bits < 64) {
    bput(&a->text, "\tmov\tx2, x0\n");
    emit_narrow_reg(a, tk, 2);
    bput(&a->text, "\tcmp\tx0, x2\n");
    emit_trap_unless(a, "eq", msg);
  }
}

/* `T(f)` from a float (d0) to an integer type: truncate toward zero, and trap
 * unless the result is representable in T — NaN included — exactly as the C
 * backend's opo_f2s/opo_f2u decide it. The bounds are doubles: below, the
 * largest value that truncates past the minimum (-2^(b-1) - 1, or -1 for an
 * unsigned type) exclusive, except at 64 bits where -2^63 - 1 is not a double
 * and -2^63 itself is the inclusive bound; above, 2^(b-1) or 2^b exclusive.
 * fcmp leaves an unordered (NaN) compare failing both gt/ge and mi. */
static void emit_float_conv(Asm *a, const NumK *tk, Token at) {
  char loc[512], msg[640];
  trap_loc(a, at, loc, sizeof(loc));
  snprintf(msg, sizeof(msg), "opossum: value does not fit in %s at %s", tk->name, loc);
  int b = tk->bits;
  double lo, hi;
  const char *locond = "gt";
  if (tk->is_signed) {
    hi = b >= 64 ? 9223372036854775808.0 : (double)(1ULL << (b - 1));
    if (b >= 64) { lo = -9223372036854775808.0; locond = "ge"; }
    else lo = -(double)(1ULL << (b - 1)) - 1.0;
  } else {
    hi = b >= 64 ? 18446744073709551616.0 : (double)(1ULL << b);
    lo = -1.0;
  }
  unsigned long long bitsv;
  memcpy(&bitsv, &lo, sizeof bitsv);
  mov_imm(a, "x1", (long long)bitsv);
  bput(&a->text, "\tfmov\td1, x1\n\tfcmp\td0, d1\n");
  emit_trap_unless(a, locond, msg);
  memcpy(&bitsv, &hi, sizeof bitsv);
  mov_imm(a, "x1", (long long)bitsv);
  bput(&a->text, "\tfmov\td1, x1\n\tfcmp\td0, d1\n");
  emit_trap_unless(a, "mi", msg);
  bput(&a->text, tk->is_signed ? "\tfcvtzs\tx0, d0\n" : "\tfcvtzu\tx0, d0\n");
  emit_narrow_reg(a, tk, 0);
}
/* x0 = x0 <op> x1 in type `nty` (len 0 → the historical signed 64-bit path),
 * leaving the result narrowed to the width. The lowerings match the C
 * backend's helpers exactly: / and % bring both operands into the type first
 * (so an out-of-range literal truncates the same way), a zero divisor, MIN / -1
 * and a shift count at or past the width trap (SYNTAX.md 6, 17), and >> is
 * logical for an unsigned type and arithmetic for a signed one. x2/x3 are
 * scratch. */
static void emit_int_binop(Asm *a, TokenKind op, Token nty, Token at) {
  const NumK *k = int_k(nty);
  int sgn = !k || k->is_signed;
  int bits = k ? k->bits : 64;
  const char *tyn = k ? k->name : "i64";
  char loc[512], msg[640];
  trap_loc(a, at, loc, sizeof(loc));
  switch (op) {
    /* the explicit wrapping forms: keep the low bits, whatever the width */
    case TOK_PLUSPCT: bput(&a->text, "\tadd\tx0, x0, x1\n"); break;
    case TOK_MINUSPCT: bput(&a->text, "\tsub\tx0, x0, x1\n"); break;
    case TOK_STARPCT: bput(&a->text, "\tmul\tx0, x0, x1\n"); break;
    /* + - * (and their compound forms) trap on overflow (SYNTAX.md 6). Below 64
     * bits the operands come into the type first, so the 64-bit result is exact
     * and "does it survive narrowing?" is the whole test. At 64 bits the carry
     * out has to be reconstructed: the sign trick for + and -, the high half of
     * the product for *. Only add/sub/mul/eor/and/mvn/cmp/asr appear, so our own
     * Mach-O and ELF emitters can encode all of it. */
    case TOK_PLUS: case TOK_PLUSEQ:
    case TOK_MINUS: case TOK_MINUSEQ:
    case TOK_STAR: case TOK_STAREQ: {
      int kind = (op == TOK_PLUS || op == TOK_PLUSEQ) ? 0
               : (op == TOK_MINUS || op == TOK_MINUSEQ) ? 1 : 2;
      const char *ops[] = {"add", "sub", "mul"};
      snprintf(msg, sizeof(msg), "opossum: integer overflow in `%s` on %s at %s",
               kind == 0 ? "+" : kind == 1 ? "-" : "*", tyn, loc);
      if (bits < 64) {
        emit_narrow_reg(a, k, 0);
        emit_narrow_reg(a, k, 1);
        bfmt(&a->text, "\t%s\tx0, x0, x1\n", ops[kind]);
        bput(&a->text, "\tmov\tx2, x0\n");
        emit_narrow_reg(a, k, 2);
        bput(&a->text, "\tcmp\tx0, x2\n");
        emit_trap_unless(a, "eq", msg);
      } else if (kind == 2) {
        if (sgn) { /* the high half must be the sign fill of the low half */
          bput(&a->text, "\tmul\tx2, x0, x1\n\tsmulh\tx3, x0, x1\n"
                         "\tmov\tx1, #63\n\tasr\tx1, x2, x1\n"
                         "\tcmp\tx3, x1\n\tmov\tx0, x2\n");
        } else {   /* the high half must be zero */
          bput(&a->text, "\tumulh\tx2, x0, x1\n\tmul\tx0, x0, x1\n\tcmp\tx2, #0\n");
        }
        emit_trap_unless(a, "eq", msg);
      } else if (sgn) {
        /* signed: overflow iff the operand signs allow it and the result's
         * differs — ~(a^b)&(a^r) for +, (a^b)&(a^r) for - , tested by its sign */
        bfmt(&a->text, "\t%s\tx2, x0, x1\n", ops[kind]);  /* x2 = r */
        bput(&a->text, "\teor\tx1, x0, x1\n");            /* x1 = a^b */
        if (kind == 0) bput(&a->text, "\tmvn\tx1, x1\n"); /* + wants ~(a^b) */
        bput(&a->text, "\teor\tx0, x0, x2\n"               /* x0 = a^r */
                       "\tand\tx0, x0, x1\n\tcmp\tx0, #0\n\tmov\tx0, x2\n");
        emit_trap_unless(a, "ge", msg);
      } else {
        /* unsigned: a + b overflows iff the sum is below a; a - b iff a < b */
        if (kind == 0) bput(&a->text, "\tadd\tx2, x0, x1\n\tcmp\tx2, x0\n\tmov\tx0, x2\n");
        else bput(&a->text, "\tcmp\tx0, x1\n\tsub\tx0, x0, x1\n");
        emit_trap_unless(a, "hs", msg);
      }
      break;
    }
    case TOK_AMP: case TOK_AMPEQ: case TOK_AMPAMP:
      bput(&a->text, "\tand\tx0, x0, x1\n"); break;
    case TOK_PIPE: case TOK_PIPEEQ: case TOK_PIPEPIPE:
      bput(&a->text, "\torr\tx0, x0, x1\n"); break;
    case TOK_CARET: case TOK_CARETEQ:
      bput(&a->text, "\teor\tx0, x0, x1\n"); break;
    case TOK_SLASH: case TOK_SLASHEQ:
    case TOK_PERCENT: case TOK_PERCENTEQ: {
      int isdiv = op == TOK_SLASH || op == TOK_SLASHEQ;
      emit_narrow_reg(a, k, 0);
      emit_narrow_reg(a, k, 1);
      /* a zero divisor is a logic error: aarch64's sdiv answers 0, which is
       * exactly the silent wrong answer this language refuses to give */
      snprintf(msg, sizeof(msg), "opossum: divide by zero in `%s` on %s at %s",
               isdiv ? "/" : "%", tyn, loc);
      bput(&a->text, "\tcmp\tx1, #0\n");
      emit_trap_unless(a, "ne", msg);
      if (isdiv && sgn) { /* MIN / -1 is one past the largest value of the type */
        snprintf(msg, sizeof(msg), "opossum: integer overflow in `/` on %s at %s", tyn, loc);
        int ok = a->label++;
        /* x3 = -1 (our own object emitter has no `cmn`, so compare registers) */
        bput(&a->text, "\tmvn\tx3, xzr\n\tcmp\tx1, x3\n");
        bfmt(&a->text, "\tb.ne\tL%d\n", ok);
        mov_imm(a, "x2", bits >= 64 ? (-9223372036854775807LL - 1) : -(1LL << (bits - 1)));
        bput(&a->text, "\tcmp\tx0, x2\n");
        bfmt(&a->text, "\tb.ne\tL%d\n", ok);
        emit_trap_msg(a, msg);
        bfmt(&a->text, "L%d:\n", ok);
      }
      if (isdiv) {
        bput(&a->text, sgn ? "\tsdiv\tx0, x0, x1\n" : "\tudiv\tx0, x0, x1\n");
      } else {
        bput(&a->text, sgn ? "\tsdiv\tx2, x0, x1\n" : "\tudiv\tx2, x0, x1\n");
        bput(&a->text, "\tmsub\tx0, x2, x1, x0\n");
      }
      break;
    }
    case TOK_SHL: case TOK_SHLEQ:
    case TOK_SHR: case TOK_SHREQ: {
      /* a count at or past the width has no meaning in the type; the count is
       * compared unsigned, so a negative one traps too */
      snprintf(msg, sizeof(msg),
               "opossum: shift count out of range for %s (width %d) at %s", tyn, bits, loc);
      bfmt(&a->text, "\tcmp\tx1, #%d\n", bits);
      emit_trap_unless(a, "lo", msg);
      if (op == TOK_SHL || op == TOK_SHLEQ) {
        bput(&a->text, "\tlsl\tx0, x0, x1\n");
      } else {
        emit_narrow_reg(a, k, 0);
        bput(&a->text, sgn ? "\tasr\tx0, x0, x1\n" : "\tlsr\tx0, x0, x1\n");
      }
      break;
    }
    default:
      unsupported(a, at, "this operator");
      return;
  }
  emit_narrow_reg(a, k, 0);
}

/* emit one tagged-switch arm: bind its payload (if a `variant(a,b)` pattern),
 * then evaluate its body (`stmt`: run it as a statement) */
static void gen_arm_stmt(Asm *a, Node *body);
static void emit_tagged_arm(Asm *a, TaggedI *t, Node *subj, Node *arm, int stmt) {
  Node *pat = arm->kids[0];
  int sv = a->nvis; /* the payload names are in scope in this arm only */
  if (pat->kind == ND_CALL && arm->nkids - 1 == 1) {
    int vidx = tagged_variant_idx(t, pat->kids[0]->tok);
    int p = 0;
    for (int j = 1; j < pat->nkids; j++) {
      if (pat->kids[j]->kind != ND_ARG) continue;
      Node *bind = pat->kids[j]->kids[pat->kids[j]->nkids - 1];
      int bli = decl_find(a, bind, bind->tok);
      int boff = loff(a, bli);
      load_struct_addr(a, subj); /* base -> x0 */
      if (vidx >= 0 && p < 4 && t->vff[vidx][p]) {
        bfmt(&a->text, "\tldr\td0, [x0, #%d]\n\tstr\td0, [x29, #%d]\n", 8 + p * 8, boff);
      } else {
        bfmt(&a->text, "\tldr\tx2, [x0, #%d]\n\tstr\tx2, [x29, #%d]\n", 8 + p * 8, boff);
      }
      vis_push(a, bli);
      p++;
    }
  }
  if (stmt) gen_arm_stmt(a, arm->kids[arm->nkids - 1]);
  else gen_arm_value(a, arm->kids[arm->nkids - 1]);
  a->nvis = sv;
}

/* a `switch` on a tagged union, as an expression (result in x0/d0) or as a
 * statement (`stmt`) */
static void gen_tagged_switch_k(Asm *a, Node *sw, TaggedI *t, int stmt) {
  Node *subj = sw->kids[0];
  Node *arms[64], *elsearm = NULL;
  int na = 0;
  for (int i = 1; i < sw->nkids; i++) {
    Node *arm = sw->kids[i];
    if (arm->kind != ND_ARM) continue;
    if (arm->flags & F_ELSE) elsearm = arm;
    else if (na < 64) arms[na++] = arm;
  }
  /* without an `else` every arm is tested and a subject no arm names traps */
  int nconds = na;
  Node *fallback = elsearm;
  int end = a->label++;
  for (int k = 0; k < nconds; k++) {
    /* an arm of several variants (`square(s), tri(s) =>`) matches any of
     * them: only its first was tested, so the others trapped as unmatched.
     * Such an arm binds no payload (as in C), so a body that reads one is
     * refused rather than handed an outer local of that name. */
    int npat = arms[k]->nkids - 1;
    Node *used = ast_multi_arm_binding_used(arms[k]);
    if (used) {
      unsupported(a, used->tok, "a payload binding in an arm with several patterns");
      return;
    }
    int hit = a->label++, next = a->label++;
    for (int p = 0; p < npat; p++) {
      Node *pat = arms[k]->kids[p];
      Token vname = pat->kind == ND_CALL ? pat->kids[0]->tok : pat->tok;
      int vidx = tagged_variant_idx(t, vname);
      load_struct_addr(a, subj);
      bput(&a->text, "\tldr\tx1, [x0]\n"); /* tag */
      bfmt(&a->text, "\tcmp\tx1, #%d\n\tb.eq\tLts%d\n", vidx, hit);
    }
    bfmt(&a->text, "\tb\tLts%d\n", next);
    bfmt(&a->text, "Lts%d:\n", hit);
    emit_tagged_arm(a, t, subj, arms[k], stmt);
    bfmt(&a->text, "\tb\tLts%d\n", end);
    bfmt(&a->text, "Lts%d:\n", next);
  }
  if (fallback) {
    if (stmt) gen_arm_stmt(a, fallback->kids[fallback->nkids - 1]);
    else gen_arm_value(a, fallback->kids[fallback->nkids - 1]);
  } else if (!stmt) {
    emit_switch_trap(a, sw);
  }
  bfmt(&a->text, "Lts%d:\n", end);
}
static void gen_tagged_switch(Asm *a, Node *sw, TaggedI *t) { gen_tagged_switch_k(a, sw, t, 0); }

/* an expression whose natural rendering is "true"/"false" */
static int is_bool_expr(Asm *a, Node *n) {
  if (n->kind == ND_BOOL) return 1;
  if (n->kind == ND_UNARY || n->kind == ND_CALL || n->kind == ND_INDEX) { /* `*p`, p: *bool */
    Node *t = deref_tnode(a, n);
    if (t) return type_is_bool(t);
  }
  if (n->kind == ND_ORELSE) { /* a bool? payload, else the default's class */
    Node *pt = opt_payload_type(a, n->kids[0]);
    return pt ? type_is_bool(pt) : is_bool_expr(a, n->kids[1]);
  }
  if (n->kind == ND_SWITCH) return switch_arm_any(a, n, is_bool_expr);
  if (n->kind == ND_IF) return if_branch_any(a, n, is_bool_expr);
  if (n->kind == ND_LOOP) { /* a `loop` used as a value (§8) */
    int li = loop_slot_idx(a, n);
    if (li >= 0) return a->lbool[li];
    Node *bv = ast_loop_break_value(n);
    if (!bv) return 0;
    int sv = path_scope_enter(a, ast_loop_body(n), bv);
    int r = is_bool_expr(a, bv);
    a->nvis = sv;
    return r;
  }
  if (n->kind == ND_UNARY && n->tok.kind == TOK_BANG) return 1;
  /* a comparison, and `&&` / `||` (which printed 1 or 0, not true or false) */
  if (n->kind == ND_BINARY)
    return cmp_cond(n->tok.kind) != NULL || n->tok.kind == TOK_AMPAMP ||
           n->tok.kind == TOK_PIPEPIPE;
  /* a call to a bool-returning function renders "true"/"false" too — without
     this the value falls through to %lld and prints 1/0 */
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT) {
    Node *lr;
    if (local_call(a, n, &lr)) return type_is_bool(lr);
    return func_returns_bool(a, n->kids[0]->tok);
  }
  if (str_method_res(a, n) == SR_BOOL) return 1; /* s.startsWith(p) … */
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_MEMBER)
    return method_returns_bool(a, recv_type(a, n->kids[0]->kids[0]), n->kids[0]->tok);
  if (n->kind == ND_IDENT && local_idx(a, n->tok) < 0) { /* an untyped bool `const` */
    CTVal cv;
    return top_const_value(a, n, &cv) && cv.is_bool;
  }
  if (n->kind == ND_IDENT) { int i = local_idx(a, n->tok); return i >= 0 ? a->lbool[i] : 0; }
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind != ND_RANGE)
    return slice_elem_bool(a, n->kids[0]); /* an element of a []bool */
  if (n->kind == ND_MEMBER) { /* a bool field of a struct local */
    Token st = expr_struct(a, n->kids[0]);
    StructI *s = st.len ? struct_find(a, st) : NULL;
    int k = s ? field_index(s, n->tok) : -1;
    return k >= 0 && type_is_bool(s->ftype[k]);
  }
  if (n->kind == ND_TRY || n->kind == ND_CATCH) {
    if (is_bool_expr(a, n->kids[0])) return 1;
    return n->kind == ND_CATCH && n->kids[n->nkids - 1]->kind != ND_BLOCK &&
           is_bool_expr(a, n->kids[n->nkids - 1]);
  }
  return 0;
}

/* arg render kinds for format() */
enum { FK_INT, FK_FLOAT, FK_STR, FK_BOOL, FK_ERR, FK_UINT };
static int format_kind(Asm *a, Node *n) {
  if (n->kind == ND_IDENT) { int i = local_idx(a, n->tok); if (i >= 0 && a->lerr[i]) return FK_ERR; }
  if (is_str_expr(a, n)) return FK_STR;
  if (is_bool_expr(a, n)) return FK_BOOL;
  if (expr_type(a, n) == T_FLOAT) return FK_FLOAT;
  /* an unsigned type prints its full range: a u64 18446744073709551615 is not -1 */
  const NumK *k = num_of(a, n);
  return (k && !k->is_signed) ? FK_UINT : FK_INT;
}

/* emit the printf-style format string for a format() call into __cstring,
 * replacing each `{}` with the right conversion; returns its label id */
static int emit_format_string(Asm *a, Token f, int *kinds, int na) {
  int id = a->nstr++;
  int flen;
  char *fb = lex_string_bytes(f, &flen); /* escapes decoded */
  bfmt(&a->cstr, "Lstr%d:\n\t.byte ", id);
  int ai = 0;
  for (int i = 0; i < flen; i++) {
    unsigned char c = (unsigned char)fb[i];
    const char *conv = NULL;
    if (c == '{' && i + 1 < flen && fb[i + 1] == '}') {
      int k = ai < na ? kinds[ai] : FK_INT;
      conv = k == FK_STR ? "%S" /* a string of ours, every byte (_opo_fmt) */
           : (k == FK_FLOAT || k == FK_BOOL || k == FK_ERR) ? "%s" /* a float via _opo_g */
           : k == FK_UINT ? "%llu" : "%lld";
      ai++; i++;
    } else if (c == '%') {
      conv = "%%"; /* a literal percent sign, not a snprintf conversion */
    }
    if (conv) {
      for (const char *p = conv; *p; p++) bfmt(&a->cstr, "%u, ", (unsigned char)*p);
    } else {
      bfmt(&a->cstr, "%u, ", c);
    }
  }
  bput(&a->cstr, "0\n");
  free(fb);
  return id;
}

/* format() and the print family render integers, floats, bools, strings, enums
 * (their backing integer) and error names. An aggregate has no rendering: a
 * struct printed its first field and a slice printed its pointer as a number,
 * with nothing to say a value had been lost. */
static int is_opt_expr(Asm *a, Node *n);
static int reject_unprintable(Asm *a, Node *n) {
  if (!n) return 0;
  Token st = expr_struct(a, n);
  if (st.len && struct_find(a, st)) { unsupported(a, n->tok, "printing a struct value"); return 1; }
  if (st.len && tagged_find(a, st)) { unsupported(a, n->tok, "printing a union value"); return 1; }
  if ((!is_str_expr(a, n) && is_slice_expr(a, n, NULL, NULL)) || list_elem(a, n) ||
      is_map_expr(a, n)) {
    unsupported(a, n->tok, "printing a slice or collection");
    return 1;
  }
  /* an optional is {has, val}: printed as a word it showed its presence flag,
   * `format("{}", f(3))` a 1 for f's 21 (C hands the struct to %s); a local
   * was refused already, a call's result was not */
  if (is_opt_expr(a, n)) {
    unsupported(a, n->tok, "an optional read as a plain value (unwrap it with `orelse` or `if let`)");
    return 1;
  }
  return 0;
}

/* format("..{}..", a, b) → a fresh heap string of exactly the length needed;
 * result ptr in x0. snprintf runs twice: once with no buffer to measure, once
 * into the malloc'd result. A shared buffer let the second format() overwrite
 * the first one's text. Strings are not reference-counted yet: never freed. */
static void gen_format(Asm *a, Node *call) {
  if (g_freestanding) { /* bare metal has neither a heap nor snprintf */
    unsupported(a, call->tok, "format() in a freestanding program");
    return;
  }
  a->used_format = 1;
  Node *args[32];
  int kinds[32], na = 0;
  Node *fmtlit = NULL;
  for (int i = 1; i < call->nkids; i++) {
    if (call->kids[i]->kind != ND_ARG) continue;
    Node *v = call->kids[i]->kids[call->kids[i]->nkids - 1];
    if (!fmtlit) { fmtlit = v; continue; }
    if (reject_unprintable(a, v)) return;
    if (na < 32) { args[na] = v; kinds[na] = format_kind(a, v); na++; }
  }
  if (!fmtlit || fmtlit->kind != ND_STRING) { unsupported(a, call->tok, "format() with a non-literal format string"); return; }
  int id = emit_format_string(a, fmtlit->tok, kinds, na);
  int saved = na * 8;                    /* two slots past the varargs: size, result */
  int nflt = 0;                          /* then a 32-byte buffer per float's text */
  for (int i = 0; i < na; i++) nflt += kinds[i] == FK_FLOAT;
  int space = (saved + 16 + nflt * 32 + 15) & ~15;
  bfmt(&a->text, "\tsub\tsp, sp, #%d\n", space);
  for (int i = 0, fb = saved + 16; i < na; i++) {
    if (kinds[i] == FK_FLOAT) { /* its %g text, as a string (F48) */
      a->used_g = 1;
      gen_as(a, args[i], T_FLOAT);
      bfmt(&a->text, "\tadd\tx0, sp, #%d\n\tbl\t_opo_g\n\tstr\tx0, [sp, #%d]\n", fb, i * 8);
      fb += 32;
    }
    else if (kinds[i] == FK_BOOL) {
      gen_expr(a, args[i]);
      bput(&a->text, "\tadrp\tx9, Ltrue@PAGE\n\tadd\tx9, x9, Ltrue@PAGEOFF\n");
      bput(&a->text, "\tadrp\tx10, Lfalse@PAGE\n\tadd\tx10, x10, Lfalse@PAGEOFF\n");
      bput(&a->text, "\tcmp\tx0, #0\n\tcsel\tx0, x9, x10, ne\n");
      bfmt(&a->text, "\tstr\tx0, [sp, #%d]\n", i * 8);
    } else if (kinds[i] == FK_ERR) {
      a->used_errname = 1;
      gen_expr(a, args[i]); /* error code in x0 */
      bput(&a->text, "\tadrp\tx9, _opo_errnames@PAGE\n\tadd\tx9, x9, _opo_errnames@PAGEOFF\n");
      bput(&a->text, "\tldr\tx0, [x9, x0, lsl #3]\n"); /* name = table[code] */
      bfmt(&a->text, "\tstr\tx0, [sp, #%d]\n", i * 8);
    } else { gen_borrow(a, args[i]); bfmt(&a->text, "\tstr\tx0, [sp, #%d]\n", i * 8); }
  }
  /* _opo_fmt(fmt, the arguments): it measures, allocates (a heap string with
   * a header under ARC) and renders, writing a string argument whole — snprintf's
   * %s stopped at a 0 byte inside one */
  a->used_strrt = 1;
  bfmt(&a->text, "\tadrp\tx0, Lstr%d@PAGE\n\tadd\tx0, x0, Lstr%d@PAGEOFF\n", id, id);
  bput(&a->text, "\tmov\tx1, sp\n\tbl\t_opo_fmt\n");
  bfmt(&a->text, "\tadd\tsp, sp, #%d\n", space);
}

static int func_returns_opt(Asm *a, Token name) {
  for (int i = 0; i < a->nfn; i++)
    if (tok_eq(a->fnames[i], name)) return a->fret_opt[i];
  return 0;
}

/* Copy a `[N]T` value's elements: x0 = source ptr, x1 = source len, x3 =
 * destination; min(len, N) 8-byte slots move. A copy of an array is its own
 * storage (§5); copying only the {ptr,len} view shared it. */
static void emit_array_copy(Asm *a, long long n) {
  int top = a->label++, done = a->label++;
  mov_imm(a, "x2", n);
  bput(&a->text, "\tcmp\tx1, x2\n\tcsel\tx1, x1, x2, lt\n\tmov\tx4, #0\n");
  bfmt(&a->text, "Lac%d:\n\tcmp\tx4, x1\n\tb.ge\tLac%d\n", top, done);
  bput(&a->text, "\tadd\tx5, x0, x4, lsl #3\n\tldr\tx6, [x5]\n");
  bput(&a->text, "\tadd\tx5, x3, x4, lsl #3\n\tstr\tx6, [x5]\n");
  bfmt(&a->text, "\tadd\tx4, x4, #1\n\tb\tLac%d\nLac%d:\n", top, done);
}

/* the frame slots an array literal used as a value is built in */
static Token alit_name(void) { return tok_lit("alit#"); }
static void gen_struct_build(Asm *a, StructI *s, Node *lit);
static void emit_words_zero(Asm *a, long n);
/* Write array literal `lit`'s elements into the storage whose address is at
 * [sp] (left there), element i at i times its words, and zero the rest up to
 * `total` elements. `et` is the element type the literal meets (NULL: its
 * own, F49). A struct literal element is built in place, a struct value
 * copied (its strings retained); a scalar is computed in the element type, so
 * an f32 element holds a single and a u8 one a byte; a string is a reference
 * of its own (an array never releases it, as before). */
static void gen_array_elems(Asm *a, Node *lit, Node *et, long long total) {
  StructI *es = et ? type_struct(a, et) : slice_elem_struct(a, lit);
  long ew = es ? struct_words(a, es) : 1;
  int ef = 0;
  if (et) ef = type_is_float(et);
  else for (int i = 0; i < lit->nkids; i++) ef = ef || expr_type(a, lit->kids[i]) == T_FLOAT;
  Token en = et ? type_nty(et) : slice_elem_nty(a, lit);
  if (et && !es && et->kind != ND_TYPE_NAME) {
    unsupported(a, lit->tok, "an array of this element type");
    return;
  }
  for (int i = 0; i < lit->nkids; i++) {
    Node *v = lit->kids[i];
    long off = (long)i * ew * 8;
    if (es) {
      if (v->kind == ND_STRUCTLIT && struct_find(a, value_struct(a, v)) == es) {
        bput(&a->text, "\tldr\tx0, [sp]\n");
        emit_add_off(a, "x0", off);
        bput(&a->text, "\tstr\tx0, [sp, #-16]!\n");
        gen_struct_build(a, es, v);
        bput(&a->text, "\tadd\tsp, sp, #16\n");
      } else if (struct_find(a, expr_struct(a, v)) == es) {
        load_struct_addr(a, v);
        bput(&a->text, "\tldr\tx1, [sp]\n");
        emit_add_off(a, "x1", off);
        emit_struct_copy(a, es, 0);
      } else {
        unsupported(a, v->tok, "this array element");
        return;
      }
      continue;
    }
    if (ef) {
      gen_as(a, v, T_FLOAT);
      emit_round_f32(a, en);
      bput(&a->text, "\tldr\tx9, [sp]\n");
      emit_mem(a, "str", "d0", "x9", off);
    } else {
      gen_expr(a, v);
      emit_narrow(a, en);
      bput(&a->text, "\tldr\tx9, [sp]\n");
      emit_mem(a, "str", "x0", "x9", off);
    }
  }
  if (total > lit->nkids) {
    bput(&a->text, "\tldr\tx1, [sp]\n");
    emit_add_off(a, "x1", (long)lit->nkids * ew * 8);
    emit_words_zero(a, (long)(total - lit->nkids) * ew);
  }
}
static void emit_local_release(Asm *a, int li);
/* An array literal used as a value (indexed, iterated, passed, assigned):
 * built in frame slots of its own, its elements of type `et` when the place
 * it goes says (NULL: its own); {ptr, len} → x0, x1. Struct elements that
 * own strings are given up when it is built again, or on return. */
static void gen_arraylit_temp(Asm *a, Node *lit, Node *et) {
  int li = decl_find(a, lit, alit_name());
  if (li < 0) { unsupported(a, lit->tok, "this array literal here"); return; }
  if (a->lown[li] == OWN_ARRAY) emit_local_release(a, li);
  bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tstr\tx0, [sp, #-16]!\n", a->offs[li]);
  gen_array_elems(a, lit, et, lit->nkids);
  bput(&a->text, "\tldr\tx0, [sp], #16\n");
  mov_imm(a, "x1", lit->nkids);
}
/* evaluate a slice-valued expression: ptr → x0, len → x1 */
static void gen_slice(Asm *a, Node *n) {
  if (n->kind == ND_IDENT) {
    int i = local_idx(a, n->tok);
    if (i >= 0 && a->lslice[i]) {
      emit_local_ldst(a, "ldr", "x0", i, 0);
      emit_local_ldst(a, "ldr", "x1", i, 8);
      return;
    }
  }
  /* xs[lo..<hi] / xs[lo..=hi] — a view into the same backing store (a
   * List's too: its storage, as the C backend views an OpoList's) */
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind == ND_RANGE &&
      (is_slice_expr(a, n->kids[0], NULL, NULL) || is_slice_expr(a, n, NULL, NULL))) {
    Node *rng = n->kids[1];
    if (list_elem(a, n->kids[0])) gen_list(a, n->kids[0]); /* x0=p, x1=len */
    else gen_slice(a, n->kids[0]);         /* x0=ptr, x1=len */
    bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n"); /* save ptr, len */
    gen_expr(a, rng->kids[0]);             /* lo → x0 */
    bput(&a->text, "\tstr\tx0, [sp, #-16]!\n"); /* save lo */
    gen_expr(a, rng->kids[1]);             /* hi → x0 */
    if (rng->tok.kind == TOK_RANGE_CLOSED) {
      /* `..=` ends at hi + 1. The i64 maximum's successor wraps to the i64
       * minimum, which the check refuses; the u64 maximum's wrapped to 0, and
       * `xs[0..=hi]` was an empty slice: it ends at the i64 minimum too, as
       * the C backend's opo_incl_end does */
      const NumK *hk = num_of(a, rng->kids[1]);
      int u64 = hk && !hk->is_float && !hk->is_signed && hk->bits == 64;
      if (u64) bput(&a->text, "\tmvn\tx9, x0\n"); /* 0 when hi is the u64 maximum */
      bput(&a->text, "\tadd\tx0, x0, #1\n");
      if (u64) bput(&a->text, "\tcmp\tx9, #0\n\tmovz\tx9, #32768, lsl #48\n\tcsel\tx0, x9, x0, eq\n");
    }
    bput(&a->text, "\tldr\tx2, [sp], #16\n");   /* x2 = lo */
    bput(&a->text, "\tldp\tx3, x4, [sp], #16\n"); /* x3 = ptr, x4 = len */
    emit_slice_check(a, "x2", "x0", "x4", n->tok);
    bput(&a->text, "\tsub\tx1, x0, x2\n");      /* len = hi - lo */
    int ew = slice_stride(a, n->kids[0]);
    if (ew == 1) bput(&a->text, "\tadd\tx0, x3, x2, lsl #3\n"); /* ptr += lo * 8 */
    else { /* ...times a struct element's words */
      mov_imm(a, "x9", (long long)ew * 8);
      bput(&a->text, "\tmul\tx2, x2, x9\n\tadd\tx0, x3, x2\n");
    }
    return;
  }
  /* a `[N]T` field is a view of its words; a `[]T` field holds one */
  if (n->kind == ND_MEMBER && type_is_slice(member_field_type(a, n))) {
    Node *ft = member_field_type(a, n);
    StructI *bs = struct_find(a, expr_struct(a, n->kids[0]));
    load_struct_addr(a, n->kids[0]);
    emit_add_off(a, "x0", field_byte_off(a, bs, field_index(bs, n->tok)));
    if (ft->kind == ND_TYPE_ARRAY) mov_imm(a, "x1", array_decl_len(a, ft));
    else bput(&a->text, "\tldr\tx1, [x0, #8]\n\tldr\tx0, [x0]\n");
    return;
  }
  if (n->kind == ND_ARRAYLIT) { /* built in slots of its own */
    gen_arraylit_temp(a, n, NULL);
    return;
  }
  if (n->kind == ND_CALL && type_is_slice(func_ret_type(a, n))) {
    gen_call_func(a, n); /* the callee returns ptr in x0, len in x1 */
    return;
  }
  if (n->kind == ND_CALL && type_is_slice(method_ret_type(a, n))) {
    gen_method_call(a, n);
    return;
  }
  if (str_method_res(a, n) == SR_SLICE) { gen_str_method(a, n); return; } /* s.split(…) */
  if (arena_alloc_elem(a, n)) {
    if (g_freestanding) { unsupported(a, n->tok, "an arena in a freestanding program"); return; }
    a->used_collrt = a->used_strrt = 1;
    gen_as(a, call_arg_n(n, 1), T_INT);
    bfmt(&a->text, "\tmov\tx1, x0\n\tadd\tx0, x29, #%d\n\tbl\t_opo_arena_alloc\n",
         loff(a, arena_call(a, n, "alloc")));
    return;
  }
  unsupported(a, n->tok, "this slice expression");
}

/* `recv.m(...)` where `m` is declared `-> T?`: its struct, with *mi = the
 * method's index; NULL for anything else */
static StructI *method_opt_ret(Asm *a, Node *call, int *mi) {
  if (call->kind != ND_CALL || call->kids[0]->kind != ND_MEMBER) return NULL;
  Node *callee = call->kids[0];
  StructI *s = methods_find(a, recv_type(a, callee->kids[0]));
  if (s)
    for (int i = 0; i < s->nm; i++)
      if (tok_eq(s->methods[i], callee->tok) && s->mret_opt[i]) { *mi = i; return s; }
  return NULL;
}
static void gen_method_call(Asm *a, Node *call); /* fwd */
static void gen_str_method(Asm *a, Node *call);

static void gen_throwing_call(Asm *a, Node *call);
/* evaluate an optional-valued expression: presence flag → x0, payload → x1
 * (an `S?`'s payload is a struct: x1 is its address, see opt_struct) */
static void gen_optional(Asm *a, Node *n) {
  if (n->kind == ND_NULLLIT) { bput(&a->text, "\tmov\tx0, #0\n"); return; }
  if (n->kind == ND_IDENT) {
    int i = local_idx(a, n->tok);
    if (i >= 0 && a->lopt[i]) {
      bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", a->offs[i]);      /* has */
      if (a->loptst[i].len) bfmt(&a->text, "\tadd\tx1, x29, #%d\n", a->offs[i] + 8); /* &S */
      else bfmt(&a->text, "\tldr\tx1, [x29, #%d]\n", a->offs[i] + 8);  /* val */
      return;
    }
  }
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT && local_idx(a, n->kids[0]->tok) < 0 &&
      func_returns_opt(a, n->kids[0]->tok)) {
    gen_call_func(a, n); /* convention: returns has in x0, val in x1 */
    if (call_opt_struct(a, n)) /* ...an `S?` the struct in this call's slots */
      bfmt(&a->text, "\tadd\tx1, x29, #%d\n", loff(a, decl_find(a, n, sret_name())));
    return;
  }
  int mi;
  if (method_opt_ret(a, n, &mi)) { /* a method returns it the same way */
    gen_method_call(a, n);
    if (call_opt_struct(a, n))
      bfmt(&a->text, "\tadd\tx1, x29, #%d\n", loff(a, decl_find(a, n, sret_name())));
    return;
  }
  if (str_method_res(a, n) == SR_OPT) { gen_str_method(a, n); return; }
  int ofi;
  StructI *oms = optmember_struct(a, n, &ofi);
  if (oms) { /* o?.f: o's presence, and its field when it is there */
    int skip = a->label++;
    gen_optional(a, n->kids[0]); /* x0 = has, x1 = &S */
    bfmt(&a->text, "\tcbz\tx0, Lom%d\n", skip);
    emit_mem(a, "ldr", "x1", "x1", field_byte_off(a, oms, ofi)); /* a float's bits */
    bfmt(&a->text, "Lom%d:\n", skip);
    return;
  }
  if (is_catch_null(a, n)) { /* {err, value} → {has = err == 0, value} */
    gen_throwing_call(a, n->kids[0]);
    bput(&a->text, "\tcmp\tx0, #0\n\tcset\tx0, eq\n");
    return;
  }
  if (is_map_get(a, n)) { gen_map_call(a, n); return; } /* has, a borrowed value */
  if (is_args_get(a, n)) { /* has, the argument (argv's own bytes) */
    if (g_freestanding) { unsupported(a, n->tok, "ctx.args in a freestanding program"); return; }
    a->used_collrt = a->used_strrt = a->uses_args = 1;
    gen_expr(a, call_arg_n(n, 0));
    bput(&a->text, "\tbl\t_opo_args_get\n");
    return;
  }
  unsupported(a, n->tok, "this optional expression");
}
/* Does an expression already yield an optional {has, val} — an optional
 * local, or a call of a function or method declared `-> T?`? Stored into an
 * optional slot it is copied whole; wrapping it as a present value stored its
 * presence flag as the payload (`let v: i64? = f()` read 1 for f's 7, and 0
 * for null). */
static int is_opt_expr(Asm *a, Node *n) {
  if (!n) return 0;
  if (n->kind == ND_IDENT) {
    int i = local_idx(a, n->tok);
    return i >= 0 && a->lopt[i];
  }
  int mi;
  if (method_opt_ret(a, n, &mi)) return 1;
  if (str_method_res(a, n) == SR_OPT || is_map_get(a, n) || is_args_get(a, n)) return 1;
  if (is_catch_null(a, n)) return 1;
  int ofi;
  if (optmember_struct(a, n, &ofi)) return 1;
  return n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT &&
         local_idx(a, n->kids[0]->tok) < 0 && func_returns_opt(a, n->kids[0]->tok);
}

/* a print/println call on a capability receiver, e.g. ctx.io.println(x) */
static int gen_print(Asm *a, Node *call) {
  Node *callee = call->kids[0];
  /* `ctx.io.println(x)`, and also a bare `println(x)` (core profile) — unless
     the program defines a function of that name, which then wins */
  if (callee->kind == ND_IDENT) {
    for (int i = 0; i < a->nfn; i++)
      if (tok_eq(a->fnames[i], callee->tok)) return 0;
  } else if (callee->kind != ND_MEMBER) {
    return 0;
  }
  int nl, err = 0;
  if (name_is(callee->tok, "println")) nl = 1;
  else if (name_is(callee->tok, "print")) nl = 0;
  else if (name_is(callee->tok, "eprintln")) { nl = 1; err = 1; }
  else if (name_is(callee->tok, "eprint")) { nl = 0; err = 1; }
  else return 0;
  Node *arg = NULL;
  for (int i = 1; i < call->nkids; i++)
    if (call->kids[i]->kind == ND_ARG) { arg = call->kids[i]->kids[call->kids[i]->nkids - 1]; break; }
  if (reject_unprintable(a, arg)) return 1;
  /* an error value prints its name, as format("{}", e) renders it: it
     printed its code */
  int is_errv = arg && format_kind(a, arg) == FK_ERR;
  int is_str = arg && (is_errv || is_str_expr(a, arg));
  int is_bool = arg && !is_str && is_bool_expr(a, arg);
  int is_flt = arg && !is_str && !is_bool && expr_type(a, arg) == T_FLOAT;
  /* an unsigned value prints its full range (%llu), never as a negative */
  const NumK *pk = (arg && !is_str && !is_bool && !is_flt) ? num_of(a, arg) : NULL;
  int is_uns = pk && !pk->is_signed;
  if (arg) gen_borrow(a, arg); else { mov_imm(a, "x0", 0); is_str = 0; }
  if (is_errv) { /* the code in x0 → its name, from the table */
    a->used_errname = 1;
    bput(&a->text, "\tadrp\tx9, _opo_errnames@PAGE\n\tadd\tx9, x9, _opo_errnames@PAGEOFF\n");
    bput(&a->text, "\tldr\tx0, [x9, x0, lsl #3]\n");
  }
  if (is_bool) { /* swap the 0/1 for its name, then print it as a string */
    a->used_bool = 1;
    bput(&a->text, "\tadrp\tx9, Ltrue@PAGE\n\tadd\tx9, x9, Ltrue@PAGEOFF\n");
    bput(&a->text, "\tadrp\tx10, Lfalse@PAGE\n\tadd\tx10, x10, Lfalse@PAGEOFF\n");
    bput(&a->text, "\tcmp\tx0, #0\n\tcsel\tx0, x9, x10, ne\n");
    is_str = 1;
  }
  /* format ids: 0 %lld, 1 %lld\n, 2 %s, 3 %s\n, 4 %g, 5 %g\n, 6 %llu, 7 %llu\n */
  if (g_freestanding) { /* no printf: the UART routines (emit_bare_print_runtime) */
    if (is_str) bput(&a->text, "\tbl\t_opo_uart_puts\n");
    else if (is_flt) { a->used_bare_float = 1; bput(&a->text, "\tbl\tLopo_uart_putg\n"); }
    else { a->used_bare_int = 1; bfmt(&a->text, "\tbl\tLopo_uart_put%c\n", is_uns ? 'u' : 'i'); }
    if (nl) bput(&a->text, "\tmovz\tx1, #0x0900, lsl #16\n\tmovz\tw2, #10\n\tstrb\tw2, [x1]\n");
    return 1;
  }
  if (is_flt && !err) { /* rendered by _opo_g, as %g means (F48) */
    a->used_g = 1;
    bfmt(&a->text, "\tmov\tx0, #%d\n\tbl\t_opo_printg\n", nl);
    return 1;
  }
  if (is_flt) { /* to stderr: rendered into a buffer on the stack, then a string */
    a->used_g = 1;
    bput(&a->text, "\tsub\tsp, sp, #32\n\tmov\tx0, sp\n\tbl\t_opo_g\n");
    call_dprintf_err(a, nl ? 3 : 2);
    bput(&a->text, "\tadd\tsp, sp, #32\n");
    return 1;
  }
  /* a string of ours prints every byte, as many as its length (§5): printf's
     %s stopped at a 0 byte inside one (read from a file), as C's did (F51) */
  if (is_str && !is_errv && !is_bool && arg && is_str_expr(a, arg)) {
    a->used_strrt = 1;
    bfmt(&a->text, "\tmov\tx1, #%d\n\tmov\tx2, #%d\n\tbl\t_opo_puts\n", nl, err ? 2 : 1);
    return 1;
  }
  int fmt = is_str ? (nl ? 3 : 2) : is_uns ? (nl ? 7 : 6) : (nl ? 1 : 0);
  /* eprint/eprintln write to stderr, as in C; they went to stdout */
  if (err) call_dprintf_err(a, fmt);
  else call_printf(a, fmt, 0);
  return 1;
}

/* a call to a free function: f(args...) — args go to x0.. (int) / d0.. (float)
 * by class, coerced to each parameter's declared type. */
/* Sema binds every call it can resolve to its declaration (§7): named
 * arguments go to their parameters and omitted ones get their defaults, so a
 * call arrives here with one argument per parameter. A call sema could not
 * resolve — a method on a receiver whose type it cannot tell — is left as
 * written, and lowering it short would read the missing arguments from
 * whatever the registers held. `want` excludes the receiver. */
static int call_arity_ok(Asm *a, Node *call, Token name, int want) {
  int have = call_argc(call);
  if (have == want) return 1;
  char what[256];
  snprintf(what, sizeof what,
           "a call sema could not resolve whose arguments do not match "
           "(`%.*s` takes %d, this call passes %d; declare the receiver's type, "
           "`let r: T = ...`, so sema can fill in defaults)",
           name.len, name.start, want, have);
  unsupported(a, call->tok, what);
  return 0;
}

/* ---- calls to `@extern func` (F34) ------------------------------------- */

/* the body-less `@extern` declaration a direct call names, or NULL; a local
 * of the same name hides it */
static Node *extern_decl_of(Asm *a, Token name) {
  if (local_idx(a, name) >= 0 || !a->root) return NULL;
  for (int i = 0; i < a->root->nkids; i++) {
    Node *it = a->root->kids[i];
    if (it->kind == ND_FUNC && tok_eq(it->tok, name) && codegen_is_extern_decl(it))
      return it;
  }
  return NULL;
}

/* Does a value of type `t` cross into C code in the register the C calling
 * convention puts it in? An integer of any width, a bool, an f64, a string (a
 * NUL-terminated byte pointer here) and a pointer do. An f32 travels in an
 * s-register and a struct by value, both of which this backend never does. */
static int extern_type_ok(Node *t, int is_ret) {
  if (!t) return is_ret; /* void */
  if (t->kind == ND_TYPE_PTR) return 1;
  if (t->kind != ND_TYPE_NAME || t->nkids) return 0;
  if (int_k(t->tok) || type_is_bool(t) || type_is_string(t) || name_is(t->tok, "f64"))
    return 1;
  return is_ret && (name_is(t->tok, "void") || name_is(t->tok, "never"));
}

static int layout_is_c(Asm *a, Node *t);
static PtK manyptr_elem(Asm *a, Node *n);
/* a call to an `@extern` function: refuse what cannot be passed the C way */
static int extern_call_ok(Asm *a, Node *call, Node *ext) {
  if (g_freestanding) {
    unsupported(a, call->kids[0]->tok, "a call to an @extern function in a "
                                       "bare-metal image (no linker resolves its "
                                       "symbol)");
    return 0;
  }
  Node *ps = find_kid(ext, ND_PARAMS);
  int np = 0;
  for (int i = 0; ps && i < ps->nkids; i++) {
    np++;
    if (!extern_type_ok(decl_type(ps->kids[i]), 0)) {
      unsupported(a, ps->kids[i]->tok,
                  "an @extern parameter of this type (only integers, bool, f64, "
                  "strings and pointers are passed to outside code natively)");
      return 0;
    }
  }
  /* Outside code reads memory as C lays it out. A struct here keeps each
   * field in an 8-byte slot, and so does an array each element: a pointer to
   * such a struct, or into such an array of a narrower type, would hand it
   * memory it misreads (F2). A pointer to one scalar is the scalar. */
  for (int i = 0; ps && i < ps->nkids && i < call_argc(call); i++) {
    Node *pt = decl_type(ps->kids[i]), *v = call_arg_n(call, i);
    if (!type_is_ptr(pt) || !v) continue;
    if (!layout_is_c(a, pt->kids[0])) {
      unsupported(a, v->tok, "passing outside code a pointer to a struct (natively each field "
                             "is an 8-byte slot, not at C's offset)");
      return 0;
    }
    Node *e = v->kind == ND_UNARY && v->tok.kind == TOK_AMP && v->nkids ? v->kids[0] : NULL;
    PtK k = ptee_kind(a, pt->kids[0]);
    if (e && e->kind == ND_INDEX && !manyptr_elem(a, e).ok && k.size != 8) {
      unsupported(a, v->tok, "passing outside code a pointer into an array of a type narrower "
                             "than 8 bytes (natively each element is an 8-byte slot)");
      return 0;
    }
  }
  Node *ret = find_kid(ext, ND_RET);
  Node *rpt = ret && ret->nkids && type_is_ptr(ret->kids[0]) ? ret->kids[0] : NULL;
  if (rpt && !layout_is_c(a, rpt->kids[0])) {
    unsupported(a, call->kids[0]->tok, "a pointer to a struct from outside code (natively each "
                                       "field is an 8-byte slot, not at C's offset)");
    return 0;
  }
  if (np > 8 || !extern_type_ok(ret && ret->nkids ? ret->kids[0] : NULL, 1)) {
    unsupported(a, ext->tok,
                np > 8 ? "an @extern function of more than 8 parameters"
                       : "an @extern result of this type (only integers, bool, "
                         "f64, strings and pointers come back from outside code "
                         "natively)");
    return 0;
  }
  return 1;
}

/* C leaves the bits above a narrow result undefined; this backend holds every
 * value in its canonical 64-bit form, so extend it (a bool is its low byte) */
static void extern_result(Asm *a, Node *ext) {
  Node *ret = find_kid(ext, ND_RET);
  Node *rt = ret && ret->nkids ? ret->kids[0] : NULL;
  if (!rt) return;
  if (type_is_bool(rt)) bput(&a->text, "\tand\tx0, x0, #0xff\n");
  else emit_narrow(a, type_nty(rt));
}

/* the builtins (§15, §17) that have no native lowering yet */
static int native_lacks_builtin(Token name) {
  static const char *const names[] = {"ptrFromInt", "intFromPtr", "fence", "volatileLoad",
                                      "volatileStore", "bitCast", "sizeOf", "alignOf",
                                      "typeInfo", "assert", "fieldCount", "typeName"};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    if (name_is(name, names[i])) return 1;
  return 0;
}

static int ptr_sink_ok(Asm *a, Node *dt, Node *v);
/* the declared type of the parameter argument `argn` of `call` binds to
 * (a method's receiver not counted), or NULL */
static Node *call_param_type(Asm *a, Node *call, int argn) {
  Node *c = call->kids[0], *fn = NULL;
  for (int i = 0; a->root && i < a->root->nkids && !fn; i++) {
    Node *it = a->root->kids[i];
    if (c->kind == ND_IDENT && it->kind == ND_FUNC && tok_eq(it->tok, c->tok)) fn = it;
    if (c->kind == ND_MEMBER && (it->kind == ND_STRUCT || it->kind == ND_EXTEND) &&
        tok_eq(it->tok, recv_type(a, c->kids[0]))) /* an `extend`'s methods too */
      for (int j = 0; j < it->nkids; j++)
        if (it->kids[j]->kind == ND_FUNC && tok_eq(it->kids[j]->tok, c->tok)) fn = it->kids[j];
  }
  Node *ps = fn ? find_kid(fn, ND_PARAMS) : NULL;
  if (!ps) return NULL;
  int k = argn + (c->kind == ND_MEMBER && ps->nkids && name_is(ps->kids[0]->tok, "self"));
  return k < ps->nkids ? decl_type(ps->kids[k]) : NULL;
}
/* a slice argument: {ptr, len} → x0, x1 (an array literal built in the
 * parameter's element type, so a `[]f32` one holds singles) */
static void gen_slice_arg(Asm *a, Node *call, int argn, Node *v) {
  if (v->kind == ND_ARRAYLIT) gen_arraylit_temp(a, v, slice_elem_type(call_param_type(a, call, argn)));
  else gen_slice(a, v);
}
/* An argument for an `S?` parameter: x0 = has, x1 = the address of the S
 * (the callee copies it in) — null, another `S?`, or an S, present */
static int gen_optstruct_arg(Asm *a, Node *v, StructI *os) {
  if (v->kind == ND_NULLLIT) {
    bput(&a->text, "\tmov\tx0, #0\n\tmov\tx1, #0\n");
    return 1;
  }
  if (opt_struct(a, v) == os) { gen_optional(a, v); return 1; }
  if (struct_find(a, expr_struct(a, v)) == os) {
    load_struct_addr(a, v);
    bput(&a->text, "\tmov\tx1, x0\n\tmov\tx0, #1\n");
    return 1;
  }
  unsupported(a, v->tok, "this value for an optional struct parameter");
  return 0;
}
static void gen_call_func(Asm *a, Node *call) {
  /* only a direct call to a named function lowers to `bl _name`; a method call
   * here (try s.toFloat(), catch on p.area()) used to branch to an unrelated
   * or undefined symbol */
  if (call->kind != ND_CALL || call->nkids == 0 || call->kids[0]->kind != ND_IDENT) {
    unsupported(a, call->tok, "try/catch on a method call");
    return;
  }
  Node *callee = call->kids[0];
  unsigned char *pf = NULL;
  int nfp = 0, known = 0;
  /* a local of the same name hides the function: a function value (§7) is
   * called through its code address, a lambda straight at its function with
   * what it captured ahead of the arguments */
  int cli = local_idx(a, callee->tok);
  Node *cft = cli >= 0 ? a->lfnt[cli] : NULL;
  LamI *clam = cli >= 0 && a->llam[cli] ? &a->lams[a->llam[cli] - 1] : NULL;
  unsigned char cpf[8] = {0};
  if (cli >= 0 && !cft) {
    unsupported(a, callee->tok, "a call of this value");
    return;
  }
  if (cft) {
    Node *rt = NULL;
    for (int k = 0; k < cft->nkids; k++) {
      Node *t = cft->kids[k];
      if (t->kind == ND_RET) { rt = t->nkids ? t->kids[0] : NULL; continue; }
      if (nfp < 8) cpf[nfp] = type_is_float(t) || type_is_float_opt(t);
      nfp++;
    }
    if (rt && (rt->kind != ND_TYPE_NAME || is_agg_type(a, rt->tok))) {
      unsupported(a, callee->tok, "a call through a function value that returns this type");
      return;
    }
    pf = cpf;
    if (!call_arity_ok(a, call, callee->tok, nfp)) return;
  }
  for (int i = 0; cli < 0 && i < a->nfn; i++)
    if (tok_eq(a->fnames[i], callee->tok)) { pf = a->fpf[i]; nfp = a->fnp[i]; known = 1; }
  if (known && !call_arity_ok(a, call, callee->tok, nfp))
    return;
  Node *ext = extern_decl_of(a, callee->tok);
  if (ext && !extern_call_ok(a, call, ext)) return;
  /* a builtin this backend has no lowering for went out as `bl _ptrFromInt`
   * and failed at link time with no location (F2): refuse it here */
  if (!known && !ext && local_idx(a, callee->tok) < 0 && native_lacks_builtin(callee->tok)) {
    char msg[96];
    snprintf(msg, sizeof(msg), "the `%.*s` builtin", callee->tok.len, callee->tok.start);
    unsupported(a, callee->tok, msg);
    return;
  }
  call_sret_release(a, call);
  /* flat list of pushed words, each with its destination register + class */
  int wreg[32], wf[32], nw = 0, ii = 0, fi = 0, argn = 0;
  for (int i = 0; clam && i < clam->ncap; i++) { /* captures: the first int args */
    bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", a->offs[cli] + 8 * i);
    push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
  }
  for (int i = 1; i < call->nkids; i++) {
    if (call->kids[i]->kind != ND_ARG) continue;
    Node *v = call->kids[i]->kids[call->kids[i]->nkids - 1];
    if (!ptr_sink_ok(a, call_param_type(a, call, argn), v)) return;
    /* an `S?` → 2 int regs {has, &S}; through a function value or a lambda,
     * as its type says (the function it holds takes it that way) */
    Node *cpt = NULL;
    for (int k = 0, j = 0; cft && k < cft->nkids && !cpt; k++)
      if (cft->kids[k]->kind != ND_RET && j++ == argn) cpt = cft->kids[k];
    StructI *pos = opt_struct_type(a, cft ? cpt : call_param_type(a, call, argn));
    if (pos) {
      if (!gen_optstruct_arg(a, v, pos)) return;
      push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
      bput(&a->text, "\tmov\tx0, x1\n"); push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
      argn++;
      continue;
    }
    if (is_slice_expr(a, v, NULL, NULL)) { /* slice → 2 int regs {ptr,len} */
      gen_slice_arg(a, call, argn, v); /* ptr→x0, len→x1 */
      push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
      bput(&a->text, "\tmov\tx0, x1\n"); push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
    } else if (list_elem(a, v) || is_map_expr(a, v)) { /* a List → 3 int regs, by value */
      gen_list(a, v);
      push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
      bput(&a->text, "\tmov\tx0, x1\n"); push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
      bput(&a->text, "\tmov\tx0, x2\n"); push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
    } else {
      if (is_opt_expr(a, v)) { /* a parameter is one word here: it would get the flag */
        unsupported(a, v->tok, "passing an optional value as an argument");
        return;
      }
      int ag = is_agg_type(a, expr_struct(a, v));
      int f = ag ? 0 : (pf && argn < 8 && argn < nfp) ? pf[argn] : (expr_type(a, v) == T_FLOAT);
      if (ag) load_struct_addr(a, v);
      else if (!f && a->arc && is_str_expr(a, v)) nstr_arg(a, v); /* the callee borrows it */
      else gen_as(a, v, f ? T_FLOAT : T_INT);
      if (f) { push_d0(a); wreg[nw] = fi++; wf[nw++] = 1; }
      else { push_x0(a); wreg[nw] = ii++; wf[nw++] = 0; }
    }
    argn++;
  }
  if (cft && (ii > 8 || fi > 8)) {
    unsupported(a, callee->tok, "a call through a function value with this many arguments");
    return;
  }
  for (int i = nw - 1; i >= 0; i--)
    bfmt(&a->text, "\tldr\t%c%d, [sp], #16\n", wf[i] ? 'd' : 'x', wreg[i]);
  if (clam && clam->ncap) { /* its captures cannot change: call it straight */
    bfmt(&a->text, "\tbl\t_%.*s\n", clam->fn->tok.len, clam->fn->tok.start);
    return;
  }
  if (cft) {
    bfmt(&a->text, "\tldr\tx9, [x29, #%d]\n\tblr\tx9\n", a->offs[cli]);
    return;
  }
  if (!ext) emit_sret_x8(a, call);
  bfmt(&a->text, "\tbl\t_%.*s\n", callee->tok.len, callee->tok.start);
  if (ext) extern_result(a, ext);
  if (ext && a->arc) { /* a string from C has no header: copy it into one of ours */
    Node *er = find_kid(ext, ND_RET);
    if (er && er->nkids && type_is_string(er->kids[0])) {
      a->used_strrt = 1;
      bput(&a->text, "\tbl\t_opo_str_from_c\n");
    }
  }
}

/* a method call: recv.method(args) — self address in x0, then args by class
 * as a free function's are (a struct by its address, a slice as {ptr,len}:
 * passed as one word, a slice argument handed over only its pointer). A
 * static call, `Rect.square(5)`, has no receiver to pass. */
static void gen_method_call(Asm *a, Node *call) {
  Node *callee = call->kids[0];
  Node *recv = callee->kids[0];
  Token st = recv_type(a, recv);
  unsigned char *pf = NULL;
  int mnp = 0;
  StructI *s = methods_find(a, st);
  int known = 0, has_self = 1;
  if (s) for (int i = 0; i < s->nm; i++)
    if (tok_eq(s->methods[i], callee->tok)) {
      pf = s->mpf[i]; mnp = s->mnp[i]; known = 1; has_self = s->mself[i];
    }
  if (!known) {
    unsupported(a, callee->tok, "this method call");
    return;
  }
  /* `P.origin()` names the type, not a value: a method without `self`, or
   * one whose `self` is the first argument (`P.sum(p, 4)`, as in C) */
  int on_type = recv->kind == ND_IDENT && local_idx(a, recv->tok) < 0;
  int first = 1; /* the first argument node */
  if (on_type && has_self) {
    while (first < call->nkids && call->kids[first]->kind != ND_ARG) first++;
    if (first == call->nkids) { unsupported(a, callee->tok, "this method call"); return; }
    recv = call->kids[first]->kids[call->kids[first]->nkids - 1];
    first++;
    if (!tok_eq(recv_type(a, recv), st)) { unsupported(a, recv->tok, "this receiver"); return; }
  }
  /* the receiver, if any, is passed as the first argument */
  if (!call_arity_ok(a, call, callee->tok, mnp - (has_self && !on_type))) return;
  call_sret_release(a, call);
  int wreg[32], wf[32], nw = 0, ii = 0, fi = 0;
  if (has_self) { /* self: int arg 0, a struct's address or an enum case */
    if (!expr_struct(a, recv).len) gen_expr(a, recv);
    else load_struct_addr(a, recv);
    push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
  }
  int pidx = has_self;
  for (int i = first; i < call->nkids; i++) {
    if (call->kids[i]->kind != ND_ARG) continue;
    Node *v = call->kids[i]->kids[call->kids[i]->nkids - 1];
    if (!ptr_sink_ok(a, call_param_type(a, call, pidx - has_self), v)) return;
    if (nw >= 30) { unsupported(a, v->tok, "a call with this many arguments"); return; }
    StructI *pos = opt_struct_type(a, call_param_type(a, call, pidx - has_self));
    if (pos) { /* an `S?` → 2 int regs {has, &S} */
      if (!gen_optstruct_arg(a, v, pos)) return;
      push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
      bput(&a->text, "\tmov\tx0, x1\n"); push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
      pidx++;
      continue;
    }
    if (list_elem(a, v) || is_map_expr(a, v)) { /* a List or Map: 3 int regs, by value */
      gen_list(a, v);
      push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
      bput(&a->text, "\tmov\tx0, x1\n"); push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
      bput(&a->text, "\tmov\tx0, x2\n"); push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
      pidx++;
      continue;
    }
    if (is_slice_expr(a, v, NULL, NULL)) { /* slice → 2 int regs {ptr,len} */
      gen_slice_arg(a, call, pidx - has_self, v);
      push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
      bput(&a->text, "\tmov\tx0, x1\n"); push_x0(a); wreg[nw] = ii++; wf[nw++] = 0;
    } else {
      if (is_opt_expr(a, v)) {
        unsupported(a, v->tok, "passing an optional value as an argument");
        return;
      }
      int ag = is_agg_type(a, expr_struct(a, v));
      int f = ag ? 0 : (pf && pidx < 8 && pidx < mnp) ? pf[pidx] : (expr_type(a, v) == T_FLOAT);
      if (ag) load_struct_addr(a, v);
      else if (!f && a->arc && is_str_expr(a, v)) nstr_arg(a, v); /* the callee borrows it */
      else gen_as(a, v, f ? T_FLOAT : T_INT);
      if (f) { push_d0(a); wreg[nw] = fi++; wf[nw++] = 1; }
      else { push_x0(a); wreg[nw] = ii++; wf[nw++] = 0; }
    }
    pidx++;
  }
  if (ii > 8) { unsupported(a, call->tok, "a method call passing more than 8 integer words"); return; }
  for (int i = nw - 1; i >= 0; i--)
    bfmt(&a->text, "\tldr\t%c%d, [sp], #16\n", wf[i] ? 'd' : 'x', wreg[i]);
  emit_sret_x8(a, call);
  bfmt(&a->text, "\tbl\t_%.*s_%.*s\n", st.len, st.start, callee->tok.len, callee->tok.start);
}

/* the struct/tagged type name of a struct-valued expression, or {0} */
static Token struct_value_type(Asm *a, Node *n) {
  if (n->kind == ND_STRUCTLIT && n->nkids > 0) return n->kids[0]->tok;
  /* two pointers are equal when they hold one address, as in C */
  if (ptr_tnode(a, n)) return (Token){0};
  Token t = expr_struct(a, n);
  if (t.len && (struct_find(a, t) || tagged_find(a, t))) return t;
  return (Token){0};
}

/* can values of struct `s` be compared field by field? A scalar (a number,
 * a bool, a plain enum), a string or a nested struct of those can; anything
 * else (sema already refuses an optional or an array, E0014) cannot */
static int struct_eq_ok(Asm *a, StructI *s, int depth) {
  for (int i = 0; s && depth < 16 && i < s->nf; i++) {
    Node *t = s->ftype[i];
    if (type_struct(a, t)) {
      if (!struct_eq_ok(a, type_struct(a, t), depth + 1)) return 0;
      continue;
    }
    if (!t || t->kind != ND_TYPE_NAME || t->nkids || tagged_find(a, t->tok)) return 0;
  }
  return s && depth < 16;
}
/* compare the fields of two values of struct `s`, at [sp, #16] and [sp]
 * plus `base` bytes, branching to Lsq<fal> at the first that differs: a
 * nested struct field by field, a float as a float, a string by contents */
static void emit_struct_eq_fields(Asm *a, StructI *s, long base, int fal) {
  for (int i = 0; i < s->nf; i++) {
    long fo = base + field_byte_off(a, s, i);
    if (type_struct(a, s->ftype[i])) {
      emit_struct_eq_fields(a, type_struct(a, s->ftype[i]), fo, fal);
      continue;
    }
    bput(&a->text, "\tldr\tx3, [sp, #16]\n");
    if (s->ffloat[i]) {
      emit_mem(a, "ldr", "d0", "x3", fo);
      bput(&a->text, "\tldr\tx3, [sp]\n");
      emit_mem(a, "ldr", "d1", "x3", fo);
      bfmt(&a->text, "\tfcmp\td0, d1\n\tb.ne\tLsq%d\n", fal);
    } else {
      emit_mem(a, "ldr", "x0", "x3", fo);
      bput(&a->text, "\tldr\tx3, [sp]\n");
      emit_mem(a, "ldr", "x1", "x3", fo);
      if (s->fstr[i]) { /* strcmp's int result, up to bit 63 (see string `==`) */
        bfmt(&a->text, "\tbl\t%s\n\tmov\tx1, #32\n\tlsl\tx0, x0, x1\n\tcmp\tx0, #0\n",
             str_cmp_fn(a));
      } else {
        bput(&a->text, "\tcmp\tx0, x1\n");
      }
      bfmt(&a->text, "\tb.ne\tLsq%d\n", fal);
    }
  }
}
/* `a == b` / `a != b` on two struct values: field-wise structural equality,
 * recursing into nested structs, on any struct value (a local, a field, an
 * element, a call's result, a literal), as the C backend compares them.
 * Natively a nested field or an operand that was not a local was E9001. */
static void gen_struct_eq(Asm *a, Node *n, Token sa, Token sb) {
  Node *l = n->kids[0], *r = n->kids[1];
  StructI *s = sa.len && sb.len && tok_eq(sa, sb) ? struct_find(a, sa) : NULL;
  if (!s) {
    unsupported(a, n->tok, "comparing these struct values");
    return;
  }
  if (!struct_eq_ok(a, s, 0)) {
    unsupported(a, n->tok, "comparing structs with a field of this type");
    return;
  }
  int fal = a->label++, end = a->label++;
  load_struct_addr(a, l); push_x0(a); /* &lhs at [sp, #16] */
  load_struct_addr(a, r); push_x0(a); /* &rhs at [sp]     */
  emit_struct_eq_fields(a, s, 0, fal);
  int eq = n->tok.kind == TOK_EQEQ;
  bfmt(&a->text, "\tmov\tx0, #%d\n\tb\tLsq%d\n", eq ? 1 : 0, end);
  bfmt(&a->text, "Lsq%d:\n\tmov\tx0, #%d\n", fal, eq ? 0 : 1);
  bfmt(&a->text, "Lsq%d:\n\tadd\tsp, sp, #32\n", end);
}

/* ------------------------------------------------------------------ */
/* ARC for strings (§11a) — see the C backend for the ownership rules.  */
/* ------------------------------------------------------------------ */
static void gen_expr_node(Asm *a, Node *n);
static Token tmp_name(void) { return tok_lit("strtmp#"); }
static int is_opt_expr(Asm *a, Node *n);
static int func_returns_opt(Asm *a, Token name);
static Node *extern_decl_of(Asm *a, Token name);
/* a kind of expression that can be a string worth a look */
static int nstr_candidate(NodeKind k) {
  return k == ND_IDENT || k == ND_MEMBER || k == ND_INDEX || k == ND_CALL || k == ND_IF ||
         k == ND_SWITCH || k == ND_LOOP || k == ND_TRY || k == ND_CATCH || k == ND_ORELSE ||
         k == ND_UNARY; /* `*p` of a `*string` */
}
/* a call to a function of this program that returns a string with a
 * reference of its own (an @extern one's result is copied into a fresh one) */
static int nstr_fresh_call(Asm *a, Node *call) {
  if (call->kind != ND_CALL) return 0;
  Node *c = call->kids[0];
  if (c->kind == ND_IDENT) {
    if (name_is(c->tok, "format") && local_idx(a, c->tok) < 0) return 1;
    Node *lr;
    if (local_call(a, call, &lr)) return type_is_string(lr); /* as a function's */
    return func_returns_string(a, c->tok);
  }
  if (c->kind == ND_MEMBER) {
    if (str_method_res(a, call) == SR_STR || is_str_join(a, call) || is_fs_read(a, call) ||
        is_from_bytes(a, call))
      return 1;
    int isf = 0, iss = 0;
    method_ret(a, recv_type(a, c->kids[0]), c->tok, &isf, &iss);
    return iss;
  }
  return 0;
}
/* does this string expression hand over a reference of its own? An if,
 * switch, orelse or catch value of type string is emitted with each arm
 * owned, so it does too. */
static int nstr_fresh(Asm *a, Node *n) {
  switch (n->kind) {
    case ND_CALL: return nstr_fresh_call(a, n);
    case ND_IF: case ND_SWITCH: case ND_ORELSE: return is_str_expr(a, n);
    case ND_INDEX: /* `s[lo..<hi]` is a fresh string; a []string element is not */
      return n->nkids > 1 && n->kids[1]->kind == ND_RANGE && is_str_expr(a, n);
    case ND_TRY: return nstr_fresh_call(a, n->kids[0]);
    case ND_CATCH: /* the handler's value is owned too, a block's included */
      return is_str_expr(a, n) && nstr_fresh_call(a, n->kids[0]);
    default: return 0;
  }
}
static void emit_retain(Asm *a) { a->used_strrt = 1; bput(&a->text, "\tbl\t_opo_str_retain\n"); }
/* x0 (owned) goes into an owning slot, whose old string is released */
static void store_owned(Asm *a, int off) {
  a->used_strrt = 1;
  bput(&a->text, "\tstr\tx0, [sp, #-16]!\n");
  bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", off);
  bput(&a->text, "\tbl\t_opo_str_release\n\tldr\tx0, [sp], #16\n");
  bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off);
}
/* store_owned into local `li`'s slot, a global's included */
static void store_owned_li(Asm *a, int li) {
  if (li < 0 || !a->lglob[li]) { store_owned(a, loff(a, li)); return; }
  a->used_strrt = 1;
  bput(&a->text, "\tstr\tx0, [sp, #-16]!\n");
  emit_local_ldst(a, "ldr", "x0", li, 0);
  bput(&a->text, "\tbl\t_opo_str_release\n\tldr\tx0, [sp], #16\n");
  emit_local_ldst(a, "str", "x0", li, 0);
}
/* a fresh string read only by its statement waits in its own slot until the
 * same expression runs again, or the function returns */
static void nstr_park(Asm *a, Node *n) {
  int li = decl_find(a, n, tmp_name());
  if (li < 0) return;
  store_owned(a, a->offs[li]);
  for (int i = 0; i < a->npend; i++) if (a->pend[i] == li) return;
  if (a->npend < MAXLOCAL) a->pend[a->npend++] = li;
}
static void gen_expr(Asm *a, Node *n) {
  int mode = a->smode;
  a->smode = SM_OWN; /* sub-expressions start from the default */
  if (mode != SM_RAW && a->arc && nstr_candidate(n->kind) && is_str_expr(a, n)) {
    int fresh = nstr_fresh(a, n);
    gen_expr_node(a, n);
    if (mode == SM_OWN && !fresh) emit_retain(a);
    else if (mode == SM_BORROW && fresh) nstr_park(a, n);
    return;
  }
  gen_expr_node(a, n);
}
static void gen_raw(Asm *a, Node *n) { a->smode = SM_RAW; gen_expr(a, n); }
static void gen_borrow(Asm *a, Node *n) { a->smode = SM_BORROW; gen_expr(a, n); }
/* a string the consumer keeps (it knows the value is one) */
static void nstr_own(Asm *a, Node *e) {
  if (!a->arc) { gen_expr(a, e); return; }
  int k = e->kind == ND_STRING || nstr_fresh(a, e);
  gen_raw(a, e);
  if (!k) emit_retain(a);
}
/* An argument to a function of this program, which borrows it. A field or an
 * element is retained and parked for the statement: the callee could
 * overwrite the place it was read from while it still uses the value. */
static void nstr_arg(Asm *a, Node *v) {
  if (!a->arc || !is_str_expr(a, v) || v->kind == ND_IDENT || v->kind == ND_STRING ||
      nstr_fresh(a, v) || decl_find(a, v, tmp_name()) < 0) {
    gen_borrow(a, v);
    return;
  }
  gen_raw(a, v);
  emit_retain(a);
  nstr_park(a, v);
}

/* x0 = the address of function `name` (a function value, §7) */
static void emit_fn_addr(Asm *a, Token name) {
  bfmt(&a->text, "\tadrp\tx0, _%.*s@PAGE\n\tadd\tx0, x0, _%.*s@PAGEOFF\n", name.len,
       name.start, name.len, name.start);
}
/* An untyped top-level `const` (§3, §13) read where sema left the name — one
 * a `comp if` branch declares (`CACHE_LINE`): the compile-time value the
 * interpreter gives it, as the C backend's constant has. A typed one, or one
 * it cannot evaluate, is not folded here. */
static int top_const_value(Asm *a, Node *id, CTVal *out) {
  if (id->kind != ND_IDENT || local_idx(a, id->tok) >= 0 || !a->root) return 0;
  for (int i = 0; i < a->root->nkids; i++) {
    Node *d = a->root->kids[i];
    if (d->kind != ND_VARDECL || !(d->flags & F_CONST) || !tok_eq(d->tok, id->tok)) continue;
    if (decl_type(d) || fn_type_kid(d) || !vardecl_init(d)) return 0;
    *out = comptime_eval(a->root, id);
    return out->ok;
  }
  return 0;
}

/* `fieldCount(T)` and `typeName(T)` (§13) over a bare type name, as the C
 * backend has them (`sizeOf`/`alignOf` are gen_ptr_builtin's, by c_layout);
 * 0 when `call` is neither */
static int is_reflect_call(Node *call) {
  if (call->kind != ND_CALL || call->kids[0]->kind != ND_IDENT || call_argc(call) != 1) return 0;
  Token t = call->kids[0]->tok;
  Node *arg = call_arg_n(call, 0);
  return arg && arg->kind == ND_IDENT && (name_is(t, "fieldCount") || name_is(t, "typeName"));
}
static void gen_reflect(Asm *a, Node *call) {
  Token t = call->kids[0]->tok, ty = call_arg_n(call, 0)->tok;
  if (name_is(t, "typeName")) { /* the name as written: a literal */
    char *q = afmt("\"%.*s\"", ty.len, ty.start);
    Token lit = ty;
    lit.kind = TOK_STRING;
    lit.start = q;
    lit.len = (int)strlen(q);
    load_str_addr(a, emit_string(a, lit));
    return;
  }
  if (name_is(t, "fieldCount")) { /* a struct's fields; 0 for anything else */
    int nf = 0;
    for (int i = 0; a->root && i < a->root->nkids; i++) {
      Node *st = a->root->kids[i];
      if (st->kind != ND_STRUCT || !tok_eq(st->tok, ty)) continue;
      for (int f = 0; f < st->nkids; f++) nf += st->kids[f]->kind == ND_FIELD;
      break;
    }
    mov_imm(a, "x0", nf);
    return;
  }
}

/* Is `name`, read as a value, a function of this program (not a local)? */
static int is_fn_value_name(Asm *a, Token name) {
  if (local_idx(a, name) >= 0) return 0;
  for (int i = 0; i < a->nfn; i++)
    if (tok_eq(a->fnames[i], name)) return !extern_decl_of(a, name);
  return 0;
}

/* a trap reporting `what` at node `n`'s place in the .opo source (an
 * imported function's, its own module) — the C backend's message */
static void emit_trap_at(Asm *a, const char *what, Node *n) {
  char loc[512];
  trap_loc(a, n->tok, loc, sizeof(loc));
  char *msg = afmt("opossum: %s at %s", what, loc);
  emit_trap_msg(a, msg);
  free(msg);
}

/* ---- pointer expressions (§11d, §15, F2) ---------------------------------- */

/* a top-level `const P: *T = ptrFromInt(n)`: a constant address, no storage */
static Node *top_ptr_const(Asm *a, Token name, Node **init) {
  for (int i = 0; a->root && i < a->root->nkids; i++) {
    Node *it = a->root->kids[i];
    if (it->kind != ND_VARDECL || !(it->flags & F_CONST) || !tok_eq(it->tok, name)) continue;
    Node *t = decl_type(it);
    if (!type_is_ptr(t)) return NULL;
    if (init) *init = vardecl_init(it);
    return t;
  }
  return NULL;
}
/* `bitCast(v, T)`'s T, or NULL */
static Node *bitcast_type(Node *n) {
  if (n->kind != ND_CALL || n->kids[0]->kind != ND_IDENT || !name_is(n->kids[0]->tok, "bitCast") ||
      call_argc(n) != 2)
    return NULL;
  Node *t = call_arg_n(n, 1);
  return t && t->kind == ND_IDENT ? tok_tnode(t->tok) : NULL;
}

/* Is a `T` laid out here as C lays it out? A scalar is accessed at its own
 * width wherever it lives. A struct keeps each field in an 8-byte slot, which
 * is C's layout only when every field is an 8-byte scalar. */
static int layout_is_c(Asm *a, Node *t) {
  if (!t || t->kind != ND_TYPE_NAME || t->nkids) return 1;
  if (tagged_find(a, t->tok)) return 0;
  StructI *s = struct_find(a, t->tok);
  if (!s) return 1;
  for (int f = 0; f < s->nf; f++) {
    Node *ft = s->ftype[f];
    const NumK *k = ft && ft->kind == ND_TYPE_NAME ? numk(ft->tok) : NULL;
    if (!(type_is_ptr(ft) || type_is_string(ft) || (k && k->bits == 64))) return 0;
  }
  return 1;
}
static int is_ptr_from_int(Node *v) {
  return v && v->kind == ND_CALL && v->kids[0]->kind == ND_IDENT &&
         name_is(v->kids[0]->tok, "ptrFromInt");
}
/* A pointer value `v` going where a `dt` is declared (a binding, an argument,
 * a field, a result). Two pointers would read memory other than C does:
 * `ptrFromInt` to a struct whose fields C packs tighter than these 8-byte
 * slots, and a `[*]T` over this program's own storage, whose elements are
 * 8-byte slots where `m[i]` steps by C's sizeOf(T). Both are refused. */
static int ptr_sink_ok(Asm *a, Node *dt, Node *v) {
  if (!type_is_ptr(dt) || !v) return 1;
  Node *pe = dt->kids[0];
  if (is_ptr_from_int(v)) {
    if (!layout_is_c(a, pe)) {
      unsupported(a, v->tok, "a pointer to a struct made from an address (natively each field "
                             "is an 8-byte slot, not at C's offset)");
      return 0;
    }
    return 1;
  }
  if (dt->kind == ND_TYPE_MANYPTR) {
    PtK k = ptee_kind(a, pe);
    Node *vt = ptr_tnode(a, v);
    if ((k.size != 8 || !k.ok) && !(vt && vt->kind == ND_TYPE_MANYPTR)) {
      unsupported(a, v->tok, "a `[*]T` of a type narrower than 8 bytes over this program's own "
                             "storage (an element is an 8-byte slot here)");
      return 0;
    }
  }
  return 1;
}
/* x0 = the address of `m[i]`, `m` a many-item pointer: C's stride */
static void gen_manyptr_elem_addr(Asm *a, Node *e, PtK k) {
  gen_expr(a, e->kids[0]);
  push_x0(a);
  gen_as(a, e->kids[1], T_INT);
  bput(&a->text, "\tmov\tx1, x0\n\tldr\tx0, [sp], #16\n");
  int sh = k.size == 8 ? 3 : k.size == 4 ? 2 : k.size == 2 ? 1 : 0;
  if (sh) bfmt(&a->text, "\tadd\tx0, x0, x1, lsl #%d\n", sh);
  else bput(&a->text, "\tadd\tx0, x0, x1\n");
}
/* `m[i]` with `m: [*]T`: T's kind, or !ok when `n` is no such index */
static PtK manyptr_elem(Asm *a, Node *n) {
  PtK k = {0};
  if (n->kind != ND_INDEX || n->nkids < 2 || n->kids[1]->kind == ND_RANGE) return k;
  Node *pt = ptr_tnode(a, n->kids[0]);
  if (!pt || pt->kind != ND_TYPE_MANYPTR) return k;
  k = ptee_kind(a, pt->kids[0]);
  if (!k.ok || k.st.len) { k.ok = 0; k.size = -1; } /* an index it cannot do */
  return k;
}

/* x0 = the address of the place `e` (`&e`). A store through the pointer
 * writes only the pointee's width, into the low bytes of an 8-byte slot: right
 * for every type whose slot is that value zero-extended. A signed narrow local
 * is re-extended wherever it is read (laddr); a signed narrow field or element,
 * or an `f32` (held as an f64), is refused rather than left half-written. */
static void gen_addr(Asm *a, Node *e, Token at) {
  if (e->kind == ND_UNARY && e->tok.kind == TOK_STAR && e->nkids) { /* `&*p` is `p` */
    gen_expr(a, e->kids[0]);
    return;
  }
  PtK mk = manyptr_elem(a, e); /* `&m[i]`: memory a `[*]T` reaches, laid out as C's */
  if (mk.ok) { gen_manyptr_elem_addr(a, e, mk); return; }
  if (mk.size < 0) { unsupported(a, at, "indexing a `[*]T` of this type"); return; }
  int local = e->kind == ND_IDENT || e->kind == ND_SELF;
  Node *t = place_tnode(a, e);
  PtK k = ptee_kind(a, t);
  if (!k.ok || (!local && k.st.len && e->kind != ND_MEMBER && e->kind != ND_INDEX)) {
    unsupported(a, at, "taking the address of this value");
    return;
  }
  if (k.isf && k.size == 4) {
    unsupported(a, at, "taking the address of an `f32` (it is held as an f64)");
    return;
  }
  if (!local && k.sign && !k.isf && k.size < 8) {
    unsupported(a, at, "taking the address of a signed field or element narrower than 64 bits "
                       "(it is held in a 64-bit slot)");
    return;
  }
  if (e->kind == ND_INDEX && k.isstr) { /* a store through it would release the old one */
    unsupported(a, at, "taking the address of a string element");
    return;
  }
  if (local) {
    int li = local_idx(a, e->kind == ND_SELF ? tok_lit("self") : e->tok);
    if (li < 0) { unsupported(a, at, "taking the address of this variable"); return; }
    if (a->lglob[li]) { /* a top-level `var`: its label (read back unextended elsewhere) */
      if (k.sign && !k.isf && k.size < 8) {
        unsupported(a, at, "taking the address of a signed top-level variable narrower than "
                           "64 bits (it is held in a 64-bit slot)");
        return;
      }
      emit_local_addr(a, li, "x0");
      return;
    }
    /* a struct parameter (and `self`) is passed by address: the slot holds it */
    if (a->lptr[li] && !a->lptrt[li]) bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", a->offs[li]);
    else bfmt(&a->text, "\tadd\tx0, x29, #%d\n", a->offs[li]);
    return;
  }
  if (e->kind == ND_MEMBER) {
    StructI *s = struct_find(a, expr_struct(a, e->kids[0]));
    int fi = s ? field_index(s, e->tok) : -1;
    if (fi < 0) { unsupported(a, at, "taking the address of this field"); return; }
    load_struct_addr(a, e->kids[0]);
    emit_add_off(a, "x0", field_byte_off(a, s, fi));
    return;
  }
  if (e->kind == ND_INDEX && e->nkids > 1 && e->kids[1]->kind != ND_RANGE &&
      list_elem(a, e->kids[0])) { /* in a List's storage (an append may move it, as in C) */
    list_elem_addr(a, e);
    return;
  }
  if (e->kind == ND_INDEX && e->nkids > 1 && e->kids[1]->kind != ND_RANGE &&
      !ptr_tnode(a, e->kids[0]) && is_slice_expr(a, e->kids[0], NULL, NULL) &&
      !is_str_expr(a, e->kids[0])) {
    gen_slice(a, e->kids[0]); /* x0 = ptr, x1 = len */
    bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n");
    gen_expr(a, e->kids[1]);
    bput(&a->text, "\tmov\tx2, x0\n\tldp\tx0, x1, [sp], #16\n");
    emit_index_check(a, "x2", "x1", e->tok);
    int ew = slice_stride(a, e->kids[0]); /* a struct element is its words */
    if (ew == 1) bput(&a->text, "\tadd\tx0, x0, x2, lsl #3\n");
    else {
      mov_imm(a, "x9", (long long)ew * 8);
      bput(&a->text, "\tmul\tx2, x2, x9\n\tadd\tx0, x0, x2\n");
    }
    return;
  }
  unsupported(a, at, "taking the address of this value");
}

/* the pointee of a dereference, or of an untyped address read by a volatile
 * builtin: C reads a `void *` as a 64-bit word there */
static PtK deref_kind(Asm *a, Node *t, int vol) {
  PtK k = ptee_kind(a, t);
  if (!t && vol) { k.ok = 1; k.size = 8; }
  return k;
}

/* `*p` / `volatileLoad(p)`: the pointee into x0 (d0 for a float) */
static void gen_deref(Asm *a, Node *n, int vol) {
  Node *p = deref_operand(n);
  PtK k = deref_kind(a, deref_tnode(a, n), vol);
  if (!k.ok) { unsupported(a, n->tok, "reading through this pointer"); return; }
  if (k.st.len) {
    unsupported(a, n->tok, "a struct read whole through a pointer (read its fields: `p.x`)");
    return;
  }
  if (vol && k.isstr) { unsupported(a, n->tok, "a volatile string"); return; }
  gen_expr(a, p);
  emit_ptee_load(a, k);
}

/* `*p = v`, `*p op= v` and `volatileStore(p, v)`: the value goes out in the
 * pointee's width, as one store */
static void gen_store_through(Asm *a, Node *p, Node *v, TokenKind op, Token at, int vol) {
  Node *pt = ptr_tnode(a, p);
  PtK k = deref_kind(a, pt ? pt->kids[0] : NULL, vol);
  if (pt && !ptr_sink_ok(a, pt->kids[0], v)) return;
  if (!k.ok) { unsupported(a, at, "a store through this pointer"); return; }
  if (k.st.len) { /* `*p = v` copies a struct (gen_struct_assign); this is the rest */
    unsupported(a, at, "storing a whole struct through a pointer here");
    return;
  }
  if (k.isstr) {
    if (vol || op != TOK_EQ) { unsupported(a, at, "this store of a string through a pointer"); return; }
    nstr_own(a, v); /* the new string first: it may be the old one */
    push_x0(a);
    gen_expr(a, p);
    if (a->arc) { /* the place owns its string: the old one goes */
      a->used_strrt = 1;
      push_x0(a);
      bput(&a->text, "\tldr\tx0, [x0]\n\tbl\t_opo_str_release\n\tldr\tx1, [sp], #16\n");
    } else {
      bput(&a->text, "\tmov\tx1, x0\n");
    }
    bput(&a->text, "\tldr\tx0, [sp], #16\n");
    emit_ptee_store(a, k);
    return;
  }
  if (op == TOK_EQ) {
    gen_as(a, v, k.isf ? T_FLOAT : T_INT);
    if (k.isf) { emit_round_f32(a, k.nty); push_d0(a); }
    else { emit_narrow(a, k.nty); push_x0(a); }
    gen_expr(a, p);
    bput(&a->text, "\tmov\tx1, x0\n");
    bput(&a->text, k.isf ? "\tldr\td0, [sp], #16\n" : "\tldr\tx0, [sp], #16\n");
    emit_ptee_store(a, k);
    return;
  }
  gen_expr(a, p);
  push_x0(a); /* the address, at [sp] */
  if (k.isf) {
    gen_as(a, v, T_FLOAT);
    bput(&a->text, "\tfmov\td1, d0\n\tldr\tx0, [sp]\n");
    emit_ptee_load(a, k);
    switch (op) {
      case TOK_PLUSEQ: bput(&a->text, "\tfadd\td0, d0, d1\n"); break;
      case TOK_MINUSEQ: bput(&a->text, "\tfsub\td0, d0, d1\n"); break;
      case TOK_STAREQ: bput(&a->text, "\tfmul\td0, d0, d1\n"); break;
      case TOK_SLASHEQ: bput(&a->text, "\tfdiv\td0, d0, d1\n"); break;
      default: unsupported(a, at, "this compound assignment"); return;
    }
    emit_round_f32(a, k.nty);
  } else {
    gen_expr(a, v);
    bput(&a->text, "\tmov\tx1, x0\n\tldr\tx0, [sp]\n");
    emit_ptee_load(a, k); /* clobbers x0 only */
    emit_int_binop(a, op, k.nty, at);
  }
  bput(&a->text, "\tldr\tx1, [sp], #16\n");
  emit_ptee_store(a, k);
}

/* C's size and alignment of a type named `t` (sizeOf/alignOf, §15): its
 * struct layout, not this backend's 8-byte slots. 0 when not computed. */
static long long c_layout(Asm *a, Node *t, long long *align, int depth);
static long long c_layout_name(Asm *a, Token t, long long *align, int depth) {
  const NumK *nk = numk(t);
  if (nk) { *align = nk->bits / 8; return nk->bits / 8; }
  if (name_is(t, "bool")) { *align = 1; return 1; }
  if (name_is(t, "string")) { *align = 8; return 8; }
  for (int i = 0; i < a->nenum; i++)
    if (tok_eq(a->enums[i].name, t)) { /* a C enum: an int while its values fit one */
      EnumI *e = &a->enums[i];
      int fits = 1, nonneg = 1;
      for (int v = 0; v < e->nv; v++) {
        if (e->vals[v] < -2147483648LL || e->vals[v] > 2147483647LL) fits = 0;
        if (e->vals[v] < 0) nonneg = 0;
        if (e->vals[v] > 4294967295LL) nonneg = 0;
      }
      if (!fits && nonneg) fits = 1; /* unsigned int */
      *align = fits ? 4 : 8;
      return *align;
    }
  StructI *s = struct_find(a, t);
  if (!s || depth > 8) return 0;
  /* the table holds MAXFIELDS fields, and a struct of more is refused (a
   * size here would have come out short); this is C's byte layout, not the
   * words a struct takes natively */
  for (int i = 0; a->root && i < a->root->nkids; i++) {
    Node *st = a->root->kids[i];
    if (st->kind != ND_STRUCT || !tok_eq(st->tok, t)) continue;
    int nf = 0;
    for (int f = 0; f < st->nkids; f++) nf += st->kids[f]->kind == ND_FIELD;
    if (nf != s->nf) return 0;
    break;
  }
  long long off = 0, al = 1;
  for (int f = 0; f < s->nf; f++) {
    long long fa = 0, fs = c_layout(a, s->ftype[f], &fa, depth + 1);
    if (!fs) return 0;
    off = (off + fa - 1) / fa * fa + fs;
    if (fa > al) al = fa;
  }
  *align = al;
  return (off + al - 1) / al * al;
}
static long long c_layout(Asm *a, Node *t, long long *align, int depth) {
  if (!t) return 0;
  if (type_is_ptr(t)) { *align = 8; return 8; }
  if (t->kind == ND_TYPE_ARRAY) { /* a `[N]T` field is inline in C */
    long long n = array_decl_len(a, t), ea = 0;
    long long es = n > 0 ? c_layout(a, slice_elem_type(t), &ea, depth + 1) : 0;
    if (!es) return 0;
    *align = ea;
    return n * es;
  }
  if (t->kind != ND_TYPE_NAME || t->nkids) return 0;
  return c_layout_name(a, t->tok, align, depth);
}

/* the C size in bytes of a bitCast source (C's own `int` for a small integer
 * literal), or 0 when unknown */
static int bitcast_src_size(Asm *a, Node *v) {
  Node *lit = v;
  if (lit->kind == ND_UNARY && lit->tok.kind == TOK_MINUS && lit->nkids) lit = lit->kids[0];
  if (lit->kind == ND_INT) {
    uint64_t u;
    if (!num_lit_u64(lit->tok.start, lit->tok.len, &u)) return 0;
    if (lit != v) return u <= 2147483648ULL ? 4 : 8;
    int based = lit->tok.len > 1 && lit->tok.start[0] == '0' &&
                (lit->tok.start[1] == 'x' || lit->tok.start[1] == 'o' || lit->tok.start[1] == 'b');
    return u <= 2147483647ULL || (based && u <= 4294967295ULL) ? 4 : 8;
  }
  if (lit->kind == ND_FLOAT) return 8;
  if (ptr_tnode(a, v)) return 8;
  if (is_bool_expr(a, v)) return 1;
  if (is_str_expr(a, v)) return 0;
  const NumK *k = numk(num_ty(a, v));
  if (k) return k->bits / 8;
  if (expr_type(a, v) == T_FLOAT) return 8;
  return 8; /* an untyped i64 local */
}

/* Does the program take the address of a field or an element anywhere? Here
 * those are 8-byte slots, not at C's offsets, so such an address read as an
 * integer (intFromPtr, bitCast) would differ from C's: `intFromPtr(&r.y) -
 * intFromPtr(&r.x)` of two `u32` fields is 4 in C and 8 here. */
static int takes_agg_addr(Node *n, int depth) {
  if (!n || depth > 400) return 0;
  if (n->kind == ND_UNARY && n->tok.kind == TOK_AMP && n->nkids &&
      (n->kids[0]->kind == ND_MEMBER || n->kids[0]->kind == ND_INDEX))
    return 1;
  for (int i = 0; i < n->nkids; i++)
    if (takes_agg_addr(n->kids[i], depth + 1)) return 1;
  return 0;
}
/* ...and so, in such a program, a pointer becomes an integer only when it
 * cannot point into one: an address from ptrFromInt, a pointer constant, or
 * `&x` of a variable */
static int addr_as_int_ok(Asm *a, Node *p, Token at) {
  if (!a->addr_in_agg || is_ptr_from_int(p) ||
      (p->kind == ND_IDENT && local_idx(a, p->tok) < 0 && top_ptr_const(a, p->tok, NULL)) ||
      (p->kind == ND_UNARY && p->tok.kind == TOK_AMP && p->nkids &&
       (p->kids[0]->kind == ND_IDENT || p->kids[0]->kind == ND_SELF)))
    return 1;
  unsupported(a, at, "an address read as an integer in a program that takes the address of a "
                     "field or an element (natively those are 8-byte slots, not at C's offsets)");
  return 0;
}

/* a call of a pointer/MMIO builtin (§15), when `n` is one. Returns 1 if it
 * emitted the call. */
static int gen_ptr_builtin(Asm *a, Node *n) {
  Node *c = n->kids[0];
  if (c->kind != ND_IDENT || local_idx(a, c->tok) >= 0 || extern_decl_of(a, c->tok)) return 0;
  for (int i = 0; i < a->nfn; i++)
    if (tok_eq(a->fnames[i], c->tok)) return 0; /* the program's own function */
  int argc = call_argc(n);
  Node *a0 = argc > 0 ? call_arg_n(n, 0) : NULL, *a1 = argc > 1 ? call_arg_n(n, 1) : NULL;
  if (name_is(c->tok, "ptrFromInt") && argc == 1) { gen_as(a, a0, T_INT); return 1; }
  if (name_is(c->tok, "intFromPtr") && argc == 1) {
    if (addr_as_int_ok(a, a0, c->tok)) gen_expr(a, a0);
    return 1;
  }
  if (name_is(c->tok, "volatileLoad") && argc == 1) { gen_deref(a, n, 1); return 1; }
  if (name_is(c->tok, "volatileStore") && argc == 2) {
    gen_store_through(a, a0, a1, TOK_EQ, c->tok, 1);
    return 1;
  }
  if (name_is(c->tok, "fence") && argc == 0) { bput(&a->text, "\tdmb\tish\n"); return 1; }
  if ((name_is(c->tok, "sizeOf") || name_is(c->tok, "alignOf")) && argc == 1 &&
      a0->kind == ND_IDENT) {
    long long al = 0, sz = c_layout(a, tok_tnode(a0->tok), &al, 0);
    if (!sz) {
      unsupported(a, a0->tok, "the size of this type");
      return 1;
    }
    mov_imm(a, "x0", name_is(c->tok, "sizeOf") ? sz : al);
    return 1;
  }
  if (name_is(c->tok, "bitCast") && argc == 2 && a1->kind == ND_IDENT) {
    const NumK *tk = numk(a1->tok);
    int ss = bitcast_src_size(a, a0);
    if (!tk || !ss || is_str_expr(a, a0)) {
      unsupported(a, c->tok, "this bitCast");
      return 1;
    }
    int ts = tk->bits / 8;
    if (ptr_tnode(a, a0) && !addr_as_int_ok(a, a0, c->tok)) return 1;
    if (ss < ts) { /* C copies `ss` bytes and leaves the rest of the result undefined */
      unsupported(a, c->tok, "a bitCast to a wider type");
      return 1;
    }
    /* the source's bytes into x0 */
    const NumK *sk = numk(num_ty(a, a0));
    if (expr_type(a, a0) == T_FLOAT) {
      gen_as(a, a0, T_FLOAT);
      if (ss == 4) bput(&a->text, "\tfcvt\ts0, d0\n\tstr\ts0, [sp, #-16]!\n\tldr\tw0, [sp], #16\n");
      else bput(&a->text, "\tfmov\tx0, d0\n");
    } else {
      gen_as(a, a0, T_INT);
      if (ss < 8) emit_narrow(a, tok_lit(ss == 4 ? "u32" : ss == 2 ? "u16" : "u8"));
    }
    (void)sk;
    /* ...read as T: its low bytes */
    if (tk->is_float) {
      if (ts == 4) bput(&a->text, "\tstr\tw0, [sp, #-16]!\n\tldr\ts0, [sp], #16\n\tfcvt\td0, s0\n");
      else bput(&a->text, "\tfmov\td0, x0\n");
    } else {
      emit_narrow(a, nty_of_name(a1->tok));
    }
    return 1;
  }
  return 0;
}

/* `try f()` / `f() catch [(e)] handler` where f throws and returns a struct:
 * the struct goes into the call site's slots (x8), the error into x0. On
 * success x0 = the slots' address. `try` propagates an error as a scalar
 * `try` does (the defers and errdefers first); `catch` runs its handler: a
 * block that leaves (return, throw, break), or a struct value copied into
 * the slots, its strings retained. */
static void emit_defers(Asm *a, int on_error);
static void gen_struct_try(Asm *a, Node *n) {
  Node *call = n->kids[0];
  StructI *rs = call_ret_struct(a, call);
  int off = a->offs[decl_find(a, call, sret_name())];
  int ok = a->label++;
  gen_call_func(a, call); /* x0 = err */
  bfmt(&a->text, "\tcbz\tx0, Ltry%d\n", ok);
  if (n->kind == ND_TRY) {
    if (a->ndefer) {
      push_x0(a);
      emit_defers(a, 1);
      bput(&a->text, "\tldr\tx0, [sp], #16\n");
    }
    bfmt(&a->text, "\tb\t%s\n", a->ret_label);
  } else {
    Node *cap = n->nkids == 3 ? n->kids[1] : NULL;
    Node *handler = n->kids[n->nkids - 1];
    int sv = a->nvis; /* the error code is in scope in the handler only */
    if (cap) {
      int li = decl_find(a, n, cap->tok);
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", loff(a, li));
      vis_push(a, li);
    }
    if (handler->kind == ND_BLOCK && block_stmts_divert(handler)) {
      gen_block(a, handler); /* it leaves: no value */
    } else {
      Node *v = handler;
      if (handler->kind == ND_BLOCK) { /* its statements, then its value */
        for (int i = 0; i + 1 < handler->nkids; i++) gen_stmt(a, handler->kids[i]);
        v = block_value(handler);
      }
      if (struct_find(a, expr_struct(a, v)) != rs) {
        unsupported(a, v->tok, "this `catch` value for a struct");
        a->nvis = sv;
        return;
      }
      load_struct_addr(a, v);
      bfmt(&a->text, "\tadd\tx1, x29, #%d\n", off);
      emit_struct_copy(a, rs, 0); /* the failed call wrote nothing there */
    }
    a->nvis = sv;
  }
  bfmt(&a->text, "Ltry%d:\n\tadd\tx0, x29, #%d\n", ok, off);
}
/* is `n` a struct value (whose users take its address)? */
static int is_struct_value(Asm *a, Node *n) {
  return struct_find(a, expr_struct(a, n)) != NULL && !ptr_tnode(a, n); /* not a pointer to one */
}

/* `o == null` / `o != null` (exactly one side the literal): the presence
 * flag of an optional local or of a call returning `T?`. A `T?` parameter is
 * one word and only a present value is ever passed (a null or optional
 * argument is E9001), so it is never null. A fresh `string?` result is not
 * released, as the C backend does not release it either. */
static void gen_null_test(Asm *a, Node *n) {
  Node *o = n->kids[0]->kind == ND_NULLLIT ? n->kids[1] : n->kids[0];
  int eq = n->tok.kind == TOK_EQEQ;
  if (is_opt_expr(a, o)) {
    gen_optional(a, o); /* x0 = has */
    bfmt(&a->text, "\tcmp\tx0, #0\n\tcset\tx0, %s\n", eq ? "eq" : "ne");
    return;
  }
  int li = o->kind == ND_IDENT ? local_idx(a, o->tok) : -1;
  if (li >= 0 && a->ldecl[li] && a->ldecl[li]->kind == ND_PARAM &&
      type_is_optional(decl_type(a->ldecl[li]))) {
    mov_imm(a, "x0", eq ? 0 : 1);
    return;
  }
  unsupported(a, n->tok, "comparing this value with null");
}

/* `recv.m(args)` on a string (k_str_methods), or `xs.join(sep)` over
 * strings. The receiver and the string arguments are borrowed — the routines
 * only read them, and a fresh one waits in its own slot — and the result comes
 * back as the table says: x0, {x0, x1}, or {x0 = err, x1 / d0 = value}. */
static void gen_str_method(Asm *a, Node *call) {
  Node *callee = call->kids[0], *recv = callee->kids[0];
  if (g_freestanding) { /* no heap and no libc on bare metal */
    unsupported(a, callee->tok, "a string method in a freestanding program");
    return;
  }
  a->used_collrt = 1;
  a->used_strrt = 1;
  if (is_str_join(a, call)) {
    if (call_argc(call) != 1) { unsupported(a, call->tok, "join without exactly one separator"); return; }
    if (list_elem(a, recv)) gen_list(a, recv); /* x0 = p, x1 = len */
    else gen_slice(a, recv);                    /* x0 = ptr, x1 = len */
    bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n");
    gen_borrow(a, call_arg_n(call, 0));
    bput(&a->text, "\tmov\tx2, x0\n\tldp\tx0, x1, [sp], #16\n\tbl\t_opo_str_join_n\n");
    return;
  }
  int k = str_method(a, call);
  if (k < 0) { unsupported(a, call->tok, "this string method"); return; }
  int argc = call_argc(call);
  if (argc != k_str_methods[k].argc) { /* the C backend's refusal, word for word */
    char msg[96];
    snprintf(msg, sizeof msg, "string.%s with %d argument(s) (it takes %d)",
             k_str_methods[k].m, argc, k_str_methods[k].argc);
    unsupported(a, call->tok, msg);
    return;
  }
  int rep = name_is(callee->tok, "repeat"); /* a count, and where a bad one traps */
  gen_borrow(a, recv);
  push_x0(a);
  for (int i = 0; i < argc; i++) {
    if (rep) gen_as(a, call_arg_n(call, i), T_INT);
    else gen_borrow(a, call_arg_n(call, i));
    push_x0(a);
  }
  for (int i = argc; i >= 0; i--) bfmt(&a->text, "\tldr\tx%d, [sp], #16\n", i);
  if (rep) {
    int id = cstr_loc(a, callee->tok);
    bfmt(&a->text, "\tadrp\tx2, Lstr%d@PAGE\n\tadd\tx2, x2, Lstr%d@PAGEOFF\n", id, id);
  }
  bfmt(&a->text, "\tbl\t%s\n", k_str_methods[k].fn);
}

/* `s[i]` is the byte at i, as a u8, and `s[lo..<hi]` a fresh string of the
 * bytes between: both checked against the string's byte count (its header's,
 * as the C backend's opo_str_blen reads it) with F20's trap text */
static void gen_str_index(Asm *a, Node *n) {
  if (g_freestanding && n->kids[1]->kind != ND_RANGE) {
    /* bare metal: every string is a literal (no header, no libc), so its
     * length is counted up to the NUL here; the bounds trap goes over the
     * UART like any other */
    gen_expr(a, n->kids[0]);
    push_x0(a);
    gen_expr(a, n->kids[1]);
    push_x0(a);
    int l = a->label++, d = a->label++;
    bput(&a->text, "\tldr\tx0, [sp, #16]\n\tmov\tx1, #0\n");
    bfmt(&a->text, "Lsbl%d:\n\tadd\tx9, x0, x1\n\tldrb\tw9, [x9]\n\tcbz\tw9, Lsbl%d\n"
                   "\tadd\tx1, x1, #1\n\tb\tLsbl%d\nLsbl%d:\n", l, d, l, d);
    bput(&a->text, "\tldr\tx2, [sp], #16\n\tldr\tx0, [sp], #16\n");
    emit_index_check(a, "x2", "x1", n->tok);
    bput(&a->text, "\tadd\tx9, x0, x2\n\tldrb\tw0, [x9]\n");
    return;
  }
  if (g_freestanding) { /* a slice is a fresh string: there is no heap */
    unsupported(a, n->tok, "slicing a string in a freestanding program");
    return;
  }
  a->used_collrt = 1;
  a->used_strrt = 1;
  Node *idx = n->kids[1];
  gen_borrow(a, n->kids[0]);
  push_x0(a);
  if (idx->kind == ND_RANGE) {
    gen_expr(a, idx->kids[0]);
    push_x0(a);
    gen_expr(a, idx->kids[1]);
    if (idx->tok.kind == TOK_RANGE_CLOSED) { /* hi + 1, the u64 maximum's too (see gen_slice) */
      const NumK *hk = num_of(a, idx->kids[1]);
      int u64 = hk && !hk->is_float && !hk->is_signed && hk->bits == 64;
      if (u64) bput(&a->text, "\tmvn\tx9, x0\n");
      bput(&a->text, "\tadd\tx0, x0, #1\n");
      if (u64) bput(&a->text, "\tcmp\tx9, #0\n\tmovz\tx9, #32768, lsl #48\n\tcsel\tx0, x9, x0, eq\n");
    }
    push_x0(a);
    bput(&a->text, "\tldr\tx0, [sp, #32]\n\tbl\t_opo_str_blen\n\tmov\tx5, x0\n");
    bput(&a->text, "\tldr\tx3, [sp], #16\n\tldr\tx2, [sp], #16\n\tldr\tx4, [sp], #16\n");
    emit_slice_check(a, "x2", "x3", "x5", n->tok);
    bput(&a->text, "\tadd\tx0, x4, x2\n\tsub\tx1, x3, x2\n\tbl\t_opo_str_dup_n\n");
    return;
  }
  gen_expr(a, idx);
  push_x0(a);
  bput(&a->text, "\tldr\tx0, [sp, #16]\n\tbl\t_opo_str_blen\n\tmov\tx1, x0\n");
  bput(&a->text, "\tldr\tx2, [sp], #16\n\tldr\tx0, [sp], #16\n");
  emit_index_check(a, "x2", "x1", n->tok);
  bput(&a->text, "\tadd\tx9, x0, x2\n\tldrb\tw0, [x9]\n");
}

/* ---- List and Map values ------------------------------------------------ */

/* x0 = the address of a List or Map field's header: inline in its struct,
 * three words at the field's offset, as an OpoList member is in C */
static void coll_field_addr(Asm *a, Node *e) {
  StructI *bs = struct_find(a, expr_struct(a, e->kids[0]));
  int fi = bs ? field_index(bs, e->tok) : -1;
  if (fi < 0) { unsupported(a, e->tok, "this List or Map field"); return; }
  load_struct_addr(a, e->kids[0]);
  emit_add_off(a, "x0", field_byte_off(a, bs, fi));
}
/* Is the List or Map field `e` held in the copy a value receiver is (`self`
 * without `*`)? C passes that `self` by value, so an append or a put through
 * it changes only the copy's header (`b.add(1)` leaves b.xs.len 0); natively
 * `self` is the caller's address, and the change would reach the caller.
 * A field reached through a pointer is the pointee's, in both. */
static int via_value_self(Asm *a, Node *e) {
  while (e->kind == ND_MEMBER) {
    Node *b = e->kids[0];
    if (b->kind == ND_SELF || (b->kind == ND_IDENT && name_is(b->tok, "self"))) {
      int li = local_idx(a, tok_lit("self"));
      Node *pd = li >= 0 ? a->ldecl[li] : NULL;
      Node *pt = pd && pd->kind == ND_PARAM ? decl_type(pd) : NULL;
      return li >= 0 && a->lptr[li] && !type_is_ptr(pt);
    }
    if (ptr_tnode(a, b)) return 0; /* the pointee's field */
    e = b;
  }
  return 0;
}

/* a List (or Map) value → x0 = p, x1 = len, x2 = cap */
static void gen_list(Asm *a, Node *e) {
  if (e->kind == ND_MEMBER && (list_elem(a, e) || is_map_expr(a, e))) { /* a field's header */
    coll_field_addr(a, e);
    bput(&a->text, "\tldr\tx2, [x0, #16]\n\tldr\tx1, [x0, #8]\n\tldr\tx0, [x0]\n");
    return;
  }
  if (e->kind == ND_IDENT) {
    int off = loff(a, local_idx(a, e->tok));
    bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tldr\tx1, [x29, #%d]\n\tldr\tx2, [x29, #%d]\n",
         off, off + 8, off + 16);
    return;
  }
  if (e->kind == ND_STRUCTLIT && (list_lit_elem(e) || map_lit(e))) {
    if (e->nkids > 1) { unsupported(a, e->tok, "a collection literal with elements"); return; }
    bput(&a->text, "\tmov\tx0, #0\n\tmov\tx1, #0\n\tmov\tx2, #0\n"); /* empty: no storage yet */
    return;
  }
  if (e->kind == ND_CALL && (list_elem(a, e) || is_map_expr(a, e))) { /* returned in x0-x2 */
    if (e->kids[0]->kind == ND_IDENT) gen_call_func(a, e);
    else gen_method_call(a, e);
    return;
  }
  if (e->kind == ND_INDEX && list_elem(a, e)) { /* an element of a List<List<T>> */
    list_elem_addr(a, e);
    bput(&a->text, "\tldr\tx2, [x0, #16]\n\tldr\tx1, [x0, #8]\n\tldr\tx0, [x0]\n");
    return;
  }
  unsupported(a, e->tok, "this List value");
}

/* `xs[i]` on a List: x0 = the element's address, the index checked against
 * the List's length with F20's trap, as OPO_LIST_AT checks it */
static void list_elem_addr(Asm *a, Node *n) {
  int esz = list_esz(a, list_elem(a, n->kids[0]));
  if (!esz) { unsupported(a, n->tok, "a List of this element type"); return; }
  gen_list(a, n->kids[0]); /* x0 = p, x1 = len */
  bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n");
  gen_expr(a, n->kids[1]);
  bput(&a->text, "\tmov\tx2, x0\n\tldp\tx0, x1, [sp], #16\n");
  emit_index_check(a, "x2", "x1", n->tok);
  if (esz == 8) bput(&a->text, "\tadd\tx0, x0, x2, lsl #3\n");
  else bfmt(&a->text, "\tmov\tx9, #%d\n\tmul\tx9, x2, x9\n\tadd\tx0, x0, x9\n", esz);
}

/* x0 = the address of a List's (or Map's) header, to change it in place: a
 * local, an element of a List<List<T>> (the element, as C appends to it), or
 * a field of a struct (`m.rows`, `self.values`) */
static int list_addr(Asm *a, Node *e) {
  if (e->kind == ND_IDENT && local_idx(a, e->tok) >= 0) {
    bfmt(&a->text, "\tadd\tx0, x29, #%d\n", loff(a, local_idx(a, e->tok)));
    return 1;
  }
  if (e->kind == ND_INDEX && list_elem(a, e)) { list_elem_addr(a, e); return 1; }
  if (e->kind == ND_MEMBER && (list_elem(a, e) || is_map_expr(a, e))) {
    coll_field_addr(a, e);
    return 1;
  }
  unsupported(a, e->tok, "changing this collection (only a local's, an element of a List, or a field, natively)");
  return 0;
}

/* Push a value of List element type `et` as esz/8 words, the first word
 * deepest: a struct literal by its fields (*idx gets each word's field, -1
 * for none); everything else in order. A string or a struct's string fields
 * go in with a reference of their own (the List owns its elements, §11a); a
 * struct copied from a place is retained once it is stored (*retain). */
static int push_elem(Asm *a, Node *et, Node *v, int *idx, int *retain) {
  int esz = list_esz(a, et), nw = 0;
  *retain = 0;
  StructI *s = list_elem_struct(a, et);
  if (list_type_elem(et)) { /* a List<U> element: its header, by value */
    gen_list(a, v);
    bput(&a->text, "\tstr\tx0, [sp, #-16]!\n\tstr\tx1, [sp, #-16]!\n\tstr\tx2, [sp, #-16]!\n");
    for (int k = 0; k < 3; k++) idx[k] = k * 8;
    return 3;
  }
  (void)esz;
  if (s) {
    if (v->kind == ND_STRUCTLIT && v->nkids && tok_eq(v->kids[0]->tok, s->name)) {
      int pos = 0;
      char set[32] = {0};
      for (int i = 1; i < v->nkids; i++) {
        Node *f = v->kids[i];
        Node *val = f->kind == ND_FIELDINIT ? f->kids[0] : f;
        int k = f->kind == ND_FIELDINIT ? field_index(s, f->tok) : pos++;
        if (k < 0 || k >= s->nf || set[k] || is_opt_expr(a, val)) {
          unsupported(a, f->tok, "this struct literal field");
          return -1;
        }
        set[k] = 1;
        if (s->ffloat[k]) { gen_as(a, val, T_FLOAT); emit_round_f32(a, type_nty(s->ftype[k])); push_d0(a); }
        else if (s->fstr[k] && a->arc) { nstr_own(a, val); push_x0(a); }
        else { gen_as(a, val, T_INT); emit_narrow(a, type_nty(s->ftype[k])); push_x0(a); }
        idx[nw++] = field_byte_off(a, s, k);
      }
      for (int k = 0; k < s->nf; k++) /* a field the literal leaves out is zero */
        if (!set[k]) { bput(&a->text, "\tstr\txzr, [sp, #-16]!\n"); idx[nw++] = field_byte_off(a, s, k); }
      return nw;
    }
    if (tok_eq(expr_struct(a, v), s->name)) { /* a struct in a place: copy its words */
      load_struct_addr(a, v);
      for (int k = 0; k < s->nf; k++) {
        bfmt(&a->text, "\tldr\tx1, [x0, #%d]\n\tstr\tx1, [sp, #-16]!\n", field_byte_off(a, s, k));
        idx[nw++] = field_byte_off(a, s, k);
      }
      *retain = a->arc;
      return nw;
    }
    unsupported(a, v->tok, "this struct value as a List element");
    return -1;
  }
  if (type_is_float(et)) {
    gen_as(a, v, T_FLOAT);
    emit_round_f32(a, type_nty(et));
    push_d0(a);
  } else if (type_is_string(et) && a->arc) {
    nstr_own(a, v);
    push_x0(a);
  } else {
    gen_as(a, v, T_INT);
    emit_narrow(a, type_nty(et));
    push_x0(a);
  }
  idx[0] = 0;
  return 1;
}

/* pop what push_elem pushed into the element at x0 (kept in x0); idx holds
 * each word's byte offset in the element */
static void pop_elem(Asm *a, Node *et, int nw, const int *idx, int retain) {
  for (int w = nw - 1; w >= 0; w--)
    bfmt(&a->text, "\tldr\tx1, [sp], #16\n\tstr\tx1, [x0, #%d]\n", idx[w]);
  StructI *s = list_elem_struct(a, et);
  if (retain && s) {
    push_x0(a);
    for (int k = 0; k < s->nf; k++)
      if (s->fstr[k]) {
        bfmt(&a->text, "\tldr\tx9, [sp]\n\tldr\tx0, [x9, #%d]\n", field_byte_off(a, s, k));
        emit_retain(a);
      }
    bput(&a->text, "\tldr\tx0, [sp], #16\n");
  }
}

/* `xs.append(v)`: the value first, then a slot at the end (the storage may
 * move), then the value into it — opo_list_slot's growth: 8, then doubling */
static void gen_list_append(Asm *a, Node *call) {
  Node *recv = call->kids[0]->kids[0];
  Node *et = list_elem(a, recv);
  int esz = list_esz(a, et);
  if (!esz) { unsupported(a, call->kids[0]->tok, "a List of this element type"); return; }
  if (call_argc(call) != 1) { unsupported(a, call->tok, "append without exactly one value"); return; }
  if (g_freestanding) { unsupported(a, call->tok, "a List in a freestanding program"); return; }
  if (via_value_self(a, recv)) {
    unsupported(a, call->kids[0]->tok,
                "appending to a List field of a by-value `self` (C appends only to its copy; "
                "a `self: *T` receiver appends to the caller's)");
    return;
  }
  a->used_coll = a->used_collrt = a->used_strrt = 1;
  int idx[32], retain;
  int nw = push_elem(a, et, call_arg_n(call, 0), idx, &retain);
  if (nw < 0) return;
  if (!list_addr(a, recv)) return;
  bfmt(&a->text, "\tmov\tx1, #%d\n\tbl\t_opo_list_slot\n", esz);
  pop_elem(a, et, nw, idx, retain);
}

/* `xs[i] = v` / `xs[i] op= v` on a List of words. The value comes first, then
 * the element's address (the storage cannot move under it); a string element
 * gives up the string it held, as the C backend's store does. */
static void gen_list_index_assign(Asm *a, Node *n) {
  Node *tgt = n->kids[0], *et = list_elem(a, tgt->kids[0]);
  if (!word_type(a, et)) { unsupported(a, n->tok, "assigning a whole element of this List"); return; }
  int isf = type_is_float(et);
  Token nty = type_nty(et);
  if (n->tok.kind == TOK_EQ && type_is_string(et) && a->arc) {
    nstr_own(a, n->kids[1]);
    push_x0(a);
    list_elem_addr(a, tgt);
    push_x0(a);
    bput(&a->text, "\tldr\tx0, [x0]\n");
    a->used_strrt = 1;
    bput(&a->text, "\tbl\t_opo_str_release\n\tldr\tx1, [sp], #16\n\tldr\tx0, [sp], #16\n"
                   "\tstr\tx0, [x1]\n");
    return;
  }
  if (n->tok.kind == TOK_EQ) {
    gen_as(a, n->kids[1], isf ? T_FLOAT : T_INT);
    if (isf) { emit_round_f32(a, nty); push_d0(a); } else { emit_narrow(a, nty); push_x0(a); }
    list_elem_addr(a, tgt);
    bput(&a->text, "\tldr\tx1, [sp], #16\n\tstr\tx1, [x0]\n");
    return;
  }
  if (type_is_string(et)) { unsupported(a, n->tok, "this compound assignment"); return; }
  gen_as(a, n->kids[1], isf ? T_FLOAT : T_INT);
  if (isf) push_d0(a); else push_x0(a);
  list_elem_addr(a, tgt);
  push_x0(a); /* [sp] = &xs[i], [sp, #16] = the value */
  if (isf) {
    bput(&a->text, "\tldr\td1, [sp, #16]\n\tldr\td0, [x0]\n");
    switch (n->tok.kind) {
      case TOK_PLUSEQ: bput(&a->text, "\tfadd\td0, d0, d1\n"); break;
      case TOK_MINUSEQ: bput(&a->text, "\tfsub\td0, d0, d1\n"); break;
      case TOK_STAREQ: bput(&a->text, "\tfmul\td0, d0, d1\n"); break;
      case TOK_SLASHEQ: bput(&a->text, "\tfdiv\td0, d0, d1\n"); break;
      default: unsupported(a, n->tok, "this compound assignment"); return;
    }
    emit_round_f32(a, nty);
    bput(&a->text, "\tldr\tx2, [sp], #16\n\tadd\tsp, sp, #16\n\tstr\td0, [x2]\n");
    return;
  }
  bput(&a->text, "\tldr\tx1, [sp, #16]\n\tldr\tx0, [x0]\n");
  emit_int_binop(a, n->tok.kind, nty, n->tok);
  bput(&a->text, "\tldr\tx2, [sp], #16\n\tadd\tsp, sp, #16\n\tstr\tx0, [x2]\n");
}

/* `m.put(k, v)` and `m.get(k)` on a Map<string, string>, the C backend's
 * whole Map: the Map owns its keys and values (a put hands it a reference to
 * each; replacing a value gives up the old one and the spare key), and get is
 * an optional of the stored value, borrowed. */
static int map_strings_only(Asm *a, Node *recv, Token at) {
  int li = recv->kind == ND_IDENT ? local_idx(a, recv->tok) : -1;
  Node *d = li >= 0 ? a->ldecl[li] : NULL;
  Node *t = d ? decl_type(d) : recv->kind == ND_MEMBER ? member_field_type(a, recv) : NULL;
  if (!t && d && d->kind == ND_VARDECL) {
    Node *init = vardecl_init(d);
    t = init && map_lit(init) ? init->kids[0] : NULL;
  }
  Node *ta = t ? find_kid(t, ND_TYPE_ARGS) : NULL;
  if (!ta || ta->nkids != 2 || !type_is_string(ta->kids[0]) || !type_is_string(ta->kids[1])) {
    unsupported(a, at, "a Map whose keys or values are not strings");
    return 0;
  }
  return 1;
}
static void gen_map_call(Asm *a, Node *call) {
  Node *callee = call->kids[0], *recv = callee->kids[0];
  if (g_freestanding) { unsupported(a, call->tok, "a Map in a freestanding program"); return; }
  if (!map_strings_only(a, recv, callee->tok)) return;
  a->used_coll = a->used_collrt = a->used_strrt = 1;
  if (name_is(callee->tok, "put") && call_argc(call) == 2) {
    if (via_value_self(a, recv)) {
      unsupported(a, callee->tok,
                  "putting into a Map field of a by-value `self` (C puts only into its copy; "
                  "a `self: *T` receiver puts into the caller's)");
      return;
    }
    nstr_own(a, call_arg_n(call, 0));
    push_x0(a);
    nstr_own(a, call_arg_n(call, 1));
    push_x0(a);
    if (!list_addr(a, recv)) return;
    bput(&a->text, "\tldr\tx2, [sp], #16\n\tldr\tx1, [sp], #16\n\tbl\t_opo_map_put\n");
    return;
  }
  if (name_is(callee->tok, "get") && call_argc(call) == 1) {
    gen_borrow(a, call_arg_n(call, 0));
    push_x0(a);
    if (!list_addr(a, recv)) return;
    bput(&a->text, "\tldr\tx1, [sp], #16\n\tbl\t_opo_map_get\n");
    return;
  }
  unsupported(a, callee->tok, "this Map method");
}
/* `m.get(k)`: the one optional a Map gives, its payload borrowed */
static int is_map_get(Asm *a, Node *n) {
  return n && n->kind == ND_CALL && n->kids[0]->kind == ND_MEMBER &&
         name_is(n->kids[0]->tok, "get") && is_map_expr(a, n->kids[0]->kids[0]);
}

/* At a `return` and at the end of the body the C backend frees each fresh
 * List or Map local in scope there that never escapes (emit_coll_frees): a
 * List of strings gives up its strings first, a List of structs their string
 * fields, a Map its keys and values. A result in x0-x2 or d0 survives. */
static void emit_coll_frees(Asm *a) {
  if (!a->arc) return;
  int any = 0;
  for (int k = 0; k < a->nvis; k++) if (a->lfree[a->vis[k]]) any = 1;
  if (!any) return;
  a->used_coll = a->used_collrt = a->used_strrt = 1;
  bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n\tstr\tx2, [sp, #-16]!\n\tstr\td0, [sp, #-16]!\n");
  for (int k = 0; k < a->nvis; k++) {
    int li = a->vis[k], dup = 0;
    for (int j = 0; j < k; j++) if (a->vis[j] == li) dup = 1;
    if (dup || !a->lfree[li]) continue;
    int off = a->offs[li];
    if (a->lmap[li]) {
      bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tbl\t_opo_map_free\n", off);
      continue;
    }
    Node *et = a->llist[li];
    StructI *s = list_elem_struct(a, et);
    if (type_is_string(et))
      bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tmov\tx1, #8\n\tmov\tx2, #0\n\tbl\t_opo_list_rel_strs\n", off);
    else if (s && list_esz(a, et) == struct_words(a, s) * 8)
      for (int f = 0; f < s->nf; f++)
        if (s->fstr[f])
          bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tmov\tx1, #%d\n\tmov\tx2, #%d\n"
                         "\tbl\t_opo_list_rel_strs\n", off, struct_words(a, s) * 8,
                 field_byte_off(a, s, f));
    bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tbl\t_opo_list_free\n", off);
  }
  bput(&a->text, "\tldr\td0, [sp], #16\n\tldr\tx2, [sp], #16\n\tldp\tx0, x1, [sp], #16\n");
}

/* the call a `try` or `catch` guards: {x0 = err, x1 = value (d0 for an f64)} */
static void gen_throwing_call(Asm *a, Node *call) {
  int r = str_method_res(a, call);
  if (r == SR_THROW_INT || r == SR_THROW_F64) { gen_str_method(a, call); return; }
  if (is_fs_read(a, call)) { /* {err, a fresh string of the file's bytes} */
    if (g_freestanding) { unsupported(a, call->tok, "a file read in a freestanding program"); return; }
    if (call_argc(call) != 1) { unsupported(a, call->tok, "readAll without exactly one path"); return; }
    a->used_collrt = a->used_strrt = 1;
    gen_borrow(a, call_arg_n(call, 0));
    bput(&a->text, "\tbl\t_opo_fs_read\n");
    return;
  }
  gen_call_func(a, call);
}

static void gen_expr_node(Asm *a, Node *n) {
  switch (n->kind) {
    case ND_UNREACHABLE: /* §17: reaching it is a bug, so it traps */
      emit_trap_at(a, "reached unreachable code", n);
      return;
    case ND_INT: {
      uint64_t v;
      if (!num_lit_u64(n->tok.start, n->tok.len, &v)) {
        unsupported(a, n->tok, "an integer literal wider than 64 bits");
        return;
      }
      mov_imm(a, "x0", (long long)v);
      return;
    }
    case ND_FLOAT:
      load_float_lit(a, float_value(n->tok));
      return;
    case ND_BOOL:
      mov_imm(a, "x0", name_is(n->tok, "true") ? 1 : 0);
      return;
    case ND_STRING: {
      int id = emit_string(a, n->tok);
      load_str_addr(a, id);
      return;
    }
    case ND_CHAR: /* 'a' / '\n' / '\u{1F600}' / 'é' → the Unicode scalar value */
      mov_imm(a, "x0", (long long)lex_char_value(n->tok));
      return;
    case ND_SELF: /* a plain enum method's `self` is its case (a struct's is
                     only ever read through its address) */
      if (expr_enum(a, n).len) {
        bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", local_off(a, tok_lit("self")));
        return;
      }
      unsupported(a, n->tok, "this expression");
      return;
    case ND_IDENT: {
      int oi = local_idx(a, n->tok); /* a local, or a top-level declaration */
      Node *pinit = NULL;
      if (oi < 0 && top_ptr_const(a, n->tok, &pinit)) {
        /* `const UART0: *volatile u32 = ptrFromInt(0x0900_0000)` is its address */
        Node *v = (pinit && pinit->kind == ND_CALL && pinit->kids[0]->kind == ND_IDENT &&
                   name_is(pinit->kids[0]->tok, "ptrFromInt") && call_argc(pinit) == 1)
                      ? call_arg_n(pinit, 0) : NULL;
        Node *ct = top_ptr_const(a, n->tok, NULL);
        if (!layout_is_c(a, ct->kids[0])) {
          unsupported(a, n->tok, "a pointer to a struct made from an address (natively each "
                                 "field is an 8-byte slot, not at C's offset)");
          return;
        }
        CTVal addr = v ? comptime_eval(a->root, v) : (CTVal){0, 0, 0};
        if (addr.ok && !addr.is_bool) {
          mov_imm(a, "x0", addr.v);
          return;
        }
        unsupported(a, n->tok, "a pointer constant whose value is not `ptrFromInt` of a constant");
        return;
      }
      if (oi < 0 && is_fn_value_name(a, n->tok)) { emit_fn_addr(a, n->tok); return; }
      CTVal cv; /* a `comp if` const the globals do not hold (they are found first) */
      if (oi < 0 && top_const_value(a, n, &cv)) { mov_imm(a, "x0", cv.v); return; }
      if (oi < 0) { unsupported(a, n->tok, "this variable"); return; }
      if (a->llist[oi] || a->lmap[oi]) { /* three words */
        unsupported(a, n->tok, "a List or Map used as a plain value");
        return;
      }
      if (a->llam[oi] && a->lams[a->llam[oi] - 1].ncap) { /* as C: it cannot be a value */
        unsupported(a, n->tok, "a capturing lambda used as a value (only a call of it)");
        return;
      }
      if (!a->lptr[oi] && struct_find(a, a->lstruct[oi])) { /* its words: its users take its address */
        unsupported(a, n->tok, "a struct value here");
        return;
      }
      if (a->lopt[oi]) { /* {has, val}: as one word it read the presence flag */
        unsupported(a, n->tok, "an optional read as a plain value (unwrap it with `orelse` or `if let`)");
        return;
      }
      emit_local_ldst(a, "ldr", local_float(a, n->tok) ? "d0" : "x0", oi, 0);
      /* a store through `&x` wrote only x's width: extend it again */
      if (a->laddr[oi] && !local_float(a, n->tok)) emit_narrow(a, a->lnty[oi]);
      return;
    }
    case ND_UNARY:
      if (n->tok.kind == TOK_AMP) { gen_addr(a, n->kids[0], n->tok); return; }
      if (n->tok.kind == TOK_STAR) { gen_deref(a, n, 0); return; }
      if (n->tok.kind == TOK_MINUS && expr_type(a, n->kids[0]) == T_FLOAT) {
        gen_expr(a, n->kids[0]);
        bput(&a->text, "\tfneg\td0, d0\n");
      } else {
        gen_expr(a, n->kids[0]);
        /* negating / complementing a sized integer stays in its width; `-` also
         * traps when the result has no representation in the type. A literal is
         * a value, not an operation: `-9223372036854775808` is the i64 minimum,
         * so it negates unchecked. Write `0 -% x` for a wrapping negation. */
        if (n->tok.kind == TOK_MINUS && n->kids[0]->kind == ND_INT) {
          bput(&a->text, "\tneg\tx0, x0\n");
          emit_narrow(a, num_ty(a, n->kids[0]));
        } else if (n->tok.kind == TOK_MINUS) {
          Token nt = num_ty(a, n->kids[0]);
          const NumK *nk = int_k(nt);
          char loc[512], msg[640];
          trap_loc(a, n->tok, loc, sizeof(loc));
          snprintf(msg, sizeof(msg), "opossum: integer overflow in `-` on %s at %s",
                   nk ? nk->name : "i64", loc);
          if (nk && !nk->is_signed) { /* only 0 negates inside an unsigned type */
            bput(&a->text, "\tcmp\tx0, #0\n");
            emit_trap_unless(a, "eq", msg);
            bput(&a->text, "\tneg\tx0, x0\n");
          } else if (nk && nk->bits < 64) {
            bput(&a->text, "\tneg\tx0, x0\n\tmov\tx2, x0\n");
            emit_narrow_reg(a, nk, 2);
            bput(&a->text, "\tcmp\tx0, x2\n");
            emit_trap_unless(a, "eq", msg);
          } else { /* 64-bit signed: only the minimum has no negation */
            mov_imm(a, "x2", -9223372036854775807LL - 1);
            bput(&a->text, "\tcmp\tx0, x2\n");
            emit_trap_unless(a, "ne", msg);
            bput(&a->text, "\tneg\tx0, x0\n");
          }
          emit_narrow(a, nt);
        } else if (n->tok.kind == TOK_BANG) {
          bput(&a->text, "\tcmp\tx0, #0\n\tcset\tx0, eq\n");
        } else if (n->tok.kind == TOK_TILDE) {
          bput(&a->text, "\tmvn\tx0, x0\n");
          emit_narrow(a, num_ty(a, n->kids[0]));
        } else unsupported(a, n->tok, "this unary operator");
      }
      return;
    case ND_BINARY: {
      /* `opt == null` / `opt != null` test the presence flag. An optional read
       * as a word was refused ("an optional read as a plain value"). */
      if ((n->tok.kind == TOK_EQEQ || n->tok.kind == TOK_BANGEQ) &&
          (n->kids[0]->kind == ND_NULLLIT) != (n->kids[1]->kind == ND_NULLLIT)) {
        gen_null_test(a, n);
        return;
      }
      /* `a && b` evaluates b only when a is true, `a || b` only when a is
       * false, as C's do. Both sides were evaluated and and-ed, so
       * `xs.len > 3 && xs[3] == 1` trapped on a short xs, and a call on the
       * right ran its effects whatever the left said. */
      if (n->tok.kind == TOK_AMPAMP || n->tok.kind == TOK_PIPEPIPE) {
        int done = a->label++;
        gen_expr(a, n->kids[0]);
        bput(&a->text, "\tcmp\tx0, #0\n\tcset\tx0, ne\n");
        bfmt(&a->text, "\t%s\tx0, Lsc%d\n", n->tok.kind == TOK_AMPAMP ? "cbz" : "cbnz", done);
        gen_expr(a, n->kids[1]);
        bfmt(&a->text, "\tcmp\tx0, #0\n\tcset\tx0, ne\nLsc%d:\n", done);
        return;
      }
      /* arithmetic on a pointer (§11d defines none; C's steps by sizeOf(T)
       * over C's layout) is refused rather than added up unscaled */
      if (!cmp_cond(n->tok.kind) && n->tok.kind != TOK_AMPAMP && n->tok.kind != TOK_PIPEPIPE &&
          (ptr_tnode(a, n->kids[0]) || ptr_tnode(a, n->kids[1]))) {
        unsupported(a, n->tok, "arithmetic on a pointer");
        return;
      }
      if (f32_meet_op(n->tok.kind)) {
        f32_literal_meets(a, n->kids[0], n->kids[1]);
        f32_literal_meets(a, n->kids[1], n->kids[0]);
      }
      /* `opt == v` is present-and-equal, `opt != v` absent-or-different (§10).
       * An optional read as a word is its presence flag, so `o == 1` held for
       * any present `o` and `o == 8080` for none. (`opt == null` tests the
       * flag, and is left to the word compare below.) */
      if ((n->tok.kind == TOK_EQEQ || n->tok.kind == TOK_BANGEQ) &&
          n->kids[0]->kind != ND_NULLLIT && n->kids[1]->kind != ND_NULLLIT &&
          is_opt_expr(a, n->kids[0]) != is_opt_expr(a, n->kids[1])) {
        int left = is_opt_expr(a, n->kids[0]);
        Node *o = n->kids[left ? 0 : 1], *v = n->kids[left ? 1 : 0];
        if (is_str_expr(a, v) && type_is_string(opt_payload_type(a, o))) {
          /* a `string?` against a string: present and the same bytes. The
           * optional first, as C evaluates it; a result one of our functions
           * handed over is released once compared (C keeps it) */
          int eq = n->tok.kind == TOK_EQEQ, abs = a->label++, done = a->label++;
          int fresh = a->arc && o->kind == ND_CALL && !is_map_get(a, o) && !is_args_get(a, o);
          gen_optional(a, o); /* x0 = has, x1 = the string */
          bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n");
          gen_borrow(a, v);
          a->used_strcmp = 1;
          bfmt(&a->text, "\tmov\tx2, x0\n\tldp\tx0, x1, [sp]\n\tcbz\tx0, Loq%d\n"
                         "\tmov\tx0, x1\n\tmov\tx1, x2\n\tbl\t_strcmp\n"
                         "\tcmp\tw0, #0\n\tcset\tx0, %s\n\tb\tLoq%d\n"
                         "Loq%d:\n\tmov\tx0, #%d\nLoq%d:\n",
               abs, eq ? "eq" : "ne", done, abs, eq ? 0 : 1, done);
          if (fresh) {
            int keep = a->label++;
            a->used_strrt = 1;
            bfmt(&a->text, "\tstr\tx0, [sp, #-16]!\n\tldr\tx9, [sp, #16]\n\tcbz\tx9, Loq%d\n"
                           "\tldr\tx0, [sp, #24]\n\tbl\t_opo_str_release\nLoq%d:\n"
                           "\tldr\tx0, [sp], #16\n", keep, keep);
          }
          bput(&a->text, "\tadd\tsp, sp, #16\n");
          return;
        }
        if (expr_type(a, v) == T_FLOAT || is_str_expr(a, v) || struct_value_type(a, v).len) {
          unsupported(a, n->tok, "comparing this optional with a value");
          return;
        }
        gen_expr(a, v); push_x0(a);
        gen_optional(a, o); /* x0 = has, x1 = val */
        bput(&a->text, "\tldr\tx2, [sp], #16\n\tcmp\tx1, x2\n");
        if (n->tok.kind == TOK_EQEQ)
          bput(&a->text, "\tcset\tx1, eq\n\tand\tx0, x0, x1\n");
        else
          bput(&a->text, "\tcset\tx1, ne\n\tcmp\tx0, #0\n\tcset\tx0, eq\n\torr\tx0, x0, x1\n");
        return;
      }
      /* struct equality is structural (never a pointer/word comparison) */
      if (n->tok.kind == TOK_EQEQ || n->tok.kind == TOK_BANGEQ) {
        Token sa = struct_value_type(a, n->kids[0]);
        Token sb = struct_value_type(a, n->kids[1]);
        if (sa.len || sb.len) { gen_struct_eq(a, n, sa, sb); return; }
      }
      /* string equality and ordering compare contents (strcmp: bytewise, so
       * UTF-8 orders by code point), never pointers */
      if (cmp_cond(n->tok.kind) && is_str_expr(a, n->kids[0]) && is_str_expr(a, n->kids[1])) {
        gen_borrow(a, n->kids[0]); push_x0(a);
        gen_borrow(a, n->kids[1]);
        bfmt(&a->text, "\tmov\tx1, x0\n\tldr\tx0, [sp], #16\n\tbl\t%s\n", str_cmp_fn(a));
        /* strcmp returns a 32-bit int: shift its sign bit up to bit 63 (the
         * upper half of x0 is unspecified), then compare the whole word */
        bput(&a->text, "\tmov\tx1, #32\n\tlsl\tx0, x0, x1\n\tcmp\tx0, #0\n");
        bfmt(&a->text, "\tcset\tx0, %s\n", cmp_cond(n->tok.kind));
        return;
      }
      const char *cc = cmp_cond(n->tok.kind);
      int fop = expr_type(a, n->kids[0]) == T_FLOAT || expr_type(a, n->kids[1]) == T_FLOAT;
      if (cc) { /* comparison → int/bool in x0 */
        if (fop) {
          gen_as(a, n->kids[0], T_FLOAT); push_d0(a);
          gen_as(a, n->kids[1], T_FLOAT);
          bput(&a->text, "\tfmov\td1, d0\n\tldr\td0, [sp], #16\n\tfcmp\td0, d1\n");
        } else {
          /* both sides come into the operand type first, then an unsigned type
           * compares with lo/ls/hi/hs — a u64 0 - 1 is above 5, not below it */
          const NumK *ck = num_of(a, n->kids[0]);
          if (!ck) ck = num_of(a, n->kids[1]);
          gen_expr(a, n->kids[0]); push_x0(a);
          gen_expr(a, n->kids[1]);
          bput(&a->text, "\tmov\tx1, x0\n\tldr\tx0, [sp], #16\n");
          emit_narrow_reg(a, ck, 0);
          emit_narrow_reg(a, ck, 1);
          bput(&a->text, "\tcmp\tx0, x1\n");
          if (ck && !ck->is_signed) cc = cmp_cond_u(n->tok.kind);
        }
        bfmt(&a->text, "\tcset\tx0, %s\n", cc);
        return;
      }
      if (fop && n->tok.kind != TOK_AMPAMP && n->tok.kind != TOK_PIPEPIPE) {
        gen_as(a, n->kids[0], T_FLOAT); push_d0(a);
        gen_as(a, n->kids[1], T_FLOAT);
        bput(&a->text, "\tfmov\td1, d0\n\tldr\td0, [sp], #16\n");
        switch (n->tok.kind) {
          case TOK_PLUS: bput(&a->text, "\tfadd\td0, d0, d1\n"); break;
          case TOK_MINUS: bput(&a->text, "\tfsub\td0, d0, d1\n"); break;
          case TOK_STAR: bput(&a->text, "\tfmul\td0, d0, d1\n"); break;
          case TOK_SLASH: bput(&a->text, "\tfdiv\td0, d0, d1\n"); break;
          default: unsupported(a, n->tok, "this float operator"); return;
        }
        /* f32 op f32 is single-precision, as in C */
        if (binop_f32(a, n->kids[0], n->kids[1])) emit_round_f32_reg(a, 0);
        return;
      }
      gen_expr(a, n->kids[0]);
      bput(&a->text, "\tstr\tx0, [sp, #-16]!\n"); /* push left */
      gen_expr(a, n->kids[1]);
      bput(&a->text, "\tmov\tx1, x0\n");           /* right -> x1 */
      bput(&a->text, "\tldr\tx0, [sp], #16\n");    /* pop left -> x0 */
      emit_int_binop(a, n->tok.kind, num_ty(a, n), n->tok);
      return;
    }
    case ND_MEMBER: {
      long long ev;
      if (is_error_ref(n)) { mov_imm(a, "x0", err_code(a, n->tok)); return; }
      if (enum_value(a, n, &ev)) { mov_imm(a, "x0", ev); return; }
      if (is_cap(a, n, "fs", "FileSystem") || is_cap(a, n, "io", "Console")) {
        mov_imm(a, "x0", 0); /* a capability passed on: one console, one file system */
        return;
      }
      /* .len on a slice (its length slot) or a string: under ARC its header's
       * byte count (_opo_str_blen), as the C backend reads it, so a loop to
       * s.len costs no strlen a turn; a core string is a bare literal */
      if (name_is(n->tok, "len")) {
        if (list_elem(a, n->kids[0]) || is_map_expr(a, n->kids[0])) {
          gen_list(a, n->kids[0]); /* x1 = len */
          bput(&a->text, "\tmov\tx0, x1\n");
          return;
        }
        if (is_slice_expr(a, n->kids[0], NULL, NULL)) {
          gen_slice(a, n->kids[0]); /* x1 = len */
          bput(&a->text, "\tmov\tx0, x1\n");
          return;
        }
        if (is_str_expr(a, n->kids[0])) {
          gen_borrow(a, n->kids[0]);
          if (a->arc) a->used_strrt = 1;
          bput(&a->text, a->arc ? "\tbl\t_opo_str_blen\n" : "\tbl\t_strlen\n");
          return;
        }
      }
      /* struct field read: base address in x0, then load the field */
      Token st = expr_struct(a, n->kids[0]);
      StructI *s = st.len ? struct_find(a, st) : NULL;
      int fi = s ? field_index(s, n->tok) : -1;
      if (fi >= 0) {
        Node *fty = s->ftype[fi];
        if (type_struct(a, fty) || (fty && (fty->kind == ND_TYPE_ARRAY || fty->kind == ND_TYPE_SLICE)) ||
            list_type_elem(fty) || map_type(fty)) {
          /* an aggregate is not one word: its users take its address */
          unsupported(a, n->tok, "this aggregate field used as a value here");
          return;
        }
        load_struct_addr(a, n->kids[0]);
        emit_mem(a, "ldr", s->ffloat[fi] ? "d0" : "x0", "x0", field_byte_off(a, s, fi));
        return;
      }
      unsupported(a, n->tok, "this field/member access");
      return;
    }
    case ND_INDEX: { /* slice[i] → element at ptr + i*8 */
      PtK mk = manyptr_elem(a, n); /* `m[i]` through a `[*]T`: unchecked, as C */
      if (mk.ok) { gen_manyptr_elem_addr(a, n, mk); emit_ptee_load(a, mk); return; }
      if (mk.size < 0) { unsupported(a, n->tok, "indexing a `[*]T` of this type"); return; }
      if (!is_slice_expr(a, n->kids[0], NULL, NULL) && is_str_expr(a, n->kids[0])) {
        gen_str_index(a, n); /* a string's byte, or a slice of it */
        return;
      }
      if (n->nkids > 1 && n->kids[1]->kind != ND_RANGE && list_elem(a, n->kids[0])) {
        Node *et = list_elem(a, n->kids[0]);
        if (!word_type(a, et)) { /* a struct or a List: read in place, not as a word */
          unsupported(a, n->tok, "this List element as a plain value");
          return;
        }
        list_elem_addr(a, n);
        bput(&a->text, type_is_float(et) ? "\tldr\td0, [x0]\n" : "\tldr\tx0, [x0]\n");
        return;
      }
      int elemf = 0, elems = 0;
      if (!is_slice_expr(a, n->kids[0], &elemf, &elems)) { unsupported(a, n->tok, "indexing this value"); return; }
      if (slice_elem_struct(a, n->kids[0])) { /* its words: its users take its address */
        unsupported(a, n->tok, "a struct value here");
        return;
      }
      gen_slice(a, n->kids[0]);        /* ptr → x0, len → x1 */
      bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n");
      gen_expr(a, n->kids[1]);          /* index → x0 */
      bput(&a->text, "\tmov\tx2, x0\n\tldp\tx0, x1, [sp], #16\n"); /* x2=idx, x0=ptr, x1=len */
      emit_index_check(a, "x2", "x1", n->tok);
      if (elemf) bput(&a->text, "\tldr\td0, [x0, x2, lsl #3]\n");
      else bput(&a->text, "\tldr\tx0, [x0, x2, lsl #3]\n");
      return;
    }
    case ND_SWITCH: {
      Token st = expr_struct(a, n->kids[0]);
      TaggedI *t = st.len ? tagged_find(a, st) : NULL;
      if (switch_arm_any(a, n, is_struct_value)) { /* one register cannot carry it */
        unsupported(a, n->tok, "a `switch` value that is a struct");
        return;
      }
      int keep = a->arm_sown;
      a->arm_sown = a->arc && is_str_expr(a, n); /* see nstr_fresh */
      if (t) gen_tagged_switch(a, n, t);
      else gen_switch_expr(a, n);
      a->arm_sown = keep;
      return;
    }
    case ND_IF: { /* `if c { a } else { b }` as a value (§8) */
      Node *els = n->nkids > 2 ? n->kids[2] : NULL;
      if (!els) { unsupported(a, n->tok, "an `if` value without an `else`"); return; }
      if (!if_value_scalar(a, n)) {
        unsupported(a, n->tok, "an `if` value that is not a scalar");
        return;
      }
      Ty want = expr_type(a, n);
      int e = a->label++, d = a->label++;
      int keep = a->arm_sown;
      a->arm_sown = 0;
      gen_expr(a, n->kids[0]);
      a->arm_sown = a->arc && is_str_expr(a, n); /* see nstr_fresh */
      bfmt(&a->text, "\tcbz\tx0, Lelse%d\n", e);
      gen_branch_value(a, n->kids[1], want);
      bfmt(&a->text, "\tb\tLend%d\n", d);
      bfmt(&a->text, "Lelse%d:\n", e);
      gen_branch_value(a, els, want);
      bfmt(&a->text, "Lend%d:\n", d);
      a->arm_sown = keep;
      return;
    }
    case ND_LOOP: { /* `loop { ... break v ... }` as a value (§8) */
      Node *bv = ast_loop_break_value(n);
      int li = loop_slot_idx(a, n);
      if (!bv || li < 0) {
        unsupported(a, n->tok, "this `loop` as a value");
        return;
      }
      int off = a->offs[li];
      int sv = path_scope_enter(a, ast_loop_body(n), bv); /* the names at its `break` */
      int scalar = loop_value_scalar(a, bv);
      a->nvis = sv;
      if (!scalar) {
        unsupported(a, n->tok, "a `loop` value that is not a scalar");
        return;
      }
      int lf = a->lfloat[li];
      int fi = loop_open(a, n, off, lf);
      if (fi < 0) return;
      a->loops[fi].own = a->lown[li] == OWN_STR;
      bfmt(&a->text, "Lcnt%d:\n", a->loops[fi].cont);
      gen_block(a, n->kids[0]);
      bfmt(&a->text, "\tb\tLcnt%d\n", a->loops[fi].cont);
      bfmt(&a->text, "Lbrk%d:\n", a->loops[fi].brk);
      loop_close(a, fi);
      bfmt(&a->text, "\tldr\t%s, [x29, #%d]\n", lf ? "d0" : "x0", off);
      return;
    }
    case ND_TRY: { /* try call → propagate error, else yield the value */
      int ok = a->label++;
      int isf = expr_type(a, n) == T_FLOAT; /* an f64 result comes back in d0 */
      gen_throwing_call(a, n->kids[0]); /* x0=err, x1=val (d0 if f64) */
      bfmt(&a->text, "\tcbz\tx0, Ltry%d\n", ok);
      /* propagate (x0=err): the defers and errdefers registered so far run
       * first, as on a `throw`; the error path skipped them all */
      if (a->ndefer) {
        push_x0(a);
        emit_defers(a, 1);
        bput(&a->text, "\tldr\tx0, [sp], #16\n");
      }
      bfmt(&a->text, "\tb\t%s\n", a->ret_label);
      bfmt(&a->text, "Ltry%d:\n", ok);
      if (!isf) bput(&a->text, "\tmov\tx0, x1\n");
      return;
    }
    case ND_CATCH: { /* call catch [(e)] handler → value, or handler on error */
      Node *cap = n->nkids == 3 ? n->kids[1] : NULL;
      Node *handler = n->kids[n->nkids - 1];
      int ok = a->label++, end = a->label++;
      int isf = expr_type(a, n) == T_FLOAT;
      /* a handler block whose value is used must end in one (or leave);
       * otherwise the value was whatever its last statement left in x0 */
      if (handler->kind == ND_BLOCK && !block_yields_or_diverts(handler) &&
          ast_catch_value_read(a->root, n)) {
        unsupported(a, handler->tok, "a `catch` handler block that ends without a value");
        return;
      }
      gen_throwing_call(a, n->kids[0]); /* x0=err, x1=val (d0 if f64) */
      bfmt(&a->text, "\tcbz\tx0, Lcat%d\n", ok);
      int sv = a->nvis; /* the error code is in scope in the handler only */
      if (cap) {
        int li = decl_find(a, n, cap->tok);
        bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", loff(a, li));
        vis_push(a, li);
      }
      if (handler->kind == ND_BLOCK && a->arc && nstr_fresh(a, n)) {
        /* a string value the call hands over: the block's own value is
         * owned too, so neither path is retained again (the call's string
         * was, and leaked: `let t = fs.readAll(p) catch (e) { return }`) */
        int bsv = a->nvis;
        for (int i = 0; i + 1 < handler->nkids; i++) gen_stmt(a, handler->kids[i]);
        Node *last = handler->nkids ? handler->kids[handler->nkids - 1] : NULL;
        if (last && last->kind == ND_EXPRSTMT) nstr_own(a, last->kids[0]);
        else if (last && ((last->kind == ND_IF && last->nkids > 2) || last->kind == ND_SWITCH))
          nstr_own(a, last);
        else { /* it leaves, or its value is never read: no string */
          if (last) gen_stmt(a, last);
          bput(&a->text, "\tmov\tx0, #0\n");
        }
        a->nvis = bsv;
      }
      else if (handler->kind == ND_BLOCK) gen_block(a, handler); /* may `return` */
      else if (a->arc && nstr_fresh(a, n)) nstr_own(a, handler); /* owned, as the call's is */
      else gen_as(a, handler, isf ? T_FLOAT : T_INT);        /* default value */
      a->nvis = sv;
      bfmt(&a->text, "\tb\tLcat%d\n", end);
      bfmt(&a->text, "Lcat%d:\n", ok);
      if (!isf) bput(&a->text, "\tmov\tx0, x1\n");
      bfmt(&a->text, "Lcat%d:\n", end);
      return;
    }
    case ND_ORELSE: { /* opt orelse default → present ? opt.val : default */
      if (opt_struct(a, n->kids[0])) { /* its words: its users take its address */
        unsupported(a, n->tok, "a struct value here");
        return;
      }
      int def = a->label++, end = a->label++;
      /* an f32?/f64? payload word holds a double's bits: the result is in d0 */
      int isf = expr_type(a, n) == T_FLOAT;
      int sown = a->arc && is_str_expr(a, n); /* see nstr_fresh */
      gen_optional(a, n->kids[0]);       /* x0=has, x1=val */
      bfmt(&a->text, "\tcbz\tx0, Lor%d\n", def);
      bput(&a->text, isf ? "\tfmov\td0, x1\n" : "\tmov\tx0, x1\n"); /* result = payload */
      /* an owned result: a call of ours handed its payload over; a local's
       * payload is retained */
      if (sown && (n->kids[0]->kind != ND_CALL || is_map_get(a, n->kids[0]))) emit_retain(a);
      bfmt(&a->text, "\tb\tLor%d\n", end);
      bfmt(&a->text, "Lor%d:\n", def);
      if (orelse_diverts(n->kids[1])) gen_divert(a, n->kids[1]); /* never comes back */
      else if (sown) nstr_own(a, n->kids[1]);
      else
      gen_as(a, n->kids[1], isf ? T_FLOAT : T_INT);
      bfmt(&a->text, "Lor%d:\n", end);
      return;
    }
    case ND_CALL:
      /* assert(c) (§17): a bug trap, naming the .opo file:line:col of the
       * `assert` as the C backend does. It lowered to `bl _assert`, which no
       * library defines, so a program with one did not link. */
      if (n->kids[0]->kind == ND_IDENT && n->kids[0]->tok.kind == TOK_KW_ASSERT &&
          call_argc(n) == 1) {
        int ok = a->label++;
        gen_expr(a, call_arg_n(n, 0));
        bfmt(&a->text, "\tcbnz\tx0, Lasrt%d\n", ok);
        emit_trap_at(a, "assertion failed", n->kids[0]);
        bfmt(&a->text, "Lasrt%d:\n", ok);
        return;
      }
      if (is_reflect_call(n)) { gen_reflect(a, n); return; }
      /* bare metal prints over the UART in gen_print: it used to be caught
       * here and every value written as a string, so println(42), (true) and
       * (1.5) each read their bits as a pointer and printed an empty line */
      if (n->kids[0]->kind == ND_IDENT && name_is(n->kids[0]->tok, "format")) {
        gen_format(a, n);
        return;
      }
      /* strLive(): how many heap strings are alive (ARC introspection) */
      if (n->kids[0]->kind == ND_IDENT && name_is(n->kids[0]->tok, "strLive") &&
          call_argc(n) == 0 && local_idx(a, n->kids[0]->tok) < 0 &&
          !extern_decl_of(a, n->kids[0]->tok)) {
        int user = 0;
        for (int i = 0; i < a->nfn; i++) if (tok_eq(a->fnames[i], n->kids[0]->tok)) user = 1;
        if (!user) {
          if (!a->arc) { mov_imm(a, "x0", 0); return; } /* nothing is counted */
          a->used_strrt = 1;
          bput(&a->text, "\tadrp\tx0, _opo_str_live@PAGE\n\tadd\tx0, x0, _opo_str_live@PAGEOFF\n"
                         "\tldr\tx0, [x0]\n");
          return;
        }
      }
      /* wrapTruncate(T, x) (§6): keep the low bits of `x` and reinterpret them
       * in `T` — the one integer conversion that never traps. */
      if (n->kids[0]->kind == ND_IDENT && name_is(n->kids[0]->tok, "wrapTruncate") &&
          call_argc(n) == 2) {
        Node *t = call_arg_n(n, 0), *v = call_arg_n(n, 1);
        const NumK *k = (t && t->kind == ND_IDENT) ? numk(t->tok) : NULL;
        if (k && !k->is_float && v) {
          gen_as(a, v, T_INT);
          emit_narrow(a, nty_of_name(t->tok));
          return;
        }
        unsupported(a, n->kids[0]->tok, "this wrapTruncate");
        return;
      }
      /* numeric conversion T(x) */
      if (n->kids[0]->kind == ND_IDENT && fname_is_num(n->kids[0]->tok)) {
        Node *arg = NULL;
        for (int i = 1; i < n->nkids; i++)
          if (n->kids[i]->kind == ND_ARG) { arg = n->kids[i]->kids[n->kids[i]->nkids - 1]; break; }
        if (arg) {
          int tof = fname_is_float(n->kids[0]->tok);
          int fromf = expr_type(a, arg) == T_FLOAT;
          Token sty = num_ty(a, arg);
          const NumK *sk = int_k(sty);
          const NumK *tk = int_k(nty_of_name(n->kids[0]->tok));
          if (tof) {
            /* f32(x) rounds to single precision. An unsigned source converts
             * as unsigned: scvtf would read a u64 above the i64 maximum as a
             * negative number, where C's (double) of a uint64_t does not. */
            if (!fromf && sk && !sk->is_signed) {
              gen_expr(a, arg);
              bput(&a->text, "\tucvtf\td0, x0\n");
            } else {
              gen_as(a, arg, T_FLOAT);
            }
            emit_round_f32(a, nty_of_name(n->kids[0]->tok));
            return;
          }
          if (tk && fromf) { /* float -> integer: checked, never saturated */
            gen_as(a, arg, T_FLOAT);
            emit_float_conv(a, tk, n->kids[0]->tok);
            return;
          }
          /* an integer target is checked, so a value the type cannot hold
           * traps instead of truncating */
          gen_as(a, arg, T_INT);
          if (tk && !conv_literal(arg)) emit_conv_check(a, tk, sty, n->kids[0]->tok);
          emit_narrow(a, nty_of_name(n->kids[0]->tok));
          return;
        }
      }
      if (gen_ptr_builtin(a, n)) return;
      /* collLive(): how many List and Map storages are alive (ARC introspection) */
      if (n->kids[0]->kind == ND_IDENT && name_is(n->kids[0]->tok, "collLive") &&
          call_argc(n) == 0 && local_idx(a, n->kids[0]->tok) < 0 &&
          !extern_decl_of(a, n->kids[0]->tok)) {
        int user = 0;
        for (int i = 0; i < a->nfn; i++) if (tok_eq(a->fnames[i], n->kids[0]->tok)) user = 1;
        if (!user) {
          a->used_coll = 1;
          bput(&a->text, "\tadrp\tx0, _opo_coll_live@PAGE\n\tadd\tx0, x0, _opo_coll_live@PAGEOFF\n"
                         "\tldr\tx0, [x0]\n");
          return;
        }
      }
      if (gen_print(a, n)) return;
      if (is_from_bytes(a, n)) { /* a fresh string, one byte from each word */
        Node *b = call_arg_n(n, 0);
        if (g_freestanding || !a->arc || !is_slice_expr(a, b, NULL, NULL)) {
          unsupported(a, n->tok, "this string.fromBytesLossy");
          return;
        }
        int top = a->label++, done = a->label++;
        a->used_strrt = 1;
        gen_slice(a, b); /* x0 = the words, x1 = how many */
        bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n\tmov\tx0, x1\n\tbl\t_opo_str_alloc\n"
                       "\tldp\tx1, x2, [sp], #16\n\tmov\tx3, #0\n");
        bfmt(&a->text, "Lfb%d:\n\tcmp\tx3, x2\n\tb.ge\tLfb%d\n\tldr\tx4, [x1, x3, lsl #3]\n"
                       "\tadd\tx5, x0, x3\n\tstrb\tw4, [x5]\n\tadd\tx3, x3, #1\n\tb\tLfb%d\n"
                       "Lfb%d:\n\tadd\tx5, x0, x2\n\tstrb\twzr, [x5]\n", top, done, top, done);
        return;
      }
      if (arena_call(a, n, "deinit") >= 0 && call_argc(n) == 0) { /* free every block */
        a->used_collrt = a->used_strrt = 1;
        bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tbl\t_opo_arena_deinit\n",
             loff(a, arena_call(a, n, "deinit")));
        return;
      }
      if (n->kids[0]->kind == ND_MEMBER && n->kids[0]->kids[0]->kind == ND_IDENT &&
          local_idx(a, n->kids[0]->kids[0]->tok) >= 0 &&
          a->larena[local_idx(a, n->kids[0]->kids[0]->tok)]) {
        unsupported(a, n->kids[0]->tok, "this use of an Arena");
        return;
      }
      /* a List's append, a Map's put and get (F27, F8) */
      if (n->kids[0]->kind == ND_MEMBER && list_elem(a, n->kids[0]->kids[0]) &&
          name_is(n->kids[0]->tok, "append")) {
        gen_list_append(a, n);
        return;
      }
      if (n->kids[0]->kind == ND_MEMBER && is_map_expr(a, n->kids[0]->kids[0])) {
        if (is_map_get(a, n))
          unsupported(a, n->tok, "an optional read as a plain value (unwrap it with `orelse` or `if let`)");
        else gen_map_call(a, n);
        return;
      }
      if (n->kids[0]->kind == ND_MEMBER && list_elem(a, n->kids[0]->kids[0]) &&
          !is_str_join(a, n)) {
        unsupported(a, n->kids[0]->tok, "this List method");
        return;
      }
      /* a string's method (F16): its value, where a plain value is wanted */
      if (str_method(a, n) >= 0 || is_str_join(a, n)) {
        int r = is_str_join(a, n) ? SR_STR : str_method_res(a, n);
        if (r == SR_STR || r == SR_BOOL) gen_str_method(a, n);
        else if (r == SR_OPT)
          unsupported(a, n->tok, "an optional read as a plain value (unwrap it with `orelse` or `if let`)");
        else if (r == SR_SLICE) unsupported(a, n->tok, "this use of a slice");
        else unsupported(a, n->tok, "a throwing string method outside `try` or `catch`");
        return;
      }
      if (n->kids[0]->kind == ND_IDENT) { gen_call_func(a, n); return; }
      if (n->kids[0]->kind == ND_MEMBER && recv_type(a, n->kids[0]->kids[0]).len) {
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

/* emit registered defers in reverse (LIFO); errdefers only on error exits */
static void emit_defers(Asm *a, int on_error) {
  for (int i = a->ndefer - 1; i >= 0; i--) {
    if (a->defer_err[i] && !on_error) continue;
    int saved[MAXLOCAL], nsaved = a->nvis;
    memcpy(saved, a->vis, sizeof(int) * (size_t)nsaved);
    memcpy(a->vis, a->defer_vis[i], sizeof(int) * (size_t)a->defer_nvis[i]);
    a->nvis = a->defer_nvis[i];
    gen_stmt(a, a->defers[i]->kids[0]);
    memcpy(a->vis, saved, sizeof(int) * (size_t)nsaved);
    a->nvis = nsaved;
  }
}

static void gen_block(Asm *a, Node *b) {
  int sv = a->nvis; /* a block is a scope */
  if (b->kind == ND_BLOCK)
    for (int i = 0; i < b->nkids; i++) gen_stmt(a, b->kids[i]);
  else
    gen_stmt(a, b);
  a->nvis = sv;
}

/* A `string?` slot pair {has, val} at x29+off takes a new value: a present
 * one with a reference of its own (an optional handed back by a function of
 * ours already has one), then the old string is released. */
static void gen_optstr_store(Asm *a, Node *rhs, int off) {
  int fresh = rhs && rhs->kind == ND_CALL && !is_map_get(a, rhs) &&
              ((rhs->kids[0]->kind == ND_IDENT && local_idx(a, rhs->kids[0]->tok) < 0 &&
                func_returns_opt(a, rhs->kids[0]->tok)) ||
               rhs->kids[0]->kind == ND_MEMBER);
  if (!rhs || rhs->kind == ND_NULLLIT) {
    bput(&a->text, "\tmov\tx0, #0\n\tmov\tx1, #0\n");
  } else if (is_opt_expr(a, rhs)) {
    gen_optional(a, rhs); /* has → x0, val → x1 */
    if (!fresh) {
      int sk = a->label++;
      bfmt(&a->text, "\tcbz\tx0, Lown%d\n", sk);
      bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n\tmov\tx0, x1\n");
      emit_retain(a);
      bfmt(&a->text, "\tldp\tx0, x1, [sp], #16\nLown%d:\n", sk);
    }
  } else {
    nstr_own(a, rhs);
    bput(&a->text, "\tmov\tx1, x0\n\tmov\tx0, #1\n");
  }
  int sk = a->label++;
  a->used_strrt = 1;
  bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n");
  bfmt(&a->text, "\tldr\tx9, [x29, #%d]\n\tcbz\tx9, Lown%d\n", off, sk);
  bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tbl\t_opo_str_release\nLown%d:\n", off + 8, sk);
  bput(&a->text, "\tldp\tx0, x1, [sp], #16\n");
  bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n\tstr\tx1, [x29, #%d]\n", off, off + 8);
}

static void gen_struct_build(Asm *a, StructI *s, Node *lit);
/* An `S?` local (`loptst`) takes a new value: null; another `S?` (copied whole
 * when present); or a struct value, present. Its payload owns its strings
 * (OWN_OPTSTRUCT): the new ones are retained before the old ones go, and an
 * absent payload is zero. `inplace`: a literal is built straight into the
 * payload (a declaration's, whose literal has no slots of its own). */
static void gen_optstruct_store(Asm *a, int li, Node *rhs, int inplace) {
  StructI *os = struct_find(a, a->loptst[li]);
  int off = a->offs[li], own = a->lown[li] == OWN_OPTSTRUCT;
  if (!rhs || rhs->kind == ND_NULLLIT) {
    if (own) {
      bfmt(&a->text, "\tadd\tx0, x29, #%d\n", off + 8);
      emit_struct_release(a, os); /* zeroes them */
    }
    bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n", off);
    return;
  }
  if (opt_struct(a, rhs) == os) {
    int abs = a->label++, done = a->label++;
    gen_optional(a, rhs); /* x0 = has, x1 = &S */
    bfmt(&a->text, "\tcbz\tx0, Los%d\n", abs);
    bfmt(&a->text, "\tmov\tx0, x1\n\tadd\tx1, x29, #%d\n", off + 8);
    emit_struct_copy(a, os, own);
    bfmt(&a->text, "\tmov\tx9, #1\n\tstr\tx9, [x29, #%d]\n\tb\tLos%d\nLos%d:\n", off, done, abs);
    if (own) {
      bfmt(&a->text, "\tadd\tx0, x29, #%d\n", off + 8);
      emit_struct_release(a, os);
    }
    bfmt(&a->text, "\tstr\txzr, [x29, #%d]\nLos%d:\n", off, done);
    return;
  }
  if (struct_find(a, expr_struct(a, rhs)) != os) {
    unsupported(a, rhs->tok, "this value for an optional struct");
    return;
  }
  if (inplace && rhs->kind == ND_STRUCTLIT) {
    if (own) {
      bfmt(&a->text, "\tadd\tx0, x29, #%d\n", off + 8);
      emit_struct_release(a, os);
    }
    bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tstr\tx0, [sp, #-16]!\n", off + 8);
    gen_struct_build(a, os, rhs);
    bput(&a->text, "\tadd\tsp, sp, #16\n");
  } else {
    load_struct_addr(a, rhs);
    bfmt(&a->text, "\tadd\tx1, x29, #%d\n", off + 8);
    emit_struct_copy(a, os, own);
  }
  bfmt(&a->text, "\tmov\tx9, #1\n\tstr\tx9, [x29, #%d]\n", off);
}

/* zero n words from the address in x1 (clobbers x2, x4) */
static void emit_words_zero(Asm *a, long n) {
  if (n <= 8) {
    for (long i = 0; i < n; i++) bfmt(&a->text, "\tstr\txzr, [x1, #%ld]\n", i * 8);
    return;
  }
  int top = a->label++, done = a->label++;
  mov_imm(a, "x2", n);
  bfmt(&a->text, "\tmov\tx4, #0\nLwz%d:\n\tcmp\tx4, x2\n\tb.ge\tLwz%d\n", top, done);
  bput(&a->text, "\tstr\txzr, [x1, x4, lsl #3]\n");
  bfmt(&a->text, "\tadd\tx4, x4, #1\n\tb\tLwz%d\nLwz%d:\n", top, done);
}

/* One field of a struct literal being built at the address at [sp]: field
 * `k` of struct `s` takes `val`. A nested struct literal is built in place; a
 * struct value is copied, its strings retained; a scalar is computed in the
 * field's type, and a string under ARC is a reference the struct owns. */
static void gen_field_init(Asm *a, StructI *s, int k, Node *val) {
  Node *ft = s->ftype[k];
  long off = field_byte_off(a, s, k);
  StructI *fs = type_struct(a, ft);
  if (fs) {
    if (val->kind == ND_STRUCTLIT && struct_find(a, value_struct(a, val)) == fs) {
      bput(&a->text, "\tldr\tx0, [sp]\n");
      emit_add_off(a, "x0", off);
      bput(&a->text, "\tstr\tx0, [sp, #-16]!\n");
      gen_struct_build(a, fs, val);
      bput(&a->text, "\tadd\tsp, sp, #16\n");
      return;
    }
    if (struct_find(a, expr_struct(a, val)) != fs) {
      unsupported(a, val->tok, "this value for a struct field");
      return;
    }
    load_struct_addr(a, val); /* x0 = the value's address */
    bput(&a->text, "\tldr\tx1, [sp]\n");
    emit_add_off(a, "x1", off);
    emit_struct_copy(a, fs, 0);
    return;
  }
  if (ft && ft->kind == ND_TYPE_ARRAY) { /* the elements, inline */
    long long cnt = array_decl_len(a, ft);
    Node *et = slice_elem_type(ft);
    if (!cnt || (et && et->kind == ND_TYPE_ARRAY)) {
      unsupported(a, val->tok, "an array field of this type");
      return;
    }
    if (val->kind == ND_ARRAYLIT) { /* built in place; what it leaves out is zero */
      if (val->nkids > cnt) { unsupported(a, val->tok, "more values than this array holds"); return; }
      bput(&a->text, "\tldr\tx0, [sp]\n");
      emit_add_off(a, "x0", off);
      bput(&a->text, "\tstr\tx0, [sp, #-16]!\n");
      gen_array_elems(a, val, et, cnt);
      bput(&a->text, "\tadd\tsp, sp, #16\n");
      return;
    }
    if (!is_slice_expr(a, val, NULL, NULL)) {
      unsupported(a, val->tok, "this value for an array field");
      return;
    }
    gen_slice(a, val); /* another array value: its elements copied in */
    bput(&a->text, "\tldr\tx3, [sp]\n");
    emit_add_off(a, "x3", off);
    emit_array_copy_s(a, cnt, type_struct(a, et), 1);
    return;
  }
  if (list_type_elem(ft) || map_type(ft)) {
    /* a List or Map field holds its header, as an OpoList member does: a
     * literal starts it empty; a collection value's header is copied in, and
     * the two share the elements (that local escapes, so nothing frees them) */
    if (!(list_type_elem(ft) ? list_elem(a, val) != NULL : is_map_expr(a, val))) {
      unsupported(a, val->tok, "this value for a List or Map field");
      return;
    }
    gen_list(a, val); /* x0 = p, x1 = len, x2 = cap */
    bput(&a->text, "\tldr\tx9, [sp]\n");
    emit_mem(a, "str", "x0", "x9", off);
    emit_mem(a, "str", "x1", "x9", off + 8);
    emit_mem(a, "str", "x2", "x9", off + 16);
    return;
  }
  if (ft && ft->kind == ND_TYPE_SLICE) { /* a view of a slice the caller owns */
    if (val->kind == ND_ARRAYLIT || !is_slice_expr(a, val, NULL, NULL)) {
      unsupported(a, val->tok, "this value for a `[]T` field");
      return;
    }
    gen_slice(a, val);
    bput(&a->text, "\tldr\tx9, [sp]\n");
    emit_mem(a, "str", "x0", "x9", off);
    emit_mem(a, "str", "x1", "x9", off + 8);
    return;
  }
  if (is_opt_expr(a, val)) { /* a field is one word here: it would get the flag */
    unsupported(a, val->tok, "an optional value in a struct field");
    return;
  }
  if (s->ffloat[k]) {
    gen_as(a, val, T_FLOAT);
    emit_round_f32(a, type_nty(ft));
    bput(&a->text, "\tldr\tx9, [sp]\n");
    emit_mem(a, "str", "d0", "x9", off);
    return;
  }
  if (s->fstr[k] && a->arc) nstr_own(a, val); /* the struct owns it */
  else {
    gen_as(a, val, T_INT);
    emit_narrow(a, type_nty(ft));
  }
  bput(&a->text, "\tldr\tx9, [sp]\n");
  emit_mem(a, "str", "x0", "x9", off);
}

/* Build struct literal `lit` (of struct `s`) in the storage whose address is
 * at [sp], which stays there. The values are computed and stored in the order
 * the literal names them; every field the literal leaves unset — after
 * fill_field_defaults, one with no default whose zero is all zero bits — is
 * zeroed (§17 zero-init). The storage must own no strings when this starts:
 * the caller releases them. A literal assigned over a value that its own
 * fields read (`p = P{ x: p.y, y: p.x }`) is built in slots of its own and
 * copied, so it reads the old fields. */
static void gen_struct_build(Asm *a, StructI *s, Node *lit) {
  char set[MAXFIELDS] = {0};
  int pos = 0;
  struct_words(a, s);
  for (int i = 1; i < lit->nkids; i++) {
    Node *f = lit->kids[i];
    Node *val = f->kind == ND_FIELDINIT ? f->kids[0] : f;
    int k = f->kind == ND_FIELDINIT ? field_index(s, f->tok) : pos++;
    if (k < 0 || k >= s->nf || set[k]) {
      unsupported(a, f->tok, "this struct literal field");
      return;
    }
    set[k] = 1;
    if (!ptr_sink_ok(a, s->ftype[k], val)) return;
    gen_field_init(a, s, k, val);
  }
  for (int k = 0; k < s->nf; k++) {
    if (set[k]) continue;
    bput(&a->text, "\tldr\tx1, [sp]\n");
    emit_add_off(a, "x1", field_byte_off(a, s, k));
    emit_words_zero(a, type_words(a, s->ftype[k]));
  }
}

/* `target = rhs` for a target of struct type `s` (a local, `self`, a field):
 * the value first (a literal is built in slots of its own), then the
 * target's address; the copy retains the new strings and releases the old */
static void gen_struct_assign(Asm *a, StructI *s, Node *target, Node *rhs) {
  if (struct_find(a, expr_struct(a, rhs)) != s) {
    unsupported(a, rhs->tok, "this value for a struct");
    return;
  }
  load_struct_addr(a, rhs);
  bput(&a->text, "\tstr\tx0, [sp, #-16]!\n");
  load_struct_addr(a, target);
  bput(&a->text, "\tmov\tx1, x0\n\tldr\tx0, [sp], #16\n");
  emit_struct_copy(a, s, 1);
}

/* ---- loops, labels, and `loop` as a value (§8) -------------------------- */

/* A `loop` value travels in one register, so only a scalar can carry it. A
 * struct, slice or optional would be truncated to a word — refuse it instead. */
static int loop_value_scalar(Asm *a, Node *bv) {
  if (!bv) return 0;
  if (bv->kind == ND_STRUCTLIT || bv->kind == ND_ARRAYLIT ||
      bv->kind == ND_NULLLIT || bv->kind == ND_TUPLE)
    return 0;
  if (is_slice_expr(a, bv, NULL, NULL)) return 0;
  if (list_elem(a, bv) || is_map_expr(a, bv)) return 0; /* three words */
  if (expr_struct(a, bv).len) return 0;
  if (is_opt_expr(a, bv)) return 0; /* an optional local, or a call of an `-> T?` */
  if (bv->kind == ND_IDENT) {
    int i = local_idx(a, bv->tok);
    if (i >= 0 && (a->lslice[i] || a->lstruct[i].len)) return 0;
  }
  return 1;
}

/* Open a loop frame. `off` is the frame slot a value loop's `break v` fills, or
 * -1 for a loop that produces nothing. */
static int loop_open(Asm *a, Node *n, int off, int isf) {
  if (a->nloops >= 32) {
    unsupported(a, n->tok, "loops nested this deeply");
    return -1;
  }
  int i = a->nloops++;
  a->loops[i].label = n->label;
  a->loops[i].brk = a->label++;
  a->loops[i].cont = a->label++;
  a->loops[i].isval = off >= 0;
  a->loops[i].off = off;
  a->loops[i].isf = isf;
  a->loops[i].own = 0;
  return i;
}

static void loop_close(Asm *a, int fi) {
  if (fi >= 0) a->nloops = fi;
}

/* the frame a `break`/`continue` leaves: the innermost loop, or the one whose
 * label it names (sema has already rejected a label that names no loop) */
static int loop_find(Asm *a, Node *n) {
  if (n->label.len == 0) return a->nloops - 1;
  for (int i = a->nloops - 1; i >= 0; i--)
    if (tok_eq(a->loops[i].label, n->label)) return i;
  return -1;
}

/* A present value as an optional's payload word, in x0. An f32?/f64?
 * payload is computed in d0 and kept as its bits (an f32 rounded to single
 * first): taking x0 after a float expression stored whatever x0 held, so
 * `let v: f64? = 2.5` read back 1. */
static void gen_opt_payload(Asm *a, Node *v, Token pnty) {
  if (nty_is_float(pnty)) {
    gen_as(a, v, T_FLOAT);
    emit_round_f32(a, pnty);
    bput(&a->text, "\tfmov\tx0, d0\n");
  } else {
    gen_expr(a, v);
  }
}

/* `let`/`var`: its initializer is evaluated in the enclosing scope (where the
 * name still means any outer declaration), then stored into local `li` */
static int ptr_sink_ok(Asm *a, Node *dt, Node *v);
static void gen_vardecl(Asm *a, Node *n, int li) {
  Node *init = vardecl_init(n);
  Node *dt = decl_type(n);
  if (!ptr_sink_ok(a, dt, init)) return;
  /* a lambda (§7): its code address, or a copy of each value it captures —
   * taken now, as C's closure environment is */
  if (li >= 0 && a->llam[li]) {
    LamI *L = &a->lams[a->llam[li] - 1];
    if (!L->ncap) {
      emit_fn_addr(a, L->fn->tok);
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", a->offs[li]);
    }
    for (int i = 0; i < L->ncap; i++) {
      bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", local_off(a, L->caps[i]));
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", a->offs[li] + 8 * i);
    }
    return;
  }
  if (li >= 0 && a->lfnt[li]) { /* a function value: a code address */
    if (init) gen_expr(a, init);
    else mov_imm(a, "x0", 0);
    bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", a->offs[li]);
    return;
  }
  /* slice local: from an array literal (fill inline backing) or copy of a
   * slice-valued expression */
  if (type_is_slice(dt) || (init && is_slice_expr(a, init, NULL, NULL))) {
    if (li < 0) return;
    if (!dt && arena_alloc_elem(a, init)) { /* as the C backend refuses it */
      unsupported(a, n->tok, "an arena allocation without a declared type (`let xs: []T = …`)");
      return;
    }
    int off = a->offs[li];
    long long alen = array_decl_len(a, dt);
    if (alen && init && init->kind == ND_ARRAYLIT && init->nkids > alen) {
      unsupported(a, n->tok, "more values than this array holds");
      return;
    }
    StructI *es = struct_find(a, a->lelemst[li]);
    if (a->lown[li] == OWN_ARRAY) emit_local_release(a, li); /* run again: last time's */
    if (init && init->kind == ND_ARRAYLIT && es) { /* elements of a struct type */
      long long cnt = alen > init->nkids ? alen : init->nkids;
      bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tstr\tx0, [sp, #-16]!\n", off + 16);
      gen_array_elems(a, init, slice_elem_type(dt), cnt);
      bput(&a->text, "\tldr\tx0, [sp], #16\n");
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off);
      mov_imm(a, "x1", cnt);
      bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", off + 8);
    } else if (init && init->kind == ND_ARRAYLIT) {
      int backing = off + 16; /* backing region follows the {ptr,len} header */
      for (int i = 0; i < init->nkids; i++) {
        if (a->lelemf[li]) {
          gen_as(a, init->kids[i], T_FLOAT);
          emit_round_f32(a, a->lelemn[li]); /* a []f32 literal holds singles */
          bfmt(&a->text, "\tstr\td0, [x29, #%d]\n", backing + i * 8);
        }
        else {
          gen_expr(a, init->kids[i]);
          emit_narrow(a, a->lelemn[li]); /* a []u8 literal holds bytes */
          bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", backing + i * 8);
        }
      }
      /* a `[N]T` literal that sets fewer than N elements leaves the rest
       * zero, and the view still spans all N */
      for (long long i = init->nkids; i < alen; i++)
        bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n", backing + (int)i * 8);
      bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tstr\tx0, [x29, #%d]\n", backing, off);
      mov_imm(a, "x1", alen > init->nkids ? alen : init->nkids);
      bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", off + 8);
    } else if (init && a->larr[li] > 0) {
      /* an array from another array value: copy the elements into this
       * local's own backing, which follows the {ptr,len} header */
      int backing = off + 16;
      gen_slice(a, init);                 /* {ptr,len} → x0,x1 */
      bfmt(&a->text, "\tadd\tx3, x29, #%d\n", backing);
      emit_array_copy_s(a, a->larr[li], es, 1); /* released above: the copy's own */
      bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tstr\tx0, [x29, #%d]\n", backing, off);
      mov_imm(a, "x1", a->larr[li]);
      bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", off + 8);
    } else if (init) {
      gen_slice(a, init);                 /* {ptr,len} → x0,x1 */
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off);
      bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", off + 8);
    } else if (alen) {
      /* `var buf: [N]T` — N zeroed elements of storage, and a view over
       * them (§3). Storing {NULL, 0} instead made `.len` 0 and every index
       * a read through a null pointer. */
      int backing = off + 16;
      if (es) { /* N structs' words */
        bfmt(&a->text, "\tadd\tx1, x29, #%d\n", backing);
        emit_words_zero(a, alen * struct_words(a, es));
      } else
      for (long long i = 0; i < alen; i++)
        bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n", backing + (int)i * 8);
      bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tstr\tx0, [x29, #%d]\n", backing, off);
      mov_imm(a, "x1", alen);
      bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", off + 8);
    } else if (dt && dt->kind == ND_TYPE_ARRAY) {
      unsupported(a, n->tok, "a fixed-size array whose length is not a constant");
      return;
    } else {
      bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n\tstr\txzr, [x29, #%d]\n", off, off + 8);
    }
    return;
  }
  /* tagged-union constructor: let g = Enum.variant(args) → {tag, payload...} */
  int vidx;
  TaggedI *tc = init ? tagged_ctor(a, init, &vidx) : NULL;
  if (tc) {
    int off = loff(a, li);
    mov_imm(a, "x0", vidx);
    bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off); /* tag */
    int p = 0;
    for (int i = 1; i < init->nkids; i++) {
      if (init->kids[i]->kind != ND_ARG) continue;
      Node *v = init->kids[i]->kids[init->kids[i]->nkids - 1];
      if (p < 4 && tc->vff[vidx][p]) {
        gen_as(a, v, T_FLOAT);
        if (vidx >= 0) emit_round_f32(a, tc->vfn[vidx][p]);
        bfmt(&a->text, "\tstr\td0, [x29, #%d]\n", off + 8 + p * 8);
      }
      else {
        gen_expr(a, v);
        /* a sized payload is stored in its width, so an arm that binds it
         * reads back a u8 255, not the 64-bit word it was computed in */
        if (p < 4 && vidx >= 0) emit_narrow(a, tc->vfn[vidx][p]);
        bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off + 8 + p * 8);
      }
      p++;
    }
    return;
  }
  /* a List or Map: its header. A literal (or none) starts empty, with no
   * storage; anything else is copied whole, sharing its elements as a copy
   * of an OpoList does. `var b = a` is invalid C in the C backend (an
   * untyped copy of a collection), so it is refused here too. */
  if (li >= 0 && a->larena[li]) { /* Arena.init(parent): no blocks yet */
    bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n", a->offs[li]);
    return;
  }
  if (li >= 0 && (a->llist[li] || a->lmap[li])) {
    int off = a->offs[li];
    if (!init || list_lit_elem(init) || map_lit(init)) {
      if (init && init->nkids > 1) { unsupported(a, init->tok, "a collection literal with elements"); return; }
      bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n\tstr\txzr, [x29, #%d]\n\tstr\txzr, [x29, #%d]\n",
           off, off + 8, off + 16);
      return;
    }
    if (init->kind == ND_IDENT && !decl_type(n)) {
      unsupported(a, n->tok, "an untyped copy of a List or Map (`var b = a`)");
      return;
    }
    if (init->kind == ND_MEMBER && !decl_type(n)) { /* C refuses its type too */
      unsupported(a, n->tok, "an untyped copy of a List or Map field (`let r = s.xs`; "
                             "write its type)");
      return;
    }
    gen_list(a, init);
    bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n\tstr\tx1, [x29, #%d]\n\tstr\tx2, [x29, #%d]\n",
         off, off + 8, off + 16);
    return;
  }
  /* optional variable: {has, val} */
  Node *dtype = decl_type(n);
  if (type_is_optional(dtype) || (init && init->kind == ND_NULLLIT) ||
      (li >= 0 && a->lopt[li])) {
    int off = loff(a, li);
    if (li >= 0 && a->loptst[li].len) { gen_optstruct_store(a, li, init, 1); return; }
    if (li >= 0 && a->lown[li] == OWN_OPTSTR) { gen_optstr_store(a, init, off); return; }
    if (!init || init->kind == ND_NULLLIT) {
      bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n", off);
    } else if (is_opt_expr(a, init)) {
      gen_optional(a, init); /* has → x0, val → x1 */
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off);
      bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", off + 8);
    } else {
      gen_opt_payload(a, init, li >= 0 ? a->loptn[li] : (Token){0});
      bput(&a->text, "\tmov\tx1, #1\n");
      bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", off);
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off + 8);
    }
    return;
  }
  /* a struct local: a literal is built in its inline words, any other struct
   * value copied there. Run again (in a loop), the local first gives up the
   * strings it held (zeroed on entry). */
  StructI *s = li >= 0 && !a->lptr[li] ? struct_find(a, a->lstruct[li]) : NULL;
  if (s) {
    int off = a->offs[li];
    if (init && init->kind == ND_STRUCTLIT && struct_find(a, value_struct(a, init)) == s) {
      if (a->lown[li]) {
        bfmt(&a->text, "\tadd\tx0, x29, #%d\n", off);
        emit_struct_release(a, s);
      }
      bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tstr\tx0, [sp, #-16]!\n", off);
      gen_struct_build(a, s, init);
      bput(&a->text, "\tadd\tsp, sp, #16\n");
    } else if (init && struct_find(a, expr_struct(a, init)) == s) {
      load_struct_addr(a, init);
      bfmt(&a->text, "\tadd\tx1, x29, #%d\n", off);
      emit_struct_copy(a, s, a->lown[li] != OWN_NONE);
    } else {
      unsupported(a, n->tok, init ? "this value for a struct" : "a struct declared without a value");
    }
    return;
  }
  int off = loff(a, li);
  int vli = li;
  int isf = vli >= 0 && a->lfloat[vli];
  if (li >= 0 && a->lown[li] == OWN_STR) { /* a string local owns its string */
    if (init) nstr_own(a, init); else mov_imm(a, "x0", 0);
    store_owned(a, off);
    return;
  }
  if (init) gen_as(a, init, isf ? T_FLOAT : T_INT);
  else if (isf) bput(&a->text, "\tfmov\td0, xzr\n");
  else mov_imm(a, "x0", 0);
  if (isf) { /* an f32 local holds only what a single can represent */
    if (vli >= 0) emit_round_f32(a, a->lnty[vli]);
    bfmt(&a->text, "\tstr\td0, [x29, #%d]\n", off);
  } else {
    if (vli >= 0) emit_narrow(a, a->lnty[vli]); /* a sized local, its width only */
    bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off);
  }
  return;
}

/* `_ = v` (§3): v runs for what it does, and its value goes nowhere — the
 * way each kind of value is evaluated, a fresh string parked for the
 * statement to release. `_ = f() catch { … }` runs the handler block, as
 * statements, on an error: there is no value either way. */
static void gen_discard(Asm *a, Node *v) {
  if (v->kind == ND_CATCH && v->kids[v->nkids - 1]->kind == ND_BLOCK && v->kids[0]->kind == ND_CALL) {
    Node *cap = v->nkids == 3 ? v->kids[1] : NULL;
    int ok = a->label++;
    gen_throwing_call(a, v->kids[0]); /* x0 = err (a struct result in its slots) */
    bfmt(&a->text, "\tcbz\tx0, Ldis%d\n", ok);
    int sv = a->nvis;
    if (cap) {
      int li = decl_find(a, v, cap->tok);
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", loff(a, li));
      vis_push(a, li);
    }
    gen_block(a, v->kids[v->nkids - 1]);
    a->nvis = sv;
    bfmt(&a->text, "Ldis%d:\n", ok);
    return;
  }
  if (is_struct_value(a, v)) load_struct_addr(a, v);
  else if (list_elem(a, v) || is_map_expr(a, v)) gen_list(a, v);
  else if (is_opt_expr(a, v)) gen_optional(a, v);
  else if (!is_str_expr(a, v) && is_slice_expr(a, v, NULL, NULL)) gen_slice(a, v);
  else gen_borrow(a, v);
}

static void gen_stmt_node(Asm *a, Node *n);
/* A statement gives up the strings it parked when it ends, as each C
 * statement releases its temporaries (`ctx.io.println(format(…))` then
 * `strLive()` counted the format() result here until the function returned).
 * A statement that leaves early (`return`, `break`) keeps its slots set; the
 * next park into one, or the return, releases them. */
static void gen_stmt(Asm *a, Node *n) {
  int pm = a->npend;
  gen_stmt_node(a, n);
  for (int i = a->npend - 1; i >= pm; i--) {
    int off = a->offs[a->pend[i]];
    a->used_strrt = 1;
    bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tbl\t_opo_str_release\n\tstr\txzr, [x29, #%d]\n",
         off, off);
  }
  a->npend = pm;
}
static void gen_stmt_node(Asm *a, Node *n) {
  switch (n->kind) {
    case ND_BLOCK:
      gen_block(a, n);
      return;
    case ND_VARDECL: {
      int li = decl_find(a, n, n->tok);
      if (li < 0) { unsupported(a, n->tok, "this declaration (no frame slot)"); return; }
      gen_vardecl(a, n, li);
      vis_push(a, li); /* in scope from here to the end of its block */
      return;
    }
    case ND_ASSIGN: {
      if (f32_meet_op(n->tok.kind)) f32_literal_meets(a, n->kids[1], n->kids[0]);
      /* `m[i] = v` through a `[*]T`: a store through `&m[i]` */
      if (n->kids[0]->kind == ND_INDEX && manyptr_elem(a, n->kids[0]).size != 0) {
        Token amp = n->kids[0]->tok;
        amp.kind = TOK_AMP;
        Node *addr = node_new(ND_UNARY, amp); /* not in the tree: never freed with it */
        node_add(addr, n->kids[0]);
        if (manyptr_elem(a, n->kids[0]).ok)
          gen_store_through(a, addr, n->kids[1], n->tok.kind, n->tok, 0);
        else
          unsupported(a, n->tok, "indexing a `[*]T` of this type");
        return;
      }
      /* a struct-typed target (a local, `self`, a field of struct type, `*p`)
       * takes a copy of the value, word by word: as one word it kept only the
       * first field (`s = r` left s.y as it was) */
      if (n->tok.kind == TOK_EQ) {
        StructI *ts = struct_find(a, expr_struct(a, n->kids[0]));
        if (ts) {
          if (!ptr_struct_of(a, n->kids[0]).len || (n->kids[0]->kind == ND_UNARY &&
                                                   n->kids[0]->tok.kind == TOK_STAR)) {
            gen_struct_assign(a, ts, n->kids[0], n->kids[1]);
            return;
          }
        }
      }
      /* slice element assignment: xs[i] = v (and the compound forms) */
      if (n->kids[0]->kind == ND_INDEX && n->kids[0]->nkids > 1 &&
          n->kids[0]->kids[1]->kind != ND_RANGE) {
        Node *tgt = n->kids[0];
        int elemf = 0;
        if (list_elem(a, tgt->kids[0])) { gen_list_index_assign(a, n); return; }
        if (!is_slice_expr(a, tgt->kids[0], &elemf, NULL)) {
          unsupported(a, n->tok, "this assignment target");
          return;
        }
        gen_slice(a, tgt->kids[0]);                       /* x0 = ptr, x1 = len */
        bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n");
        gen_expr(a, tgt->kids[1]);                        /* x0 = index */
        bput(&a->text, "\tldp\tx1, x3, [sp], #16\n");      /* x1 = ptr, x3 = len */
        emit_index_check(a, "x0", "x3", tgt->tok);
        bput(&a->text, "\tadd\tx0, x1, x0, lsl #3\n");    /* x0 = &xs[i] */
        push_x0(a);                                       /* keep the address */
        Token enty = slice_elem_nty(a, tgt->kids[0]);
        if (n->tok.kind == TOK_EQ) {
          gen_as(a, n->kids[1], elemf ? T_FLOAT : T_INT);
          if (elemf) emit_round_f32(a, enty); else emit_narrow(a, enty);
        } else if (elemf) {
          gen_as(a, n->kids[1], T_FLOAT);
          bput(&a->text, "\tfmov\td1, d0\n\tldr\tx2, [sp]\n\tldr\td0, [x2]\n");
          switch (n->tok.kind) {
            case TOK_PLUSEQ: bput(&a->text, "\tfadd\td0, d0, d1\n"); break;
            case TOK_MINUSEQ: bput(&a->text, "\tfsub\td0, d0, d1\n"); break;
            case TOK_STAREQ: bput(&a->text, "\tfmul\td0, d0, d1\n"); break;
            case TOK_SLASHEQ: bput(&a->text, "\tfdiv\td0, d0, d1\n"); break;
            default: unsupported(a, n->tok, "this compound assignment"); return;
          }
          emit_round_f32(a, enty);
        } else {
          gen_expr(a, n->kids[1]);
          bput(&a->text, "\tmov\tx1, x0\n\tldr\tx2, [sp]\n\tldr\tx0, [x2]\n");
          emit_int_binop(a, n->tok.kind, enty, n->tok);
        }
        bput(&a->text, "\tldr\tx2, [sp], #16\n");
        bput(&a->text, elemf ? "\tstr\td0, [x2]\n" : "\tstr\tx0, [x2]\n");
        return;
      }
      /* struct field assignment: self.width = ... (simple `=` only) */
      if (n->kids[0]->kind == ND_MEMBER) {
        Node *mem = n->kids[0];
        Token st = expr_struct(a, mem->kids[0]);
        StructI *s = st.len ? struct_find(a, st) : NULL;
        int fi = s ? field_index(s, mem->tok) : -1;
        Node *fty = fi >= 0 ? s->ftype[fi] : NULL;
        if (fty && type_is_slice(fty) && n->tok.kind == TOK_EQ) {
          /* `g.cells = xs`: a `[N]T` field takes a copy of the elements, a
           * `[]T` field the view */
          Node *rhs = n->kids[1];
          if (!is_slice_expr(a, rhs, NULL, NULL) ||
              (rhs->kind == ND_ARRAYLIT && fty->kind == ND_TYPE_SLICE)) {
            unsupported(a, n->tok, "this value for an array field");
            return;
          }
          if (rhs->kind == ND_ARRAYLIT) gen_arraylit_temp(a, rhs, slice_elem_type(fty));
          else gen_slice(a, rhs);
          bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n");
          load_struct_addr(a, mem->kids[0]);
          emit_add_off(a, "x0", field_byte_off(a, s, fi));
          if (fty->kind == ND_TYPE_SLICE) {
            bput(&a->text, "\tldp\tx1, x2, [sp], #16\n\tstr\tx1, [x0]\n\tstr\tx2, [x0, #8]\n");
            return;
          }
          bput(&a->text, "\tmov\tx3, x0\n\tldp\tx0, x1, [sp], #16\n");
          emit_array_copy_s(a, array_decl_len(a, fty), type_struct(a, slice_elem_type(fty)), 2);
          return;
        }
        if (fty && (list_type_elem(fty) || map_type(fty))) {
          /* `g.rows = xs`: the field takes the header, sharing the elements;
           * the one it held is not freed (C's struct assignment neither) */
          Node *rhs = n->kids[1];
          if (n->tok.kind != TOK_EQ ||
              !(list_type_elem(fty) ? list_elem(a, rhs) != NULL : is_map_expr(a, rhs))) {
            unsupported(a, n->tok, "this assignment to a List or Map field");
            return;
          }
          gen_list(a, rhs);
          bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n\tstr\tx2, [sp, #-16]!\n");
          coll_field_addr(a, mem);
          bput(&a->text, "\tldr\tx2, [sp], #16\n\tldp\tx3, x1, [sp], #16\n"
                         "\tstr\tx3, [x0]\n\tstr\tx1, [x0, #8]\n\tstr\tx2, [x0, #16]\n");
          return;
        }
        if (fty && (fty->kind == ND_TYPE_ARRAY || fty->kind == ND_TYPE_SLICE ||
                    type_struct(a, fty))) {
          unsupported(a, n->tok, "this assignment to an aggregate field");
          return;
        }
        long fo = fi >= 0 ? field_byte_off(a, s, fi) : 0;
        if (fi >= 0 && n->tok.kind == TOK_EQ && s->fstr[fi] && a->arc) {
          /* a struct owns its string fields: the new one first, then the old
           * one goes (struct storage here is a local's, or a pointer to one) */
          nstr_own(a, n->kids[1]);
          push_x0(a);
          load_struct_addr(a, mem->kids[0]);
          emit_add_off(a, "x0", fo);
          push_x0(a);
          bput(&a->text, "\tldr\tx0, [x0]\n");
          a->used_strrt = 1;
          bput(&a->text, "\tbl\t_opo_str_release\n\tldr\tx1, [sp], #16\n\tldr\tx0, [sp], #16\n");
          bput(&a->text, "\tstr\tx0, [x1]\n");
          return;
        }
        if (fi >= 0 && n->tok.kind == TOK_EQ && !ptr_sink_ok(a, s->ftype[fi], n->kids[1])) return;
        if (fi >= 0 && n->tok.kind == TOK_EQ) {
          int isf = s->ffloat[fi];
          gen_as(a, n->kids[1], isf ? T_FLOAT : T_INT);
          if (isf) emit_round_f32(a, type_nty(s->ftype[fi]));
          else emit_narrow(a, type_nty(s->ftype[fi]));
          if (isf) push_d0(a); else push_x0(a);   /* save value */
          load_struct_addr(a, mem->kids[0]);        /* base -> x0 */
          emit_add_off(a, "x0", fo);
          if (isf) bput(&a->text, "\tldr\td1, [sp], #16\n\tstr\td1, [x0]\n");
          else bput(&a->text, "\tmov\tx1, x0\n\tldr\tx0, [sp], #16\n\tstr\tx0, [x1]\n");
          return;
        }
        if (fi >= 0 && !s->fstr[fi]) {
          /* `s.f op= v`: the field's address, then the value; the operator
           * computes in the field's type, as a slice element's does */
          Token fnty = type_nty(fty);
          load_struct_addr(a, mem->kids[0]);
          emit_add_off(a, "x0", fo);
          push_x0(a);
          if (s->ffloat[fi]) {
            gen_as(a, n->kids[1], T_FLOAT);
            bput(&a->text, "\tfmov\td1, d0\n\tldr\tx2, [sp]\n\tldr\td0, [x2]\n");
            switch (n->tok.kind) {
              case TOK_PLUSEQ: bput(&a->text, "\tfadd\td0, d0, d1\n"); break;
              case TOK_MINUSEQ: bput(&a->text, "\tfsub\td0, d0, d1\n"); break;
              case TOK_STAREQ: bput(&a->text, "\tfmul\td0, d0, d1\n"); break;
              case TOK_SLASHEQ: bput(&a->text, "\tfdiv\td0, d0, d1\n"); break;
              default: unsupported(a, n->tok, "this compound assignment"); return;
            }
            emit_round_f32(a, fnty);
            bput(&a->text, "\tldr\tx2, [sp], #16\n\tstr\td0, [x2]\n");
          } else {
            gen_expr(a, n->kids[1]);
            bput(&a->text, "\tmov\tx1, x0\n\tldr\tx2, [sp]\n\tldr\tx0, [x2]\n");
            emit_int_binop(a, n->tok.kind, fnty, n->tok);
            bput(&a->text, "\tldr\tx2, [sp], #16\n\tstr\tx0, [x2]\n");
          }
          return;
        }
        unsupported(a, n->tok, "this assignment target");
        return;
      }
      /* a store through a pointer: `*p = v`, `*p += v` */
      if (n->kids[0]->kind == ND_UNARY && n->kids[0]->tok.kind == TOK_STAR && n->kids[0]->nkids) {
        gen_store_through(a, n->kids[0]->kids[0], n->kids[1], n->tok.kind, n->tok, 0);
        return;
      }
      if (n->kids[0]->kind != ND_IDENT) { unsupported(a, n->tok, "this assignment target"); return; }
      if (name_is(n->kids[0]->tok, "_") && n->tok.kind == TOK_EQ &&
          local_idx(a, n->kids[0]->tok) < 0) {
        gen_discard(a, n->kids[1]);
        return;
      }
      /* a local, or a top-level `var` (its storage at its label) */
      int li = local_idx(a, n->kids[0]->tok);
      if (li < 0) { unsupported(a, n->kids[0]->tok, "assignment to unknown variable"); return; }
      if (a->llam[li] && a->lams[a->llam[li] - 1].ncap) {
        unsupported(a, n->kids[0]->tok, "assigning to a capturing lambda");
        return;
      }
      int off = a->offs[li];
      if (li >= 0 && (a->llist[li] || a->lmap[li])) { /* a whole header (no free: C's neither) */
        if (n->tok.kind != TOK_EQ) { unsupported(a, n->tok, "this compound assignment"); return; }
        gen_list(a, n->kids[1]);
        bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n\tstr\tx1, [x29, #%d]\n\tstr\tx2, [x29, #%d]\n",
             off, off + 8, off + 16);
        return;
      }
      if (!ptr_sink_ok(a, a->lptrt[li], n->kids[1])) return;
      if (a->lptrt[li] && n->tok.kind != TOK_EQ) {
        unsupported(a, n->tok, "arithmetic on a pointer");
        return;
      }
      /* assigning to an array copies the elements into its own storage (§5) */
      if (li >= 0 && a->lslice[li] && n->tok.kind == TOK_EQ) {
        if (!is_slice_expr(a, n->kids[1], NULL, NULL)) { unsupported(a, n->tok, "this slice assignment"); return; }
        if (n->kids[1]->kind == ND_ARRAYLIT) /* a literal in the local's element type */
          gen_arraylit_temp(a, n->kids[1], a->ldecl[li] ? slice_elem_type(decl_type(a->ldecl[li])) : NULL);
        else
        gen_slice(a, n->kids[1]);                       /* {ptr,len} → x0,x1 */
        if (!a->larr[li]) { /* a slice is a view: it takes the new {ptr,len} */
          emit_local_ldst(a, "str", "x0", li, 0);
          emit_local_ldst(a, "str", "x1", li, 8);
          return;
        }
        emit_local_ldst(a, "ldr", "x3", li, 0); /* this array's storage */
        emit_array_copy_s(a, a->larr[li], struct_find(a, a->lelemst[li]), 2);
        return;
      }
      if (li >= 0 && a->lown[li] == OWN_OPTSTR && n->tok.kind == TOK_EQ) {
        gen_optstr_store(a, n->kids[1], off);
        return;
      }
      if (li >= 0 && a->loptst[li].len && n->tok.kind == TOK_EQ) {
        gen_optstruct_store(a, li, n->kids[1], 0);
        return;
      }
      if (li >= 0 && a->lopt[li] && n->tok.kind == TOK_EQ) {
        if (n->kids[1]->kind == ND_NULLLIT) {
          bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n", off);
        } else if (is_opt_expr(a, n->kids[1])) {
          gen_optional(a, n->kids[1]); /* has → x0, val → x1 */
          bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off);
          bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", off + 8);
        } else {
          gen_opt_payload(a, n->kids[1], a->loptn[li]);
          bput(&a->text, "\tmov\tx1, #1\n");
          bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", off);
          bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off + 8);
        }
        return;
      }
      int isf = li >= 0 && a->lfloat[li];
      Token lnty = li >= 0 ? a->lnty[li] : (Token){0};
      if (li >= 0 && a->lown[li] == OWN_STR && n->tok.kind == TOK_EQ) {
        nstr_own(a, n->kids[1]); /* the new string first (it may be the old one) */
        store_owned_li(a, li);
        return;
      }
      if (n->tok.kind == TOK_EQ) {
        gen_as(a, n->kids[1], isf ? T_FLOAT : T_INT);
        if (isf) emit_round_f32(a, lnty); else emit_narrow(a, lnty);
      } else if (isf) {
        /* float compound: load d0, op with rhs in d1, store */
        gen_as(a, n->kids[1], T_FLOAT);
        bput(&a->text, "\tfmov\td1, d0\n");
        emit_local_ldst(a, "ldr", "d0", li, 0);
        switch (n->tok.kind) {
          case TOK_PLUSEQ: bput(&a->text, "\tfadd\td0, d0, d1\n"); break;
          case TOK_MINUSEQ: bput(&a->text, "\tfsub\td0, d0, d1\n"); break;
          case TOK_STAREQ: bput(&a->text, "\tfmul\td0, d0, d1\n"); break;
          case TOK_SLASHEQ: bput(&a->text, "\tfdiv\td0, d0, d1\n"); break;
          default: unsupported(a, n->tok, "this compound assignment"); return;
        }
        emit_round_f32(a, lnty);
      } else {
        /* int compound: load, op in the variable's width, store */
        gen_expr(a, n->kids[1]);
        bput(&a->text, "\tmov\tx1, x0\n");
        emit_local_ldst(a, "ldr", "x0", li, 0);
        if (a->laddr[li]) emit_narrow(a, lnty); /* see ND_IDENT */
        emit_int_binop(a, n->tok.kind, lnty, n->tok);
      }
      emit_local_ldst(a, "str", isf ? "d0" : "x0", li, 0);
      return;
    }
    case ND_EXPRSTMT:
      gen_borrow(a, n->kids[0]); /* a value nobody keeps */
      return;
    case ND_SWITCH: { /* a switch statement: each arm's body runs as a statement */
      Token st = expr_struct(a, n->kids[0]);
      TaggedI *t = st.len ? tagged_find(a, st) : NULL;
      int keep = a->arm_sown;
      a->arm_sown = 0;
      if (t) gen_tagged_switch_k(a, n, t, 1);
      else gen_switch_k(a, n, 1);
      a->arm_sown = keep;
      return;
    }
    case ND_DEFER:
    case ND_ERRDEFER:
      if (a->ndefer < 64) {
        /* it runs at a later exit, where other names may be in scope: keep
         * the names it was written among */
        int *vs = malloc(sizeof(int) * (size_t)(a->nvis ? a->nvis : 1));
        memcpy(vs, a->vis, sizeof(int) * (size_t)a->nvis);
        a->defer_vis[a->ndefer] = vs;
        a->defer_nvis[a->ndefer] = a->nvis;
        a->defer_err[a->ndefer] = (n->kind == ND_ERRDEFER);
        a->defers[a->ndefer++] = n;
      } else {
        unsupported(a, n->tok, "more than 64 defers in one function");
      }
      return;
    case ND_RETURN:
      if (list_type_elem(a->cur_ret_type) || map_type(a->cur_ret_type)) {
        /* a List or Map comes back by value in x0-x2 */
        if (a->cur_throws || n->nkids == 0) {
          unsupported(a, n->tok, "returning a List or Map from a throwing function");
          return;
        }
        gen_list(a, n->kids[0]);
        bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n\tstr\tx2, [sp, #-16]!\n");
        emit_defers(a, 0);
        bput(&a->text, "\tldr\tx2, [sp], #16\n\tldp\tx0, x1, [sp], #16\n");
        emit_coll_frees(a);
        bfmt(&a->text, "\tb\t%s\n", a->ret_label);
        return;
      }
      if (a->cur_sret_s) {
        /* a struct goes into the caller's storage, saved from x8: a literal
         * is built there, any other struct value copied (its strings
         * retained: the caller owns the result). Then the defers (F47). */
        StructI *rs = a->cur_sret_s;
        int sl = loff(a, decl_find(a, a->cur_fn, sret_name()));
        Node *v = n->nkids ? n->kids[0] : NULL;
        if (a->cur_sret_opt && (!v || v->kind == ND_NULLLIT)) { /* `S?`: null, nothing written */
          emit_defers(a, 0);
          emit_coll_frees(a);
          bfmt(&a->text, "\tmov\tx0, #0\n\tb\t%s\n", a->ret_label);
          return;
        }
        if (a->cur_sret_opt && opt_struct(a, v) == rs) { /* another `S?`, passed on */
          int nul = a->label++;
          gen_optional(a, v); /* x0 = has, x1 = &S */
          bfmt(&a->text, "\tcbz\tx0, Lrn%d\n\tmov\tx0, x1\n\tldr\tx1, [x29, #%d]\n", nul, sl);
          emit_struct_copy(a, rs, 0);
          bfmt(&a->text, "\tmov\tx0, #1\nLrn%d:\n", nul);
          push_x0(a);
          emit_defers(a, 0);
          bput(&a->text, "\tldr\tx0, [sp], #16\n");
          emit_coll_frees(a);
          bfmt(&a->text, "\tb\t%s\n", a->ret_label);
          return;
        }
        if (v && v->kind == ND_STRUCTLIT && struct_find(a, value_struct(a, v)) == rs) {
          bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tstr\tx0, [sp, #-16]!\n", sl);
          gen_struct_build(a, rs, v);
          bput(&a->text, "\tadd\tsp, sp, #16\n");
        } else if (v && struct_find(a, expr_struct(a, v)) == rs) {
          load_struct_addr(a, v);
          bfmt(&a->text, "\tldr\tx1, [x29, #%d]\n", sl);
          emit_struct_copy(a, rs, 0);
        } else {
          unsupported(a, n->tok, "this returned struct value");
          return;
        }
        emit_defers(a, 0);
        emit_coll_frees(a); /* the collections in scope here, as C frees them */
        /* the address in x0; a throwing function's x0 says "no error" (0), an
         * `S?` one's that the struct is there (1) */
        if (a->cur_sret_opt) bfmt(&a->text, "\tmov\tx0, #1\n\tb\t%s\n", a->ret_label);
        else if (a->cur_throws) bfmt(&a->text, "\tmov\tx0, #0\n\tb\t%s\n", a->ret_label);
        else bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tb\t%s\n", sl, a->ret_label);
        return;
      }
      if (type_is_slice(a->cur_ret_type)) {
        /* a slice comes back as {ptr,len} in x0/x1; a `[N]T` as a heap copy,
         * since a view of a local array points into the frame being popped */
        if (a->cur_throws || a->cur_ret_opt || n->nkids == 0) {
          unsupported(a, n->tok, "returning a slice or array from this function");
          return;
        }
        if (!is_slice_expr(a, n->kids[0], NULL, NULL)) {
          unsupported(a, n->tok, "this returned slice");
          return;
        }
        Node *ret_et = slice_elem_type(a->cur_ret_type);
        if (n->kids[0]->kind == ND_ARRAYLIT && a->cur_sret > 0) {
          /* `return [k, k * 2, k * 3]`: built in the caller's storage, what
           * it leaves out zero */
          int sl = loff(a, decl_find(a, a->cur_fn, sret_name()));
          if (n->kids[0]->nkids > a->cur_sret) {
            unsupported(a, n->tok, "more values than this array holds");
            return;
          }
          bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tstr\tx0, [sp, #-16]!\n", sl);
          gen_array_elems(a, n->kids[0], ret_et, a->cur_sret);
          bput(&a->text, "\tldr\tx0, [sp], #16\n");
          mov_imm(a, "x1", a->cur_sret);
        } else if (n->kids[0]->kind == ND_ARRAYLIT) {
          /* a `[]T` result is a view, and the literal's storage is this frame */
          unsupported(a, n->tok, "returning an array literal as a `[]T` (return a `[N]T`)");
          return;
        } else {
        /* the value first, then the defers (F47): they may change it */
        gen_slice(a, n->kids[0]);
        if (a->cur_sret > 0) { /* into the caller's storage, saved from x8 */
          int sl = loff(a, decl_find(a, a->cur_fn, sret_name()));
          bfmt(&a->text, "\tldr\tx3, [x29, #%d]\n", sl);
          emit_array_copy_s(a, a->cur_sret, type_struct(a, ret_et), 1);
          bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", sl);
          mov_imm(a, "x1", a->cur_sret);
        }
        }
        bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n");
        emit_defers(a, 0);
        bput(&a->text, "\tldp\tx0, x1, [sp], #16\n");
        emit_coll_frees(a);
        bfmt(&a->text, "\tb\t%s\n", a->ret_label);
        return;
      }
      if (a->cur_throws) { /* throwing return: err=0 in x0, value in x1 (d0 if f64) */
        if (n->nkids > 0 && a->cur_ret_float) {
          gen_as(a, n->kids[0], T_FLOAT);
          push_d0(a); emit_defers(a, 0); bput(&a->text, "\tldr\td0, [sp], #16\n");
        } else if (n->nkids > 0) {
          /* a returned string hands the caller a reference of its own */
          if (a->arc && type_is_string(a->cur_ret_type)) nstr_own(a, n->kids[0]);
          else gen_expr(a, n->kids[0]);
          emit_narrow(a, a->cur_ret_nty);
          push_x0(a); emit_defers(a, 0); bput(&a->text, "\tldr\tx0, [sp], #16\n");
          bput(&a->text, "\tmov\tx1, x0\n");
        } else {
          emit_defers(a, 0);
        }
        bput(&a->text, "\tmov\tx0, #0\n");
      } else if (a->cur_ret_opt) { /* optional return: has in x0, val in x1 */
        if (n->nkids == 0 || n->kids[0]->kind == ND_NULLLIT) {
          emit_defers(a, 0);
          bput(&a->text, "\tmov\tx0, #0\n");
        } else if (is_opt_expr(a, n->kids[0])) { /* already {has, val}: pass it on */
          gen_optional(a, n->kids[0]);
          /* a `string?` result carries a reference of its own: a call of
           * ours handed one over; a local's is retained */
          if (a->arc && a->cur_ret_type->nkids && type_is_string(a->cur_ret_type->kids[0]) &&
              (n->kids[0]->kind != ND_CALL || is_map_get(a, n->kids[0]))) {
            int sk = a->label++;
            bfmt(&a->text, "\tcbz\tx0, Lown%d\n", sk);
            bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n\tmov\tx0, x1\n");
            emit_retain(a);
            bfmt(&a->text, "\tldp\tx0, x1, [sp], #16\nLown%d:\n", sk);
          }
          bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n");
          emit_defers(a, 0);
          bput(&a->text, "\tldp\tx0, x1, [sp], #16\n");
        } else if (a->arc && a->cur_ret_type->nkids && type_is_string(a->cur_ret_type->kids[0])) {
          nstr_own(a, n->kids[0]);
          push_x0(a); emit_defers(a, 0); bput(&a->text, "\tldr\tx0, [sp], #16\n");
          bput(&a->text, "\tmov\tx1, x0\n\tmov\tx0, #1\n");
        } else {
          gen_opt_payload(a, n->kids[0], opt_payload_nty(a->cur_ret_type));
          push_x0(a); emit_defers(a, 0); bput(&a->text, "\tldr\tx0, [sp], #16\n");
          bput(&a->text, "\tmov\tx1, x0\n\tmov\tx0, #1\n");
        }
      } else if (n->nkids > 0 && !ptr_sink_ok(a, a->cur_ret_type, n->kids[0])) {
        return;
      } else if (n->nkids > 0) {
        /* the value is computed before the defers run (F47): `defer { x = 5 }`
         * then `return x` returned 5, and a returned string a defer released
         * or reassigned came back as the new one */
        if (a->arc && type_is_string(a->cur_ret_type)) nstr_own(a, n->kids[0]);
        else
        gen_as(a, n->kids[0], a->cur_ret_float ? T_FLOAT : T_INT);
        if (a->cur_ret_float) emit_round_f32(a, a->cur_ret_nty);
        else emit_narrow(a, a->cur_ret_nty);
        if (a->ndefer) {
          if (a->cur_ret_float) push_d0(a); else push_x0(a);
          emit_defers(a, 0);
          bput(&a->text, a->cur_ret_float ? "\tldr\td0, [sp], #16\n" : "\tldr\tx0, [sp], #16\n");
        }
      } else {
        emit_defers(a, 0);
      }
      emit_coll_frees(a); /* the collections in scope here, as C frees them */
      bfmt(&a->text, "\tb\t%s\n", a->ret_label);
      return;
    case ND_THROW: /* throw error.X → run defers+errdefers, return err in x0 */
      emit_defers(a, 1);
      gen_expr(a, n->kids[0]);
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
      /* the condition re-test is the `continue` target */
      int fi = loop_open(a, n, -1, 0);
      if (fi < 0) return;
      bfmt(&a->text, "Lcnt%d:\n", a->loops[fi].cont);
      gen_expr(a, n->kids[0]);
      bfmt(&a->text, "\tcbz\tx0, Lbrk%d\n", a->loops[fi].brk);
      gen_block(a, n->kids[1]);
      bfmt(&a->text, "\tb\tLcnt%d\n", a->loops[fi].cont);
      bfmt(&a->text, "Lbrk%d:\n", a->loops[fi].brk);
      loop_close(a, fi);
      return;
    }
    case ND_LOOP: {
      /* a `loop` in value position is an expression; see gen_expr */
      int fi = loop_open(a, n, -1, 0);
      if (fi < 0) return;
      bfmt(&a->text, "Lcnt%d:\n", a->loops[fi].cont);
      gen_block(a, n->kids[0]);
      bfmt(&a->text, "\tb\tLcnt%d\n", a->loops[fi].cont);
      bfmt(&a->text, "Lbrk%d:\n", a->loops[fi].brk);
      loop_close(a, fi);
      return;
    }
    case ND_FOR: {
      Node *pat = n->kids[0], *iter = n->kids[1], *body = n->kids[2];
      int fi = loop_open(a, n, -1, 0);
      if (fi < 0) return;
      /* the loop variable is its own local, in scope in the body only: the
       * iterable and a range's bounds still read any outer one of that name */
      int lv = pat->kind == ND_IDENT ? decl_find(a, n, pat->tok) : -1;
      int sv = a->nvis;
      /* for (i, x) in xs.enumerate(): the slice loop below, with the index
       * also copied into i each time round */
      int eix = -1; /* the index's own local */
      if (enum_slice(a, n)) {
        eix = decl_find(a, n, pat->kids[0]->tok);
        lv = decl_find(a, n, pat->kids[1]->tok);
        iter = iter->kids[0]->kids[0];
      }
      /* for x in <slice>: [elem, index, ptr, len] at the loop var's base */
      if ((pat->kind == ND_IDENT || eix >= 0) && iter->kind != ND_RANGE &&
          is_slice_expr(a, iter, NULL, NULL)) {
        /* [elem, index, ptr, len]; a struct element is its words */
        StructI *es = lv >= 0 ? struct_find(a, a->lstruct[lv]) : NULL;
        int ew = es ? struct_words(a, es) : 1;
        int base = loff(a, lv), ix = base + ew * 8;
        int elemf = lv >= 0 && a->lfloat[lv];
        int s = a->label++, e = a->loops[fi].brk;
        if (iter->kind == ND_ARRAYLIT) gen_arraylit_temp(a, iter, NULL);
        else gen_slice(a, iter); /* ptr→x0, len→x1 */
        bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", ix + 8); /* ptr */
        bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", ix + 16); /* len */
        bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n", ix);  /* index = 0 */
        bfmt(&a->text, "Lfs%d:\n", s);
        bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tldr\tx1, [x29, #%d]\n\tcmp\tx0, x1\n", ix, ix + 16);
        bfmt(&a->text, "\tb.ge\tLbrk%d\n", e);
        /* elem = ptr[index] */
        bfmt(&a->text, "\tldr\tx2, [x29, #%d]\n\tldr\tx3, [x29, #%d]\n", ix + 8, ix);
        if (es) { /* a copy of the element, its strings its own */
          mov_imm(a, "x9", (long long)ew * 8);
          bfmt(&a->text, "\tmul\tx3, x3, x9\n\tadd\tx0, x2, x3\n\tadd\tx1, x29, #%d\n", base);
          emit_struct_copy(a, es, a->lown[lv] != OWN_NONE);
        }
        else if (elemf) bfmt(&a->text, "\tldr\td0, [x2, x3, lsl #3]\n\tstr\td0, [x29, #%d]\n", base);
        else if (lv >= 0 && a->lown[lv] == OWN_STR) { /* a reference of its own */
          bput(&a->text, "\tldr\tx0, [x2, x3, lsl #3]\n");
          emit_retain(a);
          store_owned(a, base);
        }
        else bfmt(&a->text, "\tldr\tx0, [x2, x3, lsl #3]\n\tstr\tx0, [x29, #%d]\n", base);
        if (eix >= 0) { /* the index (the slot after the element), as its own local */
          bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tstr\tx0, [x29, #%d]\n", ix, loff(a, eix));
          vis_push(a, eix);
        }
        vis_push(a, lv);
        gen_block(a, body);
        a->nvis = sv;
        bfmt(&a->text, "Lcnt%d:\n", a->loops[fi].cont);
        bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tadd\tx0, x0, #1\n\tstr\tx0, [x29, #%d]\n", ix, ix);
        bfmt(&a->text, "\tb\tLfs%d\n", s);
        bfmt(&a->text, "Lbrk%d:\n", e);
        loop_close(a, fi);
        return;
      }
      /* for x in <List>: over a copy of its header, as the C backend iterates
       * (an append in the body is not visited). The element is copied into
       * the loop variable's slots — a string retained, a struct's string
       * fields too, the old ones given up — and the index, p and len follow
       * it, off the same base. */
      if (pat->kind == ND_IDENT && iter->kind != ND_RANGE && list_elem(a, iter)) {
        Node *et = list_elem(a, iter);
        int esz = list_esz(a, et);
        if (!esz || lv < 0) { unsupported(a, n->tok, "a for over a List of this element type"); loop_close(a, fi); return; }
        int base = loff(a, lv), hid = base + esz;
        int s = a->label++, e = a->loops[fi].brk;
        StructI *es = list_elem_struct(a, et);
        gen_list(a, iter); /* x0 = p, x1 = len */
        bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n\tstr\tx1, [x29, #%d]\n\tstr\txzr, [x29, #%d]\n",
             hid + 8, hid + 16, hid);
        bfmt(&a->text, "Lfs%d:\n", s);
        bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tldr\tx1, [x29, #%d]\n\tcmp\tx0, x1\n", hid, hid + 16);
        bfmt(&a->text, "\tb.ge\tLbrk%d\n", e);
        if (es && a->lown[lv] == OWN_STRUCT) /* the last element's strings go */
          for (int f = 0; f < es->nf; f++)
            if (es->fstr[f]) {
              a->used_strrt = 1;
              bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tbl\t_opo_str_release\n",
                   base + field_byte_off(a, es, f));
            }
        /* x2 = &p[index] */
        bfmt(&a->text, "\tldr\tx2, [x29, #%d]\n\tldr\tx3, [x29, #%d]\n", hid + 8, hid);
        if (esz == 8) bput(&a->text, "\tadd\tx2, x2, x3, lsl #3\n");
        else bfmt(&a->text, "\tmov\tx9, #%d\n\tmul\tx9, x3, x9\n\tadd\tx2, x2, x9\n", esz);
        if (a->lown[lv] == OWN_STR) { /* a reference of its own */
          bput(&a->text, "\tldr\tx0, [x2]\n");
          emit_retain(a);
          store_owned(a, base);
        } else {
          for (int w = 0; w < esz / 8; w++)
            bfmt(&a->text, "\tldr\tx0, [x2, #%d]\n\tstr\tx0, [x29, #%d]\n", w * 8, base + w * 8);
          if (es && a->lown[lv] == OWN_STRUCT)
            for (int f = 0; f < es->nf; f++)
              if (es->fstr[f]) {
                bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", base + field_byte_off(a, es, f));
                emit_retain(a);
              }
        }
        vis_push(a, lv);
        gen_block(a, body);
        a->nvis = sv;
        bfmt(&a->text, "Lcnt%d:\n", a->loops[fi].cont);
        bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tadd\tx0, x0, #1\n\tstr\tx0, [x29, #%d]\n", hid, hid);
        bfmt(&a->text, "\tb\tLfs%d\n", s);
        bfmt(&a->text, "Lbrk%d:\n", e);
        loop_close(a, fi);
        return;
      }
      /* for c in <string>: each byte as a u8, as many as its length (§5): a 0
       * byte inside it (one read from a file) ended the loop, as it no longer
       * does in C (F51). On bare metal, where no string holds one, up to the
       * NUL. The element lives in the loop var's slot; hidden slots hold the
       * byte cursor and the end. */
      if (pat->kind == ND_IDENT && iter->kind != ND_RANGE && is_str_expr(a, iter) &&
          !is_slice_expr(a, iter, NULL, NULL)) {
        int base = loff(a, lv);
        int cur = local_off(a, str_cursor_name(n));
        int endo = local_off(a, range_hi_name(n));
        int s = a->label++, e = a->loops[fi].brk;
        gen_borrow(a, iter); /* ptr → x0 (a fresh one waits in its slot) */
        bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", cur);
        if (!g_freestanding) {
          a->used_strrt = 1;
          bfmt(&a->text, "\tbl\t_opo_str_blen\n\tldr\tx9, [x29, #%d]\n\tadd\tx0, x9, x0\n"
                         "\tstr\tx0, [x29, #%d]\n", cur, endo);
        }
        bfmt(&a->text, "Lfs%d:\n", s);
        if (!g_freestanding)
          bfmt(&a->text, "\tldr\tx2, [x29, #%d]\n\tldr\tx3, [x29, #%d]\n\tcmp\tx2, x3\n"
                         "\tb.hs\tLbrk%d\n\tldrb\tw0, [x2]\n", cur, endo, e);
        else {
          bfmt(&a->text, "\tldr\tx2, [x29, #%d]\n\tldrb\tw0, [x2]\n", cur);
          bfmt(&a->text, "\tcbz\tx0, Lbrk%d\n", e);
        }
        bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", base);
        vis_push(a, lv);
        gen_block(a, body);
        a->nvis = sv;
        bfmt(&a->text, "Lcnt%d:\n", a->loops[fi].cont);
        bfmt(&a->text, "\tldr\tx2, [x29, #%d]\n\tadd\tx2, x2, #1\n\tstr\tx2, [x29, #%d]\n", cur, cur);
        bfmt(&a->text, "\tb\tLfs%d\n", s);
        bfmt(&a->text, "Lbrk%d:\n", e);
        loop_close(a, fi);
        return;
      }
      if (pat->kind != ND_IDENT || iter->kind != ND_RANGE) {
        unsupported(a, n->tok, "for-loops that aren't over an integer range");
        loop_close(a, fi);
        return;
      }
      int off = loff(a, lv);
      int hoff = local_off(a, range_hi_name(n));
      int s = a->label++, e = a->loops[fi].brk;
      /* each bound is read once, left to right (`hi` was re-read every
       * turn), and compared in the range's signedness: a u64 range past
       * 2^63 compared signed */
      const NumK *rk = lv >= 0 && a->lnty[lv].len ? int_k(a->lnty[lv]) : NULL;
      int u = rk && !rk->is_signed;
      int closed = iter->tok.kind == TOK_RANGE_CLOSED;
      gen_expr(a, iter->kids[0]); /* i = lo */
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", off);
      gen_expr(a, iter->kids[1]);
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n", hoff);
      /* lo..<hi: i < hi before each turn, so i + 1 never passes the type's
       * maximum. lo..=hi: lo <= hi once, then the step stops at hi before
       * stepping past it — `i <= hi; i++` never ended at the maximum. */
      if (closed) {
        bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tldr\tx1, [x29, #%d]\n\tcmp\tx0, x1\n", off, hoff);
        bfmt(&a->text, "\tb.%s\tLbrk%d\n", u ? "hi" : "gt", e);
      }
      bfmt(&a->text, "Lfs%d:\n", s);
      if (!closed) {
        bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tldr\tx1, [x29, #%d]\n\tcmp\tx0, x1\n", off, hoff);
        bfmt(&a->text, "\tb.%s\tLbrk%d\n", u ? "hs" : "ge", e);
      }
      vis_push(a, lv);
      gen_block(a, body);
      a->nvis = sv;
      /* the step — also where `continue` lands, so it runs */
      bfmt(&a->text, "Lcnt%d:\n", a->loops[fi].cont);
      bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n", off);
      if (closed)
        bfmt(&a->text, "\tldr\tx1, [x29, #%d]\n\tcmp\tx0, x1\n\tb.eq\tLbrk%d\n", hoff, e);
      bfmt(&a->text, "\tadd\tx0, x0, #1\n\tstr\tx0, [x29, #%d]\n", off);
      bfmt(&a->text, "\tb\tLfs%d\n", s);
      bfmt(&a->text, "Lbrk%d:\n", e);
      loop_close(a, fi);
      return;
    }
    case ND_IFLET: { /* if let v = opt { body } [else ...] */
      Node *subj = n->kids[0], *body = n->kids[1];
      int li = decl_find(a, n, n->tok); /* the bound name: in scope in `then` only */
      int off = loff(a, li);
      int skip = a->label++, end = a->label++;
      gen_optional(a, subj);           /* x0=has, x1=val */
      bfmt(&a->text, "\tcbz\tx0, Lil%d\n", skip);
      StructI *os = opt_struct(a, subj);
      if (os) { /* a copy of the struct, its strings its own (the last one's go) */
        bfmt(&a->text, "\tmov\tx0, x1\n\tadd\tx1, x29, #%d\n", off);
        emit_struct_copy(a, os, li >= 0 && a->lown[li] != OWN_NONE);
      } else
      if (li >= 0 && a->lown[li] == OWN_STR) {
        /* the binding takes a reference of its own (the optional's, when a
         * function of ours handed one over) */
        int fresh = subj->kind == ND_CALL && !is_map_get(a, subj);
        bput(&a->text, "\tmov\tx0, x1\n");
        if (!fresh) emit_retain(a);
        store_owned(a, off);
      } else
      bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", off);
      int sv = a->nvis;
      vis_push(a, li);
      gen_block(a, body);
      a->nvis = sv;
      bfmt(&a->text, "\tb\tLil%d\n", end);
      bfmt(&a->text, "Lil%d:\n", skip);
      if (n->nkids > 2) gen_block(a, n->kids[2]);
      bfmt(&a->text, "Lil%d:\n", end);
      return;
    }
    case ND_BREAK: {
      int ti = loop_find(a, n);
      if (ti < 0) { unsupported(a, n->tok, "this `break`"); return; }
      if (n->nkids > 0) { /* `break v` out of a loop used as a value */
        if (!a->loops[ti].isval) {
          unsupported(a, n->tok, "`break` with a value here");
          return;
        }
        if (!loop_value_scalar(a, n->kids[0])) {
          unsupported(a, n->tok, "a `break` value that is not a scalar");
          return;
        }
        int bf = a->loops[ti].isf;
        if (a->loops[ti].own) {
          nstr_own(a, n->kids[0]);
          store_owned(a, a->loops[ti].off);
        } else {
        gen_as(a, n->kids[0], bf ? T_FLOAT : T_INT);
        bfmt(&a->text, "\tstr\t%s, [x29, #%d]\n", bf ? "d0" : "x0",
             a->loops[ti].off);
        }
      }
      bfmt(&a->text, "\tb\tLbrk%d\n", a->loops[ti].brk);
      return;
    }
    case ND_CONTINUE: {
      int ti = loop_find(a, n);
      if (ti < 0) { unsupported(a, n->tok, "this `continue`"); return; }
      bfmt(&a->text, "\tb\tLcnt%d\n", a->loops[ti].cont);
      return;
    }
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
        k != ND_TYPE_SLICE && k != ND_TYPE_ARRAY && k != ND_TYPE_MANYPTR &&
        k != ND_TYPE_FUNC)
      init = n->kids[i];
  }
  return init;
}

/* ---- lambdas and function values (§7) ---------------------------------- */

/* a type name node for `name` (a lambda's parameter or result type) */
static Node *mk_tname(Token at, const char *name) {
  Token t = at;
  t.kind = TOK_IDENT;
  t.start = name;
  t.len = (int)strlen(name);
  return node_new(ND_TYPE_NAME, t);
}
/* the names a lambda body declares (`let`), which are its own, not captures */
static void lam_lets(Node *n, Token *out, int *nout, int cap) {
  if (!n || n->kind == ND_LAMBDA) return;
  if (n->kind == ND_VARDECL && *nout < cap) out[(*nout)++] = n->tok;
  for (int i = 0; i < n->nkids; i++) lam_lets(n->kids[i], out, nout, cap);
}
/* the enclosing locals a lambda body reads: every value name (not a call's
 * callee) that is none of its parameters or own `let`s and names a local in
 * scope where the lambda is written */
static void lam_caps(Asm *a, Node *n, Node *params, Token *lets, int nlets, LamI *L) {
  if (!n || n->kind == ND_LAMBDA) return;
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT && local_idx(a, n->kids[0]->tok) >= 0)
    unsupported(a, n->kids[0]->tok, "a lambda that calls a local function value");
  if (n->kind == ND_IDENT && local_idx(a, n->tok) >= 0 && !a->lglob[local_idx(a, n->tok)]) {
    int skip = 0; /* (a top-level declaration is read where it lives, not captured) */
    for (int i = 0; params && i < params->nkids && !skip; i++)
      skip = tok_eq(params->kids[i]->tok, n->tok);
    for (int i = 0; i < nlets && !skip; i++) skip = tok_eq(lets[i], n->tok);
    for (int i = 0; i < L->ncap && !skip; i++) skip = tok_eq(L->caps[i], n->tok);
    if (!skip) {
      if (L->ncap == 8) unsupported(a, n->tok, "a lambda that captures more than 8 values");
      else L->caps[L->ncap++] = n->tok;
    }
  }
  for (int i = 0; i < n->nkids; i++) {
    if (n->kind == ND_CALL && i == 0 && n->kids[0]->kind == ND_IDENT) continue;
    lam_caps(a, n->kids[i], params, lets, nlets, L);
  }
}
/* a local holding a value of type `t` (a parameter of a lambda being
 * classified), its class set as gen_function sets a parameter's */
static int lam_param_local(Asm *a, Node *p, Node *t) {
  Token st = t && t->kind == ND_TYPE_NAME && is_agg_type(a, t->tok) ? t->tok : (Token){0};
  int li = decl_add(a, p, p->tok, 1, st, st.len > 0);
  if (li < 0 || st.len) return li;
  a->lfloat[li] = type_is_float(t);
  a->lstr[li] = type_is_string(t);
  a->lbool[li] = type_is_bool(t);
  a->lnty[li] = type_nty(t);
  if (t && t->kind == ND_TYPE_NAME && enum_find(a, t->tok)) a->lenum[li] = t->tok;
  return li;
}
static Token lam_symbol(int k) {
  char *s = afmt("__opo_lam%d", k);
  Token t = {0};
  t.kind = TOK_IDENT;
  t.start = s;
  t.len = (int)strlen(s);
  return t;
}
/* Register the lambda `let n = (params) => body` and make the function it
 * becomes. It is classified here, where the enclosing locals it reads are in
 * scope with their classes; its parameters join them for the moment. A brace
 * body (C refuses it) and a capture C cannot hold are E9001. Returns its
 * index, or -1. */
static int lam_register(Asm *a, Node *n, Node *lam) {
  for (int k = 0; k < a->nlam; k++)
    if (a->lams[k].lam == lam) return k;
  Node *params = find_kid(lam, ND_PARAMS);
  Node *body = lam->kids[lam->nkids - 1];
  if (body->kind == ND_BLOCK) {
    unsupported(a, lam->tok, "a lambda with a block body");
    return -1;
  }
  if (a->nlam == 64) {
    unsupported(a, lam->tok, "more than 64 lambdas in one program");
    return -1;
  }
  int np = params ? params->nkids : 0;
  Node *want = fn_type_kid(n); /* `let f: func(i64) -> i64 = (x) => …` */
  LamI *L = &a->lams[a->nlam];
  memset(L, 0, sizeof *L);
  L->lam = lam;
  Token lets[32];
  int nlets = 0;
  lam_lets(body, lets, &nlets, 32);
  lam_caps(a, body, params, lets, nlets, L);
  /* C holds a capture as a `long long`: an integer or a bool, nothing else */
  for (int i = 0; i < L->ncap; i++) {
    int ci = local_idx(a, L->caps[i]);
    if (ci < 0 || a->lfloat[ci] || a->lstr[ci] || a->lslice[ci] || a->lopt[ci] ||
        a->lstruct[ci].len || a->lenum[ci].len || a->lfnt[ci] || a->llam[ci] || a->lerr[ci] ||
        a->lptrt[ci]) {
      unsupported(a, n->tok, "closures capture only integer/bool values");
      return -1;
    }
  }
  /* the parameters' types: written, or the declared function type's */
  Node *pts[8];
  int wi = 0;
  if (np > 8) {
    unsupported(a, lam->tok, "a lambda of more than 8 parameters");
    return -1;
  }
  for (int i = 0; i < np; i++) {
    Node *t = decl_type(params->kids[i]);
    if (!t && fn_type_kid(params->kids[i])) {
      unsupported(a, params->kids[i]->tok, "a lambda parameter of function type");
      return -1;
    }
    while (!t && want && wi < want->nkids && want->kids[wi]->kind == ND_RET) wi++;
    if (!t && want && wi < want->nkids) t = want->kids[wi];
    wi++;
    pts[i] = t ? t : mk_tname(params->kids[i]->tok, "i64");
  }
  /* its result's class, with its parameters in scope for the moment */
  int sv_n = a->nlocals, sv_c = a->cursor, sv_v = a->nvis;
  for (int i = 0; i < np; i++) vis_push(a, lam_param_local(a, params->kids[i], pts[i]));
  const char *rname = "i64";
  Token rtok = {0};
  int bad = expr_struct(a, body).len || is_slice_expr(a, body, NULL, NULL) ||
            is_opt_expr(a, body) || (body->kind == ND_IDENT && local_idx(a, body->tok) >= 0 &&
                                     (a->lfnt[local_idx(a, body->tok)] || a->llam[local_idx(a, body->tok)]));
  if (is_str_expr(a, body)) rname = "string";
  else if (expr_type(a, body) == T_FLOAT) rname = is_f32(num_ty(a, body)) ? "f32" : "f64";
  else if (is_bool_expr(a, body)) rname = "bool";
  else if (expr_enum(a, body).len) rtok = expr_enum(a, body);
  else if (num_ty(a, body).len) rtok = num_ty(a, body);
  a->nlocals = sv_n;
  a->cursor = sv_c;
  a->nvis = sv_v;
  /* the type sema checked the body with, when it wrote one in, decides */
  Node *sret = find_kid(lam, ND_RET);
  Node *st = sret && sret->nkids ? sret->kids[0] : NULL;
  if (st && (st->kind != ND_TYPE_NAME || st->nkids || is_agg_type(a, st->tok))) bad = 1;
  if (bad) {
    unsupported(a, lam->tok, "a lambda whose result is not a number, bool, string or enum");
    return -1;
  }
  Node *rt = rtok.len ? node_new(ND_TYPE_NAME, rtok) : mk_tname(lam->tok, rname);
  if (st) rt = st;
  /* the function: (captures…, params…) -> R { return body } */
  Token name = lam_symbol(a->nlam);
  Node *fn = node_new(ND_FUNC, name);
  fn->file = lam->file;
  Node *ps = node_new(ND_PARAMS, lam->tok);
  Node *ft = node_new(ND_TYPE_FUNC, lam->tok);
  for (int i = 0; i < L->ncap; i++) {
    int ci = local_idx(a, L->caps[i]);
    Node *cp = node_new(ND_PARAM, L->caps[i]);
    node_add(cp, a->lbool[ci] ? mk_tname(L->caps[i], "bool")
                 : a->lnty[ci].len ? node_new(ND_TYPE_NAME, a->lnty[ci])
                                   : mk_tname(L->caps[i], "i64"));
    node_add(ps, cp);
  }
  for (int i = 0; i < np; i++) {
    Node *pp = node_new(ND_PARAM, params->kids[i]->tok);
    node_add(pp, pts[i]);
    node_add(ps, pp);
    node_add(ft, pts[i]);
  }
  Node *ret = node_new(ND_RET, lam->tok), *fret = node_new(ND_RET, lam->tok);
  node_add(ret, rt);
  node_add(fret, rt);
  node_add(ft, fret);
  Node *blk = node_new(ND_BLOCK, body->tok), *r = node_new(ND_RETURN, body->tok);
  node_add(r, body);
  node_add(blk, r);
  node_add(fn, ps);
  node_add(fn, ret);
  node_add(fn, blk);
  L->fn = fn;
  L->ftype = ft;
  return a->nlam++;
}

/* The C backend's coll_value_use / coll_escapes, so a collection is freed
 * exactly where it frees one: does `name` reach somewhere else as a value —
 * returned, put in a struct literal or an array, bound by another `let`,
 * passed, assigned, sent or captured? (`xs[i]`, `xs.len` and `xs.m(…)`
 * leave it where it is; `xs[a..<b]` is a view of it, so that counts.) */
static int ncoll_value_use(Node *n, Token name) {
  if (!n) return 0;
  if (n->kind == ND_IDENT) return tok_eq(n->tok, name);
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind != ND_RANGE &&
      n->kids[0]->kind == ND_IDENT && tok_eq(n->kids[0]->tok, name))
    return ncoll_value_use(n->kids[1], name);
  if (n->kind == ND_MEMBER && n->kids[0]->kind == ND_IDENT && tok_eq(n->kids[0]->tok, name))
    return 0;
  for (int i = 0; i < n->nkids; i++)
    if (ncoll_value_use(n->kids[i], name)) return 1;
  return 0;
}
static int ncoll_refs(Node *n, Token name) {
  if (!n) return 0;
  if (n->kind == ND_IDENT && tok_eq(n->tok, name)) return 1;
  for (int i = 0; i < n->nkids; i++)
    if (ncoll_refs(n->kids[i], name)) return 1;
  return 0;
}
static int is_type_kind(NodeKind k) { /* the C backend's type_node */
  return k == ND_TYPE_NAME || k == ND_TYPE_PTR || k == ND_TYPE_OPTIONAL || k == ND_TYPE_SLICE ||
         k == ND_TYPE_ARRAY || k == ND_TYPE_MANYPTR;
}
static int ncoll_escapes(Node *n, Token name) {
  if (!n) return 0;
  if (n->kind == ND_RETURN)
    for (int i = 0; i < n->nkids; i++) if (ncoll_value_use(n->kids[i], name)) return 1;
  if (n->kind == ND_STRUCTLIT)
    for (int i = 1; i < n->nkids; i++) {
      Node *f = n->kids[i];
      if (ncoll_value_use(f->kind == ND_FIELDINIT ? f->kids[0] : f, name)) return 1;
    }
  if (n->kind == ND_VARDECL)
    for (int i = 0; i < n->nkids; i++)
      if (!is_type_kind(n->kids[i]->kind) && ncoll_value_use(n->kids[i], name)) return 1;
  if (n->kind == ND_ARG && ncoll_value_use(n->kids[n->nkids - 1], name)) return 1;
  if (n->kind == ND_ASSIGN && n->nkids > 1 && ncoll_value_use(n->kids[1], name)) return 1;
  if (n->kind == ND_ARRAYLIT && ncoll_value_use(n, name)) return 1;
  if (n->kind == ND_BINARY && n->tok.kind == TOK_CHANARROW && ncoll_value_use(n->kids[1], name))
    return 1;
  if (n->kind == ND_LAMBDA && ncoll_refs(n, name)) return 1;
  for (int i = 0; i < n->nkids; i++) if (ncoll_escapes(n->kids[i], name)) return 1;
  return 0;
}

/* `for (i, x) in xs.enumerate()` over a slice (C lowers it for a slice or an
 * array; over a List it emits invalid C, so that stays E9001 here) */
static int enum_slice(Asm *a, Node *forn) {
  Node *pat = forn->kids[0], *iter = forn->kids[1];
  return pat->kind == ND_FORPAT && pat->nkids == 2 && iter->kind == ND_CALL &&
         iter->kids[0]->kind == ND_MEMBER && name_is(iter->kids[0]->tok, "enumerate") &&
         call_argc(iter) == 0 && is_slice_expr(a, iter->kids[0]->kids[0], NULL, NULL);
}

/* pre-scan the body to size the frame (params + all locals). It walks the
 * scopes exactly as the generator will, so a name classified here (float,
 * string, slice …) is the declaration the generator later resolves it to. */
static void collect_locals(Asm *a, Node *n);
static void collect_kids(Asm *a, Node *n) {
  for (int i = 0; i < n->nkids; i++) collect_locals(a, n->kids[i]);
}
/* the locals a struct literal built in place needs: its values' (a nested
 * literal is built in place too), but no slots for itself */
static void collect_lit_inplace(Asm *a, Node *lit) {
  for (int i = lit->kind == ND_STRUCTLIT ? 1 : 0; i < lit->nkids; i++) {
    Node *f = lit->kids[i];
    Node *v = f->kind == ND_FIELDINIT && f->nkids ? f->kids[0] : f;
    if ((v->kind == ND_STRUCTLIT && struct_find(a, value_struct(a, v))) || v->kind == ND_ARRAYLIT)
      collect_lit_inplace(a, v); /* an element, or an array field's literal, too */
    else
      collect_locals(a, v);
  }
}
/* a `let`/`var`: its initializer is read in the enclosing scope, so the new
 * name comes into scope only after it is classified */
static void collect_vardecl(Asm *a, Node *n) {
  Node *init = vardecl_init(n);
  Node *type = decl_type(n);
  int vidx;
  /* a lambda: one slot for its code address, or one per capture (§7) */
  if (init && init->kind == ND_LAMBDA) {
    int k = lam_register(a, n, init);
    int li = decl_add(a, n, n->tok, k >= 0 && a->lams[k].ncap ? a->lams[k].ncap : 1,
                      (Token){0}, 0);
    if (li >= 0 && k >= 0) {
      a->llam[li] = k + 1;
      a->lfnt[li] = a->lams[k].ftype;
    }
    vis_push(a, li);
    return;
  }
  /* a function value, `let h: func(i64) -> i64 = dbl`: its code address */
  if (fn_type_kid(n)) {
    if (init) collect_locals(a, init);
    int li = decl_add(a, n, n->tok, 1, (Token){0}, 0);
    if (li >= 0) a->lfnt[li] = fn_type_kid(n);
    vis_push(a, li);
    return;
  }
  /* the initializer's own locals first — a switch arm's payload bindings, a
   * block arm's `let` — so classifying this one can see their types */
  if (a->glob_mode)
    ; /* a top-level initializer is data, not code */
  else if (init && ((init->kind == ND_STRUCTLIT && struct_find(a, value_struct(a, init))) ||
                     init->kind == ND_ARRAYLIT))
    collect_lit_inplace(a, init); /* built in the local's own words */
  else if (init)
    collect_locals(a, init);
  TaggedI *tc = init ? tagged_ctor(a, init, &vidx) : NULL;
  /* a struct: a literal, a declared struct type, or any struct value (a copy) */
  StructI *s = type_struct(a, type);
  if (!s && init && !ptr_tnode(a, init)) /* (a pointer to one is a pointer) */
    s = struct_find(a, init->kind == ND_STRUCTLIT ? value_struct(a, init) : expr_struct(a, init));
  int is_sl = type_is_slice(type) || (init && is_slice_expr(a, init, NULL, NULL));
  int li;
  if (type_is_ptr(type)) { /* a pointer: one word, the address (F2) */
    li = decl_add(a, n, n->tok, 1, (Token){0}, 0);
    if (li < 0) return;
    a->lptrt[li] = type;
    Node *pe = type->kind == ND_TYPE_PTR ? type->kids[0] : NULL;
    if (pe && pe->kind == ND_TYPE_NAME && !pe->nkids && is_agg_type(a, pe->tok)) {
      a->lstruct[li] = pe->tok; /* its fields read through it */
      a->lptr[li] = 1;
    }
    vis_push(a, li);
    return;
  }
  if (tc) {
    li = decl_add(a, n, n->tok, 1 + tc->payload_slots, tc->name, 0); /* {tag, payload...} */
  } else if (is_sl) {
    /* slice local: 2 slots {ptr,len}; inline storage follows the header.
     * A `[N]T` owns N elements whatever the initializer says (§3): a shorter
     * literal leaves the rest zero and no literal at all zeroes them all, so
     * the length is always N. `[]T` has no inline storage of its own. */
    int backing = (init && init->kind == ND_ARRAYLIT) ? init->nkids : 0;
    long long alen = array_decl_len(a, type);
    if (alen > backing) backing = (int)alen;
    /* a copy of another array value owns storage of its own (§5) */
    long long src = (!alen && init && init->kind != ND_ARRAYLIT) ? array_value_len(a, init) : 0;
    if (src > backing) backing = (int)src;
    /* an element of a struct type is that struct's words, inline */
    Node *et = slice_elem_type(type);
    StructI *es = et ? type_struct(a, et) : init ? slice_elem_struct(a, init) : NULL;
    int ew = es ? struct_words(a, es) : 1;
    li = decl_add(a, n, n->tok, 2 + backing * ew, (Token){0}, 0);
    if (li < 0) return;
    a->lslice[li] = 1;
    a->larr[li] = alen ? alen
                : (init && init->kind == ND_ARRAYLIT && !type) ? init->nkids : src;
    a->lelemst[li] = es ? es->name : (Token){0};
    if (es && a->larr[li] > 0 && struct_owns_strings(a, es)) { /* an array value owns them */
      a->lown[li] = OWN_ARRAY;
      a->larrbase[li] = 16;
    }
    a->lelemf[li] = type_is_float(et);
    a->lelemn[li] = type_nty(et);
    a->lelems[li] = type_is_string(et) ||
                    (init && init->kind == ND_ARRAYLIT && init->nkids > 0 &&
                     is_str_expr(a, init->kids[0]));
    a->lelemb[li] = et ? type_is_bool(et) : (init && slice_elem_bool(a, init));
    if (init && init->kind == ND_ARRAYLIT && !et) { /* a float anywhere makes it [N]f64 (F49) */
      int ef = 0;
      is_slice_expr(a, init, &ef, NULL);
      a->lelemf[li] = a->lelemf[li] || ef;
      a->lelemn[li] = slice_elem_nty(a, init);
    }
    /* untyped `let sl = xs[1..<3]` inherits the source slice's element class */
    if (!et && init && init->kind != ND_ARRAYLIT) {
      int ef = 0, es = 0;
      if (is_slice_expr(a, init, &ef, &es)) {
        a->lelemf[li] = a->lelemf[li] || ef;
        a->lelems[li] = a->lelems[li] || es;
        a->lelemn[li] = slice_elem_nty(a, init);
      }
    }
  } else if (is_arena_init(a, init)) { /* an Arena: the head of its blocks */
    li = decl_add(a, n, n->tok, 1, (Token){0}, 0);
    if (li >= 0) a->larena[li] = 1;
  } else if (list_type_elem(type) || map_type(type) || list_lit_elem(init) || map_lit(init) ||
             (!type && init && (list_elem(a, init) || is_map_expr(a, init)))) {
    /* a List or Map: its header {p, len, cap}, by value */
    li = decl_add(a, n, n->tok, 3, (Token){0}, 0);
    if (li < 0) return;
    a->llist[li] = list_type_elem(type) ? list_type_elem(type)
                 : list_lit_elem(init) ? list_lit_elem(init)
                 : (!type && init) ? list_elem(a, init) : NULL;
    a->lmap[li] = map_type(type) || (!type && init && is_map_expr(a, init));
    /* one this declaration makes, and nothing else ever holds, is freed at
     * the exits it is in scope at (the C backend's collect_free_colls) */
    int fresh = !init || list_lit_elem(init) || map_lit(init);
    Node *body = a->cur_fn ? find_kid(a->cur_fn, ND_BLOCK) : NULL;
    a->lfree[li] = a->arc && fresh && body && !ncoll_escapes(body, n->tok);
  } else if (opt_struct_type(a, type) || (!type && opt_struct(a, init))) {
    /* an `S?`: {has, S's words}; the payload owns its strings, zero when absent */
    StructI *os = type ? opt_struct_type(a, type) : opt_struct(a, init);
    li = decl_add(a, n, n->tok, 1 + struct_words(a, os), (Token){0}, 0);
    if (li < 0) return;
    a->lopt[li] = 1;
    a->loptst[li] = os->name;
    a->loptt[li] = type ? type->kids[0] : tok_tnode(os->name);
    if (struct_owns_strings(a, os)) a->lown[li] = OWN_OPTSTRUCT;
  } else if (type_is_optional(type) || (init && init->kind == ND_NULLLIT) ||
             (!type && is_opt_expr(a, init))) { /* `let v = f()`, f -> T? */
    li = decl_add(a, n, n->tok, 2, (Token){0}, 0); /* {has, val} */
    if (li < 0) return;
    a->lopt[li] = 1;
    a->loptn[li] = type ? opt_payload_nty(type) : opt_nty(a, init);
    a->loptt[li] = (type && type_is_optional(type) && type->nkids) ? type->kids[0]
                 : (!type && init) ? opt_payload_type(a, init) : NULL;
    if (a->arc && type_is_string(a->loptt[li])) a->lown[li] = OWN_OPTSTR;
  } else if (s) {
    li = decl_add(a, n, n->tok, struct_words(a, s), s->name, 0);
    if (li >= 0 && struct_owns_strings(a, s)) a->lown[li] = OWN_STRUCT; /* owns its strings */
  } else {
    li = decl_add(a, n, n->tok, 1, (Token){0}, 0);
    if (li < 0) return;
    a->lfloat[li] = type_is_float(type) || (!type && init && expr_type(a, init) == T_FLOAT);
    /* the declared sized type, or the initializer's — `let d = a - 1` on a
     * u64 is a u64, not an i64. An untyped float `let` stays f64 though: the
     * C backend declares it `double`, so `let q = f32a / f32b` keeps the
     * single-precision quotient in a double and the two backends agree. */
    Token nt = type_nty(type);
    if (!nt.len && !type && init) {
      nt = num_ty(a, init);
      if (is_f32(nt)) nt = (Token){0};
    }
    a->lnty[li] = nt;
    a->lstr[li] = type_is_string(type) || (!type && init && is_str_expr(a, init));
    a->lbool[li] = type_is_bool(type) || (!type && init && is_bool_expr(a, init));
    if (a->arc && a->lstr[li]) a->lown[li] = OWN_STR; /* owns its string */
    a->lenum[li] = type ? (type->kind == ND_TYPE_NAME && enum_find(a, type->tok) ? type->tok
                                                                                  : (Token){0})
                 : init ? expr_enum(a, init) : (Token){0};
  }
  vis_push(a, li);
}
/* a tagged switch's arm: its payload names, each its own local, in scope for
 * the arm only (circle(r) → r) */
static void collect_tagged_arm(Asm *a, TaggedI *t, Node *arm) {
  int sv = a->nvis;
  if (arm->kids[0]->kind == ND_CALL) {
    Node *pat = arm->kids[0];
    int vi = tagged_variant_idx(t, pat->kids[0]->tok);
    int p = 0;
    for (int j = 1; j < pat->nkids; j++) {
      if (pat->kids[j]->kind != ND_ARG) continue;
      Node *bind = pat->kids[j]->kids[pat->kids[j]->nkids - 1];
      int bi = decl_add(a, bind, bind->tok, 1, (Token){0}, 0);
      if (bi >= 0 && vi >= 0 && p < 4) {
        a->lfloat[bi] = t->vff[vi][p];
        a->lstr[bi] = t->vfs[vi][p];
        a->lbool[bi] = t->vfb[vi][p];
        a->lnty[bi] = t->vfn[vi][p];
      }
      vis_push(a, bi);
      p++;
    }
  }
  collect_kids(a, arm);
  a->nvis = sv;
}
static void collect_locals(Asm *a, Node *n) {
  if (!n) return;
  /* `&x`: a store through the pointer writes only x's width (see ND_IDENT) */
  if (n->kind == ND_UNARY && n->tok.kind == TOK_AMP && n->nkids &&
      n->kids[0]->kind == ND_IDENT) {
    int li = local_idx(a, n->kids[0]->tok);
    if (li >= 0) a->laddr[li] = 1;
  }
  /* ARC: a string expression gets a slot of its own to park a fresh value
   * in (or a retained argument), released when it runs again or on return */
  if (a->arc && n->kind != ND_IDENT && nstr_candidate(n->kind) && is_str_expr(a, n)) {
    int li = decl_add(a, n, tmp_name(), 1, (Token){0}, 0);
    if (li >= 0) a->lown[li] = OWN_STR;
  }
  switch (n->kind) {
    case ND_VARDECL:
      collect_vardecl(a, n);
      return;
    case ND_LAMBDA: /* its body is a function of its own (lam_register) */
      return;
    case ND_BLOCK: { /* a block is a scope */
      int sv = a->nvis;
      collect_kids(a, n);
      a->nvis = sv;
      return;
    }
    case ND_IFLET: { /* [value, then, else?]: the name is in scope in `then` */
      collect_locals(a, n->kids[0]);
      int sv = a->nvis;
      StructI *os = opt_struct(a, n->kids[0]); /* an `S?`: the name is a struct local */
      int li = os ? decl_add(a, n, n->tok, struct_words(a, os), os->name, 0)
                  : decl_add(a, n, n->tok, 1, (Token){0}, 0);
      if (li >= 0 && os) {
        if (struct_owns_strings(a, os)) a->lown[li] = OWN_STRUCT; /* a copy of its own */
      } else if (li >= 0) { /* the payload's class: a u64, a string, a bool, a float's bits */
        Token e = opt_nty(a, n->kids[0]);
        Node *pt = opt_payload_type(a, n->kids[0]);
        a->lfloat[li] = nty_is_float(e);
        a->lnty[li] = e;
        a->lstr[li] = type_is_string(pt);
        a->lbool[li] = type_is_bool(pt);
        if (a->arc && a->lstr[li]) a->lown[li] = OWN_STR; /* a retained payload */
      }
      vis_push(a, li);
      collect_locals(a, n->kids[1]);
      a->nvis = sv;
      for (int i = 2; i < n->nkids; i++) collect_locals(a, n->kids[i]);
      return;
    }
    case ND_CATCH: /* call catch (e) handler — `e` is the error code, in the handler */
      if (n->nkids == 3) {
        collect_locals(a, n->kids[0]);
        int sv = a->nvis;
        int li = decl_add(a, n, n->kids[1]->tok, 1, (Token){0}, 0);
        if (li >= 0) a->lerr[li] = 1;
        vis_push(a, li);
        collect_locals(a, n->kids[2]);
        a->nvis = sv;
        return;
      }
      break;
    case ND_LOOP:
      /* a `loop` in value position needs a slot for the value its `break`
       * carries; its name is compiler-made, so it needs no scope */
      if (n->flags & F_LOOPVAL) {
        Token slot = loop_slot_name(n);
        int li = decl_add(a, n, slot, 1, (Token){0}, 0);
        /* the body's own locals first: the `break` value is classed with
         * the names in scope where it is written */
        collect_kids(a, n);
        Node *bv = ast_loop_break_value(n);
        if (li >= 0 && bv) {
          int sv = path_scope_enter(a, ast_loop_body(n), bv);
          a->lfloat[li] = expr_type(a, bv) == T_FLOAT;
          a->lstr[li] = is_str_expr(a, bv);
          a->lbool[li] = is_bool_expr(a, bv);
          a->lnty[li] = num_ty(a, bv); /* `break big` on a u64 keeps it unsigned */
          if (a->arc && a->lstr[li]) a->lown[li] = OWN_STR; /* `break v` hands it over */
          a->nvis = sv;
        }
        return;
      }
      break;
    case ND_FOR:
      if (n->kids[0]->kind == ND_FORPAT && enum_slice(a, n)) {
        /* for (i, x) in xs.enumerate(): the index, then x as a slice's loop
         * variable is laid out: [elem (a struct's words), index, ptr, len] */
        Node *pat = n->kids[0], *recv = n->kids[1]->kids[0]->kids[0];
        collect_locals(a, recv);
        int sv = a->nvis;
        int ii = decl_add(a, n, pat->kids[0]->tok, 1, (Token){0}, 0);
        StructI *es = slice_elem_struct(a, recv);
        int li = decl_add(a, n, pat->kids[1]->tok, es ? struct_words(a, es) + 3 : 4,
                          es ? es->name : (Token){0}, 0);
        if (li >= 0 && es && struct_owns_strings(a, es)) a->lown[li] = OWN_STRUCT;
        if (li >= 0 && !es) {
          int ef = 0, es = 0;
          is_slice_expr(a, recv, &ef, &es);
          a->lfloat[li] = ef;
          a->lstr[li] = es;
          a->lbool[li] = slice_elem_bool(a, recv);
          a->lnty[li] = slice_elem_nty(a, recv);
          if (a->arc && es) a->lown[li] = OWN_STR;
        }
        vis_push(a, ii);
        vis_push(a, li);
        for (int i = 2; i < n->nkids; i++) collect_locals(a, n->kids[i]);
        a->nvis = sv;
        return;
      }
      if (n->kids[0]->kind == ND_IDENT) {
        Node *iter = n->kids[1];
        Token v = n->kids[0]->tok;
        collect_locals(a, iter); /* the iterable is read outside the loop's scope */
        int sv = a->nvis, li;
        Node *let = iter->kind != ND_RANGE ? list_elem(a, iter) : NULL;
        if (let) {
          /* for x in List: the element's words, then [index, p, len] */
          int esz = list_esz(a, let);
          li = decl_add(a, n, v, (esz ? esz / 8 : 1) + 3, (Token){0}, 0);
          StructI *es = list_elem_struct(a, let);
          if (li >= 0 && esz) {
            if (list_type_elem(let)) a->llist[li] = list_type_elem(let);
            else if (es) {
              a->lstruct[li] = es->name; /* inline, as a struct local */
              for (int f = 0; a->arc && f < es->nf; f++)
                if (es->fstr[f]) a->lown[li] = OWN_STRUCT;
            } else {
              a->lfloat[li] = type_is_float(let);
              a->lstr[li] = type_is_string(let);
              a->lbool[li] = type_is_bool(let);
              a->lnty[li] = type_nty(let);
              if (a->arc && a->lstr[li]) a->lown[li] = OWN_STR; /* a retained element */
            }
          }
        } else if (iter->kind != ND_RANGE && is_str_expr(a, iter) && !is_slice_expr(a, iter, NULL, NULL)) {
          /* for c in string: the byte (a plain integer) + a hidden cursor slot */
          li = decl_add(a, n, v, 1, (Token){0}, 0);
          decl_add(a, n, str_cursor_name(n), 1, (Token){0}, 0);
          decl_add(a, n, range_hi_name(n), 1, (Token){0}, 0); /* the end */
        } else if (iter->kind != ND_RANGE && is_slice_expr(a, iter, NULL, NULL)) {
          /* for x in slice: reserve [elem, index, ptr, len] off one base;
           * a struct element is its words, a copy the variable owns */
          StructI *es = slice_elem_struct(a, iter);
          li = decl_add(a, n, v, es ? struct_words(a, es) + 3 : 4, es ? es->name : (Token){0}, 0);
          if (li >= 0 && es && struct_owns_strings(a, es)) a->lown[li] = OWN_STRUCT;
          if (li >= 0 && !es) {
            int ef = 0, es = 0;
            is_slice_expr(a, iter, &ef, &es);
            a->lfloat[li] = ef;
            a->lstr[li] = es;
            a->lbool[li] = slice_elem_bool(a, iter); /* `for b in [N]bool` binds a bool */
            a->lnty[li] = slice_elem_nty(a, iter); /* `for x in []u8` binds a u8 */
            if (a->arc && es) a->lown[li] = OWN_STR; /* a retained element */
          }
        } else {
          li = decl_add(a, n, v, 1, (Token){0}, 0);
          if (iter->kind == ND_RANGE) {
            /* the loop variable has the range's type (§8): over `u8` bounds
             * `i + 1` traps at 255, and a u64 prints unsigned */
            Token rt = num_ty(a, iter->kids[0]);
            if (!rt.len) rt = num_ty(a, iter->kids[1]);
            const NumK *rk = rt.len ? int_k(rt) : NULL;
            if (li >= 0 && rk) a->lnty[li] = rt;
            decl_add(a, n, range_hi_name(n), 1, (Token){0}, 0);
          }
        }
        vis_push(a, li);
        for (int i = 2; i < n->nkids; i++) collect_locals(a, n->kids[i]);
        a->nvis = sv;
        return;
      }
      break;
    case ND_RETURN: /* a returned struct or array literal is built in the caller's storage */
      if ((a->cur_sret_s && n->nkids && n->kids[0]->kind == ND_STRUCTLIT &&
           struct_find(a, value_struct(a, n->kids[0])) == a->cur_sret_s) ||
          (a->cur_sret > 0 && n->nkids && n->kids[0]->kind == ND_ARRAYLIT)) {
        collect_lit_inplace(a, n->kids[0]);
        return;
      }
      break;
    case ND_ARRAYLIT: { /* a literal used as a value is built in slots of its own */
      StructI *es = slice_elem_struct(a, n);
      int ew = es ? struct_words(a, es) : 1;
      int li = decl_add(a, n, alit_name(), n->nkids * ew > 0 ? n->nkids * ew : 1, (Token){0}, 0);
      if (li >= 0 && es && struct_owns_strings(a, es)) {
        a->lown[li] = OWN_ARRAY;
        a->lelemst[li] = es->name;
        a->larr[li] = n->nkids;
      }
      collect_lit_inplace(a, n);
      return;
    }
    case ND_STRUCTLIT: { /* a literal used as a value is built in slots of its own */
      StructI *s = struct_find(a, value_struct(a, n));
      if (!s) break;
      int li = decl_add(a, n, slit_name(), struct_words(a, s), s->name, 0);
      if (li >= 0 && struct_owns_strings(a, s)) a->lown[li] = OWN_STRUCT;
      collect_lit_inplace(a, n);
      return;
    }
    case ND_CALL: { /* a call returning `[N]T` writes it into N slots of ours */
      long long rn = call_sret_len(a, n);
      if (rn > 0) { /* N elements of its element's words; structs' strings owned */
        Node *rt = n->kids[0]->kind == ND_IDENT ? func_ret_type(a, n) : method_ret_type(a, n);
        StructI *es = type_struct(a, slice_elem_type(rt));
        int li = decl_add(a, n, sret_name(), (int)rn * (es ? struct_words(a, es) : 1), (Token){0}, 0);
        if (li >= 0 && es && struct_owns_strings(a, es)) {
          a->lown[li] = OWN_ARRAY;
          a->lelemst[li] = es->name;
          a->larr[li] = rn;
        }
      }
      StructI *rs = call_ret_struct(a, n); /* ...and one returning a struct, its words */
      if (!rs) rs = call_opt_struct(a, n); /* (or an `S?`: the struct when there is one) */
      if (rs) {
        int li = decl_add(a, n, sret_name(), struct_words(a, rs), rs->name, 0);
        if (li >= 0 && struct_owns_strings(a, rs)) a->lown[li] = OWN_STRUCT;
      }
      break;
    }
    case ND_SWITCH: { /* each arm is a scope; a tagged one binds its payload */
      Token st = expr_struct(a, n->kids[0]);
      TaggedI *t = st.len ? tagged_find(a, st) : NULL;
      collect_locals(a, n->kids[0]);
      if (!t) decl_add(a, n, sw_subj_name(), 1, (Token){0}, 0); /* the subject */
      for (int i = 1; i < n->nkids; i++) {
        Node *arm = n->kids[i];
        if (t && arm->kind == ND_ARM) { collect_tagged_arm(a, t, arm); continue; }
        int sv = a->nvis;
        collect_locals(a, arm);
        a->nvis = sv;
      }
      return;
    }
    default:
      break;
  }
  collect_kids(a, n);
}

/* Frame layout. x29 = sp after the prologue; the saved x29/x30 pair sits at
 * [x29] and the locals at [x29, #16] up to the frame size. The usual
 * `stp x29, x30, [sp, #-frame]!` only reaches 504 bytes, so a bigger frame
 * moves sp first, in at most two imm12 steps, and saves the pair at [sp]. */
#define FRAME_MAX 0xFFFFF0 /* two imm12 steps: #4095, lsl #12 plus #4095 */

static void emit_sp_adjust(Asm *a, const char *op, int n) {
  if (n >> 12) bfmt(&a->text, "\t%s\tsp, sp, #%d, lsl #12\n", op, n >> 12);
  if (n & 0xfff) bfmt(&a->text, "\t%s\tsp, sp, #%d\n", op, n & 0xfff);
}

/* A hosted stack ends in a guard page, and an overflow faults only if it
 * touches that page. A frame moved in one step can jump clean over it and
 * land in whatever is mapped below, so a frame over PROBE_STEP bytes moves sp
 * a page at a time and stores to each page on the way down (what clang's
 * `___chkstk_darwin` and -fstack-clash-protection do). No step goes more than
 * PROBE_STEP below the last store: the remainder comes last and the stp of
 * x29/x30 at the new sp touches it. Smaller frames need no probe, because that
 * stp already lands within PROBE_STEP of the caller's sp. */
#define PROBE_STEP 4096

/* Bare metal (`opo elf`) has no guard page at all: the stack runs down from
 * OPO_BARE_STACK_TOP into the top of the image, and running past it overwrote
 * the program's own data and code with no fault. So there every prologue
 * checks first. x16 = sp - `need` (the frame, plus the deepest the body pushes
 * below it) is the lowest sp the call can reach; if that is under
 * `_opo_stack_bottom`, a label on the first byte past the image, the call
 * branches to its own `Lso<n>` stub, which reports the overflow over the UART
 * and halts before anything is written. A frame that could not fit even an
 * empty image is refused at build time. */
#define BARE_STACK_MAX ((long)(OPO_BARE_STACK_TOP - OPO_BARE_LOAD))

/* the deepest a body pushes below its frame, read off its text: each
 * `str`/`stp …, [sp, #-n]!` and `sub sp, sp, #n` against each
 * `ldr`/`ldp …, [sp], #n` and `add sp, sp, #n`. The emitters push and pop in
 * the nesting of the expressions they come from, so the running sum at a line
 * is the depth there. */
static long body_push_depth(const char *s) {
  long depth = 0, max = 0;
  while (*s) {
    const char *nl = strchr(s, '\n');
    size_t len = nl ? (size_t)(nl - s) : strlen(s);
    char line[256];
    if (len < sizeof(line)) {
      memcpy(line, s, len);
      line[len] = 0;
      const char *p;
      long n;
      int sh = strstr(line, ", lsl #12") ? 12 : 0;
      if ((p = strstr(line, ", [sp, #-")) && strstr(p, "]!") && sscanf(p + 9, "%ld", &n) == 1)
        depth += n;
      else if ((p = strstr(line, ", [sp], #")) && sscanf(p + 9, "%ld", &n) == 1)
        depth -= n;
      else if (!strncmp(line, "\tsub\tsp, sp, #", 14) && sscanf(line + 14, "%ld", &n) == 1)
        depth += n << sh;
      else if (!strncmp(line, "\tadd\tsp, sp, #", 14) && sscanf(line + 14, "%ld", &n) == 1)
        depth -= n << sh;
      if (depth > max) max = depth;
    }
    s += len + (nl ? 1 : 0);
  }
  return max;
}

static void emit_prologue(Asm *a, int frame, long need, int so) {
  if (g_freestanding) { /* need <= BARE_STACK_MAX: hi fits an imm12 */
    long hi = need >> 12, lo = need & 0xfff;
    if (hi) bfmt(&a->text, "\tsub\tx16, sp, #%ld, lsl #12\n", hi);
    if (lo) bfmt(&a->text, "\tsub\tx16, %s, #%ld\n", hi ? "x16" : "sp", lo);
    bput(&a->text, "\tadrp\tx17, _opo_stack_bottom@PAGE\n"
                   "\tadd\tx17, x17, _opo_stack_bottom@PAGEOFF\n");
    bfmt(&a->text, "\tcmp\tx16, x17\n\tb.lo\tLso%d\n", so);
  }
  if (frame <= 504) {
    bfmt(&a->text, "\tstp\tx29, x30, [sp, #-%d]!\n", frame);
  } else if (frame <= PROBE_STEP || g_freestanding) { /* bare metal: no guard page to probe for */
    emit_sp_adjust(a, "sub", frame);
    bput(&a->text, "\tstp\tx29, x30, [sp]\n");
  } else {
    int top = a->label++;
    bfmt(&a->text, "\tmov\tx16, #%d\n", frame / PROBE_STEP); /* x16: pages left to probe */
    bfmt(&a->text, "Lprobe%d:\n\tsub\tsp, sp, #%d, lsl #12\n\tstr\txzr, [sp]\n", top, PROBE_STEP >> 12);
    bfmt(&a->text, "\tsub\tx16, x16, #1\n\tcbnz\tx16, Lprobe%d\n", top);
    if (frame % PROBE_STEP) bfmt(&a->text, "\tsub\tsp, sp, #%d\n", frame % PROBE_STEP);
    bput(&a->text, "\tstp\tx29, x30, [sp]\n");
  }
  bput(&a->text, "\tmov\tx29, sp\n");
}

/* is `m` (the mnemonic at the start of `s`, `len` bytes) a single-register
 * load or store, whose unsigned offset can take the low 12 bits of a local's
 * offset? Anything else (ldp/stp, ldur …) gets the whole offset folded into x16. */
static int ldst_takes_lo12(const char *s, size_t len) {
  static const char *ok[] = {"ldr", "str", "ldrb", "strb", "ldrh", "strh", "ldrsb", "ldrsh", "ldrsw"};
  for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++)
    if (strlen(ok[i]) == len && !strncmp(s, ok[i], len)) return 1;
  return 0;
}

/* In a frame over 4 KB a local's offset can outgrow the forms the body
 * addresses it with: `add Xd, x29, #off` takes 12 bits, a byte access 12
 * unscaled bits, an 8-byte one 15. Rather than teach every emitter, rewrite the
 * finished body (from `from` on): each x29-relative operand at 4 KB or more is
 * rebuilt through x16, a scratch register nothing else in a body uses.
 *   ldr x0, [x29, #40000]  ->  add x16, x29, #9, lsl #12 / ldr x0, [x16, #3136]
 *   add x0, x29, #5000     ->  add x0, x29, #1, lsl #12  / add x0, x0, #904
 * A line that is neither shape is left alone; if it is out of range, the
 * assembler (clang or ours) refuses it rather than mis-encoding it. */
static void legalize_frame_offsets(Asm *a, size_t from) {
  Buf out = {0};
  bput(&out, ""); /* allocate, so an empty body still yields a string */
  const char *s = a->text.s + from;
  while (*s) {
    const char *nl = strchr(s, '\n');
    size_t len = nl ? (size_t)(nl - s) + 1 : strlen(s);
    char line[1024];
    if (len >= sizeof(line)) { /* not an instruction line of ours: keep it whole */
      char *raw = malloc(len + 1);
      memcpy(raw, s, len); raw[len] = 0;
      bput(&out, raw);
      free(raw);
      s += len;
      continue;
    }
    memcpy(line, s, len); line[len] = 0;
    s += len;

    char *mem = strstr(line, "[x29, #");
    char *ar = (!mem && line[0] == '\t') ? strstr(line, ", x29, #") : NULL;
    char *num = mem ? mem + 7 : ar ? ar + 8 : NULL;
    char *end;
    long off = num ? strtol(num, &end, 10) : 0;
    if (!num || end == num || off < 4096) { bput(&out, line); continue; }
    long hi = off >> 12, lo = off & 0xfff;
    const char *mn = line + 1;
    size_t mnl = strcspn(mn, "\t ");
    if (mem && *end == ']' && end[1] != '!') {
      bfmt(&out, "\tadd\tx16, x29, #%ld, lsl #12\n", hi);
      if (ldst_takes_lo12(mn, mnl)) {
        bfmt(&out, "%.*s[x16, #%ld]%s", (int)(mem - line), line, lo, end + 1);
      } else {
        if (lo) bfmt(&out, "\tadd\tx16, x16, #%ld\n", lo);
        bfmt(&out, "%.*s[x16]%s", (int)(mem - line), line, end + 1);
      }
    } else if (ar && (*end == '\n' || *end == 0) && mnl == 3 &&
               (!strncmp(mn, "add", 3) || !strncmp(mn, "sub", 3))) {
      /* add/sub Rd, x29, #off: Rd is the text between the mnemonic and ", x29" */
      const char *rd = mn + mnl + 1;
      int rdl = (int)(ar - rd);
      bfmt(&out, "\t%.3s\t%.*s, x29, #%ld, lsl #12\n", mn, rdl, rd, hi);
      if (lo) bfmt(&out, "\t%.3s\t%.*s, %.*s, #%ld\n", mn, rdl, rd, rdl, rd, lo);
    } else {
      bput(&out, line);
    }
  }
  a->text.n = from;
  a->text.s[from] = 0;
  bput(&a->text, out.s);
  free(out.s);
}

/* --- contracts (§17) -------------------------------------------------- */

static int has_clause(Node *fn, NodeKind k) {
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == k) return 1;
  return 0;
}

/* one `requires`/`ensures` clause: its condition, or a trap naming the
 * clause's kind and its place in the .opo source (an imported function's
 * clause, its own module) — the C backend's message, word for word */
static void emit_contract_check(Asm *a, Node *clause) {
  int ok = a->label++;
  gen_expr(a, clause->kids[0]);
  bfmt(&a->text, "\tcbnz\tx0, Lctr%d\n", ok);
  emit_trap_at(a, clause->kind == ND_REQUIRES ? "requires failed" : "ensures failed", clause);
  bfmt(&a->text, "Lctr%d:\n", ok);
}

/* The hidden local an `ensures` clause reads as `result`: the value being
 * returned, stored from the return registers at the return label. Returns
 * its index, -1 when the function returns nothing, or -2 for a result this
 * backend cannot bind (refused, as the C backend refuses the same shapes). */
static int ensures_result_local(Asm *a, Node *fn, int is_main) {
  Node *params = find_kid(fn, ND_PARAMS);
  for (int i = 0; params && i < params->nkids; i++)
    if (name_is(params->kids[i]->tok, "result")) {
      unsupported(a, params->kids[i]->tok,
                  "a parameter named `result` in a function with `ensures` (`result` "
                  "is the value it returns there)");
      return -2;
    }
  if (is_main) { unsupported(a, fn->tok, "`ensures` on `main`"); return -2; }
  Node *rt = a->cur_ret_type;
  if (!rt) return -1;
  if (a->cur_sret > 0) {
    unsupported(a, fn->tok, "`ensures` on a function returning a fixed-size array");
    return -2;
  }
  if (a->cur_throws && rt->kind != ND_TYPE_NAME) {
    unsupported(a, fn->tok, "`ensures` on a throwing function with this return type");
    return -2;
  }
  if ((rt->kind == ND_TYPE_NAME && is_agg_type(a, rt->tok)) || a->cur_sret_opt) {
    unsupported(a, fn->tok, a->cur_sret_opt ? "`ensures` on a function returning an optional struct"
                                            : "`ensures` on a function returning a struct");
    return -2;
  }
  if (list_type_elem(rt) || map_type(rt)) {
    unsupported(a, fn->tok, "`ensures` on a function returning a List or Map");
    return -2;
  }
  Token r = tok_lit("result");
  int li;
  if (type_is_optional(rt)) {
    li = decl_add(a, fn, r, 2, (Token){0}, 0); /* {has, val} */
    if (li < 0) return -2;
    a->lopt[li] = 1;
    a->loptn[li] = opt_payload_nty(rt);
    a->loptt[li] = rt->nkids ? rt->kids[0] : NULL;
  } else if (type_is_slice(rt)) {
    li = decl_add(a, fn, r, 2, (Token){0}, 0); /* {ptr, len} */
    if (li < 0) return -2;
    Node *et = slice_elem_type(rt);
    a->lslice[li] = 1;
    a->lelemf[li] = type_is_float(et);
    a->lelemn[li] = type_nty(et);
    a->lelems[li] = type_is_string(et);
  } else {
    li = decl_add(a, fn, r, 1, (Token){0}, 0);
    if (li < 0) return -2;
    a->lfloat[li] = type_is_float(rt);
    a->lstr[li] = type_is_string(rt);
    a->lbool[li] = type_is_bool(rt);
    a->lnty[li] = type_nty(rt);
  }
  return li;
}

/* At the return label, after the body's defers have run (every return path
 * comes through it): bind `result` to the value in the return registers and
 * check each `ensures` clause, keeping x0/x1/d0 for the caller. A `throws`
 * function's clauses are checked only on a normal return (x0 = 0); an error
 * return promises nothing. */
static void emit_ensures(Asm *a, Node *fn, int li) {
  int skip = a->label++;
  bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n\tstr\td0, [sp, #-16]!\n");
  if (a->cur_throws) bfmt(&a->text, "\tcbnz\tx0, Lens%d\n", skip);
  if (li >= 0) {
    int off = a->offs[li];
    if (a->lopt[li] || a->lslice[li]) {
      bfmt(&a->text, "\tstr\tx0, [x29, #%d]\n\tstr\tx1, [x29, #%d]\n", off, off + 8);
    } else if (a->lfloat[li]) {
      bfmt(&a->text, "\tstr\td0, [x29, #%d]\n", off);
    } else {
      bfmt(&a->text, "\tstr\tx%d, [x29, #%d]\n", a->cur_throws ? 1 : 0, off);
    }
  }
  int nvis = a->nvis;
  vis_push(a, li);
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_ENSURES) emit_contract_check(a, fn->kids[i]);
  a->nvis = nvis;
  bfmt(&a->text, "Lens%d:\n", skip);
  bput(&a->text, "\tldr\td0, [sp], #16\n\tldp\tx0, x1, [sp], #16\n");
}

/* emit a function (free function if `sname` is empty, else a method
 * `_Struct_method` with `self` bound as a pointer to the struct) */
static void gen_function(Asm *a, Node *fn, Token sname) {
  int is_main = !sname.len && name_is(fn->tok, "main");
  a->nlocals = 0;
  a->nvis = 0;
  a->npend = 0;
  a->cursor = 16;
  for (int i = 0; i < a->ndefer; i++) free(a->defer_vis[i]);
  a->ndefer = 0;
  a->nloops = 0;

  Node *ret = find_kid(fn, ND_RET);
  a->cur_ret_float = ret && type_is_float(ret->kids[0]);
  a->cur_ret_nty = ret ? type_nty(ret->kids[0]) : (Token){0};
  a->cur_ret_opt = ret && type_is_optional(ret->kids[0]);
  a->cur_ret_type = ret ? ret->kids[0] : NULL;
  a->cur_throws = (fn->flags & F_THROWS) != 0;
  a->cur_fn = fn;
  a->cur_sret = (ret && ret->kids[0]->kind == ND_TYPE_ARRAY && !a->cur_throws)
                    ? array_decl_len(a, ret->kids[0]) : 0;
  a->cur_sret_s = ret ? type_struct(a, ret->kids[0]) : NULL;
  a->cur_sret_opt = 0;
  if (!a->cur_sret_s && ret && opt_struct_type(a, ret->kids[0])) { /* `-> S?` */
    if (a->cur_throws)
      unsupported(a, fn->tok, "a throwing function returning an optional struct");
    a->cur_sret_s = opt_struct_type(a, ret->kids[0]);
    a->cur_sret_opt = 1;
  }
  if (a->cur_sret > 0 || a->cur_sret_s)
    decl_add(a, fn, sret_name(), 1, (Token){0}, 0); /* x8, saved */

  /* the top-level declarations: in scope first, so any name of the
   * function's own hides one */
  a->glob_mode = 1;
  for (int i = 0; i < a->nglob; i++) collect_vardecl(a, a->globs[i]);
  a->glob_mode = 0;

  Node *params = find_kid(fn, ND_PARAMS);
  int nparams = params ? params->nkids : 0;
  for (int i = 0; i < nparams; i++) {
    Node *p = params->kids[i];
    Node *pt = decl_type(p);
    int li;
    if (sname.len && i == 0 && name_is(p->tok, "self") && enum_find(a, sname)) {
      /* a plain enum's `self` is its case, by value, as any enum argument */
      if (pt && pt->kind == ND_TYPE_PTR) {
        unsupported(a, p->tok, "a pointer receiver on an enum method");
        li = -1;
      } else {
        li = decl_add(a, p, p->tok, 1, (Token){0}, 0);
        if (li >= 0) a->lenum[li] = sname;
      }
    } else if (sname.len && i == 0 && name_is(p->tok, "self")) {
      li = decl_add(a, p, p->tok, 1, sname, 1); /* self: pointer to the struct */
    } else if (type_struct(a, pt)) {
      /* a struct parameter arrives as the address of the caller's value and
       * is copied into words of its own on entry (§5: passed by value), so a
       * write to the original during the call (a global, through a pointer)
       * does not reach it. The word after the copy keeps the address until
       * then. Its strings are borrowed, as any parameter's are. */
      int w = struct_words(a, type_struct(a, pt));
      li = decl_add(a, p, p->tok, w + 1, pt->tok, 0);
    } else if (pt && pt->kind == ND_TYPE_NAME && is_agg_type(a, pt->tok)) {
      li = decl_add(a, p, p->tok, 1, pt->tok, 1); /* tagged param: by pointer */
    } else if (type_is_ptr(pt)) { /* a pointer parameter: the address (F2) */
      Node *pe = pt->kind == ND_TYPE_PTR ? pt->kids[0] : NULL;
      int sp = pe && pe->kind == ND_TYPE_NAME && !pe->nkids && is_agg_type(a, pe->tok);
      li = decl_add(a, p, p->tok, 1, sp ? pe->tok : (Token){0}, sp);
      if (li >= 0) a->lptrt[li] = pt;
    } else if (!pt && fn_type_kid(p)) { /* `f: func(i64) -> i64`: a code address */
      li = decl_add(a, p, p->tok, 1, (Token){0}, 0);
      if (li >= 0) a->lfnt[li] = fn_type_kid(p);
    } else if (list_type_elem(pt) || map_type(pt)) { /* a List or Map: 3 regs, by value */
      li = decl_add(a, p, p->tok, 3, (Token){0}, 0);
      if (li >= 0) {
        a->llist[li] = list_type_elem(pt);
        a->lmap[li] = map_type(pt);
      }
    } else if (type_is_slice(pt)) {
      /* slice param: {ptr,len} in 2 regs; a `[N]T` one also owns N slots that
       * the caller's array is copied into at entry (§5: passed by value) */
      long long alen = array_decl_len(a, pt);
      StructI *es = type_struct(a, slice_elem_type(pt));
      li = decl_add(a, p, p->tok, 2 + (int)alen * (es ? struct_words(a, es) : 1), (Token){0}, 0);
      if (li >= 0) {
        a->lslice[li] = 1;
        a->larr[li] = alen;
        a->lelemst[li] = es ? es->name : (Token){0}; /* borrowed: never released */
        Node *et = slice_elem_type(pt);
        a->lelemf[li] = type_is_float(et);
        a->lelemn[li] = type_nty(et);
        a->lelems[li] = type_is_string(et);
        a->lelemb[li] = type_is_bool(et);
      }
    } else if (opt_struct_type(a, pt)) {
      /* an `S?` parameter arrives as {has, the address of the caller's S}
       * in two integer registers, and is copied in on entry into {has, S's
       * words} (the word after them keeps the address until then); its
       * strings are borrowed, as a struct parameter's are */
      StructI *os = opt_struct_type(a, pt);
      li = decl_add(a, p, p->tok, 2 + struct_words(a, os), (Token){0}, 0);
      if (li >= 0) {
        a->lopt[li] = 1;
        a->loptst[li] = os->name;
        a->loptt[li] = pt->kids[0];
      }
    } else {
      li = decl_add(a, p, p->tok, 1, (Token){0}, 0);
      if (li >= 0) {
        /* a `T?` parameter is one word: only a present value can be passed
         * (a null or optional argument is E9001), so an `f64?` one is a float
         * like an `f64` one — passed as an integer, 2.5 arrived as 2 */
        a->lfloat[li] = type_is_float(pt) || type_is_float_opt(pt);
        a->lstr[li] = type_is_string(pt);
        a->lbool[li] = type_is_bool(pt);
        a->lnty[li] = type_is_float_opt(pt) ? opt_payload_nty(pt) : type_nty(pt);
        if (pt && pt->kind == ND_TYPE_NAME && enum_find(a, pt->tok)) a->lenum[li] = pt->tok;
      }
    }
    vis_push(a, li); /* parameters are in scope for the whole body */
  }
  Node *body = find_kid(fn, ND_BLOCK);
  collect_locals(a, body); /* leaves only the parameters in scope */
  /* `ensures` (§17) reads the result from a slot of its own */
  int ens = has_clause(fn, ND_ENSURES);
  int ens_li = ens ? ensures_result_local(a, fn, is_main) : -1;
  /* a fresh string a clause makes waits in a slot of its own, as one the
   * body makes does, and goes on return (without one it was never freed) */
  {
    int sv = a->nvis;
    for (int i = 0; i < fn->nkids; i++)
      if (fn->kids[i]->kind == ND_REQUIRES) collect_locals(a, fn->kids[i]->kids[0]);
    vis_push(a, ens_li);
    for (int i = 0; i < fn->nkids; i++)
      if (fn->kids[i]->kind == ND_ENSURES) collect_locals(a, fn->kids[i]->kids[0]);
    a->nvis = sv;
  }

  int frame = (a->cursor + 15) & ~15; /* 16-align */
  if (frame < 16) frame = 16;
  a->frame = frame;
  if (frame > FRAME_MAX) unsupported(a, fn->tok, "a stack frame over 16 MB");

  /* the symbol, whatever its length: a 160-byte buffer cut a longer name
   * short, so calls (which spell it whole) linked to nothing, and two names
   * sharing their first 159 bytes were the same label */
  char *label = sname.len ? afmt("%.*s_%.*s", sname.len, sname.start, fn->tok.len, fn->tok.start)
                          : afmt("%.*s", fn->tok.len, fn->tok.start);
  char *retlbl = afmt("Lret_%s", label);
  a->ret_label = retlbl;

  bput(&a->text, "\t.p2align 2\n");
  bfmt(&a->text, "\t.globl\t_%s\n", label);
  bfmt(&a->text, "_%s:\n", label);
  /* the prologue goes in front of the body once the body is written: the
   * bare-metal stack check needs to know how deep the body pushes */
  size_t body_at = a->text.n;
  /* ARC: every slot that owns a string starts empty */
  for (int li = 0; li < a->nlocals; li++) {
    if (!a->lown[li] || a->lglob[li]) continue; /* a global lives on */
    if (a->lown[li] == OWN_ARRAY) continue; /* below, once the parameters are spilled */
    if (a->lown[li] == OWN_STRUCT || a->lown[li] == OWN_OPTSTRUCT) {
      int opt = a->lown[li] == OWN_OPTSTRUCT; /* {has, S}: the payload's strings */
      StructI *ss = struct_find(a, opt ? a->loptst[li] : a->lstruct[li]);
      int sw[MAXSTRW];
      int ns = ss ? struct_str_words(a, ss, 0, sw, 0, 0) : 0;
      for (int k = 0; k < ns; k++)
        bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n", a->offs[li] + opt * 8 + sw[k] * 8);
    } else {
      bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n", a->offs[li]);
      if (a->lown[li] == OWN_OPTSTR) bfmt(&a->text, "\tstr\txzr, [x29, #%d]\n", a->offs[li] + 8);
    }
  }
  if (a->cur_sret > 0 || a->cur_sret_s) /* where a `[N]T` or struct result goes */
    bfmt(&a->text, "\tstr\tx8, [x29, #%d]\n", loff(a, decl_find(a, fn, sret_name())));
  if (is_main && a->uses_args && !g_freestanding) /* ctx.args: main's argc and argv */
    bput(&a->text, "\tadrp\tx9, _opo_argc@PAGE\n\tadd\tx9, x9, _opo_argc@PAGEOFF\n"
                   "\tsxtw\tx10, w0\n\tstr\tx10, [x9]\n\tstr\tx1, [x9, #8]\n");
  /* spill incoming register params — int-class from x0.., float-class from d0.. */
  {
    int ii = 0, fi = 0;
    for (int i = 0; i < nparams; i++) {
      int li = decl_find(a, params->kids[i], params->kids[i]->tok);
      if (li < 0) continue; /* already reported */
      int off = a->offs[li];
      if (a->llist[li] || a->lmap[li]) { /* a List or Map header: three int regs */
        for (int w = 0; w < 3; w++, ii++)
          if (ii < 8) bfmt(&a->text, "\tstr\tx%d, [x29, #%d]\n", ii, off + w * 8);
      } else if (a->lslice[li]) { /* slice: {ptr,len} in two consecutive int regs */
        if (ii < 8) bfmt(&a->text, "\tstr\tx%d, [x29, #%d]\n", ii, off);
        ii++;
        if (ii < 8) bfmt(&a->text, "\tstr\tx%d, [x29, #%d]\n", ii, off + 8);
        ii++;
      } else if (a->lfloat[li]) {
        if (fi < 8) { /* an f32 param arrives in single precision */
          if (is_f32(a->lnty[li])) emit_round_f32_reg(a, fi);
          bfmt(&a->text, "\tstr\td%d, [x29, #%d]\n", fi, off);
        }
        fi++;
      } else if (a->loptst[li].len) { /* an `S?`: has, then the S's address */
        int w = struct_words(a, struct_find(a, a->loptst[li]));
        if (ii < 8) bfmt(&a->text, "\tstr\tx%d, [x29, #%d]\n", ii, off);
        ii++;
        if (ii < 8) bfmt(&a->text, "\tstr\tx%d, [x29, #%d]\n", ii, off + 8 + w * 8);
        ii++;
      } else if (!a->lptr[li] && struct_find(a, a->lstruct[li])) {
        /* a struct parameter's address, until it is copied in below */
        int w = struct_words(a, struct_find(a, a->lstruct[li]));
        if (ii < 8) bfmt(&a->text, "\tstr\tx%d, [x29, #%d]\n", ii, off + w * 8);
        ii++;
      } else {
        /* an incoming sized param arrives in its width: a caller that passed a
         * wider literal must not leave stray high bits in the slot */
        if (ii < 8) {
          emit_narrow_reg(a, int_k(a->lnty[li]), ii);
          bfmt(&a->text, "\tstr\tx%d, [x29, #%d]\n", ii, off);
        }
        ii++;
      }
    }
  }

  /* a `[N]T` parameter is the caller's array by value: copy it in, so no
   * write through a copy of it reaches the caller (its view pointed there) */
  for (int i = 0; i < nparams; i++) {
    int li = decl_find(a, params->kids[i], params->kids[i]->tok);
    if (li < 0 || !a->lslice[li] || !a->larr[li]) continue;
    int off = a->offs[li];
    bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tldr\tx1, [x29, #%d]\n", off, off + 8);
    bfmt(&a->text, "\tadd\tx3, x29, #%d\n", off + 16);
    emit_array_copy_s(a, a->larr[li], struct_find(a, a->lelemst[li]), 0);
    bfmt(&a->text, "\tadd\tx0, x29, #%d\n\tstr\tx0, [x29, #%d]\n", off + 16, off);
    mov_imm(a, "x1", a->larr[li]);
    bfmt(&a->text, "\tstr\tx1, [x29, #%d]\n", off + 8);
  }
  /* an array of structs that owns strings starts empty: every word of its
   * elements (a loop; the parameter registers are spilled by now) */
  for (int li = 0; li < a->nlocals; li++) {
    if (a->lown[li] != OWN_ARRAY || a->lglob[li]) continue;
    bfmt(&a->text, "\tadd\tx1, x29, #%d\n", a->offs[li] + a->larrbase[li]);
    emit_words_zero(a, a->larr[li] * struct_words(a, struct_find(a, a->lelemst[li])));
  }
  /* an `S?` parameter: the S copied in when it is there, words only */
  for (int i = 0; i < nparams; i++) {
    int li = decl_find(a, params->kids[i], params->kids[i]->tok);
    StructI *os = li >= 0 && a->loptst[li].len ? struct_find(a, a->loptst[li]) : NULL;
    if (!os) continue;
    int w = struct_words(a, os), skip = a->label++;
    bfmt(&a->text, "\tldr\tx9, [x29, #%d]\n\tcbz\tx9, Lpo%d\n", a->offs[li], skip);
    bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tadd\tx1, x29, #%d\n", a->offs[li] + 8 + w * 8,
         a->offs[li] + 8);
    emit_words_copy(a, w);
    bfmt(&a->text, "Lpo%d:\n", skip);
  }
  /* a struct parameter is the caller's value: copied in, words only */
  for (int i = 0; i < nparams; i++) {
    int li = decl_find(a, params->kids[i], params->kids[i]->tok);
    StructI *ps = li >= 0 && !a->lptr[li] ? struct_find(a, a->lstruct[li]) : NULL;
    if (!ps) continue;
    int w = struct_words(a, ps);
    bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tadd\tx1, x29, #%d\n", a->offs[li] + w * 8,
         a->offs[li]);
    emit_words_copy(a, w);
  }
  /* `requires` (§17) is checked on entry, before the body runs */
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_REQUIRES) emit_contract_check(a, fn->kids[i]);
  {
    int sv = a->nvis; /* the body's scope stays open to its end: what is in */
    if (body) /* scope there is what the C backend's fall-through frees */
      for (int i = 0; i < body->nkids; i++) gen_stmt(a, body->kids[i]);
    emit_defers(a, 0); /* defers run on fall-through (success) exit */
    emit_coll_frees(a);
    a->nvis = sv;
  }
  /* a throwing function that falls off the end succeeded: say so in x0, or the
   * caller's `catch` reads whatever the last statement left there and runs its
   * handler after a call that never threw */
  if (a->cur_throws) bput(&a->text, "\tmov\tx0, #0\n");
  /* every return comes to the return label: `ensures` is checked there */
  if (ens && ens_li > -2) {
    bfmt(&a->text, "%s:\n", retlbl);
    emit_ensures(a, fn, ens_li);
  }
  int own_lbl = !(ens && ens_li > -2); /* the label is still to place */

  /* ARC: every return comes through here, so this is where each owning slot
   * gives up its string — keeping the result in x0/x1/d0 */
  int own_rel = 0;
  for (int li = 0; li < a->nlocals; li++) if (a->lown[li] && !a->lglob[li]) own_rel = 1;
  if (own_rel) {
    a->used_strrt = 1;
    if (own_lbl) bfmt(&a->text, "%s:\n", retlbl);
    /* x2 too: a List comes back in x0-x2 */
    bput(&a->text, "\tstp\tx0, x1, [sp, #-16]!\n\tstp\tx2, x3, [sp, #-16]!\n\tstr\td0, [sp, #-16]!\n");
    for (int li = 0; li < a->nlocals; li++) {
      int off = a->offs[li];
      if (a->lglob[li]) continue;
      if (a->lown[li] == OWN_ARRAY) emit_local_release(a, li);
      if (a->lown[li] == OWN_STR) {
        bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tbl\t_opo_str_release\n", off);
      } else if (a->lown[li] == OWN_OPTSTR) {
        int sk = a->label++;
        bfmt(&a->text, "\tldr\tx9, [x29, #%d]\n\tcbz\tx9, Lown%d\n", off, sk);
        bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tbl\t_opo_str_release\nLown%d:\n", off + 8, sk);
      } else if (a->lown[li] == OWN_STRUCT || a->lown[li] == OWN_OPTSTRUCT) {
        int opt = a->lown[li] == OWN_OPTSTRUCT; /* an absent payload's are zero */
        StructI *ss = struct_find(a, opt ? a->loptst[li] : a->lstruct[li]);
        int sw[MAXSTRW];
        int ns = ss ? struct_str_words(a, ss, 0, sw, 0, 0) : 0;
        for (int k = 0; k < ns; k++)
          bfmt(&a->text, "\tldr\tx0, [x29, #%d]\n\tbl\t_opo_str_release\n", off + opt * 8 + sw[k] * 8);
      }
    }
    bput(&a->text, "\tldr\td0, [sp], #16\n\tldp\tx2, x3, [sp], #16\n\tldp\tx0, x1, [sp], #16\n");
  }

  /* every slot the body used must lie inside the frame the prologue reserved:
   * one allocated after the pre-scan would sit in the caller's frame */
  if (a->cursor > frame) {
    a->had_error = 1;
    diag_add(a->d, DIAG_ERROR, 9001, fn->tok,
             "native backend placed a local outside the frame of `%.*s` (internal error)",
             fn->tok.len, fn->tok.start);
  }
  if (frame > 4096) legalize_frame_offsets(a, body_at);

  /* prologue — see emit_sp_adjust for frames past stp's reach, and
   * emit_prologue for the page probe and the bare-metal stack check */
  long need = frame + body_push_depth(a->text.s + body_at);
  int so = g_freestanding ? a->label++ : -1; /* the overflow stub (bare metal) */
  if (g_freestanding && need > BARE_STACK_MAX) {
    a->had_error = 1;
    diag_add(a->d, DIAG_ERROR, 9001, fn->tok,
             "`%.*s` needs %ld bytes of stack, more than the whole bare-metal stack "
             "(%ld bytes, from the image at %#llx up to %#llx)",
             fn->tok.len, fn->tok.start, need, BARE_STACK_MAX, OPO_BARE_LOAD, OPO_BARE_STACK_TOP);
  }
  {
    size_t blen = a->text.n - body_at;
    char *b = malloc(blen + 1);
    memcpy(b, a->text.s + body_at, blen + 1);
    a->text.n = body_at;
    a->text.s[body_at] = 0;
    emit_prologue(a, frame, need, so);
    bput(&a->text, b);
    free(b);
  }

  /* epilogue */
  if (!own_rel && own_lbl) bfmt(&a->text, "%s:\n", retlbl);
  if (is_main) bput(&a->text, "\tmov\tw0, #0\n"); /* exit code */
  bput(&a->text, "\tmov\tsp, x29\n");
  if (frame <= 504) {
    bfmt(&a->text, "\tldp\tx29, x30, [sp], #%d\n", frame);
  } else {
    bput(&a->text, "\tldp\tx29, x30, [sp]\n");
    emit_sp_adjust(a, "add", frame);
  }
  bput(&a->text, "\tret\n");
  if (g_freestanding) { /* where the stack check branches: nothing is written yet */
    char loc[512];
    trap_loc(a, fn->tok, loc, sizeof(loc));
    char *msg = sname.len ? afmt("opossum: stack overflow entering `%.*s.%.*s` at %s",
                                 sname.len, sname.start, fn->tok.len, fn->tok.start, loc)
                          : afmt("opossum: stack overflow entering `%.*s` at %s",
                                 fn->tok.len, fn->tok.start, loc);
    bfmt(&a->text, "Lso%d:\n", so);
    emit_trap_msg(a, msg);
    free(msg);
  }
  if (a->cold.n) { /* the bounds-trap stubs: out of the hot path */
    bput(&a->text, a->cold.s);
    a->cold.n = 0;
    a->cold.s[0] = 0;
  }
  bput(&a->text, "\n");
  a->ret_label = NULL;
  free(retlbl);
  free(label);
}

/* the lambdas the function just emitted made, each a function of its own */
static void gen_lambdas(Asm *a) {
  while (a->lam_done < a->nlam) gen_function(a, a->lams[a->lam_done++].fn, (Token){0});
}

/* ------------------------------------------------------------------ */
/* Driver                                                              */
/* ------------------------------------------------------------------ */

/* Bare metal: where an unexpected CPU exception goes. VBAR_EL1 is 0 out of
 * reset, so a fault (a load from unmapped memory, an undefined instruction …)
 * jumped into whatever lay at address 0 and the image hung without a word.
 * _start points VBAR_EL1 at Lopo_vectors: 16 entries of 128 bytes, 2 KB
 * aligned, each putting its own number in x9 and branching to Lopo_exc, which
 * prints, over the UART,
 *   opossum: CPU exception: data abort (EC 0x25, ESR_EL1 0x96000010) at pc 0x40080a1c
 * and halts, as the other traps do. A synchronous exception is named by
 * ESR_EL1's exception class (bits 31:26); an IRQ, FIQ or SError by its vector.
 * The handler never touches the stack, which may be what faulted. */
static const struct { int ec; const char *name; } k_exc_class[] = {
    {0x00, "undefined instruction"},   {0x07, "FP/SIMD access trap"},
    {0x0e, "illegal execution state"}, {0x15, "svc"},
    {0x18, "system register trap"},    {0x20, "instruction abort"},
    {0x21, "instruction abort"},       {0x22, "pc alignment fault"},
    {0x24, "data abort"},              {0x25, "data abort"},
    {0x26, "sp alignment fault"},      {0x2c, "floating-point exception"},
    {0x3c, "brk"},
};

static void emit_exception_vectors(Asm *a) {
  int ncls = (int)(sizeof(k_exc_class) / sizeof(k_exc_class[0]));
  bput(&a->cstr, "Lopo_exc_head:\n\t.asciz \"opossum: CPU exception: \"\n"
                 "Lopo_exc_irq:\n\t.asciz \"IRQ\"\n"
                 "Lopo_exc_fiq:\n\t.asciz \"FIQ\"\n"
                 "Lopo_exc_serror:\n\t.asciz \"SError\"\n"
                 "Lopo_exc_other:\n\t.asciz \"unrecognised exception class\"\n"
                 "Lopo_exc_ec:\n\t.asciz \" (EC 0x\"\n"
                 "Lopo_exc_esr:\n\t.asciz \", ESR_EL1 0x\"\n"
                 "Lopo_exc_close:\n\t.asciz \")\"\n"
                 "Lopo_exc_at:\n\t.asciz \" at pc 0x\"\n");
  for (int i = 0; i < ncls; i++)
    bfmt(&a->cstr, "Lopo_exc_c%d:\n\t.asciz \"%s\"\n", i, k_exc_class[i].name);

  /* x0 in hex, no leading zeros, over the UART (clobbers x1-x4) */
  bput(&a->text,
    "Lopo_puthex:\n"
    "\tmovz\tx1, #0x0900, lsl #16\n"
    "\tmov\tx2, #64\n"                 /* bits still to print */
    "\tmov\tx4, #0\n"                  /* a digit printed yet? */
    "Lopo_puthex_next:\n"
    "\tsub\tx2, x2, #4\n"
    "\tlsr\tx3, x0, x2\n"
    "\tand\tx3, x3, #15\n"
    "\tcbnz\tx3, Lopo_puthex_put\n"
    "\tcbnz\tx4, Lopo_puthex_put\n"
    "\tcbnz\tx2, Lopo_puthex_next\n"  /* a leading zero, unless it is the last digit */
    "Lopo_puthex_put:\n"
    "\tmov\tx4, #1\n"
    "\tcmp\tx3, #10\n"
    "\tb.lo\tLopo_puthex_digit\n"
    "\tadd\tx3, x3, #39\n"            /* 10..15 -> 'a'..'f' */
    "Lopo_puthex_digit:\n"
    "\tadd\tx3, x3, #48\n"
    "\tstrb\tw3, [x1]\n"
    "\tcbnz\tx2, Lopo_puthex_next\n"
    "\tret\n");
  /* the handler: x9 = the entry's number, whose low two bits are the kind */
  bput(&a->text,
    "Lopo_exc:\n"
    "\tmrs\tx10, esr_el1\n"
    "\tmrs\tx11, elr_el1\n"
    "\tadrp\tx0, Lopo_exc_head@PAGE\n\tadd\tx0, x0, Lopo_exc_head@PAGEOFF\n"
    "\tbl\t_opo_uart_puts\n"
    "\tand\tx13, x9, #3\n"
    "\tcbz\tx13, Lopo_exc_sync\n"
    "\tadrp\tx0, Lopo_exc_irq@PAGE\n\tadd\tx0, x0, Lopo_exc_irq@PAGEOFF\n"
    "\tcmp\tx13, #1\n\tb.eq\tLopo_exc_async\n"
    "\tadrp\tx0, Lopo_exc_fiq@PAGE\n\tadd\tx0, x0, Lopo_exc_fiq@PAGEOFF\n"
    "\tcmp\tx13, #2\n\tb.eq\tLopo_exc_async\n"
    "\tadrp\tx0, Lopo_exc_serror@PAGE\n\tadd\tx0, x0, Lopo_exc_serror@PAGEOFF\n"
    "Lopo_exc_async:\n"
    "\tbl\t_opo_uart_puts\n"
    "\tb\tLopo_exc_pc\n"
    "Lopo_exc_sync:\n"
    "\tmov\tx13, #26\n"
    "\tlsr\tx12, x10, x13\n"
    "\tand\tx12, x12, #63\n");        /* EC: ESR_EL1 bits 31:26 */
  for (int i = 0; i < ncls; i++)
    bfmt(&a->text,
         "\tadrp\tx0, Lopo_exc_c%d@PAGE\n\tadd\tx0, x0, Lopo_exc_c%d@PAGEOFF\n"
         "\tcmp\tx12, #%d\n\tb.eq\tLopo_exc_named\n",
         i, i, k_exc_class[i].ec);
  bput(&a->text,
    "\tadrp\tx0, Lopo_exc_other@PAGE\n\tadd\tx0, x0, Lopo_exc_other@PAGEOFF\n"
    "Lopo_exc_named:\n"
    "\tbl\t_opo_uart_puts\n"
    "\tadrp\tx0, Lopo_exc_ec@PAGE\n\tadd\tx0, x0, Lopo_exc_ec@PAGEOFF\n"
    "\tbl\t_opo_uart_puts\n"
    "\tmov\tx0, x12\n\tbl\tLopo_puthex\n"
    "\tadrp\tx0, Lopo_exc_esr@PAGE\n\tadd\tx0, x0, Lopo_exc_esr@PAGEOFF\n"
    "\tbl\t_opo_uart_puts\n"
    "\tmov\tx0, x10\n\tbl\tLopo_puthex\n"
    "\tadrp\tx0, Lopo_exc_close@PAGE\n\tadd\tx0, x0, Lopo_exc_close@PAGEOFF\n"
    "\tbl\t_opo_uart_puts\n"
    "Lopo_exc_pc:\n"
    "\tadrp\tx0, Lopo_exc_at@PAGE\n\tadd\tx0, x0, Lopo_exc_at@PAGEOFF\n"
    "\tbl\t_opo_uart_puts\n"
    "\tmov\tx0, x11\n\tbl\tLopo_puthex\n"
    "\tmovz\tx1, #0x0900, lsl #16\n\tmovz\tw2, #10\n\tstrb\tw2, [x1]\n"
    "\tb\tLopo_halt\n");
  /* the table itself: VBAR_EL1 needs 2 KB alignment, each entry is 128 bytes */
  bput(&a->text, "\t.p2align 11\nLopo_vectors:\n");
  for (int k = 0; k < 16; k++)
    bfmt(&a->text, "%s\tmov\tx9, #%d\n\tb\tLopo_exc\n", k ? "\t.p2align 7\n" : "", k);
}

/* Bare metal: print an integer or a float over the UART with the same text as
 * the C backend's printf (%lld, %llu, %g). There is no libc, so these are
 * hand-written leaf routines that write each byte to the PL011 data register
 * and touch no stack (the prologue's bare-metal stack check does not count
 * them). They use only what our encoder and assembler.opo both encode, which
 * is why the divides are sdiv and a u64 of 2^63 or more prints its last digit
 * on its own: x0 / 10 is then (x0 >> 1) / 5, which fits a signed divide.
 * Clobbers x0-x15, x30 and d0-d7, d16-d23, as any call may. */
static const char *k_bare_int_rt =
  "Lopo_uart_puti:\n"                /* x0 as a signed integer (%lld) */
  "\tcmp\tx0, #0\n"
  "\tb.ge\tLopo_uart_putu\n"
  "\tmovz\tx1, #0x0900, lsl #16\n"
  "\tmov\tx2, #45\n"
  "\tstrb\tw2, [x1]\n"
  "\tneg\tx0, x0\n"                  /* i64 MIN stays 2^63, which putu reads unsigned */
  "Lopo_uart_putu:\n"                /* x0 as an unsigned integer (%llu) */
  "\tmovz\tx1, #0x0900, lsl #16\n"
  "\tmov\tx3, #10\n"
  "\tmov\tx6, #0\n"                  /* 1: the last digit, in x5, is held back */
  "\tcmp\tx0, #0\n"
  "\tb.ge\tLopo_putu_top\n"
  "\tmov\tx2, #1\n"
  "\tlsr\tx2, x0, x2\n"
  "\tmov\tx4, #5\n"
  "\tsdiv\tx2, x2, x4\n"             /* x0 / 10, now below 2^63 */
  "\tmsub\tx5, x2, x3, x0\n"
  "\tmov\tx0, x2\n"
  "\tmov\tx6, #1\n"
  "Lopo_putu_top:\n"
  "\tmov\tx2, #1\n"                  /* the place value of the first digit */
  "Lopo_putu_up:\n"
  "\tsdiv\tx4, x0, x2\n"
  "\tcmp\tx4, #10\n"
  "\tb.lt\tLopo_putu_down\n"
  "\tmul\tx2, x2, x3\n"
  "\tb\tLopo_putu_up\n"
  "Lopo_putu_down:\n"
  "\tsdiv\tx4, x0, x2\n"
  "\tmsub\tx0, x4, x2, x0\n"
  "\tadd\tx4, x4, #48\n"
  "\tstrb\tw4, [x1]\n"
  "\tsdiv\tx2, x2, x3\n"
  "\tcbnz\tx2, Lopo_putu_down\n"
  "\tcbz\tx6, Lopo_putu_ret\n"
  "\tadd\tx5, x5, #48\n"
  "\tstrb\tw5, [x1]\n"
  "Lopo_putu_ret:\n"
  "\tret\n";

/* The reporters a bounds check's stub jumps to (emit_index_check): index in
 * x0 and length in x1, or lo, hi and length in x0-x2; the `.opo` location is
 * the next register. Neither returns. Hosted: snprintf the C backend's
 * message onto the stack (variadic arguments go on the stack on Apple arm64),
 * write it to stderr, abort. Bare metal: the same text over the UART, then
 * halt; the decimal routine and puts are leaves that touch no stack, so x19-x22
 * survive them. */
static const char *k_bounds_rt_hosted =
  "Lopo_trap_index:\n"
  "\tsub\tsp, sp, #1056\n"
  "\tstp\tx0, x1, [sp]\n"
  "\tstr\tx2, [sp, #16]\n"
  "\tadrp\tx2, Lopo_bfmt_index@PAGE\n"
  "\tadd\tx2, x2, Lopo_bfmt_index@PAGEOFF\n"
  "\tb\tLopo_trap_fmt\n"
  "Lopo_trap_slice:\n"
  "\tsub\tsp, sp, #1056\n"
  "\tstp\tx0, x1, [sp]\n"
  "\tstp\tx2, x3, [sp, #16]\n"
  "\tadrp\tx2, Lopo_bfmt_slice@PAGE\n"
  "\tadd\tx2, x2, Lopo_bfmt_slice@PAGEOFF\n"
  "Lopo_trap_fmt:\n"                 /* snprintf(sp + 32, 1024, fmt, ...) */
  "\tadd\tx0, sp, #32\n"
  "\tmov\tx1, #1024\n"
  "\tbl\t_snprintf\n"
  "\tsxtw\tx0, w0\n"
  "\tmov\tx2, #1023\n"
  "\tcmp\tx0, x2\n"
  "\tcsel\tx2, x0, x2, lt\n"       /* what fit in the buffer */
  "\tmov\tx0, #2\n"
  "\tadd\tx1, sp, #32\n"
  "\tbl\t_write\n"
  "\tbl\t_abort\n";
static const char *k_bounds_rt_bare =
  "Lopo_trap_index:\n"
  "\tmov\tx19, x0\n"
  "\tmov\tx20, x1\n"
  "\tmov\tx21, x2\n"
  "\tadrp\tx0, Lopo_bmsg_index@PAGE\n"
  "\tadd\tx0, x0, Lopo_bmsg_index@PAGEOFF\n"
  "\tbl\t_opo_uart_puts\n"
  "\tmov\tx0, x19\n"
  "\tbl\tLopo_uart_puti\n"
  "\tb\tLopo_trap_len\n"
  "Lopo_trap_slice:\n"
  "\tmov\tx19, x0\n"
  "\tmov\tx22, x1\n"
  "\tmov\tx20, x2\n"
  "\tmov\tx21, x3\n"
  "\tadrp\tx0, Lopo_bmsg_slice@PAGE\n"
  "\tadd\tx0, x0, Lopo_bmsg_slice@PAGEOFF\n"
  "\tbl\t_opo_uart_puts\n"
  "\tmov\tx0, x19\n"
  "\tbl\tLopo_uart_puti\n"
  "\tadrp\tx0, Lopo_bmsg_dots@PAGE\n"
  "\tadd\tx0, x0, Lopo_bmsg_dots@PAGEOFF\n"
  "\tbl\t_opo_uart_puts\n"
  "\tmov\tx0, x22\n"
  "\tbl\tLopo_uart_puti\n"
  "\tadrp\tx0, Lopo_bmsg_close@PAGE\n"
  "\tadd\tx0, x0, Lopo_bmsg_close@PAGEOFF\n"
  "\tbl\t_opo_uart_puts\n"
  "Lopo_trap_len:\n"                 /* " out of bounds for length <x20> at <x21>\n" */
  "\tadrp\tx0, Lopo_bmsg_len@PAGE\n"
  "\tadd\tx0, x0, Lopo_bmsg_len@PAGEOFF\n"
  "\tbl\t_opo_uart_puts\n"
  "\tmov\tx0, x20\n"
  "\tbl\tLopo_uart_puti\n"
  "\tadrp\tx0, Lopo_bmsg_at@PAGE\n"
  "\tadd\tx0, x0, Lopo_bmsg_at@PAGEOFF\n"
  "\tbl\t_opo_uart_puts\n"
  "\tmov\tx0, x21\n"
  "\tbl\t_opo_uart_puts\n"
  "\tadrp\tx0, Lopo_bmsg_nl@PAGE\n"
  "\tadd\tx0, x0, Lopo_bmsg_nl@PAGEOFF\n"
  "\tbl\t_opo_uart_puts\n"
  "\tb\tLopo_halt\n";

/* Hosted: a float renders as %g means (F48). macOS printf keeps the zeros when
 * rounding to six digits is an exact tie (1000005.0 printed 1.00000e+06, not
 * 1e+06), so _opo_g lets snprintf produce the correctly rounded digits and
 * then drops the trailing zeros of the fraction, and a bare point, in place —
 * the C backend's opo_g. _opo_g: x0 = a 32-byte buffer, d0 = the value; returns
 * the buffer. _opo_printg prints d0 so, with a newline when x0 is not 0. */
static const char *k_hosted_g_rt =
  "\t.p2align 2\n\t.globl\t_opo_g\n_opo_g:\n"
  "\tstp\tx29, x30, [sp, #-32]!\n"
  "\tmov\tx29, sp\n"
  "\tstr\tx19, [sp, #16]\n"
  "\tmov\tx19, x0\n"
  "\tsub\tsp, sp, #16\n"
  "\tstr\td0, [sp]\n"                 /* the variadic double */
  "\tmov\tx1, #32\n"
  "\tadrp\tx2, Lfmt4@PAGE\n"          /* "%g" */
  "\tadd\tx2, x2, Lfmt4@PAGEOFF\n"
  "\tbl\t_snprintf\n"
  "\tadd\tsp, sp, #16\n"
  "\tmov\tx0, x19\n"
  "\tldr\tx19, [sp, #16]\n"
  "\tldp\tx29, x30, [sp], #32\n"
  "\tmov\tx1, x0\n"                   /* find the mantissa's end: 'e' or NUL */
  "\tmov\tx3, #0\n"                   /* ...and whether it has a point */
  "Lopo_gh_scan:\n"
  "\tldrb\tw2, [x1]\n"
  "\tcbz\tw2, Lopo_gh_end\n"
  "\tcmp\tx2, #101\n"                 /* 'e' */
  "\tb.eq\tLopo_gh_end\n"
  "\tcmp\tx2, #46\n"                  /* '.' */
  "\tb.ne\tLopo_gh_next\n"
  "\tmov\tx3, #1\n"
  "Lopo_gh_next:\n"
  "\tadd\tx1, x1, #1\n"
  "\tb\tLopo_gh_scan\n"
  "Lopo_gh_end:\n"
  "\tcbz\tx3, Lopo_gh_done\n"
  "\tmov\tx4, x1\n"                   /* back over the zeros */
  "Lopo_gh_zero:\n"
  "\tsub\tx5, x4, #1\n"
  "\tldrb\tw2, [x5]\n"
  "\tcmp\tx2, #48\n"                  /* '0' */
  "\tb.ne\tLopo_gh_point\n"
  "\tmov\tx4, x5\n"
  "\tb\tLopo_gh_zero\n"
  "Lopo_gh_point:\n"
  "\tcmp\tx2, #46\n"                  /* and a point left bare */
  "\tb.ne\tLopo_gh_move\n"
  "\tmov\tx4, x5\n"
  "Lopo_gh_move:\n"                     /* the exponent (or NUL) moves down */
  "\tldrb\tw2, [x1], #1\n"
  "\tstrb\tw2, [x4], #1\n"
  "\tcbnz\tw2, Lopo_gh_move\n"
  "Lopo_gh_done:\n"
  "\tret\n"
  "\t.globl\t_opo_printg\n_opo_printg:\n"
  "\tstp\tx29, x30, [sp, #-64]!\n"
  "\tmov\tx29, sp\n"
  "\tstr\tx0, [sp, #16]\n"
  "\tadd\tx0, sp, #32\n"
  "\tbl\t_opo_g\n"
  "\tldr\tx1, [sp, #16]\n"
  "\tsub\tsp, sp, #16\n"
  "\tstr\tx0, [sp]\n"                 /* the variadic string */
  "\tadrp\tx0, Lfmt2@PAGE\n"          /* "%s" */
  "\tadd\tx0, x0, Lfmt2@PAGEOFF\n"
  "\tcbz\tx1, Lopo_printg_go\n"
  "\tadrp\tx0, Lfmt3@PAGE\n"          /* "%s\n" */
  "\tadd\tx0, x0, Lfmt3@PAGEOFF\n"
  "Lopo_printg_go:\n"
  "\tbl\t_printf\n"
  "\tadd\tsp, sp, #16\n"
  "\tldp\tx29, x30, [sp], #64\n"
  "\tret\n";

/* d0 as C's %g: six significant digits, trailing zeros dropped, %e style when
 * the decimal exponent X is below -4 or 6 or more. The value is scaled to
 * 1e5 <= y < 1e6 and rounded to an integer, half to even as printf does. For
 * X from -17 to 27 the scale is one exact power of ten, so y is x * 10^k
 * correctly rounded; when y ends in exactly .5 the exact product (Dekker's
 * two-product, since neither encoder has an FMA) says which way the true value
 * lies, so the digits are exact. Past that range the scale takes several
 * inexact steps by 1e22, so y can be off in its last few bits: a value whose
 * y lies within 2^-20 of n + 1/2 (a 7-digit decimal ending in 5, such as
 * 9.999995e299, written as a literal) printed its sixth digit one off. There
 * Lopo_gx decides exactly instead: with x = m * 2^q, it compares
 * m * 10^s * 2^(q+1) with (2n + 1), putting each power on whichever side
 * keeps both integers, in 40-limb (32 bits each) numbers in Lopo_g_bn. A NaN
 * prints `nan` with no sign, as the C backend's printf does here. */
static const char *k_bare_float_rt =
  "Lopo_uart_putg:\n"
  "\tmov\tx15, x30\n"
  "\tmovz\tx1, #0x0900, lsl #16\n"
  "\tfmov\tx2, d0\n"
  "\tmov\tx4, #52\n"
  "\tlsr\tx3, x2, x4\n"
  "\tand\tx3, x3, #2047\n"           /* the biased exponent */
  "\tmov\tx4, #63\n"
  "\tlsr\tx14, x2, x4\n"             /* the sign */
  "\tcmp\tx3, #2047\n"
  "\tb.ne\tLopo_g_finite\n"
  "\tmov\tx4, #12\n"
  "\tlsl\tx4, x2, x4\n"
  "\tcbz\tx4, Lopo_g_inf\n"
  "\tmov\tx4, #110\n\tstrb\tw4, [x1]\n"
  "\tmov\tx4, #97\n\tstrb\tw4, [x1]\n"
  "\tmov\tx4, #110\n\tstrb\tw4, [x1]\n"
  "\tb\tLopo_g_done\n"
  "Lopo_g_inf:\n"
  "\tcbz\tx14, Lopo_g_inf_pos\n"
  "\tmov\tx4, #45\n\tstrb\tw4, [x1]\n"
  "Lopo_g_inf_pos:\n"
  "\tmov\tx4, #105\n\tstrb\tw4, [x1]\n"
  "\tmov\tx4, #110\n\tstrb\tw4, [x1]\n"
  "\tmov\tx4, #102\n\tstrb\tw4, [x1]\n"
  "\tb\tLopo_g_done\n"
  "Lopo_g_finite:\n"
  "\tcbz\tx14, Lopo_g_pos\n"
  "\tmov\tx4, #45\n\tstrb\tw4, [x1]\n"
  "\tfneg\td0, d0\n"
  "Lopo_g_pos:\n"
  "\tmov\tx4, #1\n"
  "\tlsl\tx4, x2, x4\n"
  "\tcbnz\tx4, Lopo_g_nonzero\n"
  "\tmov\tx4, #48\n\tstrb\tw4, [x1]\n"
  "\tb\tLopo_g_done\n"
  "Lopo_g_nonzero:\n"
  "\tsub\tx3, x3, #1023\n"           /* the binary exponent (a subnormal reads -1023) */
  "\tmovz\tx4, #0x3441\n"
  "\tmovk\tx4, #1, lsl #16\n"        /* 78913 / 2^18 is about log10(2) */
  "\tmul\tx5, x3, x4\n"
  "\tmov\tx4, #18\n"
  "\tasr\tx5, x5, x4\n"              /* x5: a guess at the decimal exponent X */
  "\tmov\tx12, #0\n"                 /* 1 once the guess has moved up */
  "\tmovz\tx4, #0x40f8, lsl #48\n\tmovk\tx4, #0x6a00, lsl #32\n\tfmov\td4, x4\n" /* 1e5 */
  "\tmovz\tx4, #0x412e, lsl #48\n\tmovk\tx4, #0x8480, lsl #32\n\tfmov\td5, x4\n" /* 1e6 */
  "\tmovz\tx4, #0x4024, lsl #48\n\tfmov\td6, x4\n"                               /* 10 */
  "\tmovz\tx4, #0x4480, lsl #48\n\tmovk\tx4, #0xf0cf, lsl #32\n"
  "\tmovk\tx4, #0x064d, lsl #16\n\tmovk\tx4, #0xd592\n\tfmov\td7, x4\n"          /* 1e22 */
  "Lopo_g_scale:\n"                  /* y = x * 10^k, k = 5 - X */
  "\tmov\tx6, #5\n"
  "\tsub\tx6, x6, x5\n"
  "\tfmov\td2, d0\n"
  "\tmov\tx13, #0\n"                 /* 0: y = d2 * d1, 1: y = d2 / d1 */
  "\tcmp\tx6, #0\n"
  "\tb.ge\tLopo_g_big\n"
  "\tneg\tx6, x6\n"
  "\tmov\tx13, #1\n"
  "Lopo_g_big:\n"                    /* a power past 1e22 is inexact: step by 1e22 */
  "\tcmp\tx6, #22\n"
  "\tb.le\tLopo_g_pow\n"
  "\tsub\tx6, x6, #22\n"
  "\tcbnz\tx13, Lopo_g_big_div\n"
  "\tfmul\td2, d2, d7\n"
  "\tb\tLopo_g_big\n"
  "Lopo_g_big_div:\n"
  "\tfdiv\td2, d2, d7\n"
  "\tb\tLopo_g_big\n"
  "Lopo_g_pow:\n"
  "\tmovz\tx4, #0x3ff0, lsl #48\n"
  "\tfmov\td1, x4\n"                 /* d1 = 10^x6, exact */
  "Lopo_g_pow_loop:\n"
  "\tcbz\tx6, Lopo_g_pow_done\n"
  "\tfmul\td1, d1, d6\n"
  "\tsub\tx6, x6, #1\n"
  "\tb\tLopo_g_pow_loop\n"
  "Lopo_g_pow_done:\n"
  "\tcbnz\tx13, Lopo_g_div\n"
  "\tfmul\td3, d2, d1\n"
  "\tb\tLopo_g_scaled\n"
  "Lopo_g_div:\n"
  "\tfdiv\td3, d2, d1\n"
  "Lopo_g_scaled:\n"                 /* want 1e5 <= y < 1e6; once up, never back down */
  "\tfcmp\td3, d5\n"
  "\tb.ge\tLopo_g_up\n"
  "\tcbnz\tx12, Lopo_g_round\n"
  "\tfcmp\td3, d4\n"
  "\tb.ge\tLopo_g_round\n"
  "\tsub\tx5, x5, #1\n"
  "\tb\tLopo_g_scale\n"
  "Lopo_g_up:\n"
  "\tadd\tx5, x5, #1\n"
  "\tmov\tx12, #1\n"
  "\tb\tLopo_g_scale\n"
  "Lopo_g_round:\n"
  "\tfcvtzs\tx7, d3\n"               /* x7 = floor(y) */
  "\tscvtf\td4, x7\n"
  "\tfsub\td4, d3, d4\n"             /* y's fraction, exactly */
  "\tmovz\tx4, #0x3fe0, lsl #48\n"
  "\tfmov\td5, x4\n"                 /* 0.5 */
  "\tmov\tx4, #5\n"
  "\tsub\tx4, x4, x5\n"              /* s = 5 - X: did the scale take steps? */
  "\tcmp\tx4, #22\n"
  "\tb.gt\tLopo_gx_near\n"
  "\tadd\tx4, x4, #22\n"
  "\tcmp\tx4, #0\n"
  "\tb.ge\tLopo_g_half\n"
  "Lopo_gx_near:\n"                  /* ...then within 2^-20 of .5 is decided exactly */
  "\tfsub\td6, d4, d5\n"
  "\tmovz\tx4, #0x3eb0, lsl #48\n"
  "\tfmov\td16, x4\n"                /* 2^-20 */
  "\tfneg\td17, d16\n"
  "\tfcmp\td6, d16\n"
  "\tb.ge\tLopo_g_half\n"
  "\tfcmp\td6, d17\n"
  "\tb.gt\tLopo_gx\n"
  "Lopo_g_half:\n"
  "\tfcmp\td4, d5\n"
  "\tb.lt\tLopo_g_rounded\n"
  "\tb.gt\tLopo_g_roundup\n"
  /* y ends in .5 exactly: a * b = p + err, exactly (Dekker) */
  "\tfmov\td16, d2\n"                /* a = x when y = x * b */
  "\tcbz\tx13, Lopo_g_tp\n"
  "\tfmov\td16, d3\n"                /* a = y when y = x / b */
  "Lopo_g_tp:\n"
  "\tmovz\tx4, #0x41a0, lsl #48\n"
  "\tmovk\tx4, #0x0200, lsl #16\n"
  "\tfmov\td21, x4\n"                /* 2^27 + 1 splits a double in two halves */
  "\tfmul\td22, d21, d16\n"
  "\tfsub\td17, d22, d16\n"
  "\tfsub\td17, d22, d17\n"          /* a's high half */
  "\tfsub\td18, d16, d17\n"          /* a's low half */
  "\tfmul\td22, d21, d1\n"
  "\tfsub\td19, d22, d1\n"
  "\tfsub\td19, d22, d19\n"          /* b's high half */
  "\tfsub\td20, d1, d19\n"           /* b's low half */
  "\tfmul\td22, d16, d1\n"           /* p */
  "\tfmul\td23, d17, d19\n"
  "\tfsub\td23, d23, d22\n"
  "\tfmul\td21, d17, d20\n"
  "\tfadd\td23, d23, d21\n"
  "\tfmul\td21, d18, d19\n"
  "\tfadd\td23, d23, d21\n"
  "\tfmul\td21, d18, d20\n"
  "\tfadd\td23, d23, d21\n"          /* err */
  "\tcbnz\tx13, Lopo_g_tp_div\n"
  "\tfmov\td22, d23\n"               /* x * b = y + err: compare err with 0 */
  "\tmov\tx4, #0\n"
  "\tfmov\td23, x4\n"
  "\tb\tLopo_g_tp_cmp\n"
  "Lopo_g_tp_div:\n"
  "\tfsub\td22, d2, d22\n"           /* x - b*y = (x - p) - err; x - p is exact */
  "Lopo_g_tp_cmp:\n"
  "\tfcmp\td22, d23\n"
  "\tb.gt\tLopo_g_roundup\n"
  "\tb.lt\tLopo_g_rounded\n"
  "\tand\tx4, x7, #1\n"              /* a true tie goes to the even digit */
  "\tcbz\tx4, Lopo_g_rounded\n"
  "Lopo_g_roundup:\n"
  "\tadd\tx7, x7, #1\n"
  "Lopo_g_rounded:\n"
  "\tmovz\tx4, #0x4240\n"
  "\tmovk\tx4, #0xf, lsl #16\n"      /* 999999.5 and up round to 1000000 */
  "\tcmp\tx7, x4\n"
  "\tb.ne\tLopo_g_digits\n"
  "\tmovz\tx7, #0x86a0\n"
  "\tmovk\tx7, #1, lsl #16\n"
  "\tadd\tx5, x5, #1\n"
  "Lopo_g_digits:\n"                 /* x7: six digits; x8: how many before the zeros */
  "\tmov\tx11, #10\n"
  "\tmov\tx8, #6\n"
  "\tmov\tx9, x7\n"
  "Lopo_g_tz:\n"
  "\tsdiv\tx10, x9, x11\n"
  "\tmsub\tx4, x10, x11, x9\n"
  "\tcbnz\tx4, Lopo_g_tz_done\n"
  "\tmov\tx9, x10\n"
  "\tsub\tx8, x8, #1\n"
  "\tb\tLopo_g_tz\n"
  "Lopo_g_tz_done:\n"
  "\tmovz\tx9, #0x86a0\n"
  "\tmovk\tx9, #1, lsl #16\n"        /* x9: the place value of x7's next digit */
  "\tadd\tx4, x5, #4\n"
  "\tcmp\tx4, #0\n"
  "\tb.lt\tLopo_g_exp\n"             /* X < -4 */
  "\tcmp\tx5, #6\n"
  "\tb.ge\tLopo_g_exp\n"             /* X >= 6 */
  "\tcmp\tx5, #0\n"
  "\tb.lt\tLopo_g_small\n"
  "\tadd\tx6, x5, #1\n"              /* digits before the point */
  "\tmov\tx3, #0\n"
  "Lopo_g_int:\n"
  "\tbl\tLopo_g_digit\n"
  "\tadd\tx3, x3, #1\n"
  "\tcmp\tx3, x6\n"
  "\tb.lt\tLopo_g_int\n"
  "\tcmp\tx8, x6\n"
  "\tb.le\tLopo_g_done\n"
  "\tmov\tx4, #46\n\tstrb\tw4, [x1]\n"
  "Lopo_g_frac:\n"
  "\tbl\tLopo_g_digit\n"
  "\tadd\tx3, x3, #1\n"
  "\tcmp\tx3, x8\n"
  "\tb.lt\tLopo_g_frac\n"
  "\tb\tLopo_g_done\n"
  "Lopo_g_small:\n"                  /* -4 <= X < 0: 0.000ddd */
  "\tmov\tx4, #48\n\tstrb\tw4, [x1]\n"
  "\tmov\tx4, #46\n\tstrb\tw4, [x1]\n"
  "\tneg\tx6, x5\n"
  "\tsub\tx6, x6, #1\n"
  "Lopo_g_small_zero:\n"
  "\tcbz\tx6, Lopo_g_small_digits\n"
  "\tmov\tx4, #48\n\tstrb\tw4, [x1]\n"
  "\tsub\tx6, x6, #1\n"
  "\tb\tLopo_g_small_zero\n"
  "Lopo_g_small_digits:\n"
  "\tmov\tx3, #0\n"
  "Lopo_g_small_loop:\n"
  "\tbl\tLopo_g_digit\n"
  "\tadd\tx3, x3, #1\n"
  "\tcmp\tx3, x8\n"
  "\tb.lt\tLopo_g_small_loop\n"
  "\tb\tLopo_g_done\n"
  "Lopo_g_exp:\n"                    /* d.ddddde+XX */
  "\tbl\tLopo_g_digit\n"
  "\tcmp\tx8, #1\n"
  "\tb.le\tLopo_g_exp_e\n"
  "\tmov\tx4, #46\n\tstrb\tw4, [x1]\n"
  "\tmov\tx3, #1\n"
  "Lopo_g_exp_frac:\n"
  "\tbl\tLopo_g_digit\n"
  "\tadd\tx3, x3, #1\n"
  "\tcmp\tx3, x8\n"
  "\tb.lt\tLopo_g_exp_frac\n"
  "Lopo_g_exp_e:\n"
  "\tmov\tx4, #101\n\tstrb\tw4, [x1]\n"
  "\tmov\tx4, #43\n"                 /* '+' */
  "\tcmp\tx5, #0\n"
  "\tb.ge\tLopo_g_exp_sign\n"
  "\tmov\tx4, #45\n"                 /* '-' */
  "\tneg\tx5, x5\n"
  "Lopo_g_exp_sign:\n"
  "\tstrb\tw4, [x1]\n"
  "\tmov\tx7, x5\n"
  "\tmov\tx9, #10\n"                 /* at least two exponent digits */
  "\tcmp\tx5, #100\n"
  "\tb.lt\tLopo_g_exp_digits\n"
  "\tmov\tx9, #100\n"
  "\tbl\tLopo_g_digit\n"
  "Lopo_g_exp_digits:\n"
  "\tbl\tLopo_g_digit\n"
  "\tbl\tLopo_g_digit\n"
  "Lopo_g_done:\n"
  "\tmov\tx30, x15\n"
  "\tret\n"
  "Lopo_g_digit:\n"                  /* print x7's digit at place x9, then x9 /= 10 */
  "\tsdiv\tx10, x7, x9\n"
  "\tmsub\tx7, x10, x9, x7\n"
  "\tsdiv\tx9, x9, x11\n"
  "\tadd\tx10, x10, #48\n"
  "\tstrb\tw10, [x1]\n"
  "\tret\n"
  "Lopo_gx:\n"                       /* round y exactly: x*10^s against n + 1/2 */
  "\tadrp\tx8, Lopo_g_bn@PAGE\n"
  "\tadd\tx8, x8, Lopo_g_bn@PAGEOFF\n" /* A: 40 limbs at x8, B: 40 more after it */
  "\tmov\tx4, #0\n"
  "\tmov\tx0, #0\n"
  "Lopo_gx_clear:\n"
  "\tadd\tx13, x8, x4, lsl #3\n"
  "\tstr\tx0, [x13]\n"
  "\tadd\tx4, x4, #1\n"
  "\tcmp\tx4, #80\n"
  "\tb.lt\tLopo_gx_clear\n"
  "\tmov\tx4, #52\n"
  "\tlsr\tx3, x2, x4\n"
  "\tand\tx3, x3, #2047\n"           /* the biased exponent */
  "\tmov\tx4, #12\n"
  "\tlsl\tx0, x2, x4\n"
  "\tlsr\tx0, x0, x4\n"              /* the 52 fraction bits */
  "\tcbz\tx3, Lopo_gx_sub\n"
  "\tmov\tx4, #1\n"
  "\tmov\tx6, #52\n"
  "\tlsl\tx4, x4, x6\n"
  "\torr\tx0, x0, x4\n"              /* m, with its implicit bit */
  "\tsub\tx12, x3, #1074\n"          /* t = q + 1, q = e - 1075 */
  "\tb\tLopo_gx_m\n"
  "Lopo_gx_sub:\n"
  "\tmov\tx12, #0\n"
  "\tsub\tx12, x12, #1073\n"         /* a subnormal: q = -1074 */
  "Lopo_gx_m:\n"
  "\tmov\tx4, #32\n"
  "\tlsr\tx6, x0, x4\n"
  "\tstr\tx6, [x8, #8]\n"
  "\tlsl\tx0, x0, x4\n"
  "\tlsr\tx0, x0, x4\n"
  "\tstr\tx0, [x8]\n"                /* A = m */
  "\tadd\tx0, x7, x7\n"
  "\tadd\tx0, x0, #1\n"
  "\tstr\tx0, [x8, #320]\n"          /* B = 2n + 1 */
  "\tmov\tx6, #5\n"
  "\tsub\tx6, x6, x5\n"              /* A *= 10^s, or B *= 10^-s */
  "\tmov\tx9, x8\n"
  "\tcmp\tx6, #0\n"
  "\tb.ge\tLopo_gx_p10\n"
  "\tneg\tx6, x6\n"
  "\tadd\tx9, x8, #320\n"
  "Lopo_gx_p10:\n"                   /* by 10^9 at a time, then by 10 */
  "\tmov\tx0, x6\n"
  "\tmov\tx4, #9\n"
  "\tsdiv\tx6, x0, x4\n"
  "\tmsub\tx2, x6, x4, x0\n"
  "\tmovz\tx10, #0xca00\n"
  "\tmovk\tx10, #0x3b9a, lsl #16\n"
  "\tbl\tLopo_gx_muln\n"
  "\tmov\tx6, x2\n"
  "\tmov\tx10, #10\n"
  "\tbl\tLopo_gx_muln\n"
  "\tmov\tx6, x12\n"                 /* A *= 2^t, or B *= 2^-t */
  "\tmov\tx9, x8\n"
  "\tcmp\tx6, #0\n"
  "\tb.ge\tLopo_gx_p2\n"
  "\tneg\tx6, x6\n"
  "\tadd\tx9, x8, #320\n"
  "Lopo_gx_p2:\n"                    /* by 2^31 at a time, then by 2 */
  "\tmov\tx0, x6\n"
  "\tmov\tx4, #31\n"
  "\tsdiv\tx6, x0, x4\n"
  "\tmsub\tx2, x6, x4, x0\n"
  "\tmovz\tx10, #0x8000, lsl #16\n"
  "\tbl\tLopo_gx_muln\n"
  "\tmov\tx6, x2\n"
  "\tmov\tx10, #2\n"
  "\tbl\tLopo_gx_muln\n"
  "\tmov\tx4, #39\n"                 /* compare, from the top limb down */
  "Lopo_gx_cmp:\n"
  "\tadd\tx13, x8, x4, lsl #3\n"
  "\tldr\tx0, [x13]\n"
  "\tldr\tx6, [x13, #320]\n"
  "\tcmp\tx0, x6\n"
  "\tb.hi\tLopo_g_roundup\n"
  "\tb.lo\tLopo_g_rounded\n"
  "\tsub\tx4, x4, #1\n"
  "\tcmp\tx4, #0\n"
  "\tb.ge\tLopo_gx_cmp\n"
  "\tand\tx4, x7, #1\n"              /* exactly n + 1/2: to the even digit */
  "\tcbz\tx4, Lopo_g_rounded\n"
  "\tb\tLopo_g_roundup\n"
  "Lopo_gx_muln:\n"                  /* the number at x9 *= x10 (< 2^32), x6 times; keeps x2 */
  "\tcbz\tx6, Lopo_gx_muln_ret\n"
  "\tmov\tx11, #0\n"                 /* carry */
  "\tmov\tx4, #0\n"
  "\tmov\tx3, #32\n"
  "Lopo_gx_limb:\n"
  "\tadd\tx13, x9, x4, lsl #3\n"
  "\tldr\tx0, [x13]\n"
  "\tmul\tx0, x0, x10\n"
  "\tadd\tx0, x0, x11\n"
  "\tlsr\tx11, x0, x3\n"
  "\tlsl\tx0, x0, x3\n"
  "\tlsr\tx0, x0, x3\n"
  "\tstr\tx0, [x13]\n"
  "\tadd\tx4, x4, #1\n"
  "\tcmp\tx4, #40\n"
  "\tb.lt\tLopo_gx_limb\n"
  "\tsub\tx6, x6, #1\n"
  "\tb\tLopo_gx_muln\n"
  "Lopo_gx_muln_ret:\n"
  "\tret\n";

/* The string library and the collection runtime (hosted), the C backend's
 * opo_str_* / opo_list_* / opo_map_* / opo_fs_read routines instruction for
 * instruction in meaning: byte-oriented, ASCII-only case mapping, whitespace
 * is ' ', '\t', '\n', '\r', and every string they make is a fresh heap string
 * (_opo_str_alloc: count 1, its length in the header). Each takes its
 * arguments in x0.. and returns in x0 (x0/x1 for an optional {has, val}, a
 * slice {ptr, len} or a throwing result {err, val}; d0 for toFloat's value).
 * libc: strlen, strstr, memcpy, malloc, realloc, free, strtoll, strtod,
 * dprintf, abort, and fopen/fseek/ftell/fread/fclose for readAll. */
static const char *k_coll_rt =
  /* x0 = s, x1 = n → a fresh string holding s's first n bytes */
  "\t.p2align 2\n\t.globl\t_opo_str_dup_n\n_opo_str_dup_n:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n"
  "\tstp\tx0, x1, [sp, #16]\n\tmov\tx0, x1\n\tbl\t_opo_str_alloc\n\tstr\tx0, [sp, #32]\n"
  "\tldp\tx1, x2, [sp, #16]\n\tbl\t_memcpy\n"
  "\tldr\tx0, [sp, #32]\n\tldr\tx2, [sp, #24]\n\tadd\tx9, x0, x2\n\tstrb\twzr, [x9]\n"
  "\tldp\tx29, x30, [sp], #48\n\tret\n"
  /* trim / trimStart / trimEnd */
  "\t.p2align 2\n\t.globl\t_opo_str_trim\n_opo_str_trim:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstr\tx21, [sp, #32]\n"
  "\tmov\tx19, x0\n\tbl\t_opo_str_blen\n\tadd\tx21, x19, x0\n"   /* end */
  "Lopo_tr_lead:\n\tcmp\tx19, x21\n\tb.hs\tLopo_tr_len\n"
  "\tldrb\tw9, [x19]\n\tbl\t_opo_is_ws\n\tcbz\tx10, Lopo_tr_len\n"
  "\tadd\tx19, x19, #1\n\tb\tLopo_tr_lead\n"
  "Lopo_tr_len:\n\tsub\tx20, x21, x19\n"
  "Lopo_tr_tail:\n\tcbz\tx20, Lopo_tr_done\n\tsub\tx9, x20, #1\n\tadd\tx9, x19, x9\n"
  "\tldrb\tw9, [x9]\n\tbl\t_opo_is_ws\n\tcbz\tx10, Lopo_tr_done\n"
  "\tsub\tx20, x20, #1\n\tb\tLopo_tr_tail\n"
  "Lopo_tr_done:\n\tmov\tx0, x19\n\tmov\tx1, x20\n\tbl\t_opo_str_dup_n\n"
  "\tldr\tx21, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n\tldp\tx29, x30, [sp], #48\n\tret\n"
  "\t.p2align 2\n\t.globl\t_opo_str_trim_start\n_opo_str_trim_start:\n"
  "\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tmov\tx19, x0\n\tbl\t_opo_str_blen\n\tadd\tx20, x19, x0\n"   /* end */
  "Lopo_ts_lead:\n\tcmp\tx19, x20\n\tb.hs\tLopo_ts_done\n"
  "\tldrb\tw9, [x19]\n\tbl\t_opo_is_ws\n\tcbz\tx10, Lopo_ts_done\n"
  "\tadd\tx19, x19, #1\n\tb\tLopo_ts_lead\n"
  "Lopo_ts_done:\n\tsub\tx1, x20, x19\n\tmov\tx0, x19\n"
  "\tbl\t_opo_str_dup_n\n"
  "\tldp\tx19, x20, [sp, #16]\n\tldp\tx29, x30, [sp], #32\n\tret\n"
  "\t.p2align 2\n\t.globl\t_opo_str_trim_end\n_opo_str_trim_end:\n"
  "\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tmov\tx19, x0\n\tbl\t_opo_str_blen\n\tmov\tx20, x0\n"
  "Lopo_te_tail:\n\tcbz\tx20, Lopo_te_done\n\tsub\tx9, x20, #1\n\tadd\tx9, x19, x9\n"
  "\tldrb\tw9, [x9]\n\tbl\t_opo_is_ws\n\tcbz\tx10, Lopo_te_done\n"
  "\tsub\tx20, x20, #1\n\tb\tLopo_te_tail\n"
  "Lopo_te_done:\n\tmov\tx0, x19\n\tmov\tx1, x20\n\tbl\t_opo_str_dup_n\n"
  "\tldp\tx19, x20, [sp, #16]\n\tldp\tx29, x30, [sp], #32\n\tret\n"
  /* w9 = a byte → x10 = 1 if it is ' ', '\t', '\n' or '\r' (a leaf: x9-x10 only) */
  "\t.globl\t_opo_is_ws\n_opo_is_ws:\n\tmov\tx10, #1\n"
  "\tcmp\tw9, #32\n\tb.eq\tLopo_is_ws_out\n\tcmp\tw9, #9\n\tb.eq\tLopo_is_ws_out\n"
  "\tcmp\tw9, #10\n\tb.eq\tLopo_is_ws_out\n\tcmp\tw9, #13\n\tb.eq\tLopo_is_ws_out\n"
  "\tmov\tx10, #0\n"
  "Lopo_is_ws_out:\n\tret\n"
  /* startsWith: s is at least as long as p, and its first len(p) bytes are p's */
  "\t.p2align 2\n\t.globl\t_opo_str_starts\n_opo_str_starts:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstr\tx21, [sp, #32]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tmov\tx0, x20\n\tbl\t_opo_str_blen\n\tmov\tx21, x0\n"
  "\tmov\tx0, x19\n\tbl\t_opo_str_blen\n\tcmp\tx21, x0\n\tb.hi\tLopo_ss_no\n"
  "\tmov\tx0, x19\n\tmov\tx1, x20\n\tmov\tx2, x21\n\tbl\t_memcmp\n\tcbnz\tw0, Lopo_ss_no\n"
  "\tmov\tx0, #1\n\tb\tLopo_ss_out\n"
  "Lopo_ss_no:\n\tmov\tx0, #0\n"
  "Lopo_ss_out:\n\tldr\tx21, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
  "\tldp\tx29, x30, [sp], #48\n\tret\n"
  /* endsWith: the last strlen(p) bytes of s are p's */
  "\t.p2align 2\n\t.globl\t_opo_str_ends\n_opo_str_ends:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstp\tx21, x22, [sp, #32]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tbl\t_opo_str_blen\n\tmov\tx21, x0\n"
  "\tmov\tx0, x20\n\tbl\t_opo_str_blen\n\tmov\tx22, x0\n"
  "\tmov\tx0, #0\n\tcmp\tx22, x21\n\tb.hi\tLopo_se_out\n"
  "\tsub\tx9, x21, x22\n\tadd\tx1, x19, x9\n\tmov\tx2, x20\n\tmov\tx3, x22\n"
  "Lopo_se_loop:\n\tmov\tx0, #1\n\tcbz\tx3, Lopo_se_out\n\tldrb\tw9, [x1], #1\n"
  "\tldrb\tw10, [x2], #1\n\tmov\tx0, #0\n\tcmp\tw9, w10\n\tb.ne\tLopo_se_out\n"
  "\tsub\tx3, x3, #1\n\tb\tLopo_se_loop\n"
  "Lopo_se_out:\n\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
  "\tldp\tx29, x30, [sp], #48\n\tret\n"
  /* contains: p occurs in s */
  "\t.p2align 2\n\t.globl\t_opo_str_contains\n_opo_str_contains:\n"
  "\tstp\tx29, x30, [sp, #-16]!\n\tmov\tx29, sp\n\tbl\t_opo_str_find\n"
  "\tcmp\tx0, #0\n\tcset\tx0, ne\n\tldp\tx29, x30, [sp], #16\n\tret\n"
  /* indexOf → {has, the byte offset of the first p in s} */
  "\t.p2align 2\n\t.globl\t_opo_str_index\n_opo_str_index:\n"
  "\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n\tstr\tx0, [sp, #16]\n\tbl\t_opo_str_find\n"
  "\tmov\tx1, #0\n\tcbz\tx0, Lopo_si_out\n\tldr\tx9, [sp, #16]\n\tsub\tx1, x0, x9\n"
  "\tmov\tx0, #1\n"
  "Lopo_si_out:\n\tldp\tx29, x30, [sp], #32\n\tret\n"
  /* lastIndexOf → {has, the offset of the last p in s}; "" is at strlen(s) */
  "\t.p2align 2\n\t.globl\t_opo_str_last_index\n_opo_str_last_index:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstp\tx21, x22, [sp, #32]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tbl\t_opo_str_blen\n\tmov\tx21, x0\n"
  "\tmov\tx0, x20\n\tbl\t_opo_str_blen\n\tmov\tx22, x0\n"
  "\tmov\tx0, #0\n\tmov\tx1, #0\n\tcmp\tx22, x21\n\tb.hi\tLopo_sl_out\n"
  "\tsub\tx4, x21, x22\n"                        /* i = n - m, down to 0 */
  "Lopo_sl_at:\n\tadd\tx1, x19, x4\n\tmov\tx2, x20\n\tmov\tx3, x22\n"
  "Lopo_sl_cmp:\n\tcbz\tx3, Lopo_sl_hit\n\tldrb\tw9, [x1], #1\n\tldrb\tw10, [x2], #1\n"
  "\tcmp\tw9, w10\n\tb.ne\tLopo_sl_next\n\tsub\tx3, x3, #1\n\tb\tLopo_sl_cmp\n"
  "Lopo_sl_next:\n\tmov\tx0, #0\n\tmov\tx1, #0\n\tcbz\tx4, Lopo_sl_out\n"
  "\tsub\tx4, x4, #1\n\tb\tLopo_sl_at\n"
  "Lopo_sl_hit:\n\tmov\tx0, #1\n\tmov\tx1, x4\n"
  "Lopo_sl_out:\n\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
  "\tldp\tx29, x30, [sp], #48\n\tret\n"
  /* replace(s, from, to): every non-overlapping `from`, left to right; an
   * empty `from` replaces nothing */
  "\t.p2align 2\n\t.globl\t_opo_str_replace\n_opo_str_replace:\n"
  "\tstp\tx29, x30, [sp, #-96]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstp\tx21, x22, [sp, #32]\n\tstp\tx23, x24, [sp, #48]\n\tstp\tx25, x26, [sp, #64]\n"
  "\tstp\tx27, x28, [sp, #80]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tmov\tx21, x2\n"
  "\tmov\tx0, x20\n\tbl\t_opo_str_blen\n\tmov\tx22, x0\n"      /* fl */
  "\tmov\tx0, x21\n\tbl\t_opo_str_blen\n\tmov\tx23, x0\n"      /* tl */
  "\tmov\tx0, x19\n\tbl\t_opo_str_blen\n\tmov\tx24, x0\n"      /* n */
  "\tadd\tx28, x19, x24\n"                                    /* end */
  "\tcbnz\tx22, Lopo_rp_count\n\tmov\tx0, x19\n\tmov\tx1, x24\n\tbl\t_opo_str_dup_n\n"
  "\tb\tLopo_rp_out\n"
  "Lopo_rp_count:\n\tmov\tx25, #0\n\tmov\tx26, x19\n"  /* cnt, p */
  "Lopo_rp_cl:\n\tmov\tx0, x26\n\tsub\tx1, x28, x26\n\tmov\tx2, x20\n\tmov\tx3, x22\n"
  "\tbl\t_opo_memfind\n\tcbz\tx0, Lopo_rp_alloc\n"
  "\tadd\tx25, x25, #1\n\tadd\tx26, x0, x22\n\tb\tLopo_rp_cl\n"
  "Lopo_rp_alloc:\n\tmul\tx9, x25, x22\n\tsub\tx0, x24, x9\n\tmul\tx9, x25, x23\n"
  "\tadd\tx0, x0, x9\n\tbl\t_opo_str_alloc\n\tmov\tx26, x0\n\tmov\tx27, x0\n" /* r, w */
  "\tmov\tx25, x19\n"                                     /* p */
  "Lopo_rp_wl:\n\tmov\tx0, x25\n\tsub\tx1, x28, x25\n\tmov\tx2, x20\n\tmov\tx3, x22\n"
  "\tbl\t_opo_memfind\n\tcbz\tx0, Lopo_rp_rest\n"
  "\tmov\tx24, x0\n\tsub\tx2, x0, x25\n\tmov\tx0, x27\n\tmov\tx1, x25\n\tbl\t_memcpy\n"
  "\tsub\tx9, x24, x25\n\tadd\tx27, x27, x9\n"
  "\tmov\tx0, x27\n\tmov\tx1, x21\n\tmov\tx2, x23\n\tbl\t_memcpy\n\tadd\tx27, x27, x23\n"
  "\tadd\tx25, x24, x22\n\tb\tLopo_rp_wl\n"
  "Lopo_rp_rest:\n\tsub\tx24, x28, x25\n"
  "\tmov\tx2, x24\n\tmov\tx0, x27\n\tmov\tx1, x25\n\tbl\t_memcpy\n"
  "\tadd\tx9, x27, x24\n\tstrb\twzr, [x9]\n\tmov\tx0, x26\n"
  "Lopo_rp_out:\n\tldp\tx27, x28, [sp, #80]\n\tldp\tx25, x26, [sp, #64]\n\tldp\tx23, x24, [sp, #48]\n"
  "\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n\tldp\tx29, x30, [sp], #96\n\tret\n"
  /* toUpper / toLower: a copy, ASCII letters mapped */
  "\t.p2align 2\n\t.globl\t_opo_str_upper\n_opo_str_upper:\n\tmov\tx3, #97\n\tb\tLopo_case\n"
  "\t.p2align 2\n\t.globl\t_opo_str_lower\n_opo_str_lower:\n\tmov\tx3, #65\n"
  "Lopo_case:\n\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstr\tx21, [sp, #32]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x3\n\tbl\t_opo_str_blen\n\tmov\tx21, x0\n"
  "\tmov\tx1, x0\n\tmov\tx0, x19\n"
  "\tbl\t_opo_str_dup_n\n\tmov\tx9, x0\n\tadd\tx21, x0, x21\n"   /* end */
  "Lopo_case_l:\n\tcmp\tx9, x21\n\tb.hs\tLopo_case_out\n"
  "\tldrb\tw10, [x9]\n\tsub\tw11, w10, w20\n"
  "\tcmp\tw11, #25\n\tb.hi\tLopo_case_n\n"
  "\tcmp\tx20, #97\n\tb.ne\tLopo_case_up\n\tsub\tw10, w10, #32\n\tb\tLopo_case_st\n"
  "Lopo_case_up:\n\tadd\tw10, w10, #32\n"
  "Lopo_case_st:\n\tstrb\tw10, [x9]\n"
  "Lopo_case_n:\n\tadd\tx9, x9, #1\n\tb\tLopo_case_l\n"
  "Lopo_case_out:\n\tldr\tx21, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
  "\tldp\tx29, x30, [sp], #48\n\tret\n"
  /* repeat(s, k, at): k copies; a negative k, or one whose total would not
   * fit, traps naming the .opo place `at` */
  "\t.p2align 2\n\t.globl\t_opo_str_repeat\n_opo_str_repeat:\n"
  "\tstp\tx29, x30, [sp, #-64]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstp\tx21, x22, [sp, #32]\n\tstr\tx23, [sp, #48]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tmov\tx21, x2\n\tbl\t_opo_str_blen\n\tmov\tx22, x0\n"
  "\tcmp\tx20, #0\n\tb.lt\tLopo_rep_trap\n\tcbz\tx22, Lopo_rep_ok\n"
  "\tmov\tx9, #0\n\tsub\tx9, x9, #2\n\tudiv\tx9, x9, x22\n"  /* (SIZE_MAX - 1) / n */
  "\tcmp\tx20, x9\n\tb.hi\tLopo_rep_trap\n"
  "Lopo_rep_ok:\n\tmul\tx23, x22, x20\n\tmov\tx0, x23\n\tbl\t_opo_str_alloc\n"
  "\tmov\tx20, x0\n\tmov\tx21, #0\n"                   /* r, i */
  "Lopo_rep_l:\n\tcmp\tx21, x23\n\tb.hs\tLopo_rep_end\n\tadd\tx0, x20, x21\n\tmov\tx1, x19\n"
  "\tmov\tx2, x22\n\tbl\t_memcpy\n\tadd\tx21, x21, x22\n\tb\tLopo_rep_l\n"
  "Lopo_rep_end:\n\tadd\tx9, x20, x23\n\tstrb\twzr, [x9]\n\tmov\tx0, x20\n"
  "\tldr\tx23, [sp, #48]\n\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
  "\tldp\tx29, x30, [sp], #64\n\tret\n"
  "Lopo_rep_trap:\n\tsub\tsp, sp, #16\n\tstp\tx20, x21, [sp]\n\tmov\tx0, #2\n"
  "\tadrp\tx1, Lopo_rep_fmt@PAGE\n\tadd\tx1, x1, Lopo_rep_fmt@PAGEOFF\n\tbl\t_dprintf\n"
  "\tbl\t_abort\n"
  /* dropPrefix(s, p): s without p in front, if it starts with p */
  "\t.p2align 2\n\t.globl\t_opo_str_drop_prefix\n_opo_str_drop_prefix:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstr\tx21, [sp, #32]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tbl\t_opo_str_blen\n\tmov\tx21, x0\n"   /* sn */
  "\tmov\tx0, x19\n\tmov\tx1, x20\n\tbl\t_opo_str_starts\n\tcbz\tx0, Lopo_dp_copy\n"
  "\tmov\tx0, x20\n\tbl\t_opo_str_blen\n\tadd\tx19, x19, x0\n\tsub\tx21, x21, x0\n"
  "Lopo_dp_copy:\n\tmov\tx0, x19\n\tmov\tx1, x21\n"
  "\tbl\t_opo_str_dup_n\n"
  "\tldr\tx21, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n\tldp\tx29, x30, [sp], #48\n\tret\n"
  /* split(s, sep) → a slice {ptr, len} of fresh strings, every piece kept
   * (an empty sep gives no pieces); the backing and the pieces are not freed,
   * as in the C backend */
  "\t.p2align 2\n\t.globl\t_opo_str_split\n_opo_str_split:\n"
  "\tstp\tx29, x30, [sp, #-96]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstp\tx21, x22, [sp, #32]\n\tstp\tx23, x24, [sp, #48]\n\tstp\tx25, x26, [sp, #64]\n"
  "\tstr\tx27, [sp, #80]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tbl\t_opo_str_blen\n\tadd\tx27, x19, x0\n"   /* end */
  "\tmov\tx0, x20\n\tbl\t_opo_str_blen\n\tmov\tx21, x0\n"
  "\tmov\tx0, #0\n\tmov\tx1, #0\n\tcbz\tx21, Lopo_sp_out\n"
  "\tmov\tx22, #8\n\tmov\tx23, #0\n\tmov\tx0, #64\n\tbl\t_malloc\n\tmov\tx24, x0\n"
  "Lopo_sp_l:\n\tmov\tx0, x19\n\tsub\tx1, x27, x19\n\tmov\tx2, x20\n\tmov\tx3, x21\n"
  "\tbl\t_opo_memfind\n\tmov\tx25, x0\n"
  "\tcbz\tx25, Lopo_sp_last\n\tsub\tx26, x25, x19\n\tb\tLopo_sp_put\n"
  "Lopo_sp_last:\n\tsub\tx26, x27, x19\n"
  "Lopo_sp_put:\n\tcmp\tx23, x22\n\tb.ne\tLopo_sp_room\n\tadd\tx22, x22, x22\n"
  "\tmov\tx0, x24\n\tmov\tx9, #8\n\tmul\tx1, x22, x9\n\tbl\t_realloc\n\tmov\tx24, x0\n"
  "Lopo_sp_room:\n\tmov\tx0, x19\n\tmov\tx1, x26\n\tbl\t_opo_str_dup_n\n"
  "\tstr\tx0, [x24, x23, lsl #3]\n\tadd\tx23, x23, #1\n"
  "\tcbz\tx25, Lopo_sp_done\n\tadd\tx19, x25, x21\n\tb\tLopo_sp_l\n"
  "Lopo_sp_done:\n\tmov\tx0, x24\n\tmov\tx1, x23\n"
  "Lopo_sp_out:\n\tldr\tx27, [sp, #80]\n\tldp\tx25, x26, [sp, #64]\n\tldp\tx23, x24, [sp, #48]\n"
  "\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n\tldp\tx29, x30, [sp], #96\n\tret\n"
  /* splitLines(s) → a slice of the lines, a trailing \r dropped from each;
   * a final newline ends the last line rather than starting an empty one */
  "\t.p2align 2\n\t.globl\t_opo_str_split_lines\n_opo_str_split_lines:\n"
  "\tstp\tx29, x30, [sp, #-80]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstp\tx21, x22, [sp, #32]\n\tstp\tx23, x24, [sp, #48]\n\tstr\tx25, [sp, #64]\n"
  "\tmov\tx19, x0\n\tbl\t_opo_str_blen\n\tadd\tx25, x19, x0\n"   /* end */
  "\tmov\tx22, #8\n\tmov\tx23, #0\n\tmov\tx0, #64\n\tbl\t_malloc\n"
  "\tmov\tx24, x0\n"
  "Lopo_sn_l:\n\tcmp\tx19, x25\n\tb.hs\tLopo_sn_done\n\tmov\tx9, x19\n"
  "Lopo_sn_scan:\n\tcmp\tx9, x25\n\tb.hs\tLopo_sn_eos\n\tldrb\tw10, [x9]\n\tcmp\tw10, #10\n"
  "\tb.eq\tLopo_sn_nl\n\tadd\tx9, x9, #1\n\tb\tLopo_sn_scan\n"
  "Lopo_sn_eos:\n\tmov\tx20, #0\n\tb\tLopo_sn_seg\n"   /* no newline: nl = NULL */
  "Lopo_sn_nl:\n\tmov\tx20, x9\n"
  "Lopo_sn_seg:\n\tsub\tx21, x9, x19\n\tcbz\tx21, Lopo_sn_put\n\tsub\tx10, x9, #1\n"
  "\tldrb\tw10, [x10]\n\tcmp\tw10, #13\n\tb.ne\tLopo_sn_put\n\tsub\tx21, x21, #1\n"
  "Lopo_sn_put:\n\tcmp\tx23, x22\n\tb.ne\tLopo_sn_room\n\tadd\tx22, x22, x22\n"
  "\tmov\tx0, x24\n\tmov\tx9, #8\n\tmul\tx1, x22, x9\n\tbl\t_realloc\n\tmov\tx24, x0\n"
  "Lopo_sn_room:\n\tmov\tx0, x19\n\tmov\tx1, x21\n\tbl\t_opo_str_dup_n\n"
  "\tstr\tx0, [x24, x23, lsl #3]\n\tadd\tx23, x23, #1\n"
  "\tcbz\tx20, Lopo_sn_done\n\tadd\tx19, x20, #1\n\tb\tLopo_sn_l\n"
  "Lopo_sn_done:\n\tmov\tx0, x24\n\tmov\tx1, x23\n\tldr\tx25, [sp, #64]\n"
  "\tldp\tx23, x24, [sp, #48]\n\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
  "\tldp\tx29, x30, [sp], #80\n\tret\n"
  /* join(v, cnt, sep): the cnt strings at v with sep between them */
  "\t.p2align 2\n\t.globl\t_opo_str_join_n\n_opo_str_join_n:\n"
  "\tstp\tx29, x30, [sp, #-80]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstp\tx21, x22, [sp, #32]\n\tstp\tx23, x24, [sp, #48]\n\tstp\tx25, x26, [sp, #64]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tmov\tx21, x2\n\tmov\tx0, x21\n\tbl\t_opo_str_blen\n"
  "\tmov\tx22, x0\n\tmov\tx23, #0\n\tmov\tx24, #0\n"   /* sl, tot, i */
  "Lopo_jn_m:\n\tcmp\tx24, x20\n\tb.hs\tLopo_jn_a\n\tldr\tx0, [x19, x24, lsl #3]\n"
  "\tbl\t_opo_str_blen\n\tadd\tx23, x23, x0\n\tadd\tx24, x24, #1\n\tb\tLopo_jn_m\n"
  "Lopo_jn_a:\n\tcbz\tx20, Lopo_jn_al\n\tsub\tx9, x20, #1\n\tmul\tx9, x9, x22\n"
  "\tadd\tx23, x23, x9\n"
  "Lopo_jn_al:\n\tmov\tx0, x23\n\tbl\t_opo_str_alloc\n\tmov\tx25, x0\n\tmov\tx26, x0\n"
  "\tmov\tx24, #0\n"                                      /* r, w, i */
  "Lopo_jn_w:\n\tcmp\tx24, x20\n\tb.hs\tLopo_jn_end\n\tcbz\tx24, Lopo_jn_item\n"
  "\tmov\tx0, x26\n\tmov\tx1, x21\n\tmov\tx2, x22\n\tbl\t_memcpy\n\tadd\tx26, x26, x22\n"
  "Lopo_jn_item:\n\tldr\tx0, [x19, x24, lsl #3]\n\tbl\t_opo_str_blen\n\tmov\tx23, x0\n"
  "\tmov\tx2, x0\n\tmov\tx0, x26\n\tldr\tx1, [x19, x24, lsl #3]\n\tbl\t_memcpy\n"
  "\tadd\tx26, x26, x23\n\tadd\tx24, x24, #1\n\tb\tLopo_jn_w\n"
  "Lopo_jn_end:\n\tstrb\twzr, [x26]\n\tmov\tx0, x25\n"
  "\tldp\tx25, x26, [sp, #64]\n\tldp\tx23, x24, [sp, #48]\n"
  "\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n\tldp\tx29, x30, [sp], #80\n\tret\n"
  /* toInt(s) → {err, value}: strtoll in base 10 over the whole string; an
   * empty string or anything after the number is error 1 */
  "\t.p2align 2\n\t.globl\t_opo_str_toInt\n_opo_str_toInt:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstr\tx19, [sp, #32]\n"
  "\tmov\tx19, x0\n\tbl\t_opo_str_blen\n\tcbz\tx0, Lopo_ti_err\n"
  "\tadd\tx9, x19, x0\n\tstr\tx9, [sp, #24]\n"            /* end: the whole string */
  "\tmov\tx0, x19\n\tadd\tx1, sp, #16\n\tmov\tx2, #10\n\tbl\t_strtoll\n"
  "\tldr\tx9, [sp, #16]\n\tldr\tx10, [sp, #24]\n\tcmp\tx9, x10\n\tb.ne\tLopo_ti_err\n"
  "\tmov\tx1, x0\n\tmov\tx0, #0\n\tldr\tx19, [sp, #32]\n\tldp\tx29, x30, [sp], #48\n\tret\n"
  "Lopo_ti_err:\n\tmov\tx0, #1\n\tmov\tx1, #0\n\tldr\tx19, [sp, #32]\n"
  "\tldp\tx29, x30, [sp], #48\n\tret\n"
  /* toFloat(s) → {err, value in d0}: [+-]digits[.digits][(e|E)[+-]digits],
   * at least one digit, nothing after, and finite; else error 1 */
  "\t.p2align 2\n\t.globl\t_opo_str_toFloat\n_opo_str_toFloat:\n"
  "\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n\tstr\tx0, [sp, #16]\n"
  "\tbl\t_opo_str_blen\n\tldr\tx9, [sp, #16]\n\tadd\tx10, x9, x0\n\tstr\tx10, [sp, #24]\n"
  "\tmov\tx0, x9\n"                                      /* end: the whole string */
  "\tmov\tx9, x0\n\tmov\tx11, #0\n"                     /* p, digits */
  "\tldrb\tw10, [x9]\n\tcmp\tw10, #43\n\tb.eq\tLopo_tf_sg\n\tcmp\tw10, #45\n"
  "\tb.ne\tLopo_tf_int\n"
  "Lopo_tf_sg:\n\tadd\tx9, x9, #1\n"
  "Lopo_tf_int:\n\tldrb\tw10, [x9]\n\tsub\tw10, w10, #48\n\tcmp\tw10, #9\n\tb.hi\tLopo_tf_dot\n"
  "\tadd\tx9, x9, #1\n\tadd\tx11, x11, #1\n\tb\tLopo_tf_int\n"
  "Lopo_tf_dot:\n\tldrb\tw10, [x9]\n\tcmp\tw10, #46\n\tb.ne\tLopo_tf_dg\n\tadd\tx9, x9, #1\n"
  "Lopo_tf_frac:\n\tldrb\tw10, [x9]\n\tsub\tw10, w10, #48\n\tcmp\tw10, #9\n\tb.hi\tLopo_tf_dg\n"
  "\tadd\tx9, x9, #1\n\tadd\tx11, x11, #1\n\tb\tLopo_tf_frac\n"
  "Lopo_tf_dg:\n\tcbz\tx11, Lopo_tf_err\n\tldrb\tw10, [x9]\n\tcmp\tw10, #101\n"
  "\tb.eq\tLopo_tf_exp\n\tcmp\tw10, #69\n\tb.ne\tLopo_tf_end\n"
  "Lopo_tf_exp:\n\tadd\tx9, x9, #1\n\tldrb\tw10, [x9]\n\tcmp\tw10, #43\n\tb.eq\tLopo_tf_esg\n"
  "\tcmp\tw10, #45\n\tb.ne\tLopo_tf_e1\n"
  "Lopo_tf_esg:\n\tadd\tx9, x9, #1\n"
  "Lopo_tf_e1:\n\tldrb\tw10, [x9]\n\tsub\tw10, w10, #48\n\tcmp\tw10, #9\n\tb.hi\tLopo_tf_err\n"
  "Lopo_tf_ed:\n\tldrb\tw10, [x9]\n\tsub\tw10, w10, #48\n\tcmp\tw10, #9\n\tb.hi\tLopo_tf_end\n"
  "\tadd\tx9, x9, #1\n\tb\tLopo_tf_ed\n"
  "Lopo_tf_end:\n\tldr\tx10, [sp, #24]\n\tcmp\tx9, x10\n\tb.ne\tLopo_tf_err\n"
  "\tmov\tx1, #0\n\tbl\t_strtod\n"
  "\tmovz\tx9, #65535\n\tmovk\tx9, #65535, lsl #16\n\tmovk\tx9, #65535, lsl #32\n"
  "\tmovk\tx9, #32751, lsl #48\n\tfmov\td1, x9\n"     /* DBL_MAX */
  "\tfcmp\td0, d1\n\tb.gt\tLopo_tf_err\n\tfneg\td1, d1\n\tfcmp\td0, d1\n\tb.mi\tLopo_tf_err\n"
  "\tmov\tx0, #0\n\tldp\tx29, x30, [sp], #32\n\tret\n"
  "Lopo_tf_err:\n\tmov\tx0, #1\n\tfmov\td0, xzr\n\tldp\tx29, x30, [sp], #32\n\tret\n";

/* Lists and Maps: a header {p, len, cap} the caller holds; storage grows as
 * opo_list_slot grows it (8 elements, then doubling, with realloc) and its
 * first allocation counts a live collection, its free one less. */
static const char *k_list_rt =
  /* x0 = &header, x1 = the element size → x0 = the new last element */
  "\t.p2align 2\n\t.globl\t_opo_list_slot\n_opo_list_slot:\n"
  "\tldr\tx9, [x0, #8]\n\tldr\tx10, [x0, #16]\n\tcmp\tx9, x10\n\tb.ne\tLopo_ls_room\n"
  "\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n\tstp\tx0, x1, [sp, #16]\n"
  "\tldr\tx11, [x0]\n\tcbnz\tx11, Lopo_ls_grow\n"
  "\tadrp\tx12, _opo_coll_live@PAGE\n\tadd\tx12, x12, _opo_coll_live@PAGEOFF\n"
  "\tldr\tx13, [x12]\n\tadd\tx13, x13, #1\n\tstr\tx13, [x12]\n"
  "Lopo_ls_grow:\n\tadd\tx10, x10, x10\n\tcbnz\tx10, Lopo_ls_cap\n\tmov\tx10, #8\n"
  "Lopo_ls_cap:\n\tstr\tx10, [x0, #16]\n\tmul\tx1, x10, x1\n\tldr\tx0, [x0]\n\tbl\t_realloc\n"
  "\tldp\tx9, x1, [sp, #16]\n\tstr\tx0, [x9]\n\tmov\tx0, x9\n\tldp\tx29, x30, [sp], #32\n"
  "Lopo_ls_room:\n\tldr\tx9, [x0, #8]\n\tldr\tx11, [x0]\n\tmul\tx12, x9, x1\n"
  "\tadd\tx12, x11, x12\n\tadd\tx9, x9, #1\n\tstr\tx9, [x0, #8]\n\tmov\tx0, x12\n\tret\n"
  /* x0 = &header: its storage freed (opo_list_free; len and cap stay) */
  "\t.p2align 2\n\t.globl\t_opo_list_free\n_opo_list_free:\n"
  "\tldr\tx9, [x0]\n\tcbz\tx9, Lopo_lf_out\n"
  "\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n\tstr\tx0, [sp, #16]\n"
  "\tmov\tx0, x9\n\tbl\t_free\n\tldr\tx0, [sp, #16]\n\tstr\txzr, [x0]\n"
  "\tadrp\tx12, _opo_coll_live@PAGE\n\tadd\tx12, x12, _opo_coll_live@PAGEOFF\n"
  "\tldr\tx13, [x12]\n\tsub\tx13, x13, #1\n\tstr\tx13, [x12]\n"
  "\tldp\tx29, x30, [sp], #32\n"
  "Lopo_lf_out:\n\tret\n"
  /* x0 = &header, x1 = the element size, x2 = an offset in it: release the
   * string at that offset in every element (a List<string>'s, or a struct
   * field's) */
  "\t.p2align 2\n\t.globl\t_opo_list_rel_strs\n_opo_list_rel_strs:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstp\tx21, x22, [sp, #32]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tmov\tx21, x2\n\tmov\tx22, #0\n"
  "Lopo_lr_l:\n\tldr\tx9, [x19, #8]\n\tcmp\tx22, x9\n\tb.hs\tLopo_lr_out\n"
  "\tldr\tx10, [x19]\n\tmul\tx11, x22, x20\n\tadd\tx10, x10, x11\n\tldr\tx0, [x10, x21]\n"
  "\tbl\t_opo_str_release\n\tadd\tx22, x22, #1\n\tb\tLopo_lr_l\n"
  "Lopo_lr_out:\n\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
  "\tldp\tx29, x30, [sp], #48\n\tret\n"
  /* x0 = &map, x1 = key, x2 = value (both handed over): replace the value of
   * an equal key (the old value and the spare key released), else append */
  "\t.p2align 2\n\t.globl\t_opo_map_put\n_opo_map_put:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstp\tx21, x22, [sp, #32]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tmov\tx21, x2\n\tmov\tx22, #0\n"
  "Lopo_mp_l:\n\tldr\tx9, [x19, #8]\n\tcmp\tx22, x9\n\tb.hs\tLopo_mp_add\n"
  "\tldr\tx10, [x19]\n\tadd\tx10, x10, x22, lsl #4\n\tldr\tx0, [x10]\n\tmov\tx1, x20\n"
  "\tbl\t_opo_str_cmp\n\tcbz\tx0, Lopo_mp_set\n\tadd\tx22, x22, #1\n\tb\tLopo_mp_l\n"
  "Lopo_mp_set:\n\tldr\tx10, [x19]\n\tadd\tx10, x10, x22, lsl #4\n\tldr\tx0, [x10, #8]\n"
  "\tstr\tx21, [x10, #8]\n\tbl\t_opo_str_release\n\tmov\tx0, x20\n\tbl\t_opo_str_release\n"
  "\tb\tLopo_mp_out\n"
  "Lopo_mp_add:\n\tmov\tx0, x19\n\tmov\tx1, #16\n\tbl\t_opo_list_slot\n"
  "\tstr\tx20, [x0]\n\tstr\tx21, [x0, #8]\n"
  "Lopo_mp_out:\n\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
  "\tldp\tx29, x30, [sp], #48\n\tret\n"
  /* x0 = &map, x1 = key → {has, the value, borrowed} */
  "\t.p2align 2\n\t.globl\t_opo_map_get\n_opo_map_get:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstr\tx21, [sp, #32]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tmov\tx21, #0\n"
  "Lopo_mg_l:\n\tldr\tx9, [x19, #8]\n\tmov\tx0, #0\n\tmov\tx1, #0\n\tcmp\tx21, x9\n"
  "\tb.hs\tLopo_mg_out\n"
  "\tldr\tx10, [x19]\n\tadd\tx10, x10, x21, lsl #4\n\tldr\tx0, [x10]\n\tmov\tx1, x20\n"
  "\tbl\t_opo_str_cmp\n\tcbz\tx0, Lopo_mg_hit\n\tadd\tx21, x21, #1\n\tb\tLopo_mg_l\n"
  "Lopo_mg_hit:\n\tldr\tx10, [x19]\n\tadd\tx10, x10, x21, lsl #4\n\tldr\tx1, [x10, #8]\n"
  "\tmov\tx0, #1\n"
  "Lopo_mg_out:\n\tldr\tx21, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
  "\tldp\tx29, x30, [sp], #48\n\tret\n"
  /* x0 = &map: its keys and values released, its storage freed */
  "\t.p2align 2\n\t.globl\t_opo_map_free\n_opo_map_free:\n"
  "\tldr\tx9, [x0]\n\tcbz\tx9, Lopo_mf_out\n"
  "\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tmov\tx19, x0\n\tmov\tx20, #0\n"
  "Lopo_mf_l:\n\tldr\tx9, [x19, #8]\n\tcmp\tx20, x9\n\tb.hs\tLopo_mf_done\n"
  "\tldr\tx10, [x19]\n\tadd\tx10, x10, x20, lsl #4\n\tldr\tx0, [x10]\n\tbl\t_opo_str_release\n"
  "\tldr\tx10, [x19]\n\tadd\tx10, x10, x20, lsl #4\n\tldr\tx0, [x10, #8]\n"
  "\tbl\t_opo_str_release\n\tadd\tx20, x20, #1\n\tb\tLopo_mf_l\n"
  "Lopo_mf_done:\n\tstr\txzr, [x19, #8]\n\tmov\tx0, x19\n\tbl\t_opo_list_free\n"
  "\tldp\tx19, x20, [sp, #16]\n\tldp\tx29, x30, [sp], #32\n"
  "Lopo_mf_out:\n\tret\n";

/* arenas: x0 = &arena, x1 = n → {x0 = n zeroed words, chained to the arena's
 * blocks, x1 = n}; and x0 = &arena → every block freed */
static const char *k_arena_rt =
  "\t.p2align 2\n\t.globl\t_opo_arena_alloc\n_opo_arena_alloc:\n"
  "\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tmov\tx19, x0\n\tmov\tx20, x1\n\tmov\tx9, #8\n\tmul\tx1, x20, x9\n\tadd\tx1, x1, #16\n"
  "\tmov\tx0, #1\n\tbl\t_calloc\n\tldr\tx9, [x19]\n\tstr\tx9, [x0]\n\tstr\tx0, [x19]\n"
  "\tadd\tx0, x0, #16\n\tmov\tx1, x20\n"
  "\tldp\tx19, x20, [sp, #16]\n\tldp\tx29, x30, [sp], #32\n\tret\n"
  "\t.p2align 2\n\t.globl\t_opo_arena_deinit\n_opo_arena_deinit:\n"
  "\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tmov\tx19, x0\n\tldr\tx20, [x0]\n"
  "Lopo_ad_l:\n\tcbz\tx20, Lopo_ad_out\n\tmov\tx0, x20\n\tldr\tx20, [x20]\n\tbl\t_free\n"
  "\tb\tLopo_ad_l\n"
  "Lopo_ad_out:\n\tstr\txzr, [x19]\n"
  "\tldp\tx19, x20, [sp, #16]\n\tldp\tx29, x30, [sp], #32\n\tret\n";

/* ctx.fs.readAll and ctx.args.get */
static const char *k_cap_rt =
  /* x0 = path → {err, a fresh string of every byte of the file}: error 1 if it
   * cannot be opened; the header's length counts what fread read */
  "\t.p2align 2\n\t.globl\t_opo_fs_read\n_opo_fs_read:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
  "\tstr\tx21, [sp, #32]\n"
  "\tadrp\tx1, Lopo_rb@PAGE\n\tadd\tx1, x1, Lopo_rb@PAGEOFF\n\tbl\t_fopen\n"
  "\tcbz\tx0, Lopo_fr_err\n\tmov\tx19, x0\n"
  "\tmov\tx1, #0\n\tmov\tx2, #2\n\tbl\t_fseek\n"            /* SEEK_END */
  "\tmov\tx0, x19\n\tbl\t_ftell\n\tcmp\tx0, #0\n\tcsel\tx20, x0, xzr, ge\n"
  "\tmov\tx0, x19\n\tmov\tx1, #0\n\tmov\tx2, #0\n\tbl\t_fseek\n" /* SEEK_SET */
  "\tmov\tx0, x20\n\tbl\t_opo_str_alloc\n\tmov\tx21, x0\n"
  "\tmov\tx1, #1\n\tmov\tx2, x20\n\tmov\tx3, x19\n\tbl\t_fread\n"
  "\tadd\tx9, x21, x0\n\tstrb\twzr, [x9]\n\tsub\tx9, x21, #24\n\tstr\tx0, [x9, #8]\n"
  "\tmov\tx0, x19\n\tbl\t_fclose\n\tmov\tx0, #0\n\tmov\tx1, x21\n\tb\tLopo_fr_out\n"
  "Lopo_fr_err:\n\tmov\tx0, #1\n\tmov\tx1, #0\n"
  "Lopo_fr_out:\n\tldr\tx21, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
  "\tldp\tx29, x30, [sp], #48\n\tret\n"
  /* x0 = i → {has, argv[i]} */
  "\t.p2align 2\n\t.globl\t_opo_args_get\n_opo_args_get:\n"
  "\tadrp\tx9, _opo_argc@PAGE\n\tadd\tx9, x9, _opo_argc@PAGEOFF\n\tldr\tx10, [x9]\n"
  "\tcmp\tx0, x10\n\tb.hs\tLopo_ag_none\n\tldr\tx11, [x9, #8]\n"
  "\tldr\tx1, [x11, x0, lsl #3]\n\tmov\tx0, #1\n\tret\n"
  "Lopo_ag_none:\n\tmov\tx0, #0\n\tmov\tx1, #0\n\tret\n";

/* the string library and the collection runtime; _opo_str_blen, which the
 * index and slice checks call, is the string runtime's (emit_str_runtime) */
/* ---- the test runner (§18): `opo test --native`, `opo test --obj` ------
 * What the C backend's runner does (k_test_runtime, k_fuzz_runtime), in its
 * words: each test runs in a child process of its own (a trap or a crash ends
 * the child, not the runner, so the tests after it still run and the failing
 * one is named), output flushed around each fork so the lines keep their
 * order; a crash that is not a trap's abort says so. A fuzz target runs on the
 * same 16 inputs every time — ten edge cases, then six splitmix64 byte strings
 * of 1 to 64 bytes — each in a child; a trap or a crash fails it, naming the
 * input. A `[]byte` here holds one byte per word, so an input is widened to
 * words before the target sees it. Only libc is called (fork, waitpid, _exit,
 * fflush, printf, dprintf, snprintf, strsignal, write), so `opo obj` links it
 * as it is. */
static const char *k_test_rt =
  /* w0 = a child's pid → w0 = its exit status, or -1 when a signal ended it */
  "\t.p2align 2\n\t.globl\t_opo_child_wait\n"
  "_opo_child_wait:\n"
  "\tstp\tx29, x30, [sp, #-32]!\n"
  "\tmov\tx29, sp\n"
  "\tstr\tx0, [x29, #24]\n"
  "\tstr\txzr, [x29, #16]\n"
  "\tadd\tx1, x29, #16\n"
  "\tmov\tx2, #0\n"
  "\tbl\t_waitpid\n"
  "\tldr\tx9, [x29, #24]\n"
  "\tcmp\tw0, w9\n"
  "\tb.ne\tLopo_cw_bad\n"
  "\tldr\tw9, [x29, #16]\n"
  "\tand\tw10, w9, #127\n"
  "\tcbnz\tw10, Lopo_cw_sig\n"
  "\tmov\tw11, #8\n"
  "\tlsr\tw0, w9, w11\n"
  "\tand\tw0, w0, #255\n"
  "\tb\tLopo_cw_out\n"
  "Lopo_cw_sig:\n"
  "\tcmp\tw10, #6\n" /* SIGABRT: a trap, which has said why already */
  "\tb.eq\tLopo_cw_bad\n"
  "\tmov\tw0, w10\n"
  "\tbl\t_strsignal\n"
  "\tsub\tsp, sp, #16\n"
  "\tstr\tx0, [sp]\n"
  "\tmov\tx0, #2\n"
  "\tadrp\tx1, Lopo_t_crash@PAGE\n"
  "\tadd\tx1, x1, Lopo_t_crash@PAGEOFF\n"
  "\tbl\t_dprintf\n"
  "\tadd\tsp, sp, #16\n"
  "Lopo_cw_bad:\n"
  "\tmov\tw0, #-1\n"
  "Lopo_cw_out:\n"
  "\tldp\tx29, x30, [sp], #32\n"
  "\tret\n"
  /* x0 = a test's function → w0 = 0 when it passed, 1 when it threw,
   * trapped or crashed */
  "\t.p2align 2\n\t.globl\t_opo_run_test\n"
  "_opo_run_test:\n"
  "\tstp\tx29, x30, [sp, #-32]!\n"
  "\tmov\tx29, sp\n"
  "\tstr\tx0, [x29, #16]\n"
  "\tmov\tx0, #0\n"
  "\tbl\t_fflush\n"
  "\tbl\t_fork\n"
  "\tcmp\tw0, #0\n"
  "\tb.lt\tLopo_rt_here\n"
  "\tb.eq\tLopo_rt_child\n"
  "\tbl\t_opo_child_wait\n"
  "\tcmp\tw0, #0\n"
  "\tcset\tw0, ne\n"
  "\tldp\tx29, x30, [sp], #32\n"
  "\tret\n"
  "Lopo_rt_child:\n"
  "\tldr\tx9, [x29, #16]\n"
  "\tblr\tx9\n"
  "\tstr\tx0, [x29, #24]\n"
  "\tmov\tx0, #0\n"
  "\tbl\t_fflush\n"
  "\tldr\tx0, [x29, #24]\n"
  "\tcmp\tx0, #0\n"
  "\tcset\tw0, ne\n"
  "\tbl\t__exit\n"
  "Lopo_rt_here:\n" /* no process to spare: run it here */
  "\tldr\tx9, [x29, #16]\n"
  "\tblr\tx9\n"
  "\tcmp\tx0, #0\n"
  "\tcset\tw0, ne\n"
  "\tldp\tx29, x30, [sp], #32\n"
  "\tret\n";
static const char *k_fuzz_rt_a =
  /* x0 = &state → x0 = splitmix64's next value */
  "\t.p2align 2\n\t.globl\t_opo_sm64\n"
  "_opo_sm64:\n"
  "\tldr\tx9, [x0]\n"
  "\tmovz\tx10, #31765\n"
  "\tmovk\tx10, #32586, lsl #16\n"
  "\tmovk\tx10, #31161, lsl #32\n"
  "\tmovk\tx10, #40503, lsl #48\n"
  "\tadd\tx9, x9, x10\n"
  "\tstr\tx9, [x0]\n"
  "\tmov\tx11, #30\n"
  "\tlsr\tx10, x9, x11\n"
  "\teor\tx9, x9, x10\n"
  "\tmovz\tx10, #58809\n"
  "\tmovk\tx10, #7396, lsl #16\n"
  "\tmovk\tx10, #18285, lsl #32\n"
  "\tmovk\tx10, #48984, lsl #48\n"
  "\tmul\tx9, x9, x10\n"
  "\tmov\tx11, #27\n"
  "\tlsr\tx10, x9, x11\n"
  "\teor\tx9, x9, x10\n"
  "\tmovz\tx10, #4587\n"
  "\tmovk\tx10, #4913, lsl #16\n"
  "\tmovk\tx10, #18875, lsl #32\n"
  "\tmovk\tx10, #38096, lsl #48\n"
  "\tmul\tx9, x9, x10\n"
  "\tmov\tx11, #31\n"
  "\tlsr\tx10, x9, x11\n"
  "\teor\tx0, x9, x10\n"
  "\tret\n";
static const char *k_fuzz_rt_b =
  /* input k (x0) into the 64 bytes at x1 → x0 = its length */
  "\t.p2align 2\n\t.globl\t_opo_fuzz_input\n"
  "_opo_fuzz_input:\n"
  "\tstp\tx29, x30, [sp, #-48]!\n"
  "\tmov\tx29, sp\n"
  "\tstr\tx1, [x29, #16]\n"
  "\tcmp\tx0, #10\n"
  "\tb.ge\tLopo_fi_rand\n"
  "\tadrp\tx9, Lopo_fz_fixed@PAGE\n" /* 16 bytes each: the length, the bytes */
  "\tadd\tx9, x9, Lopo_fz_fixed@PAGEOFF\n"
  "\tadd\tx9, x9, x0, lsl #4\n"
  "\tldrb\tw0, [x9]\n"
  "\tmov\tx2, #0\n"
  "Lopo_fi_c:\n"
  "\tcmp\tx2, x0\n"
  "\tb.ge\tLopo_fi_out\n"
  "\tadd\tx10, x9, x2\n"
  "\tldrb\tw11, [x10, #1]\n"
  "\tadd\tx10, x1, x2\n"
  "\tstrb\tw11, [x10]\n"
  "\tadd\tx2, x2, #1\n"
  "\tb\tLopo_fi_c\n"
  "Lopo_fi_rand:\n" /* s = k; n = 1 + next % 64; each byte the next's low 8 bits */
  "\tstr\tx0, [x29, #24]\n"
  "\tadd\tx0, x29, #24\n"
  "\tbl\t_opo_sm64\n"
  "\tand\tx0, x0, #63\n"
  "\tadd\tx0, x0, #1\n"
  "\tstr\tx0, [x29, #32]\n"
  "\tstr\txzr, [x29, #40]\n"
  "Lopo_fi_r:\n"
  "\tldr\tx9, [x29, #40]\n"
  "\tldr\tx10, [x29, #32]\n"
  "\tcmp\tx9, x10\n"
  "\tb.ge\tLopo_fi_rd\n"
  "\tadd\tx0, x29, #24\n"
  "\tbl\t_opo_sm64\n"
  "\tldr\tx9, [x29, #40]\n"
  "\tldr\tx1, [x29, #16]\n"
  "\tadd\tx1, x1, x9\n"
  "\tstrb\tw0, [x1]\n"
  "\tadd\tx9, x9, #1\n"
  "\tstr\tx9, [x29, #40]\n"
  "\tb\tLopo_fi_r\n"
  "Lopo_fi_rd:\n"
  "\tldr\tx0, [x29, #32]\n"
  "Lopo_fi_out:\n"
  "\tldp\tx29, x30, [sp], #48\n"
  "\tret\n"
  /* input k (x0), its bytes (x1) and length (x2) → stderr, as C's
   * opo_fuzz_report writes it: "…fuzz input 5 of 16 failed: \"-1\" (2 bytes)" */
  "\t.p2align 2\n\t.globl\t_opo_fuzz_report\n"
  "_opo_fuzz_report:\n"
  "\tsub\tsp, sp, #608\n"
  "\tstp\tx29, x30, [sp]\n"
  "\tmov\tx29, sp\n"
  "\tstp\tx1, x2, [x29, #16]\n"
  "\tadd\tx9, x0, #1\n"
  "\tsub\tsp, sp, #16\n"
  "\tstr\tx9, [sp]\n"
  "\tmov\tx9, #16\n"
  "\tstr\tx9, [sp, #8]\n"
  "\tadd\tx0, x29, #96\n"
  "\tmov\tx1, #512\n"
  "\tadrp\tx2, Lopo_fz_head@PAGE\n"
  "\tadd\tx2, x2, Lopo_fz_head@PAGEOFF\n"
  "\tbl\t_snprintf\n"
  "\tadd\tsp, sp, #16\n"
  "\tsxtw\tx0, w0\n"
  "\tstr\tx0, [x29, #32]\n" /* where the next byte goes */
  "\tstr\txzr, [x29, #40]\n" /* i */
  "Lopo_fr_l:\n"
  "\tldr\tx9, [x29, #40]\n"
  "\tldr\tx10, [x29, #24]\n"
  "\tcmp\tx9, x10\n"
  "\tb.ge\tLopo_fr_end\n"
  "\tldr\tx10, [x29, #16]\n"
  "\tadd\tx10, x10, x9\n"
  "\tldrb\tw11, [x10]\n"
  "\tadd\tx12, x29, #96\n"
  "\tldr\tx13, [x29, #32]\n"
  "\tadd\tx12, x12, x13\n"
  "\tcmp\tw11, #34\n" /* a quote and a backslash are escaped */
  "\tb.eq\tLopo_fr_bs\n"
  "\tcmp\tw11, #92\n"
  "\tb.eq\tLopo_fr_bs\n"
  "\tcmp\tw11, #10\n"
  "\tb.eq\tLopo_fr_nl\n"
  "\tcmp\tw11, #32\n"
  "\tb.lt\tLopo_fr_hex\n"
  "\tcmp\tw11, #127\n"
  "\tb.ge\tLopo_fr_hex\n"
  "\tstrb\tw11, [x12]\n"
  "\tadd\tx13, x13, #1\n"
  "\tb\tLopo_fr_next\n"
  "Lopo_fr_bs:\n"
  "\tmov\tw14, #92\n"
  "\tstrb\tw14, [x12]\n"
  "\tstrb\tw11, [x12, #1]\n"
  "\tadd\tx13, x13, #2\n"
  "\tb\tLopo_fr_next\n"
  "Lopo_fr_nl:\n"
  "\tmov\tw14, #92\n"
  "\tstrb\tw14, [x12]\n"
  "\tmov\tw14, #110\n"
  "\tstrb\tw14, [x12, #1]\n"
  "\tadd\tx13, x13, #2\n"
  "\tb\tLopo_fr_next\n"
  "Lopo_fr_hex:\n" /* \xNN, two lowercase hex digits */
  "\tmov\tw14, #92\n"
  "\tstrb\tw14, [x12]\n"
  "\tmov\tw14, #120\n"
  "\tstrb\tw14, [x12, #1]\n"
  "\tmov\tw15, #4\n"
  "\tlsr\tw14, w11, w15\n"
  "\tadd\tw15, w14, #48\n"
  "\tadd\tw16, w14, #87\n"
  "\tcmp\tw14, #10\n"
  "\tcsel\tw14, w15, w16, lt\n"
  "\tstrb\tw14, [x12, #2]\n"
  "\tand\tw14, w11, #15\n"
  "\tadd\tw15, w14, #48\n"
  "\tadd\tw16, w14, #87\n"
  "\tcmp\tw14, #10\n"
  "\tcsel\tw14, w15, w16, lt\n"
  "\tstrb\tw14, [x12, #3]\n"
  "\tadd\tx13, x13, #4\n"
  "Lopo_fr_next:\n"
  "\tstr\tx13, [x29, #32]\n"
  "\tadd\tx9, x9, #1\n"
  "\tstr\tx9, [x29, #40]\n"
  "\tb\tLopo_fr_l\n"
  "Lopo_fr_end:\n"
  "\tldr\tx10, [x29, #24]\n"
  "\tadrp\tx11, Lopo_fz_s@PAGE\n"
  "\tadd\tx11, x11, Lopo_fz_s@PAGEOFF\n"
  "\tadrp\tx12, Lopo_fz_none@PAGE\n"
  "\tadd\tx12, x12, Lopo_fz_none@PAGEOFF\n"
  "\tcmp\tx10, #1\n"
  "\tcsel\tx11, x12, x11, eq\n"
  "\tsub\tsp, sp, #16\n"
  "\tstp\tx10, x11, [sp]\n"
  "\tldr\tx13, [x29, #32]\n"
  "\tadd\tx0, x29, #96\n"
  "\tadd\tx0, x0, x13\n"
  "\tmov\tx1, #512\n"
  "\tsub\tx1, x1, x13\n"
  "\tadrp\tx2, Lopo_fz_tail@PAGE\n"
  "\tadd\tx2, x2, Lopo_fz_tail@PAGEOFF\n"
  "\tbl\t_snprintf\n"
  "\tadd\tsp, sp, #16\n"
  "\tsxtw\tx0, w0\n"
  "\tldr\tx13, [x29, #32]\n"
  "\tadd\tx2, x13, x0\n"
  "\tmov\tx0, #2\n"
  "\tadd\tx1, x29, #96\n"
  "\tbl\t_write\n"
  "\tldp\tx29, x30, [sp]\n"
  "\tadd\tsp, sp, #608\n"
  "\tret\n"
  /* x0 = a fuzz target (ptr, len) → w0 = 0, or 1 when an input made it trap
   * or crash (reported). The bytes at [x29, #48], as words at [x29, #112]. */
  "\t.p2align 2\n\t.globl\t_opo_run_fuzz\n"
  "_opo_run_fuzz:\n"
  "\tsub\tsp, sp, #640\n"
  "\tstp\tx29, x30, [sp]\n"
  "\tmov\tx29, sp\n"
  "\tstr\tx0, [x29, #16]\n"
  "\tstr\txzr, [x29, #24]\n"
  "Lopo_fz_top:\n"
  "\tldr\tx0, [x29, #24]\n"
  "\tcmp\tx0, #16\n"
  "\tb.ge\tLopo_fz_pass\n"
  "\tadd\tx1, x29, #48\n"
  "\tbl\t_opo_fuzz_input\n"
  "\tstr\tx0, [x29, #32]\n"
  "\tmov\tx1, #0\n"
  "Lopo_fz_w:\n"
  "\tcmp\tx1, x0\n"
  "\tb.ge\tLopo_fz_wd\n"
  "\tadd\tx9, x29, #48\n"
  "\tadd\tx9, x9, x1\n"
  "\tldrb\tw10, [x9]\n"
  "\tadd\tx9, x29, #112\n"
  "\tadd\tx9, x9, x1, lsl #3\n"
  "\tstr\tx10, [x9]\n"
  "\tadd\tx1, x1, #1\n"
  "\tb\tLopo_fz_w\n"
  "Lopo_fz_wd:\n"
  "\tmov\tx0, #0\n"
  "\tbl\t_fflush\n"
  "\tbl\t_fork\n"
  "\tcmp\tw0, #0\n"
  "\tb.lt\tLopo_fz_here\n"
  "\tb.eq\tLopo_fz_child\n"
  "\tbl\t_opo_child_wait\n"
  "\tcbz\tw0, Lopo_fz_next\n"
  "\tldr\tx0, [x29, #24]\n"
  "\tadd\tx1, x29, #48\n"
  "\tldr\tx2, [x29, #32]\n"
  "\tbl\t_opo_fuzz_report\n"
  "\tmov\tw0, #1\n"
  "\tb\tLopo_fz_out\n"
  "Lopo_fz_child:\n" /* returning or throwing is fine; only a trap fails it */
  "\tadd\tx0, x29, #112\n"
  "\tldr\tx1, [x29, #32]\n"
  "\tldr\tx9, [x29, #16]\n"
  "\tblr\tx9\n"
  "\tmov\tx0, #0\n"
  "\tbl\t_fflush\n"
  "\tmov\tx0, #0\n"
  "\tbl\t__exit\n"
  "Lopo_fz_here:\n" /* no process to spare: run it here */
  "\tadd\tx0, x29, #112\n"
  "\tldr\tx1, [x29, #32]\n"
  "\tldr\tx9, [x29, #16]\n"
  "\tblr\tx9\n"
  "Lopo_fz_next:\n"
  "\tldr\tx0, [x29, #24]\n"
  "\tadd\tx0, x0, #1\n"
  "\tstr\tx0, [x29, #24]\n"
  "\tb\tLopo_fz_top\n"
  "Lopo_fz_pass:\n"
  "\tmov\tw0, #0\n"
  "Lopo_fz_out:\n"
  "\tldp\tx29, x30, [sp]\n"
  "\tadd\tsp, sp, #640\n"
  "\tret\n";
/* the ten fixed fuzz inputs, 16 bytes each: the length, then the bytes */
static const char *k_fuzz_fixed =
  "\t.section __DATA,__data\n\t.p2align 3\nLopo_fz_fixed:\n"
  "\t.byte 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0\n"               /* "" */
  "\t.byte 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0\n"               /* "\0" */
  "\t.byte 1, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0\n"             /* "\xff" */
  "\t.byte 1, 48, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0\n"              /* "0" */
  "\t.byte 2, 45, 49, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0\n"             /* "-1" */
  "\t.byte 1, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0\n"              /* "\n" */
  "\t.byte 6, 97, 32, 61, 32, 98, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0\n"         /* "a = b\n" */
  "\t.byte 12, 104, 101, 108, 108, 111, 44, 32, 119, 111, 114, 108, 100, 0, 0, 0\n" /* "hello, world" */
  "\t.byte 5, 195, 169, 226, 130, 172, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0\n"     /* "é€" */
  "\t.byte 1, 195, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0\n";            /* "\xc3" */

static void emit_coll_runtime(Asm *a) {
  bput(&a->text, k_list_rt);
  bput(&a->text, k_cap_rt);
  bput(&a->text, k_arena_rt);
  bput(&a->cstr, "Lopo_rb:\n\t.asciz \"rb\"\n");
  bput(&a->text, k_coll_rt);
  bput(&a->cstr, "Lopo_rep_fmt:\n\t.asciz \"opossum: repeat count %lld is out of range at %s\\n\"\n");
}

/* The string runtime (hosted, ARC on). A heap string is the 24-byte header
 * {count, length, magic | flags << 32} followed by its bytes and a NUL, the
 * same layout the C backend uses; a pointer to a string points at the bytes.
 * Retain and release leave alone anything whose header word is not the magic
 * with no flags (an immortal literal, or NULL). x0 is the string; release
 * frees it when the count reaches 0, and _opo_str_live counts the live ones. */
static void emit_str_runtime(Asm *a) {
  char magic[160];
  snprintf(magic, sizeof(magic), "\tmovz\tx11, #%llu\n\tmovk\tx11, #%llu, lsl #16\n",
           OPO_STR_MAGIC & 0xffff, (OPO_STR_MAGIC >> 16) & 0xffff);
  bput(&a->text, "\t.p2align 2\n\t.globl\t_opo_str_retain\n_opo_str_retain:\n"
                 "\tcbz\tx0, Lopo_sret_out\n\tsub\tx9, x0, #24\n\tldr\tx10, [x9, #16]\n");
  bput(&a->text, magic);
  bput(&a->text, "\tcmp\tx10, x11\n\tb.ne\tLopo_sret_out\n"
                 "\tldr\tx10, [x9]\n\tadd\tx10, x10, #1\n\tstr\tx10, [x9]\n"
                 "Lopo_sret_out:\n\tret\n");
  bput(&a->text, "\t.p2align 2\n\t.globl\t_opo_str_release\n_opo_str_release:\n"
                 "\tcbz\tx0, Lopo_srel_out\n\tsub\tx9, x0, #24\n\tldr\tx10, [x9, #16]\n");
  bput(&a->text, magic);
  bput(&a->text, "\tcmp\tx10, x11\n\tb.ne\tLopo_srel_out\n"
                 "\tldr\tx10, [x9]\n\tsub\tx10, x10, #1\n\tstr\tx10, [x9]\n"
                 "\tcbnz\tx10, Lopo_srel_out\n"
                 "\tstr\txzr, [x9, #16]\n" /* no longer a string: a stale release is a no-op */
                 "\tadrp\tx10, _opo_str_live@PAGE\n\tadd\tx10, x10, _opo_str_live@PAGEOFF\n"
                 "\tldr\tx11, [x10]\n\tsub\tx11, x11, #1\n\tstr\tx11, [x10]\n"
                 "\tstp\tx29, x30, [sp, #-16]!\n\tmov\tx29, sp\n"
                 "\tmov\tx0, x9\n\tbl\t_free\n"
                 "\tldp\tx29, x30, [sp], #16\n"
                 "Lopo_srel_out:\n\tret\n");
  /* x0 = n → a fresh string of n bytes (the caller writes them and the NUL) */
  bput(&a->text, "\t.p2align 2\n\t.globl\t_opo_str_alloc\n_opo_str_alloc:\n"
                 "\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n"
                 "\tstr\tx0, [sp, #16]\n\tadd\tx0, x0, #25\n\tbl\t_malloc\n"
                 "\tldr\tx1, [sp, #16]\n\tmov\tx2, #1\n\tstr\tx2, [x0]\n\tstr\tx1, [x0, #8]\n");
  bput(&a->text, magic);
  bput(&a->text, "\tstr\tx11, [x0, #16]\n"
                 "\tadrp\tx3, _opo_str_live@PAGE\n\tadd\tx3, x3, _opo_str_live@PAGEOFF\n"
                 "\tldr\tx4, [x3]\n\tadd\tx4, x4, #1\n\tstr\tx4, [x3]\n"
                 "\tadd\tx0, x0, #24\n"
                 "\tldp\tx29, x30, [sp], #32\n\tret\n");
  /* x0 = a string → its byte count: the header's length when it has one
   * (a literal or a heap string), else strlen (a string from C); 0 for NULL */
  bput(&a->text, "\t.p2align 2\n\t.globl\t_opo_str_blen\n_opo_str_blen:\n"
                 "\tcbz\tx0, Lopo_sbl_out\n\tsub\tx9, x0, #24\n\tldr\tx10, [x9, #16]\n"
                 "\tand\tx10, x10, #4294967295\n");
  bput(&a->text, magic);
  bput(&a->text, "\tcmp\tx10, x11\n\tb.ne\tLopo_sbl_c\n"
                 "\tldr\tx0, [x9, #8]\n"
                 "Lopo_sbl_out:\n\tret\n"
                 "Lopo_sbl_c:\n"
                 "\tstp\tx29, x30, [sp, #-16]!\n\tmov\tx29, sp\n"
                 "\tbl\t_strlen\n"
                 "\tldp\tx29, x30, [sp], #16\n\tret\n");
  /* A string is as long as its length says, a 0 byte inside it included
   * (§5): the library searched with strstr and compared with strcmp, which
   * stop at one. x0 = h, x1 = its length, x2 = needle, x3 = its length →
   * x0 = the first needle in h, or 0 */
  bput(&a->text, "\t.p2align 2\n\t.globl\t_opo_memfind\n_opo_memfind:\n"
                 "\tstp\tx29, x30, [sp, #-64]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
                 "\tstp\tx21, x22, [sp, #32]\n\tstr\tx23, [sp, #48]\n"
                 "\tmov\tx19, x0\n\tmov\tx21, x2\n\tmov\tx22, x3\n"
                 "\tmov\tx0, #0\n\tcmp\tx22, x1\n\tb.hi\tLopo_mfd_out\n"
                 "\tsub\tx23, x1, x22\n\tmov\tx20, #0\n"          /* the last start; i */
                 "Lopo_mfd_l:\n\tcmp\tx20, x23\n\tb.hi\tLopo_mfd_none\n"
                 "\tadd\tx0, x19, x20\n\tmov\tx1, x21\n\tmov\tx2, x22\n\tbl\t_memcmp\n"
                 "\tcbz\tw0, Lopo_mfd_hit\n\tadd\tx20, x20, #1\n\tb\tLopo_mfd_l\n"
                 "Lopo_mfd_hit:\n\tadd\tx0, x19, x20\n\tb\tLopo_mfd_out\n"
                 "Lopo_mfd_none:\n\tmov\tx0, #0\n"
                 "Lopo_mfd_out:\n\tldr\tx23, [sp, #48]\n\tldp\tx21, x22, [sp, #32]\n"
                 "\tldp\tx19, x20, [sp, #16]\n\tldp\tx29, x30, [sp], #64\n\tret\n");
  /* x0 = s, x1 = p → x0 = the first p in s, or 0 */
  bput(&a->text, "\t.p2align 2\n\t.globl\t_opo_str_find\n_opo_str_find:\n"
                 "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
                 "\tstr\tx21, [sp, #32]\n"
                 "\tmov\tx19, x0\n\tmov\tx20, x1\n\tbl\t_opo_str_blen\n\tmov\tx21, x0\n"
                 "\tmov\tx0, x20\n\tbl\t_opo_str_blen\n\tmov\tx3, x0\n"
                 "\tmov\tx0, x19\n\tmov\tx1, x21\n\tmov\tx2, x20\n\tbl\t_opo_memfind\n"
                 "\tldr\tx21, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
                 "\tldp\tx29, x30, [sp], #48\n\tret\n");
  /* x0 = a, x1 = b → x0 < 0, 0 or > 0 as a orders before, with or after b:
   * bytewise over the shorter length (memcmp: unsigned bytes, so UTF-8
   * orders by code point), then the shorter first */
  bput(&a->text, "\t.p2align 2\n\t.globl\t_opo_str_cmp\n_opo_str_cmp:\n"
                 "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
                 "\tstp\tx21, x22, [sp, #32]\n"
                 "\tmov\tx19, x0\n\tmov\tx20, x1\n\tbl\t_opo_str_blen\n\tmov\tx21, x0\n"
                 "\tmov\tx0, x20\n\tbl\t_opo_str_blen\n\tmov\tx22, x0\n"
                 "\tcmp\tx21, x22\n\tcsel\tx2, x21, x22, lo\n"
                 "\tmov\tx0, x19\n\tmov\tx1, x20\n\tbl\t_memcmp\n\tsxtw\tx0, w0\n"
                 "\tcbnz\tx0, Lopo_scmp_out\n"
                 "\tcmp\tx21, x22\n\tcset\tx0, hi\n\tcset\tx9, lo\n\tsub\tx0, x0, x9\n"
                 "Lopo_scmp_out:\n\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
                 "\tldp\tx29, x30, [sp], #48\n\tret\n");
  /* format(): x0 = its format (the conversions emit_format_string writes:
   * %lld, %llu, %s a C string, %S a string of ours, %%), x1 = the arguments,
   * 8 bytes each → x0 = a fresh string. Two passes: measure, then write. */
  bput(&a->text, "\t.p2align 2\n\t.globl\t_opo_fmt\n_opo_fmt:\n"
                 "\tstp\tx29, x30, [sp, #-112]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
                 "\tstp\tx21, x22, [sp, #32]\n\tstp\tx23, x24, [sp, #48]\n\tstp\tx25, x26, [sp, #64]\n"
                 "\tmov\tx19, x0\n\tmov\tx20, x1\n\tmov\tx24, #0\n"   /* out: none while measuring */
                 "Lopo_fmt_pass:\n\tmov\tx21, x19\n\tmov\tx22, #0\n\tmov\tx23, #0\n" /* p, n, arg */
                 "Lopo_fmt_l:\n\tldrb\tw9, [x21]\n\tcbz\tw9, Lopo_fmt_end\n"
                 "\tcmp\tw9, #37\n\tb.eq\tLopo_fmt_pct\n"
                 "\tmov\tx25, x21\n\tmov\tx26, #1\n\tadd\tx21, x21, #1\n\tb\tLopo_fmt_put\n"
                 "Lopo_fmt_pct:\n\tldrb\tw9, [x21, #1]\n"
                 "\tcmp\tw9, #115\n\tb.eq\tLopo_fmt_cs\n"   /* %s */
                 "\tcmp\tw9, #83\n\tb.eq\tLopo_fmt_os\n"    /* %S */
                 "\tcmp\tw9, #108\n\tb.eq\tLopo_fmt_num\n"  /* %lld, %llu */
                 "\tadd\tx25, x21, #1\n\tmov\tx26, #1\n\tadd\tx21, x21, #2\n\tb\tLopo_fmt_put\n"
                 "Lopo_fmt_cs:\n\tldr\tx25, [x20, x23, lsl #3]\n\tadd\tx23, x23, #1\n"
                 "\tadd\tx21, x21, #2\n\tmov\tx0, x25\n\tbl\t_strlen\n\tmov\tx26, x0\n"
                 "\tb\tLopo_fmt_put\n"
                 "Lopo_fmt_os:\n\tldr\tx25, [x20, x23, lsl #3]\n\tadd\tx23, x23, #1\n"
                 "\tadd\tx21, x21, #2\n\tmov\tx0, x25\n\tbl\t_opo_str_blen\n\tmov\tx26, x0\n"
                 "\tb\tLopo_fmt_put\n"
                 "Lopo_fmt_num:\n\tldr\tx9, [x20, x23, lsl #3]\n\tadd\tx23, x23, #1\n"
                 "\tldrb\tw10, [x21, #3]\n\tadd\tx21, x21, #4\n"
                 "\tsub\tsp, sp, #16\n\tstr\tx9, [sp]\n\tadd\tx0, x29, #80\n\tmov\tx1, #32\n"
                 "\tcmp\tw10, #117\n\tb.eq\tLopo_fmt_nu\n"
                 "\tadrp\tx2, Lopo_fmt_d@PAGE\n\tadd\tx2, x2, Lopo_fmt_d@PAGEOFF\n\tb\tLopo_fmt_nc\n"
                 "Lopo_fmt_nu:\n\tadrp\tx2, Lopo_fmt_u@PAGE\n\tadd\tx2, x2, Lopo_fmt_u@PAGEOFF\n"
                 "Lopo_fmt_nc:\n\tbl\t_snprintf\n\tadd\tsp, sp, #16\n"
                 "\tsxtw\tx26, w0\n\tadd\tx25, x29, #80\n"
                 "Lopo_fmt_put:\n\tcbz\tx24, Lopo_fmt_skip\n\tcbz\tx26, Lopo_fmt_skip\n"
                 "\tadd\tx0, x24, x22\n\tmov\tx1, x25\n\tmov\tx2, x26\n\tbl\t_memcpy\n"
                 "Lopo_fmt_skip:\n\tadd\tx22, x22, x26\n\tb\tLopo_fmt_l\n"
                 "Lopo_fmt_end:\n\tcbnz\tx24, Lopo_fmt_done\n\tmov\tx0, x22\n");
  /* the result: a heap string with a header (count 1) under ARC, else malloc'd */
  bput(&a->text, a->arc ? "\tbl\t_opo_str_alloc\n" : "\tadd\tx0, x0, #1\n\tbl\t_malloc\n");
  bput(&a->text, "\tmov\tx24, x0\n\tb\tLopo_fmt_pass\n"
                 "Lopo_fmt_done:\n\tadd\tx9, x24, x22\n\tstrb\twzr, [x9]\n\tmov\tx0, x24\n"
                 "\tldp\tx25, x26, [sp, #64]\n\tldp\tx23, x24, [sp, #48]\n"
                 "\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
                 "\tldp\tx29, x30, [sp], #112\n\tret\n");
  bput(&a->cstr, "Lopo_fmt_d:\n\t.asciz \"%lld\"\nLopo_fmt_u:\n\t.asciz \"%llu\"\n");
  /* print: x0 = a string, x1 = 1 to end the line, x2 = 2 for stderr (else
   * stdout) → its every byte, through printf (or dprintf) so the output stays
   * in order with the rest: each run of bytes up to a 0 as %s, each 0 as %c */
  bput(&a->text, "\t.p2align 2\n\t.globl\t_opo_puts\n_opo_puts:\n"
                 "\tstp\tx29, x30, [sp, #-48]!\n\tmov\tx29, sp\n\tstp\tx19, x20, [sp, #16]\n"
                 "\tstp\tx21, x22, [sp, #32]\n"
                 "\tmov\tx19, x0\n\tmov\tx20, x1\n\tmov\tx21, x2\n"
                 "\tbl\t_opo_str_blen\n\tadd\tx22, x19, x0\n"          /* end */
                 "Lopo_pu_l:\n\tmov\tx9, x19\n"
                 "\tadrp\tx10, Lopo_pu_s@PAGE\n\tadd\tx10, x10, Lopo_pu_s@PAGEOFF\n"
                 "\tbl\t_opo_puts_out\n"
                 "\tmov\tx0, x19\n\tbl\t_strlen\n\tadd\tx19, x19, x0\n"
                 "\tcmp\tx19, x22\n\tb.hs\tLopo_pu_nl\n"
                 "\tmov\tx9, #0\n"                                      /* a 0 byte */
                 "\tadrp\tx10, Lopo_pu_c@PAGE\n\tadd\tx10, x10, Lopo_pu_c@PAGEOFF\n"
                 "\tbl\t_opo_puts_out\n\tadd\tx19, x19, #1\n\tb\tLopo_pu_l\n"
                 "Lopo_pu_nl:\n\tcbz\tx20, Lopo_pu_done\n\tmov\tx9, #10\n"
                 "\tadrp\tx10, Lopo_pu_c@PAGE\n\tadd\tx10, x10, Lopo_pu_c@PAGEOFF\n"
                 "\tbl\t_opo_puts_out\n"
                 "Lopo_pu_done:\n\tldp\tx21, x22, [sp, #32]\n\tldp\tx19, x20, [sp, #16]\n"
                 "\tldp\tx29, x30, [sp], #48\n\tret\n"
                 /* x9 = the value, x10 = its format, x21 = the stream */
                 "\t.p2align 2\n\t.globl\t_opo_puts_out\n_opo_puts_out:\n\tstp\tx29, x30, [sp, #-16]!\n\tmov\tx29, sp\n"
                 "\tsub\tsp, sp, #16\n\tstr\tx9, [sp]\n"
                 "\tcmp\tx21, #2\n\tb.eq\tLopo_pu_err\n"
                 "\tmov\tx0, x10\n\tbl\t_printf\n\tb\tLopo_pu_ret\n"
                 "Lopo_pu_err:\n\tmov\tx0, #2\n\tmov\tx1, x10\n\tbl\t_dprintf\n"
                 "Lopo_pu_ret:\n\tadd\tsp, sp, #16\n\tldp\tx29, x30, [sp], #16\n\tret\n");
  bput(&a->cstr, "Lopo_pu_s:\n\t.asciz \"%s\"\nLopo_pu_c:\n\t.asciz \"%c\"\n");
  /* x0 = a C string (or NULL) → a fresh copy of it */
  bput(&a->text, "\t.p2align 2\n\t.globl\t_opo_str_from_c\n_opo_str_from_c:\n"
                 "\tcbz\tx0, Lopo_sfc_out\n"
                 "\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n"
                 "\tstr\tx0, [sp, #16]\n\tbl\t_strlen\n\tstr\tx0, [sp, #24]\n"
                 "\tbl\t_opo_str_alloc\n"
                 "\tldr\tx1, [sp, #16]\n\tldr\tx2, [sp, #24]\n\tadd\tx2, x2, #1\n"
                 "\tstr\tx0, [sp, #16]\n\tbl\t_memcpy\n\tldr\tx0, [sp, #16]\n"
                 "\tldp\tx29, x30, [sp], #32\n"
                 "Lopo_sfc_out:\n\tret\n");
}

/* ------------------------------------------------------------------ */
/* Top-level declarations (§3): their storage and values, in __data    */
/* ------------------------------------------------------------------ */

/* one word of a global's data: a number, or the address of a label */
typedef struct {
  unsigned long long v;
  char *lbl;
} GWord;

/* A numeric constant as the C backend's static initializer computes it: an
 * integer while only integers are involved (comptime_eval, which also folds a
 * const, a `comp` expression or a call it can run), a double once a float is.
 * 0 when it is no constant. */
static int glob_num(Asm *a, Node *e, int *isf, long long *iv, double *dv) {
  long long ev;
  *isf = 0;
  if (e->kind == ND_FLOAT) { *isf = 1; *dv = float_value(e->tok); return 1; }
  if (e->kind == ND_CHAR) { *iv = (long long)lex_char_value(e->tok); return 1; }
  if (enum_value(a, e, &ev)) { *iv = ev; return 1; }
  CTVal c = comptime_eval(a->root, e);
  if (c.ok) { *iv = c.v; return 1; }
  if (e->kind == ND_UNARY && e->tok.kind == TOK_MINUS) {
    if (!glob_num(a, e->kids[0], isf, iv, dv) || !*isf) return 0;
    *dv = -*dv;
    return 1;
  }
  if (e->kind == ND_BINARY) {
    int lf, rf;
    long long li, ri;
    double ld, rd;
    if (!glob_num(a, e->kids[0], &lf, &li, &ld) || !glob_num(a, e->kids[1], &rf, &ri, &rd))
      return 0;
    if (!lf && !rf) return 0; /* an integer operation with no value (overflow, ÷ 0) */
    double l = lf ? ld : (double)li, r = rf ? rd : (double)ri;
    switch (e->tok.kind) {
      case TOK_PLUS: *dv = l + r; break;
      case TOK_MINUS: *dv = l - r; break;
      case TOK_STAR: *dv = l * r; break;
      case TOK_SLASH: *dv = l / r; break;
      default: return 0;
    }
    *isf = 1;
    return 1;
  }
  return 0;
}

/* a scalar of type `t` (NULL: the value's own; `wantf`, an untyped array's
 * element where another element is a float) into one word */
static int glob_scalar(Asm *a, Node *t, Node *e, int wantf, GWord *w) {
  if (!e) return 1; /* zero */
  if (type_is_string(t) || (!t && e->kind == ND_STRING)) {
    if (e->kind != ND_STRING) return 0;
    w->lbl = afmt("Lstr%d", emit_string(a, e->tok));
    return 1;
  }
  if (t && (t->kind != ND_TYPE_NAME || t->nkids)) return 0;
  int isf;
  long long iv = 0;
  double dv = 0;
  if (!glob_num(a, e, &isf, &iv, &dv)) return 0;
  if (type_is_float(t) || (!t && (isf || wantf))) {
    double d = isf ? dv : (double)iv;
    if (is_f32(type_nty(t))) d = (double)(float)d; /* an f32 holds a single's value */
    memcpy(&w->v, &d, 8);
    return 1;
  }
  if (isf) return 0;
  w->v = (unsigned long long)iv;
  return 1;
}

/* does an untyped array literal hold a float (so every element is one, §11d)? */
static int glob_lit_float(Asm *a, Node *lit) {
  for (int i = 0; i < lit->nkids; i++) {
    int isf;
    long long iv;
    double dv;
    if (glob_num(a, lit->kids[i], &isf, &iv, &dv) && isf) return 1;
  }
  return 0;
}
/* the struct an untyped array literal's elements are, or NULL */
static StructI *glob_lit_struct(Asm *a, Node *lit) {
  return lit && lit->kind == ND_ARRAYLIT && lit->nkids ? struct_find(a, value_struct(a, lit->kids[0]))
                                                        : NULL;
}

/* the n words of a value of type `t` (NULL: the value's own), at w: a struct
 * literal field by field, an array literal element by element (what it leaves
 * out stays zero, as in C), a scalar */
static int glob_fill(Asm *a, Node *t, Node *e, int wantf, GWord *w, int n) {
  StructI *s = type_struct(a, t);
  if (!s && !t && e && e->kind == ND_STRUCTLIT) s = struct_find(a, value_struct(a, e));
  if (s) {
    if (!e) return 1;
    if (e->kind != ND_STRUCTLIT || struct_find(a, value_struct(a, e)) != s) return 0;
    int pos = 0;
    struct_words(a, s);
    for (int i = 1; i < e->nkids; i++) {
      Node *f = e->kids[i];
      Node *v = f->kind == ND_FIELDINIT ? f->kids[0] : f;
      int k = f->kind == ND_FIELDINIT ? field_index(s, f->tok) : pos++;
      if (k < 0 || k >= s->nf) return 0;
      if (!glob_fill(a, s->ftype[k], v, 0, w + s->foff[k], type_words(a, s->ftype[k]))) return 0;
    }
    return 1;
  }
  if ((t && t->kind == ND_TYPE_ARRAY) || (!t && e && e->kind == ND_ARRAYLIT)) {
    if (e && e->kind != ND_ARRAYLIT) return 0;
    Node *et = t ? slice_elem_type(t) : NULL;
    StructI *es = et ? type_struct(a, et) : glob_lit_struct(a, e);
    int ew = et ? type_words(a, et) : es ? struct_words(a, es) : 1;
    int ef = !et && e && glob_lit_float(a, e);
    if (e && (long long)e->nkids * ew > n) return 0;
    for (int i = 0; e && i < e->nkids; i++)
      if (!glob_fill(a, et, e->kids[i], ef, w + i * ew, ew)) return 0;
    return 1;
  }
  if (n != 1) return 0;
  return glob_scalar(a, t, e, wantf, w);
}

/* append n words to __data: zero runs as .space, a label's address as .quad */
static void glob_emit_words(Asm *a, GWord *w, long n) {
  for (long i = 0; i < n;) {
    if (!w[i].lbl && !w[i].v) {
      long j = i;
      while (j < n && !w[j].lbl && !w[j].v) j++;
      bfmt(&a->gdata, "\t.space %ld\n", (j - i) * 8);
      i = j;
      continue;
    }
    if (w[i].lbl) {
      bfmt(&a->gdata, "\t.quad %s\n", w[i].lbl);
    } else {
      bput(&a->gdata, "\t.byte ");
      for (int b = 0; b < 8; b++)
        bfmt(&a->gdata, b ? ", %u" : "%u", (unsigned)((w[i].v >> (8 * b)) & 0xff));
      bput(&a->gdata, "\n");
    }
    i++;
  }
}

/* Lay out each top-level `let`/`var`/`const` in __data, with its value (C's
 * static initializer: a constant, a `comp` value, a call comptime can fold, a
 * literal of those), and list it for the functions to see (a->globs). One the
 * C backend refuses is refused here, in its words: a value that is no
 * constant, a type with no static form (an optional, a collection, a pointer,
 * an enum, a tagged union), a struct with no value. */
static void gen_globals(Asm *a) {
  for (int i = 0; i < a->root->nkids; i++) {
    Node *g = a->root->kids[i];
    if (g->kind != ND_VARDECL) continue;
    if (a->nglob >= 256) { unsupported(a, g->tok, "this many top-level declarations"); continue; }
    Node *t = decl_type(g), *e = vardecl_init(g);
    if (type_is_ptr(t)) continue; /* a pointer constant: its address, folded where read */
    int is_seq = (t && (t->kind == ND_TYPE_ARRAY || t->kind == ND_TYPE_SLICE)) ||
                 (!t && e && e->kind == ND_ARRAYLIT);
    StructI *s = type_struct(a, t);
    if (!s && !t && e && e->kind == ND_STRUCTLIT) s = struct_find(a, value_struct(a, e));
    Node *et = is_seq && t ? slice_elem_type(t) : NULL;
    StructI *es = et ? type_struct(a, et) : is_seq ? glob_lit_struct(a, e) : NULL;
    Node *scalar_t = is_seq ? et : t;
    if (scalar_t && !type_struct(a, scalar_t) &&
        (scalar_t->kind != ND_TYPE_NAME || scalar_t->nkids || find_kid(scalar_t, ND_TYPE_ARGS) ||
         (!numk(scalar_t->tok) && !type_is_string(scalar_t) && !type_is_bool(scalar_t)))) {
      unsupported(a, g->tok, "a top-level declaration of this type");
      continue;
    }
    if (!is_seq && !s && e && (e->kind == ND_STRUCTLIT || e->kind == ND_GENERIC ||
                               e->kind == ND_NULLLIT)) {
      unsupported(a, g->tok, "a top-level declaration of this type");
      continue;
    }
    if (s && !e) {
      unsupported(a, g->tok, "a top-level struct declared without a value");
      continue;
    }
    if (is_seq && e && e->kind != ND_ARRAYLIT) {
      unsupported(a, g->tok, "this value for a top-level array");
      continue;
    }
    long long alen = t && t->kind == ND_TYPE_ARRAY ? array_decl_len(a, t) : 0;
    if (t && t->kind == ND_TYPE_ARRAY && !alen) {
      unsupported(a, g->tok, "a top-level array whose length is not a constant");
      continue;
    }
    long long cnt = alen ? alen : (e && is_seq) ? e->nkids : 0;
    if (is_seq && e && e->nkids > cnt) {
      unsupported(a, g->tok, "more values than this array holds");
      continue;
    }
    long ew = es ? struct_words(a, es) : 1;
    long n = is_seq ? cnt * ew : s ? struct_words(a, s) : 1;
    GWord *w = calloc((size_t)(n > 0 ? n : 1), sizeof(GWord));
    int ok;
    if (!is_seq && !s && type_is_string(t) && !e) { /* zero-initialized: "" (§3) */
      Token z = g->tok;
      z.kind = TOK_STRING;
      z.start = "\"\"";
      z.len = 2;
      w[0].lbl = afmt("Lstr%d", emit_string(a, z));
      ok = 1;
    } else if (is_seq && t && t->kind == ND_TYPE_SLICE) { /* `[]T = [...]`: elements of T */
      ok = 1;
      for (int k = 0; ok && e && k < e->nkids; k++)
        ok = glob_fill(a, et, e->kids[k], 0, w + k * ew, (int)ew);
    } else {
      ok = glob_fill(a, t, e, 0, w, (int)n);
    }
    if (!ok) {
      unsupported(a, g->tok, "a top-level initializer that is not a compile-time constant");
      for (long k = 0; k < n; k++) free(w[k].lbl);
      free(w);
      continue;
    }
    Token nm = g->tok;
    bfmt(&a->gdata, "\t.p2align 3\nLglob_%.*s:\n", nm.len, nm.start);
    if (is_seq) { /* the {ptr, len} view, then the elements */
      GWord hdr[2] = {{0, NULL}, {(unsigned long long)cnt, NULL}};
      if (n) hdr[0].lbl = afmt("Lglob_%.*s_b", nm.len, nm.start);
      glob_emit_words(a, hdr, 2);
      free(hdr[0].lbl);
      if (n) bfmt(&a->gdata, "Lglob_%.*s_b:\n", nm.len, nm.start);
    }
    glob_emit_words(a, w, n);
    for (long k = 0; k < n; k++) free(w[k].lbl);
    free(w);
    a->globs[a->nglob++] = g;
  }
}

/* A `test` or `fuzz` block as a function of its own, `_opo_test_<k>` /
 * `_opo_fuzz_<k>`: a throws-void body, as C's gen_test_func makes it, so `try`
 * and `throw` work (x0 = the error, 0 when it passed) and a failed assert
 * traps; a fuzz target's `[]byte` input is its parameter. The node shares the
 * block's children (and is never freed). */
static void gen_test_block(Asm *a, Node *t, const char *name) {
  Token tk = t->tok;
  tk.kind = TOK_IDENT;
  tk.start = strdup(name);
  tk.len = (int)strlen(name);
  Node *fn = node_new(ND_FUNC, tk);
  fn->flags |= F_THROWS;
  for (int i = 0; i < t->nkids; i++)
    if (t->kids[i]->kind == ND_PARAMS || t->kids[i]->kind == ND_BLOCK) node_add(fn, t->kids[i]);
  gen_function(a, fn, (Token){0});
  gen_lambdas(a);
}
/* a fuzz target takes one `[]byte` (or `[]u8`) input, as C requires */
static int fuzz_input_ok(Node *t) {
  Node *ps = find_kid(t, ND_PARAMS);
  Node *pt = ps && ps->nkids == 1 ? decl_type(ps->kids[0]) : NULL;
  Node *et = pt && pt->kind == ND_TYPE_SLICE ? slice_elem_type(pt) : NULL;
  return et && et->kind == ND_TYPE_NAME && !et->nkids &&
         (name_is(et->tok, "byte") || name_is(et->tok, "u8"));
}
/* a test's name (its string literal's bytes) into __cstring as Lopo_tn<k> */
static void emit_test_name(Asm *a, Token name, int k) {
  int n;
  char *bytes = lex_string_bytes(name, &n);
  bfmt(&a->cstr, "Lopo_tn%d:\n\t.byte ", k);
  for (int i = 0; i < n; i++) bfmt(&a->cstr, "%u, ", (unsigned char)bytes[i]);
  bput(&a->cstr, "0\n");
  free(bytes);
}
/* The runner `main`: each test and fuzz target in source order, "ok   <name>"
 * on stdout or "FAIL <name>" on stderr, then "all N tests passed" (exit 0) or
 * "N test(s) failed" on stderr (exit 1); "no tests to run" when there are
 * none. The name is a %s argument, never the format. */
static void emit_test_main(Asm *a, Node *root) {
  int nt = 0, nf = 0, n = 0;
  for (int i = 0; i < root->nkids; i++) {
    Node *t = root->kids[i];
    if (t->kind != ND_TEST && t->kind != ND_FUZZ) continue;
    emit_test_name(a, t->tok, n++);
  }
  bput(&a->cstr, "Lopo_t_ok:\n\t.asciz \"ok   %s\\n\"\n"
                 "Lopo_t_okfz:\n\t.asciz \"ok   %s (fuzz: %d inputs)\\n\"\n"
                 "Lopo_t_fail:\n\t.asciz \"FAIL %s\\n\"\n"
                 "Lopo_t_nfail:\n\t.asciz \"%d test(s) failed\\n\"\n"
                 "Lopo_t_all:\n\t.asciz \"all %d tests passed\\n\"\n"
                 "Lopo_t_none:\n\t.asciz \"no tests to run\\n\"\n"
                 "Lopo_t_crash:\n\t.asciz \"opossum: the test crashed: %s\\n\"\n"
                 "Lopo_fz_head:\n\t.asciz \"opossum: fuzz input %d of %d failed: \\\"\"\n"
                 "Lopo_fz_tail:\n\t.asciz \"\\\" (%zu byte%s)\\n\"\n"
                 "Lopo_fz_s:\n\t.asciz \"s\"\n"
                 "Lopo_fz_none:\n\t.asciz \"\"\n");
  bput(&a->text, "\t.p2align 2\n\t.globl\t_main\n_main:\n\tstp\tx29, x30, [sp, #-32]!\n\tmov\tx29, sp\n");
  if (a->uses_args) /* a helper may read ctx.args: main's argc and argv */
    bput(&a->text, "\tadrp\tx9, _opo_argc@PAGE\n\tadd\tx9, x9, _opo_argc@PAGEOFF\n"
                   "\tsxtw\tx10, w0\n\tstr\tx10, [x9]\n\tstr\tx1, [x9, #8]\n");
  if (!n) {
    bput(&a->text, "\tadrp\tx0, Lopo_t_none@PAGE\n\tadd\tx0, x0, Lopo_t_none@PAGEOFF\n"
                   "\tbl\t_printf\n\tmov\tw0, #0\n\tldp\tx29, x30, [sp], #32\n\tret\n");
    return;
  }
  bput(&a->text, "\tstr\txzr, [x29, #16]\n"); /* the failures */
  for (int i = 0, k = 0; i < root->nkids; i++) {
    Node *t = root->kids[i];
    if (t->kind != ND_TEST && t->kind != ND_FUZZ) continue;
    int fz = t->kind == ND_FUZZ;
    char fn[48];
    snprintf(fn, sizeof fn, fz ? "_opo_fuzz_%d" : "_opo_test_%d", fz ? nf++ : nt++);
    bfmt(&a->text, "\tadrp\tx0, %s@PAGE\n\tadd\tx0, x0, %s@PAGEOFF\n\tbl\t%s\n", fn, fn,
         fz ? "_opo_run_fuzz" : "_opo_run_test");
    bfmt(&a->text, "\tcbz\tw0, Lopo_tp%d\n", k);
    bfmt(&a->text, "\tsub\tsp, sp, #16\n\tadrp\tx9, Lopo_tn%d@PAGE\n\tadd\tx9, x9, Lopo_tn%d@PAGEOFF\n"
                   "\tstr\tx9, [sp]\n\tmov\tx0, #2\n"
                   "\tadrp\tx1, Lopo_t_fail@PAGE\n\tadd\tx1, x1, Lopo_t_fail@PAGEOFF\n"
                   "\tbl\t_dprintf\n\tadd\tsp, sp, #16\n", k, k);
    bfmt(&a->text, "\tldr\tx9, [x29, #16]\n\tadd\tx9, x9, #1\n\tstr\tx9, [x29, #16]\n\tb\tLopo_tx%d\n", k);
    bfmt(&a->text, "Lopo_tp%d:\n\tsub\tsp, sp, #16\n\tadrp\tx9, Lopo_tn%d@PAGE\n"
                   "\tadd\tx9, x9, Lopo_tn%d@PAGEOFF\n\tstr\tx9, [sp]\n", k, k, k);
    if (fz) bput(&a->text, "\tmov\tx9, #16\n\tstr\tx9, [sp, #8]\n");
    bfmt(&a->text, "\tadrp\tx0, %s@PAGE\n\tadd\tx0, x0, %s@PAGEOFF\n\tbl\t_printf\n"
                   "\tadd\tsp, sp, #16\nLopo_tx%d:\n", fz ? "Lopo_t_okfz" : "Lopo_t_ok",
         fz ? "Lopo_t_okfz" : "Lopo_t_ok", k);
    k++;
  }
  bput(&a->text, "\tmov\tx0, #0\n\tbl\t_fflush\n"
                 "\tldr\tx9, [x29, #16]\n\tcbz\tx9, Lopo_t_allok\n"
                 "\tsub\tsp, sp, #16\n\tstr\tx9, [sp]\n\tmov\tx0, #2\n"
                 "\tadrp\tx1, Lopo_t_nfail@PAGE\n\tadd\tx1, x1, Lopo_t_nfail@PAGEOFF\n"
                 "\tbl\t_dprintf\n\tadd\tsp, sp, #16\n"
                 "\tmov\tw0, #1\n\tldp\tx29, x30, [sp], #32\n\tret\n"
                 "Lopo_t_allok:\n\tsub\tsp, sp, #16\n");
  mov_imm(a, "x9", n);
  bput(&a->text, "\tstr\tx9, [sp]\n"
                 "\tadrp\tx0, Lopo_t_all@PAGE\n\tadd\tx0, x0, Lopo_t_all@PAGEOFF\n"
                 "\tbl\t_printf\n\tadd\tsp, sp, #16\n"
                 "\tmov\tw0, #0\n\tldp\tx29, x30, [sp], #32\n\tret\n");
  bput(&a->text, k_test_rt);
  if (nf) {
    bput(&a->text, k_fuzz_rt_a);
    bput(&a->text, k_fuzz_rt_b);
  }
}

/* does any `x.<m>` appear under n? */
static int mentions_member(Node *n, const char *m) {
  if (!n) return 0;
  if (n->kind == ND_MEMBER && name_is(n->tok, m)) return 1;
  for (int i = 0; i < n->nkids; i++)
    if (mentions_member(n->kids[i], m)) return 1;
  return 0;
}

char *codegen_asm(Node *root, Diagnostics *out) {
  Asm *a = calloc(1, sizeof(Asm));
  a->d = out;
  a->root = root;
  /* ARC (§11a) for strings: hosted `profile app` (the default). Bare metal
   * has no heap, so every string there is a literal. */
  a->arc = !g_freestanding;
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_PROFILE) a->arc = a->arc && name_is(root->kids[i]->tok, "app");

  /* `comp if` keeps the branch its condition selects, then generics are
   * expanded into concrete specializations (both as in C) */
  codegen_lower_comptime(root);
  monomorphize(root);
  a->uses_args = mentions_member(root, "args"); /* main keeps argc and argv */
  fill_field_defaults(root); /* omitted struct fields → default / zero (F26) */

  /* i128 / u128 / f16 have no 64-bit representation: refuse, never guess */
  if (codegen_reject_wide_numerics(root, out)) { free(a); return NULL; }
  /* an attribute or `packed` this backend would ignore, `@export` included (F4) */
  if (codegen_reject_attrs(root, out, "native backend", 0)) { free(a); return NULL; }

  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_ENUM) {
      if (is_tagged_enum(root->kids[i])) record_tagged(a, root->kids[i]);
      else record_enum(a, root->kids[i]);
    }
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_STRUCT) record_struct(a, root->kids[i]);
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_EXTEND) record_extend(a, root->kids[i]);
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_ERRORSET) record_errorset(a, root->kids[i]);
  collect_error_refs(a, root); /* variants thrown without a declared error set */
  a->addr_in_agg = takes_agg_addr(root, 0);

  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind != ND_FUNC || a->nfn >= 128) continue;
    Node *ret = find_kid(it, ND_RET);
    a->fnames[a->nfn] = it->tok;
    a->fret_str[a->nfn] = ret && type_is_string(ret->kids[0]);
    a->fret_float[a->nfn] = ret && type_is_float(ret->kids[0]);
    a->fret_bool[a->nfn] = ret && type_is_bool(ret->kids[0]);
    a->fret_opt[a->nfn] = ret && type_is_optional(ret->kids[0]);
    a->fret_type[a->nfn] = ret ? ret->kids[0] : NULL;
    a->fret_nty[a->nfn] = ret ? type_nty(ret->kids[0]) : (Token){0};
    a->fret_optn[a->nfn] = ret ? opt_payload_nty(ret->kids[0]) : (Token){0};
    Node *ps = find_kid(it, ND_PARAMS);
    int np = ps ? ps->nkids : 0;
    a->fnp[a->nfn] = np;
    for (int k = 0; k < np && k < 8; k++)
      a->fpf[a->nfn][k] = type_is_float(decl_type(ps->kids[k])) ||
                          type_is_float_opt(decl_type(ps->kids[k]));
    a->nfn++;
  }

  gen_globals(a); /* the top-level declarations' data */

  bput(&a->text, "\t.text\n");
  /* freestanding runtime: _start (entry, sets SP, points VBAR_EL1 at the
   * exception vectors, turns on the FP/SIMD unit, calls _main, then halts),
   * the UART puts helper (writes a NUL-terminated string to the PL011 at
   * 0x0900_0000, the QEMU `virt` serial port) and the exception handler (see
   * emit_exception_vectors).
   * The CPU comes out of reset with CPACR_EL1.FPEN = 0, so every FP/SIMD
   * instruction traps: the first float operation took an exception and the
   * image hung after its earlier output. FPEN = 0b11 (bits 21:20) stops the
   * trap at EL1 and EL0; the isb makes the write take effect before main. */
  if (g_freestanding) {
    bfmt(&a->text, "\t.globl\t_start\n_start:\n\tmovz\tx0, #%#llx, lsl #16\n", /* SP = 0x40200000 */
         OPO_BARE_STACK_TOP >> 16);                                            /* (QEMU virt RAM) */
    bput(&a->text,
      "\tmov\tsp, x0\n"
      "\tadrp\tx0, Lopo_vectors@PAGE\n"  /* a CPU exception reports itself */
      "\tadd\tx0, x0, Lopo_vectors@PAGEOFF\n"
      "\tmsr\tvbar_el1, x0\n"
      "\tmovz\tx0, #0x30, lsl #16\n"     /* CPACR_EL1.FPEN = 0b11 */
      "\tmsr\tcpacr_el1, x0\n"
      "\tisb\n"
      "\tbl\t_main\n"
      "Lopo_halt:\n\tb\tLopo_halt\n"
      "\t.globl\t_opo_uart_puts\n_opo_uart_puts:\n"
      "\tmovz\tx1, #0x0900, lsl #16\n"   /* x1 = 0x09000000 UART data register */
      "Lopo_puts:\n"
      "\tldrb\tw2, [x0], #1\n"
      "\tcbz\tw2, Lopo_puts_done\n"
      "\tstrb\tw2, [x1]\n"
      "\tb\tLopo_puts\n"
      "Lopo_puts_done:\n\tret\n");
    emit_exception_vectors(a);
  }
  /* struct methods, and those an `extend` adds to a struct or an enum */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind != ND_STRUCT && it->kind != ND_EXTEND) continue;
    if (it->kind == ND_EXTEND && !extend_target_ok(a, it->tok)) continue;
    for (int j = 0; j < it->nkids; j++)
      if (it->kids[j]->kind == ND_FUNC) {
        gen_function(a, it->kids[j], it->tok);
        gen_lambdas(a);
      }
  }
  /* free functions, main last */
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && !name_is(root->kids[i]->tok, "main") &&
        !codegen_is_extern_decl(root->kids[i])) { /* defined outside (F34) */
      gen_function(a, root->kids[i], (Token){0});
      gen_lambdas(a);
    }
  /* the test runner (§18) is `main` under `opo test --native`, and for a
   * file with tests or fuzz targets and no `main` of its own, as in C */
  int ntests = 0, nfuzz = 0, has_main = 0;
  for (int i = 0; i < root->nkids; i++) {
    if (root->kids[i]->kind == ND_TEST) ntests++;
    else if (root->kids[i]->kind == ND_FUZZ) nfuzz++;
    else if (root->kids[i]->kind == ND_FUNC && name_is(root->kids[i]->tok, "main")) has_main = 1;
  }
  int runner = g_asm_test || (!has_main && ntests + nfuzz > 0);
  if (runner && g_freestanding) { /* no fork, no stdout: at the first test */
    for (int i = 0; i < root->nkids; i++)
      if (root->kids[i]->kind == ND_TEST || root->kids[i]->kind == ND_FUZZ) {
        unsupported(a, root->kids[i]->tok, "tests in a freestanding program");
        break;
      }
    runner = 0;
  }
  if (!g_asm_test || !runner)
    for (int i = 0; i < root->nkids; i++)
      if (root->kids[i]->kind == ND_FUNC && name_is(root->kids[i]->tok, "main")) {
        gen_function(a, root->kids[i], (Token){0});
        gen_lambdas(a);
      }
  if (runner) {
    for (int i = 0, kt = 0, kf = 0; i < root->nkids; i++) {
      Node *t = root->kids[i];
      char name[48];
      if (t->kind == ND_TEST) {
        snprintf(name, sizeof name, "opo_test_%d", kt++);
        if (t->flags & F_FORALL) unsupported(a, t->tok, "a property-based `forall` test");
        else gen_test_block(a, t, name);
      } else if (t->kind == ND_FUZZ) {
        snprintf(name, sizeof name, "opo_fuzz_%d", kf++);
        if (!fuzz_input_ok(t)) unsupported(a, t->tok, "a fuzz target that does not take one `[]byte` input");
        else gen_test_block(a, t, name);
      }
    }
    emit_test_main(a, root);
  }
  if (a->used_g && !g_freestanding) bput(&a->text, k_hosted_g_rt);
  /* the bounds-trap reporters (bare metal prints its numbers itself) */
  if (a->used_bounds) {
    bput(&a->text, g_freestanding ? k_bounds_rt_bare : k_bounds_rt_hosted);
    if (g_freestanding) {
      a->used_bare_int = 1;
      bput(&a->cstr, "Lopo_bmsg_index:\n\t.asciz \"opossum: index \"\n"
                     "Lopo_bmsg_slice:\n\t.asciz \"opossum: slice [\"\n"
                     "Lopo_bmsg_dots:\n\t.asciz \"..\"\n"
                     "Lopo_bmsg_close:\n\t.asciz \"]\"\n"
                     "Lopo_bmsg_len:\n\t.asciz \" out of bounds for length \"\n"
                     "Lopo_bmsg_at:\n\t.asciz \" at \"\n"
                     "Lopo_bmsg_nl:\n\t.asciz \"\\n\"\n");
    } else {
      bput(&a->cstr, "Lopo_bfmt_index:\n\t.asciz \"opossum: index %lld out of bounds for "
                     "length %lld at %s\\n\"\n"
                     "Lopo_bfmt_slice:\n\t.asciz \"opossum: slice [%lld..%lld] out of bounds "
                     "for length %lld at %s\\n\"\n");
    }
  }
  /* bare metal: the decimal and %g printers, if anything printed a number */
  if (g_freestanding && a->used_bare_int) bput(&a->text, k_bare_int_rt);
  /* bare metal has no libc: string `==`, ordering and a string switch call
   * this strcmp (bytewise, the difference of the first unequal bytes) */
  if (g_freestanding && a->used_strcmp)
    bput(&a->text,
         "\t.globl\t_strcmp\n_strcmp:\n"
         "Lopo_strcmp:\n"
         "\tldrb\tw2, [x0], #1\n"
         "\tldrb\tw3, [x1], #1\n"
         "\tcmp\tx2, x3\n"
         "\tb.ne\tLopo_strcmp_end\n"
         "\tcbz\tx2, Lopo_strcmp_end\n"
         "\tb\tLopo_strcmp\n"
         "Lopo_strcmp_end:\n"
         "\tsub\tx0, x2, x3\n\tret\n");
  if (g_freestanding && a->used_bare_float) bput(&a->text, k_bare_float_rt);

  if (a->used_collrt) emit_coll_runtime(a);
  if (a->used_strrt) emit_str_runtime(a);
  /* rodata: printf format strings + collected string literals */
  Buf out_buf = {0};
  bput(&out_buf, a->text.s ? a->text.s : "");
  bput(&out_buf, "\t.section __TEXT,__cstring,cstring_literals\n");
  if (!g_freestanding) { /* printf format literals — hosted only */
    bput(&out_buf, "Lfmt0:\n\t.asciz \"%lld\"\n");
    bput(&out_buf, "Lfmt1:\n\t.asciz \"%lld\\n\"\n");
    bput(&out_buf, "Lfmt2:\n\t.asciz \"%s\"\n");
    bput(&out_buf, "Lfmt3:\n\t.asciz \"%s\\n\"\n");
    bput(&out_buf, "Lfmt4:\n\t.asciz \"%g\"\n");
    bput(&out_buf, "Lfmt5:\n\t.asciz \"%g\\n\"\n");
    bput(&out_buf, "Lfmt6:\n\t.asciz \"%llu\"\n");
    bput(&out_buf, "Lfmt7:\n\t.asciz \"%llu\\n\"\n");
  }
  if (a->used_format || a->used_bool) {
    bput(&out_buf, "Ltrue:\n\t.asciz \"true\"\n");
    bput(&out_buf, "Lfalse:\n\t.asciz \"false\"\n");
  }
  if (a->used_errname) {
    bput(&out_buf, "Lerrname0:\n\t.asciz \"error\"\n");
    for (int i = 0; i < a->nerr; i++)
      bfmt(&out_buf, "Lerrname%d:\n\t.asciz \"%.*s\"\n", i + 1, a->errs[i].len, a->errs[i].start);
  }
  if (a->cstr.s) bput(&out_buf, a->cstr.s);
  if (a->sdata.n || a->used_strrt) { /* immortal literals, and the live count */
    bput(&out_buf, "\t.section __DATA,__data\n");
    if (a->sdata.s) bput(&out_buf, a->sdata.s);
    if (a->used_strrt) bput(&out_buf, "\t.p2align 3\n_opo_str_live:\n\t.space 8\n");
  }
  if (a->used_coll || a->used_collrt) /* the live List and Map count (collLive) */
    bput(&out_buf, "\t.section __DATA,__data\n\t.p2align 3\n_opo_coll_live:\n\t.space 8\n");
  if (a->used_collrt || (a->uses_args && !g_freestanding)) /* main's argc and argv (ctx.args) */
    bput(&out_buf, "\t.section __DATA,__data\n\t.p2align 3\n_opo_argc:\n\t.space 16\n");
  if (a->used_errname) {
    bput(&out_buf, "\t.section __DATA,__data\n\t.p2align 3\n_opo_errnames:\n");
    bput(&out_buf, "\t.quad Lerrname0\n");
    for (int i = 0; i < a->nerr; i++) bfmt(&out_buf, "\t.quad Lerrname%d\n", i + 1);
    /* a builtin's failure (toInt, readAll) is code 1: with no error declared
     * the C backend names it "error" */
    if (!a->nerr) bput(&out_buf, "\t.quad Lerrname0\n");
  }
  if (a->gdata.n) { /* the top-level declarations */
    bput(&out_buf, "\t.section __DATA,__data\n");
    bput(&out_buf, a->gdata.s);
  }
  /* bare metal: the bottom of the stack is the first byte past the image —
   * __data is laid out last, and this is its last line (see emit_prologue) */
  if (runner && nfuzz) bput(&out_buf, k_fuzz_fixed); /* the fuzz inputs */
  if (g_freestanding && a->used_bare_float) /* %g's exact rounding (Lopo_gx) */
    bput(&out_buf, "\t.section __DATA,__data\n\t.p2align 3\nLopo_g_bn:\n\t.space 640\n");
  if (g_freestanding)
    bput(&out_buf, "\t.section __DATA,__data\n\t.p2align 3\n_opo_stack_bottom:\n");

  int had = a->had_error || out->error_count > 0;
  for (int i = 0; i < a->ndefer; i++) free(a->defer_vis[i]);
  free(a->text.s);
  free(a->cstr.s);
  free(a->cold.s);
  free(a->sdata.s);
  free(a->gdata.s);
  free(a);
  if (had) { free(out_buf.s); return NULL; }
  return out_buf.s;
}
