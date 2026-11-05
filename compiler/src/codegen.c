#include "codegen.h"
#include "comptime.h"
#include "lexer.h"
#include "mono.h"
#include "num.h"

#include <stdarg.h>

/* when set, codegen emits a test-runner main (running `test` blocks) instead of
 * the user's main — see `opo test`. */
static int g_test_mode = 0;
void codegen_set_test_mode(int on) { g_test_mode = on; }
#include <stdint.h>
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
/* splice `l` bytes into the buffer at offset `at` (text after it moves up) */
static void buf_insert(Buf *b, size_t at, const char *s, size_t l) {
  if (!l) return;
  buf_reserve(b, l);
  memmove(b->s + at + l, b->s + at, b->n - at + 1);
  memcpy(b->s + at, s, l);
  b->n += l;
}
/* Words C reserves that opossum does not: `default`, `int`, `static`, the
 * fixed-width typedefs the runtime uses, ... A field or local named after one
 * emitted `long long default;`, which clang rejects. An identifier that
 * collides gets a trailing underscore — at its declaration and at every use,
 * since every opossum identifier reaches C through bemit_tok. */
static int c_reserved_word(Token t) {
  static const char *words[] = {
      "auto",     "case",     "char",     "default",  "do",       "double",
      "extern",   "float",    "goto",     "inline",   "int",      "long",
      "register", "restrict", "short",    "signed",   "sizeof",   "static",
      "typedef",  "unsigned", "void",     "bool",     "size_t",   "ssize_t",
      "ptrdiff_t","wchar_t",  "va_list",  "int8_t",   "int16_t",  "int32_t",
      "int64_t",  "uint8_t",  "uint16_t", "uint32_t", "uint64_t", "complex",
      "_Bool",    "_Atomic",  "_Generic", "_Noreturn","_Thread_local",
  };
  if (t.kind != TOK_IDENT) return 0; /* literals and keywords pass through */
  for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
    size_t n = strlen(words[i]);
    if ((size_t)t.len == n && memcmp(t.start, words[i], n) == 0) return 1;
  }
  return 0;
}

static void bemit_tok(Buf *b, Token t) {
  int esc = c_reserved_word(t);
  buf_reserve(b, (size_t)t.len + (esc ? 1u : 0u));
  memcpy(b->s + b->n, t.start, (size_t)t.len);
  b->n += (size_t)t.len;
  if (esc) b->s[b->n++] = '_';
  b->s[b->n] = '\0';
}

/* Rewrite an opossum numeric literal into text C accepts, preserving its value:
   `1_000_000` → `1000000`, `0o755` → `0755`, `0b1010` → `0xa`, `0xFF` → `0xff`.
   A literal of any length reads correctly — leading zeros, separators and a
   long fraction or exponent included (F43) — so a float is written back as the
   shortest decimal that is the same double. Returns 0 for an integer literal
   wider than 64 bits, which has no C spelling. */
static int norm_num_lit(Token t, char *out, size_t cap) {
  if (t.kind == TOK_FLOAT) {
    num_float_text(num_lit_f64(t.start, t.len), out, (int)cap);
    return 1;
  }
  uint64_t v;
  if (!num_lit_u64(t.start, t.len, &v)) return 0;
  int base = 10;
  if (t.len > 2 && t.start[0] == '0') {
    char p = t.start[1];
    if (p == 'x' || p == 'X' || p == 'b' || p == 'B') base = 16;
    else if (p == 'o' || p == 'O') base = 8;
  }
  /* the base is kept, which keeps the C type C gives the literal; a decimal
     above INT64_MAX (a u64 such as 18446744073709551615) is spelled unsigned
     so C neither warns nor guesses its type */
  if (base == 16) snprintf(out, cap, "0x%llx", (unsigned long long)v);
  else if (base == 8) snprintf(out, cap, "0%llo", (unsigned long long)v);
  else snprintf(out, cap, v > 9223372036854775807ULL ? "%lluULL" : "%llu",
                (unsigned long long)v);
  return 1;
}
/* emit bytes as the inside of a C string literal (no quotes): everything that
 * is not plain printable ASCII becomes a 3-digit octal escape, so the C
 * compiler sees exactly these bytes whatever follows */
static void bemit_cbytes(Buf *b, const char *s, int n) {
  char esc[8];
  for (int i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"' || c == '\\') { esc[0] = '\\'; esc[1] = (char)c; esc[2] = 0; }
    else if (c == '\n') { esc[0] = '\\'; esc[1] = 'n'; esc[2] = 0; }
    else if (c < 0x20 || c >= 0x7F || c == '?') snprintf(esc, sizeof(esc), "\\%03o", c);
    else { esc[0] = (char)c; esc[1] = 0; }
    bemit(b, esc);
  }
}
/* a string literal token as a C string literal: opossum escapes (\u{X} ...)
 * decoded to UTF-8, then re-escaped for C */
static void bemit_strlit(Buf *b, Token t) {
  int n;
  char *bytes = lex_string_bytes(t, &n);
  bemit(b, "\"");
  bemit_cbytes(b, bytes, n);
  bemit(b, "\"");
  free(bytes);
}
/* forward: the string literal as a value — an immortal string with a header */
typedef struct Gen Gen;
static void gen_str_lit(Gen *g, const char *bytes, int n);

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
  Token slice_elem; /* element type name (len 0 if not a slice/array of T) */
  int is_err;       /* 1 if this binds an error code (a `catch (e)` capture) */
  Token nty;        /* sized numeric type (i8..u64, f32, f64; byte → u8), len 0 if untyped */
  Node *tnode;      /* the declared type node, when there is one. A single
                     * element token cannot describe `List<List<i64>>`, so
                     * nested collections read their element off this. */
  int clos;         /* a capturing-lambda local: 1 + its index into closlam/
                     * closenv (0 otherwise). Kept on the binding, not in a
                     * table keyed by name, so a same-named sibling is not it. */
  long long arrlen; /* N when the binding holds a `[N]T` value: an array, not
                     * a slice view, so a copy of it copies the elements (§5) */
  int owns;         /* ARC (§11a): the binding holds references of its own and
                     * releases them where it goes out of scope — OWN_STR, a
                     * string; OWN_OPTSTR, a `string?`; OWN_STRUCT, the
                     * strings inside a struct value (0: borrowed or no strings) */
  char alias[16];   /* a pointer to it, declared where a later binding hides
                     * its name, so an exit there can still release it */
} Binding;
enum { OWN_NONE, OWN_STR, OWN_OPTSTR, OWN_STRUCT };

typedef struct {
  Token name;
  Ty ty;
  Node *type; /* the field's type node (for collections/optionals/slices) */
  int is_box;  /* 1 if the field is a Box (ARC-managed) */
  int is_weak; /* 1 if a `weak` field (doesn't retain — breaks cycles, §11a) */
} FieldInfo;

typedef struct {
  Token name;
  int has_self, self_ptr;
  int nargs;      /* parameters after the receiver — what a call must pass */
  Ty ret;
  Node *ret_type; /* return type node (NULL if void) — for struct/optional info */
  int throws;     /* the method is declared `throws` */
  int res_void;   /* throws but returns no value (int result: 0 ok / err code) */
  Token res_name; /* success type name for Res_<name> (len 0 if none) */
} MethodInfo;

/* A dropped declaration means later inference silently guesses: a field past
 * the end of this table printed as an empty string instead of its value. Every
 * table that fills up now reports E9001 instead (see the record_* functions). */
#define GEN_MAX_FIELDS 256

typedef struct {
  Token name;
  FieldInfo fields[GEN_MAX_FIELDS];
  int nfields;
  MethodInfo methods[256];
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
  Node *decl;     /* the ND_FUNC node (for param types at call sites) */
} FuncInfo;

typedef struct {
  Token name;
  Node *type;
} ResInfo;

struct Gen {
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
  Token cur_struct;   /* the struct type of the method currently being emitted */
  Token ret_opt;      /* element type if the current function returns an optional */
  int cur_throw_kind; /* 0 = non-throwing, 1 = throws void, 2 = throws value */
  Token cur_res_name; /* success type name of the current throwing function */
  Node *cur_ret_type; /* return type node of the current function (NULL if void) */
  long long cur_sret; /* N when it returns `[N]T` through `__opo_sret` */
  Node *defers[64];   /* deferred statements registered in the current function */
  int defer_err[64];  /* 1 if the corresponding entry is an errdefer */
  int defer_nvars[64]; /* how many bindings were in scope where it was written */
  int ndefer;
  int in_main;        /* emitting main()'s body */
  /* appended to the name a signature declares: the body of a function with
   * `ensures` clauses is `<name>__ens`, under its checking wrapper (§17) */
  const char *sig_suffix;
  int tmp;            /* counter for generated temporaries */
  int profile_app;    /* 1 if `profile app` → ARC is on (§11a) */
  Token boxes[64];    /* refcounted heap-box locals in the current function */
  int nbox;
  Token boxholders[64]; /* struct locals holding Box fields (release at scope) */
  int nboxholder;
  Token freecolls[64];  /* List/Map locals that don't escape → free at scope exit */
  int nfreecoll;
  Node *lambdas[64];    /* lambdas assigned to locals → hoisted to C functions */
  char lamname[64][24];
  int nlam;
  Token lamcap[64][8];  /* captured (free) variables per lambda — closures */
  int lamncap[64];
  const Token *cur_caps; /* captures of the lambda body being emitted (or NULL) */
  int cur_ncap;
  Token closloc[64];    /* locals bound to a capturing lambda */
  int closlam[64];      /* → index into lambdas[] */
  char closenv[64][40]; /* → the C name of its heap-allocated env */
  int nclos;
  Token gconst[64];     /* top-level const names + their scalar type */
  Ty gconst_ty[64];
  Token gconst_nty[64]; /* ...and their sized numeric type (len 0 if untyped) */
  int ngconst;
  Binding gbind[64];    /* aggregate globals (arrays, structs) — seeded into
                         * every function body so indexing, `.len`, `for`-in and
                         * field access resolve the same way a local's do */
  int ngbind;
  Node *root;           /* the program root — for comptime const/func lookup */
  Token lit_elem;       /* declared element type for the array literal about to be
                         * emitted (`let xs: []u8 = [..]`), consumed by it */
  /* enclosing loops of the function being emitted — labels and `loop` as a
   * value (§8). C has no labeled break, so a jump that leaves more than the
   * innermost loop becomes a `goto` to a label this frame owns. */
  struct {
    Token label;  /* the loop's declared label (len 0 if unlabeled) */
    int brk_id;   /* id of the `goto` label placed after the loop, or -1 */
    int cont_id;  /* id of the one placed at the end of its body, or -1 */
    int isval;    /* a `loop` in value position: `break v` fills `slot` */
    int sown;     /* ...with a string: `break v` hands over a reference */
    int nsel;     /* g->nsel when the frame was pushed */
    int nvars0;   /* g->nvars when it was pushed: what a jump out releases */
    char slot[24]; /* the C temporary holding its value (isval only) */
  } loops[32];
  int nloops;
  int nsel;             /* select poll loops open here — plain `break` can't cross one */
  /* Declarations hoisted to the top of the C function being emitted: storage
   * a call site needs for the whole activation (a returned `[N]T`). They are
   * collected in `hoist` and spliced in at `hoist_at` when the body is done. */
  Buf hoist;
  size_t hoist_at;
  int hoist_on;
  Node *arr_ctx;        /* a call returning `[N]T` whose consumer copies or only
                         * reads the result before the function returns: it may
                         * use frame storage instead of a heap copy */
  /* --- ARC for strings (§11a) ---
   * smode says what the consumer of the next gen_expr needs from a string:
   * SM_OWN (the default) a reference of its own, which it keeps — a borrowed
   * value is retained, so a consumer this file knows nothing about leaks
   * rather than dangles; SM_BORROW only a value that lives to the end of the
   * statement — a fresh string becomes a statement temporary; SM_RAW the
   * expression exactly as written (an lvalue, or a caller that wraps it). */
  int smode;
  int tmps_ok;          /* statement temporaries can be hoisted here */
  int nslot;            /* `__st[0..nslot)`: this function's temporaries */
  int pend[512];        /* temporaries of the statements being emitted */
  int npend;
  Buf lits;             /* immortal string literals, spliced in after the runtime */
  char **litv;          /* ...their bytes (deduplicated) */
  int *litl;
  int nlit, litcap;
};
enum { SM_OWN, SM_BORROW, SM_RAW };

static Token mk_tok(const char *lit); /* an identifier token for a literal name */

static int name_is(Token t, const char *w) {
  size_t l = strlen(w);
  return (size_t)t.len == l && memcmp(t.start, w, l) == 0;
}
static int tok_eq(Token a, Token b) {
  return a.len == b.len && a.len > 0 &&
         memcmp(a.start, b.start, (size_t)a.len) == 0;
}

/* --- ARC box tracking (current function) --- */
static int is_box_local(Gen *g, Token name) {
  for (int i = 0; i < g->nbox; i++)
    if (name.len == g->boxes[i].len && name.len > 0 &&
        memcmp(name.start, g->boxes[i].start, (size_t)name.len) == 0)
      return 1;
  return 0;
}
static void box_add(Gen *g, Token name) {
  if (g->nbox < 64) g->boxes[g->nbox++] = name;
}
/* is `init` a Box.new(...) constructor call? */
static int is_box_new(Node *init) {
  return init && init->kind == ND_CALL && init->kids[0]->kind == ND_MEMBER &&
         init->kids[0]->kids[0]->kind == ND_IDENT &&
         name_is(init->kids[0]->kids[0]->tok, "Box") &&
         name_is(init->kids[0]->tok, "new");
}
static FuncInfo *func_info(Gen *g, Token name); /* fwd */
static int tokset_has(const Token *set, int n, Token t); /* fwd */
/* is `init` a call to a free function that returns a Box? (ownership transfers) */
static int call_returns_box(Gen *g, Node *init) {
  if (!init || init->kind != ND_CALL || init->kids[0]->kind != ND_IDENT) return 0;
  FuncInfo *fi = func_info(g, init->kids[0]->tok);
  return fi && fi->res_name.len && name_is(fi->res_name, "Box");
}

/* A string literal as a value: an immortal string whose header precedes its
 * bytes, defined once at file scope (and shared by every use of the same
 * bytes), so retain and release see the header and leave it alone. A plain C
 * literal has no header: reading one before it is outside the object. */
static void gen_str_lit(Gen *g, const char *bytes, int n) {
  int id = -1;
  for (int i = 0; i < g->nlit && id < 0; i++)
    if (g->litl[i] == n && memcmp(g->litv[i], bytes, (size_t)n) == 0) id = i;
  if (id < 0) {
    if (g->nlit == g->litcap) {
      g->litcap = g->litcap ? g->litcap * 2 : 64;
      g->litv = realloc(g->litv, sizeof(char *) * (size_t)g->litcap);
      g->litl = realloc(g->litl, sizeof(int) * (size_t)g->litcap);
    }
    id = g->nlit++;
    g->litv[id] = malloc((size_t)n + 1);
    memcpy(g->litv[id], bytes, (size_t)n);
    g->litl[id] = n;
    char hd[160];
    snprintf(hd, sizeof(hd),
             "static const struct { OpoStrHdr h; char s[%d]; } __opo_lit%d = { OPO_STR_LIT(%d), \"",
             n + 1, id, n);
    bemit(&g->lits, hd);
    bemit_cbytes(&g->lits, bytes, n);
    bemit(&g->lits, "\" };\n");
  }
  char ref[40];
  snprintf(ref, sizeof(ref), "__opo_lit%d.s", id);
  bemit(&g->out, ref);
}
static void gen_str_lit_tok(Gen *g, Token t) {
  int n;
  char *bytes = lex_string_bytes(t, &n);
  gen_str_lit(g, bytes, n);
  free(bytes);
}

/* `"<file>:<line>:<col>"`, a C string literal naming the opossum source a
 * trap fired in. A token inside an imported module names that module's file,
 * not the program's (diag_file_of). Every runtime trap takes its location this
 * way: overflow, conversion, bounds, `repeat`. */
static void emit_trap_loc(Gen *g, Token at) {
  const char *p = diag_file_of(at.start);
  if (!p) p = (g->d && g->d->path) ? g->d->path : "<input>";
  bemit(&g->out, "\"");
  for (; *p; p++) {
    char s[2] = {*p, 0};
    if (*p == '"' || *p == '\\') bemit(&g->out, "\\");
    bemit(&g->out, s);
  }
  char b[32];
  snprintf(b, sizeof(b), ":%d:%d\"", at.line, at.col);
  bemit(&g->out, b);
}
static void unsupported(Gen *g, Token at, const char *what) {
  diag_add(g->d, DIAG_ERROR, CODEGEN_E_UNSUPPORTED, at,
           "code generation does not support %s yet", what);
}

int codegen_is_extern_decl(Node *fn) {
  if (!fn || fn->kind != ND_FUNC) return 0;
  int ext = 0;
  for (int i = 0; i < fn->nkids; i++) {
    if (fn->kids[i]->kind == ND_BLOCK) return 0;
    if (fn->kids[i]->kind == ND_ATTR && fn->kids[i]->tok.len == 6 &&
        memcmp(fn->kids[i]->tok.start, "extern", 6) == 0)
      ext = 1;
  }
  return ext;
}

/* F4: the attributes a backend acts on. `@extern` on a body-less function is
 * lowered by both, `@inline` on a function is a hint either may ignore, and
 * `@noreturn` on a function whose result is `never` only says what sema
 * already checks (`@extern var`, or `@extern` on a function with a body, was
 * ignored like the rest). `@export("sym")` is
 * lowered where `exports` is set (the C backend gives the function that
 * symbol). Every other attribute was parsed and ignored: `@align(4096)` did
 * not align, `@section` placed nothing, `@naked` kept the prologue and
 * `@interrupt` returned with a plain `ret`. And a `packed struct` got the
 * ordinary padded layout, so the spec's PageEntry segfaulted. Each is
 * reported (`who` says which backend) at the attribute, or at the struct,
 * until it is implemented; returns how many. */
static int attr_is(Node *a, const char *name) {
  return a->kind == ND_ATTR && name_is(a->tok, name);
}
/* the symbol of `@export("sym")`, or {0} when the argument is not one string
 * literal spelling a plain symbol name */
static Token export_symbol(Node *attr) {
  Token none = {0};
  if (attr->nkids != 1 || attr->kids[0]->kind != ND_RAW) return none;
  Token t = attr->kids[0]->tok;
  if (t.kind != TOK_STRING || t.len < 3) return none;
  for (int i = 1; i < t.len - 1; i++) {
    char c = t.start[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
          c == '_' || c == '.' || c == '$'))
      return none;
  }
  t.start += 1;
  t.len -= 2;
  return t;
}
static int returns_never(Node *fn) {
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_RET && fn->kids[i]->nkids &&
        fn->kids[i]->kids[0]->kind == ND_TYPE_NAME && name_is(fn->kids[i]->kids[0]->tok, "never"))
      return 1;
  return 0;
}
int codegen_reject_attrs(Node *root, Diagnostics *out, const char *who, int exports) {
  int bad = 0;
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind == ND_STRUCT && (it->flags & F_PACKED)) {
      diag_add(out, DIAG_ERROR, CODEGEN_E_UNSUPPORTED, it->tok,
               "%s does not support a `packed struct` yet (its fields would get the "
               "ordinary, padded layout)", who);
      bad++;
    }
    for (int k = 0; k < it->nkids; k++) {
      Node *a = it->kids[k];
      if (a->kind != ND_ATTR) continue;
      if (attr_is(a, "extern") && codegen_is_extern_decl(it)) continue; /* body-less */
      if (attr_is(a, "inline") && it->kind == ND_FUNC) continue;
      if (attr_is(a, "noreturn") && it->kind == ND_FUNC && returns_never(it)) continue;
      if (attr_is(a, "export") && exports && it->kind == ND_FUNC && !name_is(it->tok, "main") &&
          export_symbol(a).len)
        continue;
      diag_add(out, DIAG_ERROR, CODEGEN_E_UNSUPPORTED, a->tok,
               "%s does not support the `@%.*s` attribute%s yet", who, a->tok.len, a->tok.start,
               attr_is(a, "noreturn") ? " on a function whose result is not `never`"
               : attr_is(a, "export") && exports ? " here (only `@export(\"symbol\")` on a "
                                                   "function other than main)"
               : attr_is(a, "extern") ? " here (only on a function declared without a body)"
               : attr_is(a, "inline") ? " here (only on a function)"
               : "");
      bad++;
    }
    /* a method's attributes (the parser keeps them now): `@inline` is a hint
     * and `@noreturn` on a `never` method says what sema checks; no backend
     * lowers any other on a method (`@export("k")` was ignored) */
    if (it->kind != ND_STRUCT && it->kind != ND_EXTEND) continue;
    for (int m = 0; m < it->nkids; m++) {
      Node *fn = it->kids[m];
      for (int k = 0; k < fn->nkids; k++) {
        Node *a = fn->kids[k];
        if (a->kind != ND_ATTR) continue;
        if (fn->kind == ND_FUNC &&
            (attr_is(a, "inline") || (attr_is(a, "noreturn") && returns_never(fn))))
          continue;
        /* nothing lowers one on a field or a member binding (`@align(8) x`) */
        diag_add(out, DIAG_ERROR, CODEGEN_E_UNSUPPORTED, a->tok,
                 "%s does not support the `@%.*s` attribute on a %s yet", who, a->tok.len,
                 a->tok.start, fn->kind == ND_FUNC ? "method" : fn->kind == ND_FIELD ? "field"
                                                                : "member binding");
        bad++;
      }
    }
  }
  return bad;
}

/* §5 lists i128, u128 and f16, but no backend can represent one: the emitted C
 * computes every sized integer through uint64_t and printf has no conversion
 * for a 128-bit value, and the native backend holds every integer in a 64-bit
 * x-register and every float in a d-register. Silently answering in 64 bits (or
 * in double) is exactly the wrong-answer failure this project guards against,
 * so every use is reported. Both backends call this — see codegen.h. */
static const char *wide_num_name(Token t) {
  if (name_is(t, "i128")) return "i128";
  if (name_is(t, "u128")) return "u128";
  if (name_is(t, "f16")) return "f16";
  return NULL;
}
/* An integer of any other width, `i3` or `u10` (§15's packed fields), is the
 * same failure: the backends held one in 64 bits with no range check, so
 * `let y: i3 = 100` printed 100 natively (F52) and the C backend refused it
 * only where clang happened to reject the C. A name the program declares as
 * a type of its own is not one. */
static int odd_width_int(Token t) {
  if (t.len < 2 || t.len > 4 || (t.start[0] != 'i' && t.start[0] != 'u')) return 0;
  int w = 0;
  for (int i = 1; i < t.len; i++) {
    if (t.start[i] < '0' || t.start[i] > '9') return 0;
    w = w * 10 + (t.start[i] - '0');
  }
  if (t.start[1] == '0' || w == 0) return 0;
  return w != 8 && w != 16 && w != 32 && w != 64 && w != 128;
}
static int declares_type(Node *root, Token t) {
  for (int i = 0; i < root->nkids; i++) {
    NodeKind k = root->kids[i]->kind;
    if ((k == ND_STRUCT || k == ND_ENUM || k == ND_UNION || k == ND_ERRORSET || k == ND_PROTOCOL) &&
        root->kids[i]->tok.len == t.len && memcmp(root->kids[i]->tok.start, t.start, (size_t)t.len) == 0)
      return 1;
  }
  return 0;
}
static int reject_wide(Node *root, Node *n, Diagnostics *out) {
  if (!n) return 0;
  const char *w = NULL;
  Token at = n->tok, name = {0};
  if (n->kind == ND_TYPE_NAME) {
    w = wide_num_name(n->tok);
    name = n->tok;
  } else if (n->kind == ND_CALL && n->nkids > 0 && n->kids[0]->kind == ND_IDENT) {
    w = wide_num_name(n->kids[0]->tok); /* the conversion form, i128(x) */
    at = name = n->kids[0]->tok;
  }
  int bad = 0;
  if (w) {
    diag_add(out, DIAG_ERROR, CODEGEN_E_UNSUPPORTED, at,
             "%s is not supported yet: no backend can represent it, and a "
             "64-bit stand-in would answer wrongly without saying so", w);
    bad = 1;
  } else if (name.len && odd_width_int(name) && !declares_type(root, name)) {
    diag_add(out, DIAG_ERROR, CODEGEN_E_UNSUPPORTED, at,
             "the %d-bit integer `%.*s` is not supported yet: every backend holds it in "
             "64 bits with no range check, which would answer wrongly without saying so",
             atoi(name.start + 1), name.len, name.start);
    bad = 1;
  }
  /* a packed struct's fields are the bit layout §15 gives odd widths for;
   * codegen_reject_attrs refuses the struct itself */
  if (n->kind == ND_STRUCT && (n->flags & F_PACKED)) return bad;
  for (int i = 0; i < n->nkids; i++) bad |= reject_wide(root, n->kids[i], out);
  return bad;
}
int codegen_reject_wide_numerics(Node *root, Diagnostics *out) {
  return reject_wide(root, root, out);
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
  g->vars[g->nvars++] =
      (Binding){name, ty, sname, is_ptr, (Token){0}, (Token){0}, 0, (Token){0}, NULL, 0, 0, 0, {0}};
}
static Token num_canon(Token t); /* fwd */
/* a scalar binding whose declared type is the type name `tname` (a sized
 * numeric type is remembered so operators and printing honour its width) */
static void var_set_n(Gen *g, Token name, Ty ty, Token sname, int is_ptr, Token tname) {
  var_set(g, name, ty, sname, is_ptr);
  if (g->nvars > 0 && tok_eq(g->vars[g->nvars - 1].name, name))
    g->vars[g->nvars - 1].nty = num_canon(tname);
}
static void var_set_opt(Gen *g, Token name, Ty elem_ty, Token elem) {
  if (g->nvars >= 256) return;
  g->vars[g->nvars++] =
      (Binding){name, elem_ty, (Token){0}, 0, elem, (Token){0}, 0, (Token){0}, NULL, 0, 0, 0, {0}};
}
/* a slice/array binding: `elem` is the element type name (len 0 = unknown). */
static void var_set_slice(Gen *g, Token name, Token elem) {
  if (g->nvars >= 256) return;
  g->vars[g->nvars++] =
      (Binding){name, TY_UNK, (Token){0}, 0, (Token){0}, elem, 0, (Token){0}, NULL, 0, 0, 0, {0}};
}
/* ...and the declared type node with it, so `[]List<i64>` keeps the inner args */
static void var_set_slice_t(Gen *g, Token name, Token elem, Node *type) {
  var_set_slice(g, name, elem);
  if (g->nvars > 0) g->vars[g->nvars - 1].tnode = type;
}
/* an error-code binding (a `catch (e)` capture). */
static void var_set_err(Gen *g, Token name) {
  if (g->nvars >= 256) return;
  g->vars[g->nvars++] =
      (Binding){name, TY_INT, (Token){0}, 0, (Token){0}, (Token){0}, 1, (Token){0}, NULL, 0, 0, 0, {0}};
}
/* a Channel<T> binding: sname marks it a channel, slice_elem is T. */
static void var_set_chan(Gen *g, Token name, Token elem) {
  if (g->nvars >= 256) return;
  g->vars[g->nvars++] =
      (Binding){name, TY_UNK, mk_tok("Channel"), 0, (Token){0}, elem, 0, (Token){0}, NULL, 0, 0, 0, {0}};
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
  if (g->nerr >= 128) { unsupported(g, name, "this many error variants"); return; }
  g->errs[g->nerr++] = name;
}
static void res_add(Gen *g, Token name, Node *type) {
  if (name_is(name, "string")) return; /* Res_string is predefined in the runtime */
  for (int i = 0; i < g->nres; i++)
    if (tok_eq(g->res[i].name, name)) return;
  if (g->nres >= 64) { unsupported(g, name, "this many distinct throwing return types"); return; }
  g->res[g->nres++] = (ResInfo){name, type};
}
static StructInfo *struct_find(Gen *g, Token name) {
  for (int i = 0; i < g->nstructs; i++)
    if (tok_eq(g->structs[i].name, name)) return &g->structs[i];
  return NULL;
}
/* find a method holder for `name`, creating an empty one if needed (used for
 * `extend`/tagged-union methods, which have no struct definition of their own) */
static StructInfo *struct_find_or_add(Gen *g, Token name) {
  StructInfo *s = struct_find(g, name);
  if (s) return s;
  if (g->nstructs >= 64) return NULL;
  s = &g->structs[g->nstructs++];
  memset(s, 0, sizeof(*s));
  s->name = name;
  return s;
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

/* the element type node of `[N]T` (kids: length, element) or `[]T` (kids:
 * element); NULL for anything else */
static Node *seq_elem_type(Node *t) {
  if (!t || t->nkids == 0) return NULL;
  if (t->kind == ND_TYPE_ARRAY) return t->kids[t->nkids - 1];
  if (t->kind == ND_TYPE_SLICE) return t->kids[0];
  return NULL;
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
/* ------------------------------------------------------------------ */
/* Sized numeric types (F3): width and signedness of i8..u64, f32/f64  */
/* ------------------------------------------------------------------ */

typedef struct {
  const char *name; /* canonical opossum spelling */
  int bits;
  int is_signed;
  int is_float;
  const char *c; /* the C storage type */
} NumInfo;

static const NumInfo NUM_TYPES[] = {
    {"i8", 8, 1, 0, "int8_t"},      {"i16", 16, 1, 0, "int16_t"},
    {"i32", 32, 1, 0, "int32_t"},   {"i64", 64, 1, 0, "int64_t"},
    {"isize", 64, 1, 0, "ptrdiff_t"},
    {"u8", 8, 0, 0, "uint8_t"},     {"u16", 16, 0, 0, "uint16_t"},
    {"u32", 32, 0, 0, "uint32_t"},  {"u64", 64, 0, 0, "uint64_t"},
    {"usize", 64, 0, 0, "size_t"},  {"char", 32, 0, 0, "uint32_t"},
    {"f32", 32, 1, 1, "float"},     {"f64", 64, 1, 1, "double"},
};

/* the NumInfo for a numeric type name (`byte` is `u8`), or NULL */
static const NumInfo *num_info(Token t) {
  if (name_is(t, "byte")) return &NUM_TYPES[5];
  for (size_t i = 0; i < sizeof(NUM_TYPES) / sizeof(NUM_TYPES[0]); i++)
    if (name_is(t, NUM_TYPES[i].name)) return &NUM_TYPES[i];
  return NULL;
}
/* the canonical token for a numeric type name, or len 0 if `t` isn't one */
static Token num_canon(Token t) {
  const NumInfo *k = t.len ? num_info(t) : NULL;
  return k ? mk_tok(k->name) : (Token){0};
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
  if (type->kind == ND_TYPE_FUNC) {
    /* a function value is a C function pointer. `__typeof__` spells its type
     * where C would want the name inside it — a parameter, a field, a result;
     * it was `void`, so `apply(f: func(i64) -> i64, …)` was invalid C */
    Node *ret = NULL;
    for (int i = 0; i < type->nkids; i++)
      if (type->kids[i]->kind == ND_RET) ret = type->kids[i];
    bemit(&g->out, "__typeof__(");
    emit_ctype(g, ret && ret->nkids ? ret->kids[0] : NULL);
    bemit(&g->out, " (*)(");
    int np = 0;
    for (int i = 0; i < type->nkids; i++) {
      if (type->kids[i]->kind == ND_RET) continue;
      if (np++) bemit(&g->out, ", ");
      emit_ctype(g, type->kids[i]);
    }
    if (!np) bemit(&g->out, "void");
    bemit(&g->out, "))");
    return;
  }
  if (type->kind == ND_TYPE_OPTIONAL) {
    bemit(&g->out, "Opt_");
    bemit_tok(&g->out, type->kids[0]->tok);
    return;
  }
  if (type->kind == ND_TYPE_PTR || type->kind == ND_TYPE_MANYPTR) { /* `[*]T` is a `T *` too */
    emit_ctype(g, type->kids[0]);
    /* `*volatile T` keeps its qualifier (F2): without it two stores through
     * the pointer folded into one at -O2. Written after the pointee, so it
     * qualifies that pointee whatever it is (`T volatile*`). */
    if (type->flags & F_VOLATILE) bemit(&g->out, " volatile");
    bemit(&g->out, "*");
    return;
  }
  if (type->kind == ND_TYPE_SLICE || type->kind == ND_TYPE_ARRAY) {
    bemit(&g->out, "OpoSlice"); /* {ptr,len} — element type tracked separately */
    return;
  }
  if (type->kind == ND_TYPE_NAME) {
    if (name_is(type->tok, "Map")) { bemit(&g->out, "OpoMap"); return; }
    if (name_is(type->tok, "List")) { bemit(&g->out, "OpoList"); return; }
    if (name_is(type->tok, "Allocator")) { bemit(&g->out, "OpoAllocator"); return; }
    if (name_is(type->tok, "Arena")) { bemit(&g->out, "OpoArena"); return; }
    if (name_is(type->tok, "Box")) { bemit(&g->out, "OpoBox*"); return; }
    if (name_is(type->tok, "Console") || name_is(type->tok, "FakeConsole")) {
      bemit(&g->out, "OpoConsole"); return;
    }
    if (name_is(type->tok, "FileSystem") || name_is(type->tok, "FakeFileSystem")) {
      bemit(&g->out, "OpoFS"); return;
    }
    if (name_is(type->tok, "Channel")) { bemit(&g->out, "OpoChan*"); return; }
    if (name_is(type->tok, "Net")) { bemit(&g->out, "OpoNet"); return; }
    if (name_is(type->tok, "Response")) { bemit(&g->out, "OpoResp"); return; }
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

static Token expr_struct_name(Gen *g, Node *n);
static Token expr_enum_name(Gen *g, Node *n);

/* the struct that a receiver expression has (var of struct type, or a type
 * name used for an associated call). NULL if unknown. */
static StructInfo *recv_struct(Gen *g, Node *recv) {
  if (recv->kind == ND_SELF)
    return g->cur_struct.len ? struct_find(g, g->cur_struct) : NULL;
  if (recv->kind == ND_IDENT) {
    Binding *b = var_find(g, recv->tok);
    if (b && b->sname.len) return struct_find(g, b->sname);
    return struct_find(g, recv->tok); /* associated: Type.method(...) */
  }
  /* a nested receiver — `a.b.c`, `xs[i].c`, `f().c` — resolves through the same
   * inference as any other struct-valued expression */
  Token sn = expr_struct_name(g, recv);
  if (!sn.len) sn = expr_enum_name(g, recv); /* `Color.blue.code()`: an `extend`ed enum */
  return sn.len ? struct_find(g, sn) : NULL;
}

/* the FieldInfo for a `recv.field` access, or NULL */
static FieldInfo *member_field(Gen *g, Node *n) {
  if (n->kind != ND_MEMBER) return NULL;
  StructInfo *s = recv_struct(g, n->kids[0]);
  if (!s) return NULL;
  for (int i = 0; i < s->nfields; i++)
    if (tok_eq(s->fields[i].name, n->tok)) return &s->fields[i];
  return NULL;
}
/* a Box-valued expression: a box local, or a struct field of type Box */
static int is_box_expr(Gen *g, Node *n) {
  if (n->kind == ND_IDENT && is_box_local(g, n->tok)) return 1;
  FieldInfo *f = member_field(g, n);
  return f && f->is_box;
}

static int is_string(Gen *g, Node *n);
static Token slice_elem_of(Gen *g, Node *n);
static Token opt_elem_of(Gen *g, Node *n);
static Token optmember_field_type(Gen *g, Node *n);
static int type_node(NodeKind k);
static Node *param_type(Node *param);
static const char *lambda_name(Gen *g, Node *lam);
static int lam_reads_self(Node *n);
static int lam_calls_local(Gen *g, Node *n);
static Token coll_elem_of(Gen *g, Node *n);
static Token expr_struct_name(Gen *g, Node *n);
static Token expr_enum_name(Gen *g, Node *n);
static Node *field_type_node(Gen *g, Node *member);
static Token map_result_elem(Gen *g, Node *call);
static Node *find_kid(Node *n, NodeKind k);
static Token mk_tok(const char *lit);
static Node *block_value(Node *n);

/* the type-name token best representing a primitive Ty */
static Token ty_token(Ty t) {
  switch (t) {
    case TY_INT: return mk_tok("i64");
    case TY_FLOAT: return mk_tok("f64");
    case TY_STR: return mk_tok("string");
    case TY_BOOL: return mk_tok("bool");
    default: return mk_tok("i64");
  }
}

static int is_string_join(Gen *g, Node *call);
static Token coll_name(Gen *g, Node *n);

/* the Ty of a `loop`'s break value (§8) — see loop_value_ty below */
static Ty loop_value_ty(Gen *g, Node *n);
/* the Ty / sized type of a `switch` expression's value — see switch_value_ty */
static Ty switch_value_ty(Gen *g, Node *sw);
static Token switch_value_nty(Gen *g, Node *sw);
/* ...and of an `if` expression, from whichever branch resolves first */
static Ty if_value_ty(Gen *g, Node *n);
static Token num_ty(Gen *g, Node *n);

/* ---- pointers (§11d, F2) -------------------------------------------------
 * `*p` and `volatileLoad(p)` read what `p` points at. It was typed as the
 * pointer itself, an integer, so `println(*p)` of an `f64` printed `2` for
 * 2.5 and of a `bool` printed `1`. */
static Node *expr_type_node(Gen *g, Node *n);
static int call_argc(Node *n);
static Node *call_arg_n(Node *n, int i);
static Node *arg_value(Node *arg);
/* the pointer a dereference reads through (`*p`, `volatileLoad(p)`), or NULL */
static Node *deref_operand(Node *n) {
  if (n->kind == ND_UNARY && n->tok.kind == TOK_STAR && n->nkids) return n->kids[0];
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT &&
      name_is(n->kids[0]->tok, "volatileLoad") && n->nkids > 1 &&
      n->kids[1]->kind == ND_ARG)
    return arg_value(n->kids[1]);
  return NULL;
}
/* `&x` itself, when the pointer is written as one: `*&x` is an `x` */
static Node *addr_of_operand(Node *p) {
  return (p->kind == ND_UNARY && p->tok.kind == TOK_AMP && p->nkids) ? p->kids[0] : NULL;
}
/* the type node of what pointer `p` points at, or NULL */
static Node *pointee_tnode(Gen *g, Node *p) {
  Node *t = expr_type_node(g, p);
  return t && (t->kind == ND_TYPE_PTR || t->kind == ND_TYPE_MANYPTR) && t->nkids ? t->kids[0]
                                                                              : NULL;
}
/* `m[i]` through a many-item pointer `[*]T` (§11d): the element's type node */
static Node *manyptr_elem(Gen *g, Node *n) {
  if (n->kind != ND_INDEX || n->nkids < 2 || n->kids[1]->kind == ND_RANGE) return NULL;
  Node *t = expr_type_node(g, n->kids[0]);
  return t && t->kind == ND_TYPE_MANYPTR && t->nkids ? t->kids[0] : NULL;
}

static Ty infer(Gen *g, Node *n) {
  Node *mpe = manyptr_elem(g, n);
  if (mpe) return mpe->kind == ND_TYPE_NAME && enum_find(g, mpe->tok) ? TY_INT
                                                                     : ty_from_typename(mpe);
  Node *dp = deref_operand(n);
  if (dp) {
    Node *x = addr_of_operand(dp);
    if (x) return infer(g, x);
    Node *pt = pointee_tnode(g, dp);
    if (!pt) return TY_INT;
    if (pt->kind == ND_TYPE_NAME && enum_find(g, pt->tok)) return TY_INT;
    return ty_from_typename(pt);
  }
  switch (n->kind) {
    case ND_INT: case ND_CHAR: return TY_INT;
    case ND_FLOAT: return TY_FLOAT;
    case ND_STRING: return TY_STR;
    case ND_BOOL: return TY_BOOL;
    case ND_IDENT: {
      Ty t = var_ty(g, n->tok);
      if (t == TY_UNK) /* maybe a top-level const */
        for (int i = 0; i < g->ngconst; i++)
          if (tok_eq(g->gconst[i], n->tok)) return g->gconst_ty[i];
      /* an enum value is its backing integer (§7 gives enums one) */
      if (t == TY_UNK && expr_enum_name(g, n).len) return TY_INT;
      return t;
    }
    case ND_ORELSE: { /* type of the unwrapped optional, else the default's */
      Token e = opt_elem_of(g, n->kids[0]);
      if (e.len) return ty_from_name(e);
      return infer(g, n->kids[1]);
    }
    case ND_OPTMEMBER: { /* a?.v — the field's type (wrapped as optional) */
      Token ft = optmember_field_type(g, n);
      return ft.len ? ty_from_name(ft) : TY_UNK;
    }
    case ND_CALL: {
      Node *callee = n->kids[0];
      if (callee->kind == ND_IDENT) {
        if (name_is(callee->tok, "format")) return TY_STR;
        if (name_is(callee->tok, "wrapTruncate")) return TY_INT; /* §6 */
        if (name_is(callee->tok, "typeName")) return TY_STR; /* reflection */
        if (name_is(callee->tok, "sizeOf") || name_is(callee->tok, "alignOf") ||
            name_is(callee->tok, "fieldCount"))
          return TY_INT; /* reflection intrinsics */
        /* `bitCast(v, T)` is a `T` (it was an integer, so a `bitCast(n, f64)`
         * printed its bits as one) */
        if (name_is(callee->tok, "bitCast") && call_argc(n) == 2) {
          Node *t = call_arg_n(n, 1);
          if (t && t->kind == ND_IDENT && ty_from_name(t->tok) != TY_UNK)
            return ty_from_name(t->tok);
        }
        if (name_is(callee->tok, "intFromPtr") || name_is(callee->tok, "ptrFromInt") ||
            name_is(callee->tok, "bitCast"))
          return TY_INT; /* pointer / MMIO intrinsics */
        if ((name_is(callee->tok, "arcLive") || name_is(callee->tok, "rcOf") ||
             name_is(callee->tok, "collLive") || name_is(callee->tok, "strLive")) &&
            !func_info(g, callee->tok))
          return TY_INT; /* ARC introspection */
        if (name_is(callee->tok, "weakAlive")) return TY_BOOL;
        /* call through a lambda-valued local: its recorded return type */
        Binding *lb = var_find(g, callee->tok);
        if (lb) return lb->ty;
        /* numeric conversion T(x) has type T */
        Ty ct = ty_from_name(callee->tok);
        if ((ct == TY_INT || ct == TY_FLOAT) && c_prim(callee->tok)) return ct;
        return func_ret(g, callee->tok);
      }
      if (callee->kind == ND_MEMBER) {
        /* fs.writeBytes(path, bytes) → the number of bytes written */
        if (name_is(callee->tok, "writeBytes")) return TY_INT;
        /* box.get() → the boxed value (int payload in this slice) */
        if (name_is(callee->tok, "get") && is_box_expr(g, callee->kids[0]))
          return TY_INT;
        /* string builtin methods */
        if (name_is(callee->tok, "fromBytesLossy")) return TY_STR;
        if (is_string(g, callee->kids[0])) {
          if (name_is(callee->tok, "trim") || name_is(callee->tok, "dropPrefix") ||
              name_is(callee->tok, "trimStart") || name_is(callee->tok, "trimEnd") ||
              name_is(callee->tok, "replace") || name_is(callee->tok, "toUpper") ||
              name_is(callee->tok, "toLower") || name_is(callee->tok, "repeat"))
            return TY_STR;
          if (name_is(callee->tok, "startsWith") || name_is(callee->tok, "endsWith") ||
              name_is(callee->tok, "contains"))
            return TY_BOOL;
          if (name_is(callee->tok, "toInt")) return TY_INT;
          if (name_is(callee->tok, "toFloat")) return TY_FLOAT;
        }
        /* xs.join(sep) on []string / List<string> */
        if (is_string_join(g, n)) return TY_STR;
        StructInfo *s = recv_struct(g, callee->kids[0]);
        if (s) { MethodInfo *m = method_find(s, callee->tok); if (m) return m->ret; }
      }
      return TY_UNK;
    }
    case ND_MEMBER: {
      /* .len (string or slice) is an integer count */
      if (name_is(n->tok, "len")) return TY_INT;
      /* console.out is the captured output string */
      if (name_is(n->tok, "out") && n->kids[0]->kind == ND_IDENT) {
        Binding *cb = var_find(g, n->kids[0]->tok);
        if (cb && name_is(cb->sname, "Console")) return TY_STR;
      }
      /* Enum.variant is its backing integer */
      if (expr_enum_name(g, n).len) return TY_INT;
      /* struct field: resolve the base's struct, then look up the field type */
      Node *base = n->kids[0];
      Token sn = (Token){0};
      if (base->kind == ND_SELF) sn = g->cur_struct;
      else if (base->kind == ND_INDEX) {
        Token e = slice_elem_of(g, base->kids[0]);
        if (!e.len) e = coll_elem_of(g, base->kids[0]);
        if (e.len && (struct_find(g, e) || tagged_find(g, e))) sn = e;
      } else sn = expr_struct_name(g, base);
      StructInfo *s = sn.len ? struct_find(g, sn) : recv_struct(g, base);
      if (s)
        for (int i = 0; i < s->nfields; i++)
          if (tok_eq(s->fields[i].name, n->tok)) return s->fields[i].ty;
      return TY_UNK;
    }
    case ND_INDEX: {
      if (is_string(g, n->kids[0]))
        return n->kids[1]->kind == ND_RANGE ? TY_STR : TY_INT; /* s[i] = a byte */
      /* xs[lo..<hi] is a sub-slice, not an element */
      if (n->kids[1]->kind == ND_RANGE) return TY_UNK;
      Token elem = slice_elem_of(g, n->kids[0]);
      if (!elem.len) elem = coll_elem_of(g, n->kids[0]); /* List/Map element (incl. fields) */
      return elem.len ? ty_from_name(elem) : TY_UNK;
    }
    case ND_IF: /* if-expression: the type its branches produce */
      return if_value_ty(g, n);
    case ND_LOOP: /* loop-expression: the type of its `break` value (§8) */
      return loop_value_ty(g, n);
    case ND_SWITCH: /* switch-expression: the type its arms produce */
      return switch_value_ty(g, n);
    case ND_TRY: /* `try f()` has the call's success type */
      return infer(g, n->kids[0]);
    case ND_CATCH: { /* `f() catch v`: the success value, or the fallback's */
      Node *h = n->kids[n->nkids - 1];
      if (h->kind == ND_NULLLIT) return TY_UNK; /* an optional, not a scalar */
      Ty t = infer(g, n->kids[0]);
      return t != TY_UNK ? t : infer(g, h);
    }
    case ND_UNARY:
      /* `&x` is an address, whatever `x` is: a string's was retained */
      if (n->tok.kind == TOK_AMP) return TY_INT;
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

static Ty infer(Gen *g, Node *n);
static int is_string(Gen *g, Node *n) { return infer(g, n) == TY_STR; }

/* The initializer of the `let`/`var` declaring `name` somewhere in `scope`. The
 * walk stops at a lambda, whose locals are another function's. */
static Node *decl_init_in(Node *scope, Token name) {
  if (!scope || scope->kind == ND_LAMBDA) return NULL;
  if (scope->kind == ND_VARDECL && tok_eq(scope->tok, name)) {
    for (int i = 0; i < scope->nkids; i++) {
      NodeKind k = scope->kids[i]->kind;
      if (k != ND_TYPE_NAME && k != ND_TYPE_OPTIONAL && k != ND_TYPE_PTR &&
          k != ND_TYPE_SLICE && k != ND_TYPE_ARRAY)
        return scope->kids[i];
    }
    return NULL;
  }
  for (int i = 0; i < scope->nkids; i++) {
    Node *r = decl_init_in(scope->kids[i], name);
    if (r) return r;
  }
  return NULL;
}

/* The type of one `break` value. A value loop is typed before its body is
 * emitted, so a name declared *inside* the body is not a binding yet; resolve
 * such a name against its declaration in `body` instead of giving up. */
static Ty break_value_ty(Gen *g, Node *v, Node *body, int depth) {
  if (!v || depth > 4) return TY_UNK;
  Ty t = infer(g, v);
  if (t != TY_UNK) return t;
  if (v->kind == ND_IDENT)
    return break_value_ty(g, decl_init_in(body, v->tok), body, depth + 1);
  if (v->kind == ND_LOOP)
    return break_value_ty(g, ast_loop_break_value(v), ast_loop_body(v), depth + 1);
  if (v->kind == ND_BINARY && !is_cmp_or_logical(v->tok.kind)) {
    Ty a = break_value_ty(g, v->kids[0], body, depth + 1);
    Ty b = break_value_ty(g, v->kids[1], body, depth + 1);
    if (a == TY_FLOAT || b == TY_FLOAT) return TY_FLOAT;
    if (a == TY_INT && b == TY_INT) return TY_INT;
    return TY_UNK;
  }
  return TY_UNK;
}

/* Bind one `let`/`var` ahead of its emission, by its declared type or else
 * its initializer's, so a value read after it can be typed from outside. */
static void bind_decl(Gen *g, Node *d) {
  Node *type = NULL, *init = NULL;
  for (int j = 0; j < d->nkids; j++) {
    if (type_node(d->kids[j]->kind)) type = d->kids[j];
    else init = d->kids[j];
  }
  if (type && type->kind == ND_TYPE_OPTIONAL && type->nkids &&
      type->kids[0]->kind == ND_TYPE_NAME) {
    var_set_opt(g, d->tok, ty_from_name(type->kids[0]->tok), type->kids[0]->tok);
    return;
  }
  Ty t = type ? ty_from_typename(type) : init ? infer(g, init) : TY_UNK;
  Token sn = (type && type->kind == ND_TYPE_NAME &&
              (struct_find(g, type->tok) || tagged_find(g, type->tok) ||
               enum_find(g, type->tok))) ? type->tok
           : (!type && init) ? expr_struct_name(g, init) : (Token){0};
  Token nt = (type && type->kind == ND_TYPE_NAME) ? type->tok
           : (!type && init && t == TY_INT) ? num_ty(g, init) : (Token){0};
  var_set_n(g, d->tok, t, sn, 0, nt);
}

/* Bind the names a value block declares itself (its own `let`/`var`s, in
 * order), so the value it ends in can be typed from outside, before the block
 * is emitted. Typed against the enclosing scope, a value naming a shadowing
 * local took the outer name's type: `let x = 2.5` then `x`, under an outer
 * `x: i64`, became a long long 2. The caller restores g->nvars. */
static void bind_block_decls(Gen *g, Node *b) {
  if (!b || b->kind != ND_BLOCK) return;
  for (int i = 0; i < b->nkids; i++)
    if (b->kids[i]->kind == ND_VARDECL) bind_decl(g, b->kids[i]);
}

/* Both branches of an `if` expression have one type (sema checks it), but a
 * block branch's value can read a local the block declares, which is not a
 * binding until the block is emitted; the first branch that resolves decides. */
static Ty if_value_ty(Gen *g, Node *n) {
  for (int i = 1; i < n->nkids && i < 3; i++) {
    int save = g->nvars;
    bind_block_decls(g, n->kids[i]);
    Ty t = break_value_ty(g, block_value(n->kids[i]), n->kids[i], 0);
    g->nvars = save;
    if (t != TY_UNK) return t;
  }
  return TY_UNK;
}

/* Every `break` out of one loop carries the same type (sema checks it), so the
 * first value whose type resolves decides. Each is typed with the names in
 * scope at its `break` bound: typed against the names outside the loop,
 * `let x = 2.5` then `break x` under an outer `x: i64` made the loop a long
 * long 2. */
static void bind_scope_path(Gen *g, Node *root, Node *target);
static Ty loop_value_ty(Gen *g, Node *n) {
  Node *bvs[32];
  Node *body = ast_loop_body(n);
  int nb = ast_loop_break_values(n, bvs, 32);
  for (int i = 0; i < nb; i++) {
    int save = g->nvars;
    bind_scope_path(g, body, bvs[i]);
    Ty t = break_value_ty(g, bvs[i], body, 0);
    g->nvars = save;
    if (t != TY_UNK) return t;
  }
  return TY_UNK;
}
/* ...and its sized numeric type, the same way: an untyped literal `break 0`
 * says nothing, so the first sized value decides (`break big` on a u64 keeps
 * the loop unsigned; typed as a long long it printed -1) */
static Token loop_value_nty(Gen *g, Node *n) {
  Node *bvs[32];
  Node *body = ast_loop_body(n);
  int nb = ast_loop_break_values(n, bvs, 32);
  for (int i = 0; i < nb; i++) {
    int save = g->nvars;
    bind_scope_path(g, body, bvs[i]);
    Token t = num_ty(g, bvs[i]);
    g->nvars = save;
    if (t.len) return t;
  }
  return (Token){0};
}

/* emit the C type for a slice/array element named by `elem` */
static void emit_elem_ctype(Gen *g, Token elem) {
  const char *c = c_prim(elem);
  if (c) { bemit(&g->out, c); return; }
  /* a collection element — `List<List<i64>>` holds OpoList values, and sizing
   * them as `long long` would store only the first word of each */
  if (name_is(elem, "List")) { bemit(&g->out, "OpoList"); return; }
  if (name_is(elem, "Map")) { bemit(&g->out, "OpoMap"); return; }
  if (elem.len &&
      (struct_find(g, elem) || enum_find(g, elem) || tagged_find(g, elem))) {
    bemit_tok(&g->out, elem);
    return;
  }
  bemit(&g->out, "long long"); /* unknown/generic element — best effort */
}

/* --- declarations hoisted to the top of the C function being emitted ----- */
static void hoist_begin(Gen *g) {
  g->hoist_at = g->out.n;
  g->hoist.n = 0;
  g->hoist_on = 1;
}
static void hoist_end(Gen *g) {
  if (g->hoist_on && g->hoist.n) buf_insert(&g->out, g->hoist_at, g->hoist.s, g->hoist.n);
  g->hoist.n = 0;
  g->hoist_on = 0;
}

static long long array_type_len(Gen *g, Node *t);
static int gconst_find(Gen *g, Token name);
/* A `[N]T` result comes back through storage the caller provides: a hidden
 * first parameter `T *__opo_sret`, like the C ABI's sret, so returning an
 * array allocates nothing. N, or 0 when the result is not such an array; a
 * throwing function keeps the heap copy, and an @extern one is C's own. */
static long long sret_len(Gen *g, Node *ret_type, int throws) {
  if (throws || !ret_type || ret_type->kind != ND_TYPE_ARRAY) return 0;
  Node *et = seq_elem_type(ret_type);
  if (!et || et->kind != ND_TYPE_NAME) return 0;
  return array_type_len(g, ret_type);
}
static long long fn_sret_len(Gen *g, Node *fn) {
  if (!fn || codegen_is_extern_decl(fn)) return 0;
  Node *ret = find_kid(fn, ND_RET);
  return sret_len(g, ret ? ret->kids[0] : NULL, (fn->flags & F_THROWS) != 0);
}
/* the storage a call returning `[N]T` writes its result into: an array of
 * its own per call site, declared at the top of the calling function so it
 * lives as long as the activation; where nothing can be hoisted, a compound
 * literal that lives as long as the enclosing block */
static void emit_sret_arg(Gen *g, Node *ret_type, long long n) {
  Node *et = seq_elem_type(ret_type);
  char nb[64];
  if (!g->hoist_on) {
    bemit(&g->out, "(");
    emit_elem_ctype(g, et->tok);
    snprintf(nb, sizeof(nb), "[%lld]){0}", n);
    bemit(&g->out, nb);
    return;
  }
  char name[32];
  snprintf(name, sizeof(name), "__rs%d", g->tmp++);
  Buf keep = g->out;
  g->out = g->hoist;
  emit_elem_ctype(g, et->tok);
  snprintf(nb, sizeof(nb), " %s[%lld];\n", name, n);
  bemit(&g->out, nb);
  g->hoist = g->out;
  g->out = keep;
  bemit(&g->out, name);
}
/* An expression whose consumer copies a `[N]T` result, or reads it only
 * while this function runs (an argument, an index, a `for`), so a call
 * returning one may hand back a view of frame storage. Anything else gets a
 * heap copy, as before, since the view could outlive the frame. */
static void gen_expr(Gen *g, Node *n);
static void gen_arr_use(Gen *g, Node *e) {
  g->arr_ctx = e;
  gen_expr(g, e);
  g->arr_ctx = NULL;
}

/* a synthetic identifier token for a known type name (static lifetime) */
static Token mk_tok(const char *lit) {
  Token t = (Token){0};
  t.kind = TOK_IDENT;
  t.start = lit;
  t.len = (int)strlen(lit);
  return t;
}

static Token tagged_ctor_enum(Gen *g, Node *init);
static Token expr_struct_name(Gen *g, Node *n);
static Token num_ty(Gen *g, Node *n);

/* the element type token of an array literal, inferred from its first element */
static Token arraylit_elem(Gen *g, Node *lit) {
  if (lit->nkids == 0) return mk_tok("long long");
  Node *first = lit->kids[0];
  Token s = tagged_ctor_enum(g, first);
  if (s.len) return s;
  s = expr_struct_name(g, first);
  if (s.len) return s;
  s = num_ty(g, first); /* `[a, b]` of sized values keeps their type */
  if (s.len) return s;
  switch (infer(g, first)) {
    case TY_STR: return mk_tok("string");
    case TY_FLOAT: return mk_tok("f64");
    case TY_BOOL: return mk_tok("bool");
    default: return mk_tok("i64");
  }
}

/* the lambda argument of a `recv.map(lambda)` call, or NULL */
static Node *call_lambda(Node *call) {
  for (int i = 1; i < call->nkids; i++)
    if (call->kids[i]->kind == ND_ARG) {
      Node *v = call->kids[i]->kids[call->kids[i]->nkids - 1];
      if (v->kind == ND_LAMBDA) return v;
    }
  return NULL;
}

/* the element type token of a slice/array expression (len 0 if not a slice) */
static Node *call_ret_type_node(Gen *g, Node *n);
static Token slice_elem_of(Gen *g, Node *n) {
  if (n->kind == ND_IDENT) {
    Binding *b = var_find(g, n->tok);
    if (b && b->slice_elem.len) return b->slice_elem;
  }
  if (n->kind == ND_ARRAYLIT) return arraylit_elem(g, n);
  /* xs[lo..<hi] on a slice/array yields a slice of the same element type */
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind == ND_RANGE &&
      !is_string(g, n->kids[0]))
    return slice_elem_of(g, n->kids[0]);
  /* recv.map(lambda) yields a slice of the lambda's result type */
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_MEMBER &&
      name_is(n->kids[0]->tok, "map") && call_lambda(n))
    return map_result_elem(g, n);
  /* string.split(sep) and string.splitLines() yield []string */
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_MEMBER &&
      (name_is(n->kids[0]->tok, "split") || name_is(n->kids[0]->tok, "splitLines")) &&
      is_string(g, n->kids[0]->kids[0]))
    return mk_tok("string");
  /* a slice- or array-typed struct field (e.g. self.buf : []T, cells: [3]T).
   * `[N]T` holds its length first, so the element is the last child. */
  if (n->kind == ND_MEMBER) {
    Node *et = seq_elem_type(field_type_node(g, n));
    if (et && et->kind == ND_TYPE_NAME) return et->tok;
  }
  /* a call to a function returning `[]T` / `[N]T` */
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT) {
    FuncInfo *fi = func_info(g, n->kids[0]->tok);
    Node *ret = fi && fi->decl ? find_kid(fi->decl, ND_RET) : NULL;
    Node *et = ret && ret->nkids ? seq_elem_type(ret->kids[0]) : NULL;
    if (et && et->kind == ND_TYPE_NAME) return et->tok;
  }
  /* ...or a method returning one */
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_MEMBER) {
    Node *rt = call_ret_type_node(g, n);
    Node *et = rt && (rt->kind == ND_TYPE_SLICE || rt->kind == ND_TYPE_ARRAY) ? seq_elem_type(rt) : NULL;
    if (et && et->kind == ND_TYPE_NAME) return et->tok;
  }
  return (Token){0};
}

/* is this call `xs.join(sep)` with xs a []string / [N]string / List<string>? */
static int is_string_join(Gen *g, Node *call) {
  if (call->kind != ND_CALL || call->kids[0]->kind != ND_MEMBER ||
      !name_is(call->kids[0]->tok, "join"))
    return 0;
  Node *recv = call->kids[0]->kids[0];
  if (name_is(slice_elem_of(g, recv), "string")) return 1;
  return name_is(coll_name(g, recv), "List") && name_is(coll_elem_of(g, recv), "string");
}

/* the optional element type token of an expression that yields an optional
 * (a method call returning T?, or an optional-typed variable); len 0 if not. */
static Token coll_name(Gen *g, Node *n);

/* the declared type name of field `n->tok` on the struct wrapped by the
 * optional receiver of an `?.` chain (`a?.v`), or len 0 */
static Token optmember_field_type(Gen *g, Node *n) {
  Token e = opt_elem_of(g, n->kids[0]);
  StructInfo *s = e.len ? struct_find(g, e) : NULL;
  if (s)
    for (int i = 0; i < s->nfields; i++)
      if (tok_eq(s->fields[i].name, n->tok) && s->fields[i].type &&
          s->fields[i].type->kind == ND_TYPE_NAME)
        return s->fields[i].type->tok;
  return (Token){0};
}

static Token opt_elem_of(Gen *g, Node *n) {
  if (n->kind == ND_IDENT) {
    Binding *b = var_find(g, n->tok);
    if (b && b->opt_elem.len) return b->opt_elem;
  }
  /* optional chaining `a?.v` yields an optional of the field's type */
  if (n->kind == ND_OPTMEMBER) return optmember_field_type(g, n);
  /* a `T?` field */
  if (n->kind == ND_MEMBER) {
    FieldInfo *f = member_field(g, n);
    if (f && f->type && f->type->kind == ND_TYPE_OPTIONAL && f->type->nkids > 0 &&
        f->type->kids[0]->kind == ND_TYPE_NAME)
      return f->type->kids[0]->tok;
  }
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_MEMBER) {
    Node *callee = n->kids[0];
    /* Map.get yields string? */
    if (name_is(callee->tok, "get") && name_is(coll_name(g, callee->kids[0]), "Map"))
      return mk_tok("string");
    /* ctx.args.get(i) yields string? (program arguments) */
    if (name_is(callee->tok, "get") && callee->kids[0]->kind == ND_MEMBER &&
        name_is(callee->kids[0]->tok, "args"))
      return mk_tok("string");
    /* string.indexOf / lastIndexOf yield i64?: an index is an i64, as a
     * length is (sema, F39) */
    if ((name_is(callee->tok, "indexOf") || name_is(callee->tok, "lastIndexOf")) &&
        is_string(g, callee->kids[0]))
      return mk_tok("i64");
    StructInfo *s = recv_struct(g, callee->kids[0]);
    MethodInfo *m = s ? method_find(s, callee->tok) : NULL;
    if (m && m->ret_type && m->ret_type->kind == ND_TYPE_OPTIONAL)
      return m->ret_type->kids[0]->tok;
  }
  /* a free function declared `-> T?` (not a lambda local of that name): its
   * call is already an Opt_T. Without this, `let v: i64? = f()` wrapped the
   * returned Opt_i64 in another one, which clang rejected. */
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT && !var_find(g, n->kids[0]->tok)) {
    FuncInfo *fi = func_info(g, n->kids[0]->tok);
    Node *rt = fi && !fi->throws ? fi->res_type : NULL;
    if (rt && rt->kind == ND_TYPE_OPTIONAL && rt->nkids && rt->kids[0]->kind == ND_TYPE_NAME)
      return rt->kids[0]->tok;
  }
  return (Token){0};
}

static Token coll_elem_of(Gen *g, Node *n);
/* the struct/tagged type name an expression evaluates to (len 0 if none) */
static Token expr_struct_name(Gen *g, Node *n) {
  if (!n) return (Token){0};
  if (n->kind == ND_STRUCTLIT) return n->kids[0]->tok;
  Node *mpe = manyptr_elem(g, n);
  if (mpe) return mpe->kind == ND_TYPE_NAME && struct_find(g, mpe->tok) ? mpe->tok : (Token){0};
  Node *dp = deref_operand(n); /* `*p` with `p: *Point` is a Point */
  if (dp) {
    Node *x = addr_of_operand(dp);
    if (x) return expr_struct_name(g, x);
    Node *pt = pointee_tnode(g, dp);
    return pt && pt->kind == ND_TYPE_NAME &&
                   (struct_find(g, pt->tok) || tagged_find(g, pt->tok))
               ? pt->tok
               : (Token){0};
  }
  if (n->kind == ND_IDENT) {
    Binding *b = var_find(g, n->tok);
    if (b && b->sname.len) return b->sname;
  }
  if (n->kind == ND_INDEX && n->nkids > 1 &&
      n->kids[1]->kind != ND_RANGE) { /* List[i] / slice[i] with a struct element */
    Token e = coll_elem_of(g, n->kids[0]);
    if (!e.len) e = slice_elem_of(g, n->kids[0]);
    if (e.len && (struct_find(g, e) || tagged_find(g, e))) return e;
  }
  if (n->kind == ND_MEMBER) { /* a struct-typed field */
    FieldInfo *f = member_field(g, n);
    Node *ft = f ? f->type : NULL;
    if (ft && ft->kind == ND_TYPE_PTR && ft->nkids > 0)
      ft = ft->kids[0]; /* `p: *T` reads as a T — member access auto-derefs */
    if (ft && ft->kind == ND_TYPE_NAME &&
        (struct_find(g, ft->tok) || tagged_find(g, ft->tok)))
      return ft->tok;
  }
  if (n->kind == ND_ORELSE) {
    Token e = opt_elem_of(g, n->kids[0]);
    if (e.len && (struct_find(g, e) || tagged_find(g, e))) return e;
    return expr_struct_name(g, n->kids[1]); /* else the default's type */
  }
  if (n->kind == ND_SWITCH) /* a switch whose arms produce one struct type */
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARM) {
        Node *body = n->kids[i]->kids[n->kids[i]->nkids - 1];
        int save = g->nvars;
        bind_block_decls(g, body); /* the arm's own locals, as in switch_value_ty */
        Token t = expr_struct_name(g, block_value(body));
        g->nvars = save;
        if (t.len) return t;
      }
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_MEMBER) {
    Node *callee = n->kids[0];
    StructInfo *s = recv_struct(g, callee->kids[0]);
    MethodInfo *m = s ? method_find(s, callee->tok) : NULL;
    if (m && m->ret_type && m->ret_type->kind == ND_TYPE_NAME &&
        (struct_find(g, m->ret_type->tok) || tagged_find(g, m->ret_type->tok)))
      return m->ret_type->tok;
  }
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT) {
    /* a plain function call whose declared return type is a struct/tagged enum */
    FuncInfo *fi = func_info(g, n->kids[0]->tok);
    Node *ret = fi && fi->decl ? find_kid(fi->decl, ND_RET) : NULL;
    if (ret && ret->nkids > 0 && ret->kids[0]->kind == ND_TYPE_NAME &&
        (struct_find(g, ret->kids[0]->tok) || tagged_find(g, ret->kids[0]->tok)))
      return ret->kids[0]->tok;
  }
  return (Token){0};
}

/* the plain-enum type name an expression evaluates to (Enum.variant, an enum
 * local, or an if-expression whose branches are enum values); else len 0 */
static Token expr_enum_name(Gen *g, Node *n) {
  if (!n) return (Token){0};
  if (n->kind == ND_MEMBER && n->kids[0]->kind == ND_IDENT) {
    EnumInfo *e = enum_find(g, n->kids[0]->tok);
    if (e && enum_has_variant(e, n->tok)) return e->name;
  }
  if (n->kind == ND_IDENT) {
    Binding *b = var_find(g, n->tok);
    if (b && b->sname.len && enum_find(g, b->sname)) return b->sname;
  }
  if (n->kind == ND_IF && n->nkids > 1) return expr_enum_name(g, block_value(n->kids[1]));
  return (Token){0};
}

/* the declared type node of a `recv.field` member access, or NULL */
static Node *field_type_node(Gen *g, Node *member) {
  if (member->kind != ND_MEMBER) return NULL;
  StructInfo *s = NULL;
  Node *base = member->kids[0];
  if (base->kind == ND_SELF) {
    s = g->cur_struct.len ? struct_find(g, g->cur_struct) : NULL;
  } else {
    s = recv_struct(g, base);
  }
  if (!s) return NULL;
  for (int f = 0; f < s->nfields; f++)
    if (tok_eq(s->fields[f].name, member->tok)) return s->fields[f].type;
  return NULL;
}

/* the declared return type node of a call (free function or method), or NULL */
static Node *call_ret_type_node(Gen *g, Node *n) {
  if (n->kind != ND_CALL) return NULL;
  Node *callee = n->kids[0];
  if (callee->kind == ND_IDENT) {
    FuncInfo *fi = func_info(g, callee->tok);
    return fi ? fi->res_type : NULL;
  }
  if (callee->kind == ND_MEMBER) {
    StructInfo *s = recv_struct(g, callee->kids[0]);
    MethodInfo *m = s ? method_find(s, callee->tok) : NULL;
    return m ? m->ret_type : NULL;
  }
  return NULL;
}

/* The declared type node an expression evaluates to, or NULL. An element type
 * held as a single token cannot describe `List<List<i64>>` — `m[0]` would come
 * back as the bare name `List` with no argument list — so nested collections
 * resolve through the node instead, one `[i]` step at a time. */
static Node *expr_type_node(Gen *g, Node *n) {
  if (!n) return NULL;
  switch (n->kind) {
    case ND_IDENT: {
      Binding *b = var_find(g, n->tok);
      return b ? b->tnode : NULL;
    }
    case ND_MEMBER: return field_type_node(g, n);
    case ND_CALL: return call_ret_type_node(g, n);
    case ND_UNARY: { /* `*pp` with `pp: **T` is a `*T` */
      if (n->tok.kind != TOK_STAR || !n->nkids) return NULL;
      Node *t = expr_type_node(g, n->kids[0]);
      return t && t->kind == ND_TYPE_PTR && t->nkids ? t->kids[0] : NULL;
    }
    case ND_INDEX: {
      if (n->nkids > 1 && n->kids[1]->kind == ND_RANGE) return NULL; /* a sub-slice */
      Node *bt = expr_type_node(g, n->kids[0]);
      if (!bt) return NULL;
      if (bt->kind == ND_TYPE_SLICE || bt->kind == ND_TYPE_ARRAY)
        return seq_elem_type(bt);
      if (bt->kind == ND_TYPE_MANYPTR) return bt->nkids ? bt->kids[0] : NULL;
      Node *args = find_kid(bt, ND_TYPE_ARGS);
      return (args && args->nkids > 0) ? args->kids[args->nkids - 1] : NULL;
    }
    default: return NULL;
  }
}

/* the element type node of an iterable expression (one step into its type) */
static Node *elem_type_node(Gen *g, Node *iter) {
  Node *t = expr_type_node(g, iter);
  if (!t) return NULL;
  if (t->kind == ND_TYPE_SLICE || t->kind == ND_TYPE_ARRAY) return seq_elem_type(t);
  Node *args = find_kid(t, ND_TYPE_ARGS);
  return (args && args->nkids > 0) ? args->kids[args->nkids - 1] : NULL;
}

/* Bind a for-loop's element variable. An element that is itself a collection or
 * a slice keeps its own type node, so `for row in grid` over `List<List<i64>>`
 * gives `row` a `List<i64>` it can index, count and iterate in turn — binding
 * it by the bare name `List` made its body "for-loops over non-ranges". */
static void bind_elem(Gen *g, Token name, Token elem, Node *etype) {
  if (etype && etype->kind == ND_TYPE_NAME &&
      (name_is(elem, "List") || name_is(elem, "Map"))) {
    Node *args = find_kid(etype, ND_TYPE_ARGS);
    Token inner =
        (args && args->nkids > 0) ? args->kids[args->nkids - 1]->tok : (Token){0};
    if (g->nvars < 256)
      g->vars[g->nvars++] = (Binding){name,       TY_UNK, elem, 0, (Token){0},
                                      inner, 0,   (Token){0}, etype, 0, 0, 0, {0}};
    return;
  }
  if (etype && (etype->kind == ND_TYPE_SLICE || etype->kind == ND_TYPE_ARRAY)) {
    Node *iet = seq_elem_type(etype);
    var_set_slice_t(g, name, (iet && iet->kind == ND_TYPE_NAME) ? iet->tok : (Token){0},
                    etype);
    return;
  }
  Token esn = (struct_find(g, elem) || tagged_find(g, elem)) ? elem : (Token){0};
  var_set_n(g, name, ty_from_name(elem), esn, 0, elem);
}

/* "Map"/"List" if the expression is that collection, else a zero-length token */
static Token coll_name(Gen *g, Node *n) {
  if (n->kind == ND_IDENT) {
    Binding *b = var_find(g, n->tok);
    if (b && (name_is(b->sname, "Map") || name_is(b->sname, "List")))
      return b->sname;
  }
  Node *ft = field_type_node(g, n);
  if (!ft) ft = call_ret_type_node(g, n); /* a call returning a collection */
  if (!ft) ft = expr_type_node(g, n);     /* an element of a nested collection */
  if (ft && ft->kind == ND_TYPE_NAME &&
      (name_is(ft->tok, "Map") || name_is(ft->tok, "List")))
    return ft->tok;
  return (Token){0};
}

/* is `n` a Channel binding? and its element type */
static int is_chan(Gen *g, Node *n) {
  if (n->kind != ND_IDENT) return 0;
  Binding *b = var_find(g, n->tok);
  return b && name_is(b->sname, "Channel");
}
static Token chan_elem_of(Gen *g, Node *n) {
  if (n->kind == ND_IDENT) {
    Binding *b = var_find(g, n->tok);
    if (b && name_is(b->sname, "Channel")) return b->slice_elem;
  }
  return (Token){0};
}

/* the element type token of a Map/List expression (for List: the value type) */
static Token coll_elem_of(Gen *g, Node *n) {
  Node *ft = NULL;
  if (n->kind == ND_IDENT) {
    Binding *b = var_find(g, n->tok);
    if (b && b->slice_elem.len) return b->slice_elem;
  }
  ft = field_type_node(g, n);
  if (!ft) ft = call_ret_type_node(g, n);
  if (!ft) ft = expr_type_node(g, n); /* `m[0]` of a `List<List<i64>>` */
  if (ft) {
    Node *args = find_kid(ft, ND_TYPE_ARGS);
    if (args && args->nkids > 0) return args->kids[args->nkids - 1]->tok;
  }
  return (Token){0};
}

/* the key type of a Map expression (its first type argument), len 0 if absent */
static Token coll_key_of(Gen *g, Node *n) {
  Node *ft = NULL;
  if (n->kind == ND_IDENT) {
    Binding *b = var_find(g, n->tok);
    if (b) ft = b->tnode;
  }
  if (!ft) ft = field_type_node(g, n);
  if (!ft) ft = call_ret_type_node(g, n);
  if (!ft) ft = expr_type_node(g, n);
  if (ft) {
    Node *args = find_kid(ft, ND_TYPE_ARGS);
    if (args && args->nkids > 1) return args->kids[0]->tok;
  }
  return (Token){0};
}

/* the element type produced by `recv.map((x) => body)`: infer `body` with the
 * lambda parameter bound to the source element type */
static Token map_result_elem(Gen *g, Node *call) {
  Node *recv = call->kids[0]->kids[0];
  Node *lam = call_lambda(call);
  if (!lam) return (Token){0};
  Node *params = find_kid(lam, ND_PARAMS);
  Node *body = lam->kids[lam->nkids - 1];
  Token src = slice_elem_of(g, recv);
  int save = g->nvars;
  if (params && params->nkids > 0) {
    Token esn = (struct_find(g, src) || tagged_find(g, src)) ? src : (Token){0};
    var_set_n(g, params->kids[0]->tok, ty_from_name(src), esn, 0, src);
  }
  Token res = expr_struct_name(g, body);
  if (!res.len) res = ty_token(infer(g, body));
  g->nvars = save;
  return res;
}

/* the sized numeric type (canonical i8..u64 / isize / usize / char / f32 / f64
 * token) an expression evaluates to, or len 0 when it is untyped (an integer
 * literal, `.len`, a string byte …), which keeps the historical i64 / f64
 * behaviour. Operators, printing and untyped `let`s consult this so a `u64`
 * compares unsigned, an `i8` wraps at 8 bits, and so on. */
static int call_argc(Node *n);
static Node *call_arg_n(Node *n, int i);
static Token num_ty(Gen *g, Node *n) {
  if (!n) return (Token){0};
  Node *mpe = manyptr_elem(g, n); /* so does `m[i]` of a `[*]u8` */
  if (mpe) return mpe->kind == ND_TYPE_NAME ? num_canon(mpe->tok) : (Token){0};
  Node *dp = deref_operand(n); /* `*p` has its pointee's width: a `*u8` is a u8 */
  if (dp) {
    Node *x = addr_of_operand(dp);
    if (x) return num_ty(g, x);
    Node *pt = pointee_tnode(g, dp);
    return pt && pt->kind == ND_TYPE_NAME ? num_canon(pt->tok) : (Token){0};
  }
  switch (n->kind) {
    case ND_IDENT: {
      Binding *b = var_find(g, n->tok);
      if (b) return b->nty;
      for (int i = 0; i < g->ngconst; i++)
        if (tok_eq(g->gconst[i], n->tok)) return g->gconst_nty[i];
      return (Token){0};
    }
    case ND_BINARY:
      switch (n->tok.kind) {
        case TOK_SHL: case TOK_SHR: /* a shift has the type of what is shifted */
          return num_ty(g, n->kids[0]);
        case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH:
        case TOK_PERCENT: case TOK_PLUSPCT: case TOK_MINUSPCT: case TOK_STARPCT:
        case TOK_AMP: case TOK_PIPE: case TOK_CARET: {
          Token a = num_ty(g, n->kids[0]);
          return a.len ? a : num_ty(g, n->kids[1]);
        }
        default: return (Token){0};
      }
    case ND_UNARY:
      if (n->tok.kind == TOK_MINUS || n->tok.kind == TOK_TILDE)
        return num_ty(g, n->kids[0]);
      return (Token){0};
    case ND_CALL: {
      Node *callee = n->kids[0];
      /* an explicit conversion T(x) has type T */
      if (callee->kind == ND_IDENT && call_argc(n) == 1 && num_info(callee->tok))
        return num_canon(callee->tok);
      /* and `bitCast(v, T)` too */
      if (callee->kind == ND_IDENT && name_is(callee->tok, "bitCast") && call_argc(n) == 2) {
        Node *t = call_arg_n(n, 1);
        if (t && t->kind == ND_IDENT && num_info(t->tok)) return num_canon(t->tok);
      }
      /* so does `wrapTruncate(T, x)` (§6) */
      if (callee->kind == ND_IDENT && name_is(callee->tok, "wrapTruncate") &&
          call_argc(n) == 2) {
        Node *t = call_arg_n(n, 0);
        if (t && t->kind == ND_IDENT && num_info(t->tok)) return num_canon(t->tok);
      }
      /* a call through a lambda or `func(…) -> R` local: its binding's nty is
       * the result's (a `u8` result added past 255 without a trap) */
      Binding *fb = callee->kind == ND_IDENT ? var_find(g, callee->tok) : NULL;
      if (fb) return fb->nty;
      Node *rt = call_ret_type_node(g, n);
      if (rt && rt->kind == ND_TYPE_NAME) return num_canon(rt->tok);
      return (Token){0};
    }
    case ND_TRY: case ND_CATCH: {
      Node *rt = call_ret_type_node(g, n->kids[0]);
      if (rt && rt->kind == ND_TYPE_NAME) return num_canon(rt->tok);
      return (Token){0};
    }
    case ND_MEMBER: { /* a struct field's declared type (`.len` of a slice/string is untyped) */
      Node *base = n->kids[0];
      Token sn = (Token){0};
      if (base->kind == ND_SELF) sn = g->cur_struct;
      else if (base->kind == ND_INDEX) {
        Token e = slice_elem_of(g, base->kids[0]);
        if (!e.len) e = coll_elem_of(g, base->kids[0]);
        if (e.len && struct_find(g, e)) sn = e;
      } else sn = expr_struct_name(g, base);
      StructInfo *s = sn.len ? struct_find(g, sn) : recv_struct(g, base);
      if (s)
        for (int i = 0; i < s->nfields; i++)
          if (tok_eq(s->fields[i].name, n->tok) && s->fields[i].type &&
              s->fields[i].type->kind == ND_TYPE_NAME)
            return num_canon(s->fields[i].type->tok);
      return (Token){0};
    }
    case ND_INDEX: {
      if (n->kids[1]->kind == ND_RANGE || is_string(g, n->kids[0])) return (Token){0};
      Token e = slice_elem_of(g, n->kids[0]);
      if (!e.len && name_is(coll_name(g, n->kids[0]), "List")) e = coll_elem_of(g, n->kids[0]);
      return num_canon(e);
    }
    case ND_IF: /* an untyped literal branch says nothing: the first sized one decides */
      for (int i = 1; i < n->nkids && i < 3; i++) {
        int save = g->nvars;
        bind_block_decls(g, n->kids[i]);
        Token t = num_ty(g, block_value(n->kids[i]));
        g->nvars = save;
        if (t.len) return t;
      }
      return (Token){0};
    case ND_SWITCH: /* a switch expression has its arms' sized type */
      return switch_value_nty(g, n);
    case ND_LOOP: /* ...and a `loop` expression its `break` values' */
      return loop_value_nty(g, n);
    case ND_ORELSE: {
      Token e = opt_elem_of(g, n->kids[0]);
      if (!e.len) { /* `f() orelse 0` where `f` returns `T?` is a T */
        Node *rt = call_ret_type_node(g, n->kids[0]);
        if (rt && rt->kind == ND_TYPE_OPTIONAL && rt->nkids) e = rt->kids[0]->tok;
      }
      return e.len ? num_canon(e) : num_ty(g, n->kids[1]);
    }
    default:
      return (Token){0};
  }
}
/* the NumInfo of an expression's sized numeric type, or NULL if untyped */
static const NumInfo *num_of(Gen *g, Node *n) {
  Token t = num_ty(g, n);
  return t.len ? num_info(t) : NULL;
}

/* Can no value of the source integer type fail to convert? A widening inside
 * one signedness keeps every value, and an unsigned value fits any strictly
 * wider signed type. Everything else — a narrowing, or a change of signedness
 * at the same width — needs the runtime check (SYNTAX.md §6). Both backends
 * ask this question, so they agree on which conversions are free. */
static int conv_lossless(int sbits, int ssigned, int tbits, int tsigned) {
  if (ssigned == tsigned) return tbits >= sbits;
  return !ssigned && tsigned && tbits > sbits;
}
/* Is the argument of `T(x)` an integer literal, possibly negated? Sema has
 * already range-checked it against T (error[E0044]), so it needs no run-time
 * check — and must not get one: an untyped value is checked as an i64, which
 * would refuse `u64(18446744073709551615)`, a constant that fits. */
static int conv_literal(Node *n) {
  if (n && n->kind == ND_UNARY && n->tok.kind == TOK_MINUS && n->nkids == 1) n = n->kids[0];
  return n && n->kind == ND_INT;
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static void gen_expr(Gen *g, Node *n);
static void gen_stmt(Gen *g, Node *n);
/* loop frames — labels and `loop` as a value (§8) */
static int gen_loop_push(Gen *g, Node *n);
static void gen_loop_body(Gen *g, Node *body, int fi);
static void gen_loop_pop(Gen *g, int fi);
static void emit_trap_args(Gen *g, const NumInfo *k, Token at, int with_bits);
static void emit_elem_ctype(Gen *g, Token elem);
/* the constant length of a `[N]T` type (0 if it is not one) */
static long long array_type_len(Gen *g, Node *t);
/* the element type token of a slice/array expression, len 0 if not a slice */
static Token slice_elem_of(Gen *g, Node *n);
static void emit_switch_ternary(Gen *g, Node *sw);
static void gen_arm_value_k(Gen *g, Node *body, int sown);
static void gen_switch_stmt(Gen *g, Node *sw);
static void gen_select(Gen *g, Node *sel);
static void emit_defers(Gen *g, int on_error);
static FuncInfo *emit_guard(Gen *g, Node *call, char *tmp);
static void emit_err_test(Gen *g, const char *tmp, int res_void);
static void gen_catch_value(Gen *g, Node *n, FuncInfo *fi, const char *tmp);
/* The end of an inclusive slice `lo..=hi`, `hi + 1`, through opo_incl_end:
 * `hi + 1` on the i64 maximum overflowed (undefined in C), and on the u64
 * maximum it wrapped to 0, so `xs[0..=hi]` was an empty slice. Either end is
 * past every length, and opo_slice_chk traps on it. */
static void gen_incl_end(Gen *g, Node *hi) {
  const NumInfo *k = num_of(g, hi);
  bemit(&g->out, "opo_incl_end((long long)(");
  gen_expr(g, hi);
  bemit(&g->out, k && !k->is_float && !k->is_signed && k->bits == 64 ? "), 1)" : "), 0)");
}

/* §6: a float literal that meets an f32 operand is an f32. Sema writes one
 * back as `f32(c)`, but not in a generic body, which it checks per binding on
 * a copy: in an f32 instance (`a == 0.1`, `a * 0.1`, `a += 0.1` with `a: T`,
 * T = f32) the literal arrives bare, and C would widen `a` to meet a double.
 * It becomes that conversion here, to its f32 value exactly. */
static void f32_literal_meets(Gen *g, Node *lit, Node *other) {
  Node *f = lit;
  if (f && f->kind == ND_UNARY && f->tok.kind == TOK_MINUS && f->nkids == 1) f = f->kids[0];
  if (!f || f->kind != ND_FLOAT || !other || !name_is(num_ty(g, other), "f32")) return;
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

static const char *print_base(Token name) {
  if (name_is(name, "println")) return "opo_println";
  if (name_is(name, "print")) return "opo_print";
  if (name_is(name, "eprintln")) return "opo_eprintln";
  if (name_is(name, "eprint")) return "opo_eprint";
  return NULL;
}
static Node *arg_value(Node *arg) { return arg->kids[arg->nkids - 1]; }

/* the value expression of a block (its last statement's expression), or the
 * node itself if it isn't a block — used for if/switch in value position */
static Node *block_value(Node *n) {
  if (n->kind != ND_BLOCK || n->nkids == 0) return n;
  Node *last = n->kids[n->nkids - 1];
  if (last->kind == ND_EXPRSTMT) return last->kids[0];
  return last;
}

/* is `recv` a Console value? (a Console/FakeConsole binding, or ctx.io) */
static int is_console_recv(Gen *g, Node *recv) {
  if (recv->kind == ND_IDENT) {
    Binding *b = var_find(g, recv->tok);
    return b && name_is(b->sname, "Console");
  }
  if (recv->kind == ND_MEMBER && name_is(recv->tok, "io") &&
      recv->kids[0]->kind == ND_IDENT) {
    Binding *b = var_find(g, recv->kids[0]->tok);
    return b && name_is(b->sname, "Context");
  }
  return 0;
}
/* is `recv` a FileSystem value? (a FileSystem/FakeFileSystem binding, or ctx.fs) */
static int is_fs_recv(Gen *g, Node *recv) {
  if (recv->kind == ND_IDENT) {
    Binding *b = var_find(g, recv->tok);
    return b && name_is(b->sname, "FileSystem");
  }
  if (recv->kind == ND_MEMBER && name_is(recv->tok, "fs") &&
      recv->kids[0]->kind == ND_IDENT) {
    Binding *b = var_find(g, recv->kids[0]->tok);
    return b && name_is(b->sname, "Context");
  }
  return 0;
}

/* ARC (§11a) — defined with the expression emitter below */
static int arc_on(Gen *g);
static int type_is_str(Node *t);
static int type_is_optstr(Node *t);
static StructInfo *arc_struct(Gen *g, Token sname);
static Node *own_call_ret(Gen *g, Node *call, int *throws);
static int str_fresh(Gen *g, Node *e);
static int str_value(Gen *g, Node *n);
static int str_fresh_throwing(Gen *g, Node *call);
static void gen_raw(Gen *g, Node *n);
static void gen_borrow(Gen *g, Node *n);
static void gen_str_own(Gen *g, Node *e);
static void gen_struct_own(Gen *g, Node *e, StructInfo *s);
static void gen_own_as(Gen *g, Node *e, Node *t);
static void gen_str_arg(Gen *g, Node *e);
static int tmp_open(Gen *g);
static void emit_releases(Gen *g, int from);
static void own_last(Gen *g, Token name, int k);
static int place_owned(Gen *g, Node *e);
/* does a `string?` expression hand over a reference of its own? (a function
 * of ours returning one, or `f() catch null` on one returning a string) */
static int optstr_fresh(Gen *g, Node *e) {
  int th = 0;
  if (e->kind == ND_CALL) {
    Node *rt = own_call_ret(g, e, &th);
    return rt && !th && type_is_optstr(rt);
  }
  if (e->kind == ND_CATCH && e->kids[e->nkids - 1]->kind == ND_NULLLIT)
    return str_fresh_throwing(g, e->kids[0]);
  return 0;
}
/* Wrap a value/null into an Opt_<elem> literal (or copy an optional through).
 * `keep`: the consumer keeps it — a `string?` gets a reference of its own,
 * and so does a struct payload — rather than only reading it. */
static void gen_opt_rhs_k(Gen *g, Token elem, Node *rhs, int keep) {
  int ostr = arc_on(g) && name_is(elem, "string");
  /* an expression that already yields an optional (an optional var, a
   * Map.get/indexOf, a method returning T?) passes straight through */
  if ((rhs && opt_elem_of(g, rhs).len) ||
      /* `x catch null` also already yields an optional */
      (rhs && rhs->kind == ND_CATCH && rhs->kids[rhs->nkids - 1]->kind == ND_NULLLIT)) {
    if (ostr && keep && !optstr_fresh(g, rhs)) {
      bemit(&g->out, "opo_optstr_retain(");
      gen_raw(g, rhs);
      bemit(&g->out, ")");
    } else {
      gen_raw(g, rhs);
    }
    return;
  }
  bemit(&g->out, "(Opt_");
  bemit_tok(&g->out, elem);
  if (!rhs || rhs->kind == ND_NULLLIT) {
    bemit(&g->out, "){ .has = false, .val = 0 }");
  } else {
    bemit(&g->out, "){ .has = true, .val = ");
    if (ostr && keep) gen_str_own(g, rhs);
    else if (ostr) gen_borrow(g, rhs);
    else if (keep && arc_struct(g, elem)) gen_struct_own(g, rhs, arc_struct(g, elem));
    else gen_expr(g, rhs);
    bemit(&g->out, " }");
  }
}
static void gen_opt_rhs(Gen *g, Token elem, Node *rhs) { gen_opt_rhs_k(g, elem, rhs, 1); }

/* an error-code binding (catch capture) — printed by name, not as a number */
static int is_err_arg(Gen *g, Node *n) {
  if (n->kind != ND_IDENT) return 0;
  Binding *b = var_find(g, n->tok);
  return b && b->is_err;
}

/* is `n` an unsigned sized integer (printed with %llu, not %lld)? */
static int is_unsigned_arg(Gen *g, Node *n) {
  const NumInfo *k = num_of(g, n);
  return k && !k->is_float && !k->is_signed;
}

/* format() and the print family render integers, floats, bools, strings, enums
 * (as their backing integer) and error values. Anything aggregate reached the
 * "%s" fallback and was handed to printf as a pointer: a struct or a slice
 * crashed the program before its output was flushed (so `opo run` printed
 * nothing at all and exited 1, with no diagnostic) and `f() catch null` — an
 * optional — rendered the Opt struct's bytes. Report it at the argument. */
static int reject_unprintable(Gen *g, Node *a) {
  if (!a) return 0;
  if (a->kind == ND_CATCH && a->nkids > 0 &&
      a->kids[a->nkids - 1]->kind == ND_NULLLIT) {
    unsupported(g, a->tok, "printing an optional (`catch null`)");
    return 1;
  }
  if (is_err_arg(g, a)) return 0; /* an error value prints as its name */
  const char *what = NULL;
  Token sn = expr_struct_name(g, a);
  if (sn.len && struct_find(g, sn)) what = "printing a struct value";
  else if (sn.len && tagged_find(g, sn)) what = "printing a union value";
  else if (!is_string(g, a) && (coll_elem_of(g, a).len || slice_elem_of(g, a).len))
    what = "printing a slice or collection";
  if (!what) return 0;
  unsupported(g, a->tok, what);
  return 1;
}

/* A switch expression whose value type nothing here can tell would be printed
 * as a string whatever it holds; refuse it rather than guess. */
static int reject_untyped_switch(Gen *g, Node *a) {
  if (!a || a->kind != ND_SWITCH || infer(g, a) != TY_UNK) return 0;
  unsupported(g, a->tok, "printing a switch expression whose value type cannot be inferred");
  return 1;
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
  for (int i = 1; i < na; i++)
    if (reject_unprintable(g, args[i]) || reject_untyped_switch(g, args[i])) return;
  int flen;
  char *fb = lex_string_bytes(args[0]->tok, &flen); /* escapes decoded */
  /* opo_fmt, not printf: a string argument (%S) is written whole, a 0 byte
   * inside it included */
  bemit(&g->out, "opo_fmt(\"");
  int ai = 1; /* next value arg */
  Ty used[64];
  int nused = 0;
  for (int i = 0; i < flen; i++) {
    char c = fb[i];
    if (c == '{' && i + 1 < flen && fb[i + 1] == '}') {
      Ty t = (ai < na) ? (is_err_arg(g, args[ai]) ? TY_STR : infer(g, args[ai]))
                       : TY_STR;
      if (nused < 64) used[nused++] = t;
      ai++;
      i++; /* consume '}' */
      bemit(&g->out, t == TY_INT ? (ai - 1 < na && is_unsigned_arg(g, args[ai - 1]) ? "%llu" : "%lld")
                     : (t == TY_FLOAT || t == TY_BOOL || (ai - 1 < na && is_err_arg(g, args[ai - 1])))
                         ? "%s"  /* a float is rendered by opo_g; a bool, an error: C text */
                         : "%S"); /* a string of ours, by its length */
    } else if (c == '%') {
      bemit(&g->out, "%%");
    } else {
      bemit_cbytes(&g->out, &fb[i], 1);
    }
  }
  free(fb);
  bemit(&g->out, "\"");
  for (int k = 0; k < nused; k++) {
    Node *a = args[k + 1];
    bemit(&g->out, ", ");
    if (is_err_arg(g, a)) { bemit(&g->out, "opo_err_name("); gen_expr(g, a); bemit(&g->out, ")"); }
    else if (used[k] == TY_INT && is_unsigned_arg(g, a)) { bemit(&g->out, "(unsigned long long)("); gen_expr(g, a); bemit(&g->out, ")"); }
    else if (used[k] == TY_INT) { bemit(&g->out, "(long long)("); gen_expr(g, a); bemit(&g->out, ")"); }
    else if (used[k] == TY_FLOAT) { bemit(&g->out, "opo_g((char[32]){0}, (double)("); gen_expr(g, a); bemit(&g->out, "))"); }
    else if (used[k] == TY_BOOL) { bemit(&g->out, "(("); gen_expr(g, a); bemit(&g->out, ") ? \"true\" : \"false\")"); }
    else gen_borrow(g, a); /* read while formatting */
  }
  bemit(&g->out, ")");
}

static void gen_structlit(Gen *g, Node *n) {
  /* a collection literal as an expression: List<T>{} / Map<K,V>{} → fresh
   * runtime collection (works anywhere: struct fields, args, returns) */
  if (n->kids[0]->kind == ND_GENERIC) {
    Token head = n->kids[0]->tok;
    if (name_is(head, "List")) {
      Node *args = find_kid(n->kids[0], ND_TYPE_ARGS);
      bemit(&g->out, "opo_list_new(sizeof(");
      if (args && args->nkids > 0) emit_elem_ctype(g, args->kids[args->nkids - 1]->tok);
      else bemit(&g->out, "long long");
      bemit(&g->out, "))");
      return;
    }
    if (name_is(head, "Map")) { bemit(&g->out, "opo_map_new()"); return; }
  }
  StructInfo *si = struct_find(g, n->kids[0]->tok);
  /* An inline `[N]T` field set from another array value (`cells: make(v)`,
   * `cells: xs`) cannot be a C initializer: the literal is built in a
   * temporary and the elements are copied in after it. */
  int late = 0;
  char lt[32] = "";
  for (int i = 1, pos = 0; i < n->nkids; i++) {
    Node *f = n->kids[i];
    FieldInfo *fd = NULL;
    for (int k = 0; si && k < si->nfields && !fd; k++)
      if (f->kind == ND_FIELDINIT ? tok_eq(si->fields[k].name, f->tok) : k == pos) fd = &si->fields[k];
    if (f->kind != ND_FIELDINIT) pos++;
    Node *val = f->kind == ND_FIELDINIT ? f->kids[0] : f;
    if (fd && array_type_len(g, fd->type) && val->kind != ND_ARRAYLIT &&
        slice_elem_of(g, val).len)
      late = 1;
  }
  if (late) {
    snprintf(lt, sizeof(lt), "__sl%d", g->tmp++);
    bemit(&g->out, "({ ");
    bemit_tok(&g->out, n->kids[0]->tok);
    bemit(&g->out, " ");
    bemit(&g->out, lt);
    bemit(&g->out, " = ");
  }
  bemit(&g->out, "(");
  bemit_tok(&g->out, n->kids[0]->tok); /* the type name */
  bemit(&g->out, "){");
  int printed = 0, pos = 0;
  for (int i = 1; i < n->nkids; i++) {
    Node *f = n->kids[i];
    if (printed++) bemit(&g->out, ", ");
    Node *val = f;
    FieldInfo *fd = NULL;
    if (f->kind == ND_FIELDINIT) {
      bemit(&g->out, ".");
      bemit_tok(&g->out, f->tok);
      bemit(&g->out, " = ");
      val = f->kids[0];
      for (int k = 0; si && k < si->nfields && !fd; k++)
        if (tok_eq(si->fields[k].name, f->tok)) fd = &si->fields[k];
    } else if (si && pos < si->nfields) {
      fd = &si->fields[pos++]; /* positional */
    }
    /* a `T?` field holds an Opt_T: wrap null or a value known to be a plain
     * T (C brace elision would otherwise put the value in `.has` and leave
     * `.val` 0). Anything of unknown type is passed through as before. */
    Node *ft = fd ? fd->type : NULL;
    /* A `[]T` field is a view, and an array literal's storage lives only until
     * the enclosing block returns: `xs: []i64 = [1, 2, 3]` read garbage as soon
     * as the struct outlived the literal. A fixed `[N]T` field holds its
     * elements inline and is the way to own them. */
    if (ft && ft->kind == ND_TYPE_SLICE && val->kind == ND_ARRAYLIT) {
      unsupported(g, f->tok,
                  "an array literal in a `[]T` field (its storage would not "
                  "outlive the literal — declare the field `[N]T`)");
      continue;
    }
    /* an inline array field takes an initializer list, not an OpoSlice */
    long long falen = array_type_len(g, ft);
    if (falen && late && val->kind != ND_ARRAYLIT && slice_elem_of(g, val).len) {
      bemit(&g->out, "{0}"); /* copied in below */
      continue;
    }
    if (falen) {
      if (val->kind != ND_ARRAYLIT) {
        unsupported(g, f->tok, "this value for a fixed-size array field");
      } else if (val->nkids > falen) {
        unsupported(g, f->tok, "more values than this array field holds");
      } else if (val->nkids == 0) {
        bemit(&g->out, "{0}");
      } else {
        bemit(&g->out, "{ ");
        for (int k = 0; k < val->nkids; k++) {
          if (k) bemit(&g->out, ", ");
          gen_expr(g, val->kids[k]);
        }
        bemit(&g->out, " }"); /* C zeroes any element the literal omits */
      }
      continue;
    }
    if (ft && ft->kind == ND_TYPE_OPTIONAL && ft->nkids > 0 &&
        ft->kids[0]->kind == ND_TYPE_NAME &&
        (val->kind == ND_NULLLIT ||
         (!opt_elem_of(g, val).len && val->kind != ND_CATCH &&
          (infer(g, val) != TY_UNK || val->kind == ND_STRUCTLIT))))
      gen_opt_rhs(g, ft->kids[0]->tok, val);
    else if (type_is_optstr(ft))
      gen_opt_rhs(g, ft->kids[0]->tok, val); /* an optional passed through, owned */
    else
      gen_own_as(g, val, ft); /* the struct owns its strings (§11a) */
  }
  bemit(&g->out, "}");
  if (!late) return;
  bemit(&g->out, "; ");
  for (int i = 1, fpos = 0; i < n->nkids; i++) {
    Node *f = n->kids[i];
    FieldInfo *fd = NULL;
    for (int k = 0; si && k < si->nfields && !fd; k++)
      if (f->kind == ND_FIELDINIT ? tok_eq(si->fields[k].name, f->tok) : k == fpos) fd = &si->fields[k];
    if (f->kind != ND_FIELDINIT) fpos++;
    Node *val = f->kind == ND_FIELDINIT ? f->kids[0] : f;
    long long falen = fd ? array_type_len(g, fd->type) : 0;
    if (!falen || val->kind == ND_ARRAYLIT || !slice_elem_of(g, val).len) continue;
    char nb[256];
    bemit(&g->out, "{ OpoSlice __v = ");
    gen_arr_use(g, val);
    snprintf(nb, sizeof(nb),
             "; memcpy(%s.%.*s, __v.ptr, sizeof %s.%.*s[0] * (__v.len < %lld ? __v.len : %lld)); } ",
             lt, fd->name.len, fd->name.start, lt, fd->name.len, fd->name.start, falen, falen);
    bemit(&g->out, nb);
  }
  bemit(&g->out, lt);
  bemit(&g->out, "; })");
}

/* number of ND_ARG children of a call */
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
    if (n->kids[j]->kind == ND_ARG && k++ == i) return arg_value(n->kids[j]);
  return NULL;
}

/* Sema binds every call it can resolve to its declaration (§7): named
 * arguments go to their parameters and omitted ones get their defaults, so a
 * call reaches a backend with exactly one argument per parameter. A call sema
 * could not resolve — a method on a receiver whose type it cannot tell — is
 * left as written, and passing it on short would read missing arguments from
 * nowhere. `want` is what the declaration takes; 1 when the counts agree. */
static int call_arity_ok(Gen *g, Node *call, Token name, int want) {
  int have = call_argc(call);
  if (have == want) return 1;
  char what[256];
  snprintf(what, sizeof what,
           "a call sema could not resolve whose arguments do not match "
           "(`%.*s` takes %d, this call passes %d; declare the receiver's type, "
           "`let r: T = ...`, so sema can fill in defaults)",
           name.len, name.start, want, have);
  unsupported(g, call->tok, what);
  return 0;
}

static void gen_call(Gen *g, Node *n) {
  Node *callee = n->kids[0];
  /* may a `[N]T` result stay in frame storage? (see gen_arr_use) */
  int arr_frame = g->arr_ctx == n;
  g->arr_ctx = NULL;

  /* format(...) builtin */
  if (callee->kind == ND_IDENT && name_is(callee->tok, "format")) {
    gen_format(g, n);
    return;
  }

  /* wrapTruncate(T, x) (§6): the explicit opt-in to silent truncation — keep
   * the low bits of `x` and reinterpret them in `T`. This is the one integer
   * conversion that never traps, so it lowers to a bare C cast. */
  if (callee->kind == ND_IDENT && name_is(callee->tok, "wrapTruncate") &&
      call_argc(n) == 2) {
    Node *t = call_arg_n(n, 0), *v = call_arg_n(n, 1);
    const char *cty = (t && t->kind == ND_IDENT) ? c_prim(t->tok) : NULL;
    if (cty && num_info(t->tok) && !num_info(t->tok)->is_float) {
      bemit(&g->out, "(");
      bemit(&g->out, cty);
      bemit(&g->out, ")(");
      gen_expr(g, v);
      bemit(&g->out, ")");
      return;
    }
  }

  /* explicit numeric conversion: T(x) where T is a primitive number type.
   * Lowers to a C cast — opossum has no implicit coercion, so these are the
   * only place widths change. `char`/`byte` included; `bool`/`string` are not
   * casts and fall through to the normal call path. */
  if (callee->kind == ND_IDENT && call_argc(n) == 1) {
    Ty ct = ty_from_name(callee->tok);
    const char *cty = c_prim(callee->tok);
    if (cty && (ct == TY_INT || ct == TY_FLOAT)) {
      Node *arg = call_arg_n(n, 0);
      const NumInfo *tk = num_info(callee->tok);
      const NumInfo *sk = arg ? num_of(g, arg) : NULL;
      /* to an integer type the conversion is *checked* (§6): a value the type
       * cannot hold traps instead of becoming a different number. An untyped
       * source is the historical signed 64-bit value. */
      int fromf = arg && (sk ? sk->is_float : infer(g, arg) == TY_FLOAT);
      if (arg && tk && !tk->is_float && fromf) {
        /* from a float: truncate toward zero, and trap unless the result fits
         * — a C cast of an out-of-range double is undefined behaviour */
        bemit(&g->out, "(");
        bemit(&g->out, cty);
        bemit(&g->out, ")");
        bemit(&g->out, tk->is_signed ? "opo_f2s((double)(" : "opo_f2u((double)(");
        gen_expr(g, arg);
        bemit(&g->out, ")");
        emit_trap_args(g, tk, callee->tok, 1);
        return;
      }
      if (arg && tk && !tk->is_float && !conv_literal(arg) && !fromf) {
        int sb = sk ? sk->bits : 64, ss = sk ? sk->is_signed : 1;
        if (!conv_lossless(sb, ss, tk->bits, tk->is_signed)) {
          bemit(&g->out, "(");
          bemit(&g->out, cty);
          bemit(&g->out, ")");
          bemit(&g->out, ss ? (tk->is_signed ? "opo_i2s((int64_t)(" : "opo_i2u((int64_t)(")
                            : (tk->is_signed ? "opo_u2s((uint64_t)(" : "opo_u2u((uint64_t)("));
          gen_expr(g, arg);
          bemit(&g->out, ")");
          emit_trap_args(g, tk, callee->tok, 1);
          return;
        }
      }
      bemit(&g->out, "(");
      bemit(&g->out, cty);
      bemit(&g->out, ")(");
      gen_expr(g, arg);
      bemit(&g->out, ")");
      return;
    }
  }

  /* assert(cond) — a bug trap, not a recoverable error */
  if (callee->kind == ND_IDENT && name_is(callee->tok, "assert") &&
      call_argc(n) == 1) {
    Node *arg = NULL;
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { arg = arg_value(n->kids[i]); break; }
    bemit(&g->out, "opo_assert_at(");
    gen_expr(g, arg);
    bemit(&g->out, ", ");
    emit_trap_loc(g, callee->tok);
    bemit(&g->out, ")");
    return;
  }

  /* pointer / MMIO intrinsics (§15). A volatile access must survive the C
     optimizer, so each goes through a volatile-qualified lvalue. */
  if (callee->kind == ND_IDENT) {
    Node *a0 = NULL, *a1 = NULL;
    int seen = 0;
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) {
        if (seen == 0) a0 = arg_value(n->kids[i]);
        else if (seen == 1) a1 = arg_value(n->kids[i]);
        seen++;
      }
    if (name_is(callee->tok, "ptrFromInt") && a0) {
      bemit(&g->out, "(void*)(uintptr_t)("); gen_expr(g, a0); bemit(&g->out, ")");
      return;
    }
    if (name_is(callee->tok, "intFromPtr") && a0) {
      bemit(&g->out, "(long long)(uintptr_t)("); gen_expr(g, a0); bemit(&g->out, ")");
      return;
    }
    /* the access has the pointee's width (F2): it was always 64-bit, so a
     * store to a `u32` overwrote the next four bytes too, and a load read
     * them. A pointer with no pointee type (`void*`, an unannotated
     * ptrFromInt) keeps the old 64-bit access. */
    if (name_is(callee->tok, "volatileLoad") && a0) {
      bemit(&g->out, "(*OPO_VOLATILE_PTR("); gen_expr(g, a0); bemit(&g->out, "))");
      return;
    }
    if (name_is(callee->tok, "volatileStore") && a0 && a1) {
      bemit(&g->out, "(*OPO_VOLATILE_PTR("); gen_expr(g, a0);
      bemit(&g->out, ") = ("); gen_expr(g, a1); bemit(&g->out, "))");
      return;
    }
    if (name_is(callee->tok, "fence") && !a0) {
      bemit(&g->out, "__sync_synchronize()");
      return;
    }
    if (name_is(callee->tok, "bitCast") && a0 && a1 && a1->kind == ND_IDENT) {
      /* reinterpret the bits, not a numeric conversion */
      bemit(&g->out, "({ ");
      emit_elem_ctype(g, a1->tok);
      bemit(&g->out, " __bc; __builtin_memcpy(&__bc, &(__typeof__(");
      gen_expr(g, a0);
      bemit(&g->out, ")){");
      gen_expr(g, a0);
      bemit(&g->out, "}, sizeof(__bc) < sizeof(");
      gen_expr(g, a0);
      bemit(&g->out, ") ? sizeof(__bc) : sizeof(");
      gen_expr(g, a0);
      bemit(&g->out, ")); __bc; })");
      return;
    }
  }

  /* comptime reflection intrinsics over a type argument (§13):
   *   sizeOf(T) alignOf(T) → integer; typeName(T) → string; fieldCount(T) → int.
   * The argument is a bare type name; C constant-folds sizeof/_Alignof. */
  if (callee->kind == ND_IDENT && call_argc(n) == 1 &&
      (name_is(callee->tok, "sizeOf") || name_is(callee->tok, "alignOf") ||
       name_is(callee->tok, "typeName") || name_is(callee->tok, "fieldCount"))) {
    Node *arg = NULL;
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { arg = arg_value(n->kids[i]); break; }
    if (arg && arg->kind == ND_IDENT) {
      if (name_is(callee->tok, "sizeOf")) {
        bemit(&g->out, "(long long)sizeof("); emit_elem_ctype(g, arg->tok); bemit(&g->out, ")");
        return;
      }
      if (name_is(callee->tok, "alignOf")) {
        bemit(&g->out, "(long long)_Alignof("); emit_elem_ctype(g, arg->tok); bemit(&g->out, ")");
        return;
      }
      if (name_is(callee->tok, "typeName")) {
        gen_str_lit(g, arg->tok.start, arg->tok.len);
        return;
      }
      if (name_is(callee->tok, "fieldCount")) {
        StructInfo *s = struct_find(g, arg->tok);
        char b[16]; snprintf(b, sizeof(b), "%d", s ? s->nfields : 0);
        bemit(&g->out, b);
        return;
      }
    }
  }

  /* string builtin methods: recv.method(args) where recv is a string */
  if (callee->kind == ND_MEMBER && is_string(g, callee->kids[0])) {
    Node *recv = callee->kids[0];
    struct { const char *m, *fn; int argc; } smap[] = {
        {"trim", "opo_str_trim", 0},          {"startsWith", "opo_str_starts", 1},
        {"contains", "opo_str_contains", 1},  {"dropPrefix", "opo_str_drop_prefix", 1},
        {"indexOf", "opo_str_index", 1},      {"toInt", "opo_str_toInt", 0},
        {"split", "opo_str_split", 1},        {"endsWith", "opo_str_ends", 1},
        {"lastIndexOf", "opo_str_last_index", 1}, {"replace", "opo_str_replace", 2},
        {"toUpper", "opo_str_upper", 0},      {"toLower", "opo_str_lower", 0},
        {"repeat", "opo_str_repeat", 1},      {"trimStart", "opo_str_trim_start", 0},
        {"trimEnd", "opo_str_trim_end", 0},   {"splitLines", "opo_str_split_lines", 0},
        {"toFloat", "opo_str_toFloat", 0},
    };
    for (size_t i = 0; i < sizeof(smap) / sizeof(smap[0]); i++) {
      if (name_is(callee->tok, smap[i].m)) {
        if (call_argc(n) != smap[i].argc) {
          char msg[96];
          snprintf(msg, sizeof(msg), "string.%s with %d argument(s) (it takes %d)",
                   smap[i].m, call_argc(n), smap[i].argc);
          unsupported(g, n->tok, msg);
          return;
        }
        bemit(&g->out, smap[i].fn);
        bemit(&g->out, "(");
        gen_borrow(g, recv); /* read during the call */
        for (int k = 1; k < n->nkids; k++) {
          if (n->kids[k]->kind != ND_ARG) continue;
          bemit(&g->out, ", ");
          if (name_is(callee->tok, "repeat")) bemit(&g->out, "(long long)(");
          gen_borrow(g, arg_value(n->kids[k]));
          if (name_is(callee->tok, "repeat")) bemit(&g->out, ")");
        }
        /* a trap names where it fired, like the bounds checks */
        if (name_is(callee->tok, "repeat")) { bemit(&g->out, ", "); emit_trap_loc(g, callee->tok); }
        bemit(&g->out, ")");
        return;
      }
    }
    /* toInt is throwing — handled by the try/catch machinery, not here */
  }

  /* string.fromBytesLossy(bytes) → interpret bytes as text */
  if (callee->kind == ND_MEMBER && callee->kids[0]->kind == ND_IDENT &&
      name_is(callee->kids[0]->tok, "string") &&
      name_is(callee->tok, "fromBytesLossy")) {
    bemit(&g->out, "opo_str_from_bytes(");
    for (int k = 1; k < n->nkids; k++)
      if (n->kids[k]->kind == ND_ARG) { gen_expr(g, arg_value(n->kids[k])); break; }
    bemit(&g->out, ")");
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

  /* Console capability methods: io.println/print/eprintln/eprint(arg) — dispatch
   * at runtime so a fake console captures instead of writing to the terminal */
  if (callee->kind == ND_MEMBER && print_base(callee->tok) &&
      is_console_recv(g, callee->kids[0])) {
    Node *recv = callee->kids[0];
    int nl = name_is(callee->tok, "println") || name_is(callee->tok, "eprintln");
    int err = name_is(callee->tok, "eprintln") || name_is(callee->tok, "eprint");
    Node *arg = NULL;
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { arg = arg_value(n->kids[i]); break; }
    if (reject_unprintable(g, arg)) return;
    bemit(&g->out, "opo_console_write(");
    gen_raw(g, recv);
    bemit(&g->out, ", ");
    Ty t = arg ? infer(g, arg) : TY_STR;
    int iserr = arg && is_err_arg(g, arg);
    /* a number is rendered into a statement temporary (it was never freed) */
    int numtmp = arg && (iserr || t == TY_INT || t == TY_FLOAT) && tmp_open(g);
    /* the texts are string literals with headers, as every string printed
     * is: the printer reads its length from the header (opo_put) */
    if (!arg) gen_str_lit(g, "", 0);
    /* an error value: its name, as format("{}", e) renders it, not its code */
    else if (iserr) { bemit(&g->out, "opo_format(\"%s\", opo_err_name("); gen_expr(g, arg); bemit(&g->out, "))"); }
    else if (t == TY_INT && is_unsigned_arg(g, arg)) { bemit(&g->out, "opo_format(\"%llu\", (unsigned long long)("); gen_expr(g, arg); bemit(&g->out, "))"); }
    else if (t == TY_INT) { bemit(&g->out, "opo_format(\"%lld\", (long long)("); gen_expr(g, arg); bemit(&g->out, "))"); }
    else if (t == TY_FLOAT) { bemit(&g->out, "opo_format(\"%s\", opo_g((char[32]){0}, (double)("); gen_expr(g, arg); bemit(&g->out, ")))"); }
    else if (t == TY_BOOL) {
      bemit(&g->out, "(("); gen_expr(g, arg); bemit(&g->out, ") ? ");
      gen_str_lit(g, "true", 4); bemit(&g->out, " : "); gen_str_lit(g, "false", 5); bemit(&g->out, ")");
    }
    else gen_borrow(g, arg);
    if (numtmp) bemit(&g->out, ")");
    char tail[24];
    snprintf(tail, sizeof(tail), ", %d, %d)", nl, err);
    bemit(&g->out, tail);
    return;
  }

  /* ctx.args.get(i) — the program's arguments */
  if (callee->kind == ND_MEMBER && name_is(callee->tok, "get") &&
      callee->kids[0]->kind == ND_MEMBER && name_is(callee->kids[0]->tok, "args")) {
    bemit(&g->out, "opo_args_get(");
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { gen_expr(g, arg_value(n->kids[i])); break; }
    bemit(&g->out, ")");
    return;
  }

  /* Channel.close() */
  if (callee->kind == ND_MEMBER && name_is(callee->tok, "close") &&
      is_chan(g, callee->kids[0])) {
    bemit(&g->out, "opo_chan_close(");
    gen_expr(g, callee->kids[0]);
    bemit(&g->out, ")");
    return;
  }

  /* Net.fetch(url) — throwing; returns a Response (stub: always 200) */
  if (callee->kind == ND_MEMBER && name_is(callee->tok, "fetch")) {
    bemit(&g->out, "opo_net_fetch(");
    gen_expr(g, callee->kids[0]);
    bemit(&g->out, ", ");
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { gen_expr(g, arg_value(n->kids[i])); break; }
    bemit(&g->out, ")");
    return;
  }

  /* FileSystem.readAll(path) — throwing; returns the file contents as a string */
  if (callee->kind == ND_MEMBER && name_is(callee->tok, "readAll") &&
      is_fs_recv(g, callee->kids[0])) {
    bemit(&g->out, "opo_fs_read(");
    gen_raw(g, callee->kids[0]);
    bemit(&g->out, ", ");
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { gen_borrow(g, arg_value(n->kids[i])); break; }
    bemit(&g->out, ")");
    return;
  }

  /* FileSystem.writeBytes(path, bytes) — emit a binary file; returns the count */
  if (callee->kind == ND_MEMBER && name_is(callee->tok, "writeBytes") &&
      is_fs_recv(g, callee->kids[0])) {
    Node *w0 = NULL, *w1 = NULL;
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { if (!w0) w0 = arg_value(n->kids[i]); else w1 = arg_value(n->kids[i]); }
    bemit(&g->out, "opo_fs_write(");
    gen_expr(g, callee->kids[0]);
    bemit(&g->out, ", ");
    if (w0) gen_expr(g, w0);
    bemit(&g->out, ", ");
    if (w1) gen_expr(g, w1);
    bemit(&g->out, ")");
    return;
  }

  /* FileSystem.put(name, content) — populate a fake filesystem */
  if (callee->kind == ND_MEMBER && name_is(callee->tok, "put") &&
      is_fs_recv(g, callee->kids[0])) {
    Node *a0 = NULL, *a1 = NULL;
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { if (!a0) a0 = arg_value(n->kids[i]); else a1 = arg_value(n->kids[i]); }
    bemit(&g->out, "opo_fs_put(&(");
    gen_raw(g, callee->kids[0]);
    bemit(&g->out, "), ");
    gen_str_own(g, a0); /* its map owns the name and the content */
    bemit(&g->out, ", ");
    gen_str_own(g, a1);
    bemit(&g->out, ")");
    return;
  }

  /* print/println family */
  if (callee->kind == ND_MEMBER || callee->kind == ND_IDENT) {
    const char *base = print_base(callee->tok);
    if (base) {
      Node *arg = NULL;
      for (int i = 1; i < n->nkids; i++)
        if (n->kids[i]->kind == ND_ARG) { arg = arg_value(n->kids[i]); break; }
      if (reject_unprintable(g, arg) || reject_untyped_switch(g, arg)) return;
      Ty t = arg ? infer(g, arg) : TY_STR;
      const NumInfo *nk = arg ? num_of(g, arg) : NULL;
      /* every variant has a stderr twin: `eprintln(42)` named an
       * opo_eprintln_int that was never declared (F27). An error value
       * prints its name, as format("{}", e) does; it printed its code. */
      const char *suffix =
          (arg && is_err_arg(g, arg)) ? "_err"
          : (t == TY_INT) ? (nk && !nk->is_float && !nk->is_signed ? "_u64" : "_int")
          : (t == TY_FLOAT) ? "_f64"
          : (t == TY_BOOL) ? "_bool" : "";
      bemit(&g->out, base);
      bemit(&g->out, suffix);
      bemit(&g->out, "(");
      if (arg) gen_borrow(g, arg); else gen_str_lit(g, "", 0);
      bemit(&g->out, ")");
      return;
    }
  }

  /* slice.map((x) => expr) — apply a lambda over a slice into a new slice */
  if (callee->kind == ND_MEMBER && name_is(callee->tok, "map") && call_lambda(n)) {
    Node *recv = callee->kids[0];
    Node *lam = call_lambda(n);
    Node *params = find_kid(lam, ND_PARAMS);
    Node *body = lam->kids[lam->nkids - 1];
    Token src = slice_elem_of(g, recv);
    Token res = map_result_elem(g, n);
    char s[32], i[32], b[32];
    snprintf(s, sizeof(s), "__ms%d", g->tmp++);
    snprintf(i, sizeof(i), "__mi%d", g->tmp++);
    snprintf(b, sizeof(b), "__mb%d", g->tmp++);
    bemit(&g->out, "({ OpoSlice ");
    bemit(&g->out, s); bemit(&g->out, " = "); gen_expr(g, recv); bemit(&g->out, "; ");
    emit_elem_ctype(g, res); bemit(&g->out, " *"); bemit(&g->out, b);
    bemit(&g->out, " = malloc(("); bemit(&g->out, s); bemit(&g->out, ".len?");
    bemit(&g->out, s); bemit(&g->out, ".len:1)*sizeof("); emit_elem_ctype(g, res);
    bemit(&g->out, ")); for (size_t "); bemit(&g->out, i); bemit(&g->out, "=0; ");
    bemit(&g->out, i); bemit(&g->out, "<"); bemit(&g->out, s); bemit(&g->out, ".len; ");
    bemit(&g->out, i); bemit(&g->out, "++) { ");
    int save = g->nvars;
    if (params && params->nkids > 0) {
      emit_elem_ctype(g, src); bemit(&g->out, " ");
      bemit_tok(&g->out, params->kids[0]->tok);
      bemit(&g->out, " = OPO_AT("); emit_elem_ctype(g, src); bemit(&g->out, ", ");
      bemit(&g->out, s); bemit(&g->out, ", "); bemit(&g->out, i); bemit(&g->out, ", ");
      emit_trap_loc(g, n->tok); bemit(&g->out, "); ");
      Token esn = (struct_find(g, src) || tagged_find(g, src)) ? src : (Token){0};
      var_set_n(g, params->kids[0]->tok, ty_from_name(src), esn, 0, src);
    }
    bemit(&g->out, b); bemit(&g->out, "["); bemit(&g->out, i); bemit(&g->out, "] = (");
    gen_expr(g, body);
    bemit(&g->out, "); } (OpoSlice){ "); bemit(&g->out, b); bemit(&g->out, ", ");
    bemit(&g->out, s); bemit(&g->out, ".len }; })");
    g->nvars = save;
    return;
  }

  /* slice.max() — the maximum element, or absent if empty */
  if (callee->kind == ND_MEMBER && name_is(callee->tok, "max") && call_argc(n) == 0) {
    Node *recv = callee->kids[0];
    Token elem = slice_elem_of(g, recv);
    if (elem.len) {
      char s[32], i[32];
      snprintf(s, sizeof(s), "__xs%d", g->tmp++);
      snprintf(i, sizeof(i), "__xi%d", g->tmp++);
      bemit(&g->out, "({ OpoSlice "); bemit(&g->out, s); bemit(&g->out, " = ");
      gen_expr(g, recv); bemit(&g->out, "; bool __xh=false; ");
      emit_elem_ctype(g, elem); bemit(&g->out, " __xm=0; for (size_t ");
      bemit(&g->out, i); bemit(&g->out, "=0; "); bemit(&g->out, i); bemit(&g->out, "<");
      bemit(&g->out, s); bemit(&g->out, ".len; "); bemit(&g->out, i); bemit(&g->out, "++) { ");
      emit_elem_ctype(g, elem); bemit(&g->out, " __xv=OPO_AT("); emit_elem_ctype(g, elem);
      bemit(&g->out, ", "); bemit(&g->out, s); bemit(&g->out, ", "); bemit(&g->out, i);
      bemit(&g->out, ", "); emit_trap_loc(g, n->tok);
      bemit(&g->out, "); if (!__xh || __xv>__xm) { __xm=__xv; __xh=true; } } (Opt_");
      bemit_tok(&g->out, elem); bemit(&g->out, "){ __xh, __xm }; })");
      return;
    }
  }

  /* ARC (§11a): Box.new(v), box.get(), rcOf(box), and arcLive() introspection */
  if (callee->kind == ND_IDENT && name_is(callee->tok, "arcLive") && call_argc(n) == 0) {
    bemit(&g->out, "opo_arc_live_count()");
    return;
  }
  if (callee->kind == ND_IDENT && name_is(callee->tok, "collLive") && call_argc(n) == 0) {
    bemit(&g->out, "opo_coll_live_count()");
    return;
  }
  /* strLive(): how many heap strings are alive — proves strings are freed */
  if (callee->kind == ND_IDENT && name_is(callee->tok, "strLive") && call_argc(n) == 0 &&
      !var_find(g, callee->tok) && !func_info(g, callee->tok)) {
    bemit(&g->out, "opo_str_live_count()");
    return;
  }
  if (callee->kind == ND_IDENT && name_is(callee->tok, "rcOf") && call_argc(n) == 1) {
    bemit(&g->out, "opo_box_rc(");
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { gen_expr(g, arg_value(n->kids[i])); break; }
    bemit(&g->out, ")");
    return;
  }
  /* weakAlive(box) — false once the referent's value has been deallocated */
  if (callee->kind == ND_IDENT && name_is(callee->tok, "weakAlive") && call_argc(n) == 1) {
    bemit(&g->out, "opo_weak_alive(");
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { gen_expr(g, arg_value(n->kids[i])); break; }
    bemit(&g->out, ")");
    return;
  }
  if (callee->kind == ND_MEMBER && callee->kids[0]->kind == ND_IDENT &&
      name_is(callee->kids[0]->tok, "Box") && name_is(callee->tok, "new")) {
    bemit(&g->out, "opo_box_new(");
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { gen_expr(g, arg_value(n->kids[i])); break; }
    bemit(&g->out, ")");
    return;
  }
  if (callee->kind == ND_MEMBER && name_is(callee->tok, "get") &&
      is_box_expr(g, callee->kids[0])) {
    bemit(&g->out, "opo_box_get(");
    gen_expr(g, callee->kids[0]);
    bemit(&g->out, ")");
    return;
  }

  /* arena (§11c): Arena.init(parent), arena.alloc(T, n), arena.deinit() */
  if (callee->kind == ND_MEMBER && callee->kids[0]->kind == ND_IDENT &&
      name_is(callee->kids[0]->tok, "Arena") && name_is(callee->tok, "init")) {
    bemit(&g->out, "opo_arena_new(");
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { gen_expr(g, arg_value(n->kids[i])); break; }
    bemit(&g->out, ")");
    return;
  }
  if (callee->kind == ND_MEMBER && callee->kids[0]->kind == ND_IDENT) {
    Binding *rb = var_find(g, callee->kids[0]->tok);
    if (rb && name_is(rb->sname, "Arena")) {
      if (name_is(callee->tok, "alloc") && call_argc(n) == 2) {
        Node *ty = NULL, *cnt = NULL;
        for (int i = 1; i < n->nkids; i++)
          if (n->kids[i]->kind == ND_ARG) { if (!ty) ty = arg_value(n->kids[i]); else cnt = arg_value(n->kids[i]); }
        bemit(&g->out, "opo_arena_alloc(&");
        gen_expr(g, callee->kids[0]);
        bemit(&g->out, ", ");
        gen_expr(g, cnt);
        bemit(&g->out, ", sizeof(");
        emit_elem_ctype(g, ty->tok);
        bemit(&g->out, "))");
        return;
      }
      if (name_is(callee->tok, "deinit")) {
        bemit(&g->out, "opo_arena_deinit(&");
        gen_expr(g, callee->kids[0]);
        bemit(&g->out, ")");
        return;
      }
    }
  }

  /* allocator builtins: alloc.alloc(T, n) / alloc.free(slice) */
  if (callee->kind == ND_MEMBER && name_is(callee->tok, "alloc") && call_argc(n) == 2) {
    Node *ty = NULL, *cnt = NULL;
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { if (!ty) ty = arg_value(n->kids[i]); else cnt = arg_value(n->kids[i]); }
    bemit(&g->out, "opo_alloc(");
    gen_expr(g, cnt);
    bemit(&g->out, ", sizeof(");
    emit_elem_ctype(g, ty->tok); /* first arg is the element type name */
    bemit(&g->out, "))");
    return;
  }
  if (callee->kind == ND_MEMBER && name_is(callee->tok, "free") && call_argc(n) == 1) {
    bemit(&g->out, "opo_free(");
    for (int i = 1; i < n->nkids; i++)
      if (n->kids[i]->kind == ND_ARG) { gen_expr(g, arg_value(n->kids[i])); break; }
    bemit(&g->out, ")");
    return;
  }

  /* xs.join(sep) on []string / [N]string / List<string> */
  if (is_string_join(g, n)) {
    Node *recv = callee->kids[0];
    int list = name_is(coll_name(g, recv), "List");
    if (call_argc(n) != 1) { unsupported(g, n->tok, "join without exactly one separator"); return; }
    bemit(&g->out, list ? "opo_str_join_list(" : "opo_str_join_slice(");
    gen_raw(g, recv);
    for (int k = 1; k < n->nkids; k++)
      if (n->kids[k]->kind == ND_ARG) { bemit(&g->out, ", "); gen_borrow(g, arg_value(n->kids[k])); }
    bemit(&g->out, ")");
    return;
  }

  /* Map / List builtin methods */
  if (callee->kind == ND_MEMBER) {
    Node *recv = callee->kids[0];
    Token coll = coll_name(g, recv);
    if (coll.len) {
      Node *a0 = NULL, *a1 = NULL;
      for (int i = 1; i < n->nkids; i++)
        if (n->kids[i]->kind == ND_ARG) { if (!a0) a0 = arg_value(n->kids[i]); else if (!a1) a1 = arg_value(n->kids[i]); }
      if (name_is(coll, "Map")) {
        /* the runtime Map is a pair of string arrays, so a key or value of any
         * other type reaches opo_map_put as a `const char *` it is not — an
         * integer value was passed as a pointer under -Wint-conversion, which
         * is only a warning in some clangs */
        Token mk = coll_key_of(g, recv), mv = coll_elem_of(g, recv);
        if ((mk.len && !name_is(mk, "string")) ||
            (mv.len && !name_is(mv, "string"))) {
          unsupported(g, callee->tok, "a Map whose keys or values are not strings");
          return;
        }
        if (name_is(callee->tok, "get")) {
          bemit(&g->out, "opo_map_get("); gen_raw(g, recv); bemit(&g->out, ", "); gen_borrow(g, a0); bemit(&g->out, ")");
          return;
        }
        if (name_is(callee->tok, "put")) { /* the map owns its keys and values */
          bemit(&g->out, "opo_map_put(&("); gen_raw(g, recv); bemit(&g->out, "), "); gen_str_own(g, a0); bemit(&g->out, ", "); gen_str_own(g, a1); bemit(&g->out, ")");
          return;
        }
      } else { /* List */
        Token elem = coll_elem_of(g, recv); /* element type (list local OR field) */
        if (name_is(callee->tok, "append")) {
          /* the list owns its elements (§11a): a string or a struct with
           * strings goes in with a reference of its own */
          bemit(&g->out, "(*("); emit_elem_ctype(g, elem); bemit(&g->out, "*)opo_list_slot(&(");
          gen_raw(g, recv); bemit(&g->out, ")) = (");
          if (arc_on(g) && name_is(elem, "string")) gen_str_own(g, a0);
          else if (arc_struct(g, elem)) gen_struct_own(g, a0, arc_struct(g, elem));
          else gen_expr(g, a0);
          bemit(&g->out, "))");
          return;
        }
      }
    }
  }

  /* method / associated call: recv.method(args) */
  if (callee->kind == ND_MEMBER) {
    Node *recv = callee->kids[0];
    StructInfo *s = recv_struct(g, recv);
    MethodInfo *m = s ? method_find(s, callee->tok) : NULL;
    if (s && m) {
      int associated = (recv->kind == ND_IDENT && !var_find(g, recv->tok));
      if (!call_arity_ok(g, n, m->name, m->nargs + (m->has_self && associated)))
        return;
      Binding *rb = (recv->kind == ND_IDENT) ? var_find(g, recv->tok) : NULL;
      int recv_ptr = rb ? rb->is_ptr : (recv->kind == ND_SELF ? g->self_ptr : 0);
      long long srn = sret_len(g, m->ret_type, m->throws);
      if (srn && !arr_frame) bemit(&g->out, "opo_arr_dup(");
      bemit_tok(&g->out, s->name);
      bemit(&g->out, "_");
      bemit_tok(&g->out, m->name);
      bemit(&g->out, "(");
      int printed = 0;
      if (srn) { emit_sret_arg(g, m->ret_type, srn); printed = 1; }
      if (m->has_self && !associated) {
        if (printed) bemit(&g->out, ", ");
        /* the receiver is borrowed (or addressed): no reference is taken */
        if (m->self_ptr) {
          if (!recv_ptr) bemit(&g->out, "&");
          gen_raw(g, recv);
        } else {
          if (recv_ptr) { bemit(&g->out, "(*"); gen_raw(g, recv); bemit(&g->out, ")"); }
          else gen_raw(g, recv);
        }
        printed = 1;
      }
      for (int i = 1; i < n->nkids; i++) {
        if (n->kids[i]->kind != ND_ARG) continue;
        if (printed++) bemit(&g->out, ", ");
        Node *av = arg_value(n->kids[i]);
        if (arc_on(g) && str_value(g, av)) gen_str_arg(g, av); /* the callee borrows it */
        else { g->smode = SM_BORROW; gen_arr_use(g, av); }
      }
      bemit(&g->out, ")");
      if (srn && !arr_frame) {
        bemit(&g->out, ", sizeof(");
        emit_elem_ctype(g, seq_elem_type(m->ret_type)->tok);
        bemit(&g->out, "))");
      }
      return;
    }
    unsupported(g, n->tok, "this method call");
    return;
  }

  /* call through a capturing-closure local: __lamN(env, args). The local in
   * scope decides: a same-named lambda in a sibling block is another local,
   * and calling it through the first one's closure read a stale env. */
  if (callee->kind == ND_IDENT) {
    Binding *cb = var_find(g, callee->tok);
    if (cb && cb->clos > 0) {
      int c = cb->clos - 1;
      bemit(&g->out, g->lamname[g->closlam[c]]);
      bemit(&g->out, "(");
      bemit(&g->out, g->closenv[c]); /* the env pointer */
      for (int i = 1; i < n->nkids; i++) {
        if (n->kids[i]->kind != ND_ARG) continue;
        bemit(&g->out, ", ");
        gen_str_arg(g, arg_value(n->kids[i]));
      }
      bemit(&g->out, ")");
      return;
    }
  }

  /* plain function call */
  if (callee->kind == ND_IDENT) {
    FuncInfo *fi = func_info(g, callee->tok);
    Node *params = fi && fi->decl ? find_kid(fi->decl, ND_PARAMS) : NULL;
    /* a local of the same name (a lambda) hides the function, as in C */
    if (params && !var_find(g, callee->tok) &&
        !call_arity_ok(g, n, callee->tok, params->nkids))
      return;
    long long srn = (fi && !var_find(g, callee->tok)) ? fn_sret_len(g, fi->decl) : 0;
    if (srn && !arr_frame) bemit(&g->out, "opo_arr_dup(");
    /* a string from C has no header: copy it into one of ours (a fresh one) */
    int xstr = arc_on(g) && fi && fi->decl && !var_find(g, callee->tok) &&
               codegen_is_extern_decl(fi->decl) && type_is_str(fi->res_type);
    if (xstr) bemit(&g->out, "opo_str_from_c(");
    bemit_tok(&g->out, callee->tok);
    bemit(&g->out, "(");
    int printed = 0, pi = 0;
    if (srn) { emit_sret_arg(g, fi->res_type, srn); printed = 1; }
    for (int i = 1; i < n->nkids; i++) {
      if (n->kids[i]->kind != ND_ARG) continue;
      if (printed++) bemit(&g->out, ", ");
      Node *arg = arg_value(n->kids[i]);
      /* value→optional coercion: a `T` passed where the param is `T?` */
      Node *pt = params && pi < params->nkids ? param_type(params->kids[pi]) : NULL;
      if (pt && pt->kind == ND_TYPE_OPTIONAL && pt->kids[0]->kind == ND_TYPE_NAME &&
          !opt_elem_of(g, arg).len && arg->kind != ND_NULLLIT)
        gen_opt_rhs_k(g, pt->kids[0]->tok, arg, 0); /* the callee borrows it */
      else {
        /* an array literal passed to a `[]T` parameter is built with element T */
        if (arg->kind == ND_ARRAYLIT && pt && (pt->kind == ND_TYPE_SLICE || pt->kind == ND_TYPE_ARRAY) &&
            pt->nkids > 0 && pt->kids[0]->kind == ND_TYPE_NAME)
          g->lit_elem = pt->kids[0]->tok;
        if (arc_on(g) && str_value(g, arg)) gen_str_arg(g, arg); /* the callee borrows it */
        else { g->smode = SM_BORROW; gen_arr_use(g, arg); }
        g->lit_elem = (Token){0};
      }
      pi++;
    }
    bemit(&g->out, ")");
    if (xstr) bemit(&g->out, ")");
    if (srn && !arr_frame) {
      bemit(&g->out, ", sizeof(");
      emit_elem_ctype(g, seq_elem_type(fi->res_type)->tok);
      bemit(&g->out, "))");
    }
    return;
  }
  unsupported(g, n->tok, "this call form");
}

static void gen_member(Gen *g, Node *n) {
  Node *base = n->kids[0];
  /* a built-in allocator value (std.testing.allocator, std.mem.*) → the dummy
   * OpoAllocator (0), unless it's an actual struct field named `allocator` */
  if (name_is(n->tok, "allocator") && base->kind == ND_MEMBER) {
    bemit(&g->out, "0");
    return;
  }
  /* ctx.<capability> — pull a real capability out of the Context bundle */
  if (base->kind == ND_IDENT) {
    Binding *cb = var_find(g, base->tok);
    if (cb && name_is(cb->sname, "Context")) {
      if (name_is(n->tok, "io")) bemit(&g->out, "opo_console_real()");
      else if (name_is(n->tok, "fs")) bemit(&g->out, "opo_fs_real()");
      else if (name_is(n->tok, "net")) bemit(&g->out, "opo_net_real()");
      else if (name_is(n->tok, "cancel")) bemit(&g->out, "opo_never_chan()");
      else bemit(&g->out, "0"); /* args handled at call site */
      return;
    }
  }
  /* console.out — the captured output of a fake console */
  if (name_is(n->tok, "out") && base->kind == ND_IDENT) {
    Binding *cb = var_find(g, base->tok);
    if (cb && name_is(cb->sname, "Console")) {
      bemit(&g->out, "opo_console_out(");
      gen_expr(g, base);
      bemit(&g->out, ")");
      return;
    }
  }
  /* error.X → the integer error code OpoErr_X */
  if (base->kind == ND_IDENT && name_is(base->tok, "error")) {
    bemit(&g->out, "OpoErr_");
    bemit_tok(&g->out, n->tok);
    return;
  }
  /* string.len → its byte count (§5: a string is bytes), from the header a
   * literal or a runtime-made string carries, so it costs no strlen and
   * agrees with the bounds of `s[i]` and `s[lo..<hi]` when a byte is 0 */
  if (name_is(n->tok, "len") && is_string(g, base)) {
    bemit(&g->out, "opo_str_blen(");
    gen_borrow(g, base);
    bemit(&g->out, ")");
    return;
  }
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
  } else if (base->kind == ND_MEMBER) {
    /* `a.p.x` where `p: *T` — member access auto-derefs, Go-style (§8) */
    FieldInfo *bf = member_field(g, base);
    if (bf && bf->type && bf->type->kind == ND_TYPE_PTR) deref = 1;
  }
  /* A `[N]T` field is stored inline (§7: arrays are value types), so reading it
   * yields a {ptr,len} view of those elements, built at the use site: indexing,
   * `.len`, iteration and passing it to a `[]T` parameter all work, and the
   * view never outlives the struct it points into. */
  FieldInfo *mf = member_field(g, n);
  Node *mft = mf ? mf->type : NULL;
  long long alen = array_type_len(g, mft);
  if (mft && mft->kind == ND_TYPE_ARRAY && !alen) {
    unsupported(g, n->tok, "an array field whose length is not a constant");
    return;
  }
  /* parenthesized: the view is often a macro argument, and the comma inside
   * the braces would otherwise split it */
  if (alen) bemit(&g->out, "((OpoSlice){ (void*)");
  if (deref) { bemit(&g->out, "(*"); gen_raw(g, base); bemit(&g->out, ")"); }
  else if (base->kind == ND_UNARY) { /* `(*q).y`: C's `.` binds tighter than `*` */
    bemit(&g->out, "(");
    gen_raw(g, base);
    bemit(&g->out, ")");
  } else { g->smode = SM_RAW; gen_arr_use(g, base); } /* `make().len` only reads the result */
  bemit(&g->out, ".");
  bemit_tok(&g->out, n->tok);
  if (alen) {
    char nb[32];
    snprintf(nb, sizeof(nb), ", %lld })", alen);
    bemit(&g->out, nb);
  }
}

/* --- comptime: fold constant int/bool expressions at compile time --- */
/* the interpreter lives in comptime.c, where sema reads it too (§6, F42) */
static CTVal cteval(Node *root, Node *n) { return comptime_eval(root, n); }

/* The constant length of a `[N]T` type; 0 when `t` is not a fixed-size array,
 * or its length does not fold to a positive constant. A C array member's size
 * must be a constant expression, so a length that cannot be folded here has to
 * be reported rather than emitted. */
static long long array_type_len(Gen *g, Node *t) {
  if (!t || t->kind != ND_TYPE_ARRAY || t->nkids < 2) return 0;
  CTVal v = cteval(g->root, t->kids[0]);
  return (v.ok && v.v > 0) ? v.v : 0;
}

/* The N of an expression that denotes a `[N]T` value — an array local or
 * parameter, an array field, an array literal, a call returning `[N]T` — or 0
 * for a slice (a view) and anything else. An array is a value type (§5): a
 * copy of one copies its elements, where a copy of a slice shares them. */
static long long array_value_len(Gen *g, Node *e) {
  if (!e) return 0;
  if (e->kind == ND_IDENT) {
    Binding *b = var_find(g, e->tok);
    if (!b) return 0;
    return b->arrlen ? b->arrlen : array_type_len(g, b->tnode);
  }
  if (e->kind == ND_ARRAYLIT) return e->nkids;
  if (e->kind == ND_MEMBER) return array_type_len(g, field_type_node(g, e));
  if (e->kind == ND_CALL && e->kids[0]->kind == ND_IDENT) {
    FuncInfo *fi = func_info(g, e->kids[0]->tok);
    Node *ret = fi && fi->decl ? find_kid(fi->decl, ND_RET) : NULL;
    return ret && ret->nkids ? array_type_len(g, ret->kids[0]) : 0;
  }
  if (e->kind == ND_CALL && e->kids[0]->kind == ND_MEMBER)
    return array_type_len(g, call_ret_type_node(g, e));
  return 0;
}
/* mark the binding just made for `name` as holding an `[N]T` value */
static void var_mark_array(Gen *g, Token name, long long n) {
  if (g->nvars > 0 && tok_eq(g->vars[g->nvars - 1].name, name))
    g->vars[g->nvars - 1].arrlen = n;
}

/* May this expression stand as the initializer of a top-level declaration? It
 * becomes a C static initializer, which cannot run code and cannot read another
 * object's value — not even a `const` one. A `const` is compile-time by
 * definition (§3) and a top-level `var` gets the same storage, so both are held
 * to it; an integer expression that merely names other consts is folded by the
 * caller instead, and anything else is reported rather than handed to clang. */
static int const_init_ok(Gen *g, Node *n, int depth) {
  if (!n || depth > 8) return 0;
  switch (n->kind) {
    case ND_INT: case ND_FLOAT: case ND_STRING: case ND_RAWSTRING:
    case ND_CHAR: case ND_BOOL:
      return 1;
    case ND_UNARY: return const_init_ok(g, n->kids[0], depth + 1);
    case ND_BINARY:
      return const_init_ok(g, n->kids[0], depth + 1) &&
             const_init_ok(g, n->kids[1], depth + 1);
    case ND_MEMBER: return expr_enum_name(g, n).len != 0; /* Color.red */
    case ND_ARRAYLIT: case ND_STRUCTLIT:
      /* a struct literal's first child is the type it names, not a value */
      for (int i = (n->kind == ND_STRUCTLIT ? 1 : 0); i < n->nkids; i++) {
        Node *k = n->kids[i];
        Node *v = (k->kind == ND_FIELDINIT && k->nkids > 0) ? k->kids[0] : k;
        if (!const_init_ok(g, v, depth + 1)) return 0;
      }
      return 1;
    default: return 0;
  }
}

/* ------------------------------------------------------------------ */
/* Structural equality (a == b on two struct values)                   */
/* ------------------------------------------------------------------ */

/* can values of struct `s` be compared field-wise? scalars, strings and
 * nested structs can; collections, slices, optionals and pointers cannot.
 * `bad` receives the offending field name on failure. */
static int struct_eq_ok(Gen *g, StructInfo *s, int depth, Token *bad) {
  if (!s || depth > 8) return 0;
  for (int i = 0; i < s->nfields; i++) {
    Node *t = s->fields[i].type;
    if (bad) *bad = s->fields[i].name;
    if (!t || t->kind != ND_TYPE_NAME) return 0; /* slice / array / ptr / fn */
    if (t->nkids > 0) return 0;                  /* List<T>, Map<K,V>, … */
    if (c_prim(t->tok)) continue;                /* i64 / f64 / bool / string */
    StructInfo *nested = struct_find(g, t->tok);
    if (nested) {
      if (!struct_eq_ok(g, nested, depth + 1, bad)) return 0;
      continue;
    }
    if (enum_find(g, t->tok)) continue; /* plain enums are integers */
    return 0;                          /* anything else: no structural equality */
  }
  if (bad) *bad = (Token){0};
  return 1;
}

/* the struct type of an `==` operand; *isptr is set when the value is held
 * through a pointer (a `*T` receiver or parameter) and needs a deref */
static Token eq_struct_operand(Gen *g, Node *n, int *isptr) {
  *isptr = 0;
  if (n->kind == ND_SELF) { *isptr = g->self_ptr; return g->cur_struct; }
  if (n->kind == ND_IDENT) {
    Binding *b = var_find(g, n->tok);
    if (b) *isptr = b->is_ptr;
    /* two `*Point`s are equal when they are one address, as in C: a pointer
     * parameter compared the structs it pointed at */
    if (b && b->tnode && b->tnode->kind == ND_TYPE_PTR) return (Token){0};
  }
  /* ...and so are two pointer fields or results (`a.next == b.next`) */
  Node *tn = n->kind == ND_IDENT ? NULL : expr_type_node(g, n);
  if (tn && (tn->kind == ND_TYPE_PTR || tn->kind == ND_TYPE_MANYPTR)) return (Token){0};
  return expr_struct_name(g, n);
}

/* emit `pa.f == pb.f && …` for every field of `s`, recursing into nested
 * structs and comparing string fields by content. */
static void emit_struct_eq(Gen *g, StructInfo *s, const char *pa, const char *pb,
                           int depth) {
  if (s->nfields == 0) { bemit(&g->out, "1"); return; }
  char la[256], lb[256];
  for (int i = 0; i < s->nfields; i++) {
    if (i) bemit(&g->out, " && ");
    Token f = s->fields[i].name;
    /* these paths are built as text, so they need the same escape bemit_tok
     * applies to a field named after a C keyword */
    const char *esc = c_reserved_word(f) ? "_" : "";
    snprintf(la, sizeof(la), "%s.%.*s%s", pa, f.len, f.start, esc);
    snprintf(lb, sizeof(lb), "%s.%.*s%s", pb, f.len, f.start, esc);
    Node *t = s->fields[i].type;
    StructInfo *nested = t && t->kind == ND_TYPE_NAME ? struct_find(g, t->tok) : NULL;
    if (nested && depth < 8) {
      bemit(&g->out, "(");
      emit_struct_eq(g, nested, la, lb, depth + 1);
      bemit(&g->out, ")");
    } else if (t && t->kind == ND_TYPE_NAME && name_is(t->tok, "string")) {
      bemit(&g->out, "opo_streq(");
      bemit(&g->out, la);
      bemit(&g->out, ", ");
      bemit(&g->out, lb);
      bemit(&g->out, ")");
    } else {
      bemit(&g->out, "(");
      bemit(&g->out, la);
      bemit(&g->out, " == ");
      bemit(&g->out, lb);
      bemit(&g->out, ")");
    }
  }
}

/* --- sized integer operators (F3) ------------------------------------
 * Every operator on a sized integer computes in 64 bits and converts back to
 * the operand type, so a value never leaves its width: `u8` 255 + 1 is 0,
 * `i32` max + 1 is min, a `u64` compares and divides unsigned and shifts right
 * logically. The helpers keep C's undefined cases (INT64_MIN / -1, a shift by
 * 64 or more) defined: a shift past the width yields 0 (or the sign fill for
 * `>>` on a signed value), as in Go. Overflow traps are a separate step; for
 * now arithmetic wraps. */

static int is_cmp_op(TokenKind k) {
  return k == TOK_EQEQ || k == TOK_BANGEQ || k == TOK_LT || k == TOK_LE ||
         k == TOK_GT || k == TOK_GE;
}
/* the binary operator a compound assignment applies (`+=` → `+`), or 0 */
static TokenKind compound_base(TokenKind k) {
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
    default: return (TokenKind)0;
  }
}
/* the numeric type an operator works in: a shift follows its left operand,
 * anything else whichever operand is typed. Untyped integer division and
 * shifts are i64 (so they get the same defined edge cases); NULL = plain C. */
static const NumInfo *binop_num(Gen *g, TokenKind op, Node *l, Node *r) {
  const NumInfo *k;
  if (op == TOK_SHL || op == TOK_SHR) k = num_of(g, l);
  else {
    k = num_of(g, l);
    if (!k) k = num_of(g, r);
  }
  /* an untyped integer is an i64 (SYNTAX.md 5), so it computes in i64: the same
   * defined edge cases and the same overflow, divide-by-zero and shift traps a
   * declared i64 gets, instead of C's undefined behaviour */
  if (!k && infer(g, l) == TY_INT && infer(g, r) == TY_INT) {
    switch (op) {
      case TOK_PLUS: case TOK_MINUS: case TOK_STAR:
      case TOK_PLUSPCT: case TOK_MINUSPCT: case TOK_STARPCT:
      case TOK_SLASH: case TOK_PERCENT: case TOK_SHL: case TOK_SHR:
        k = num_info(mk_tok("i64"));
        break;
      default:
        break;
    }
  }
  return k;
}
/* does `op` on type `k` have a sized lowering? */
static int sized_binop_ok(const NumInfo *k, TokenKind op) {
  if (!k || k->is_float) return 0;
  switch (op) {
    case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_PLUSPCT:
    case TOK_MINUSPCT: case TOK_STARPCT: case TOK_SLASH: case TOK_PERCENT:
    case TOK_AMP: case TOK_PIPE: case TOK_CARET: case TOK_SHL: case TOK_SHR:
      return 1;
    default:
      return is_cmp_op(op);
  }
}
/* an operand: a node, or raw C text (the target of a compound assignment) */
static void emit_operand(Gen *g, Node *x, const char *raw) {
  if (raw) bemit(&g->out, raw);
  else gen_expr(g, x);
}
static void emit_cast_operand(Gen *g, const char *ct, Node *x, const char *raw) {
  bemit(&g->out, "("); bemit(&g->out, ct); bemit(&g->out, ")(");
  emit_operand(g, x, raw);
  bemit(&g->out, ")");
}
/* `unreachable` reached: a trap naming where, then `tail` (`;` for a
 * statement, `,` before the value an expression still has to yield) */
static void gen_unreachable(Gen *g, Node *n, const char *tail) {
  bemit(&g->out, "opo_fail_at(\"reached unreachable code\", ");
  emit_trap_loc(g, n->tok);
  bemit(&g->out, ")");
  bemit(&g->out, tail);
}
/* `, <bits>, "<type>", "<file:line:col>")` — the trailing arguments every
 * trapping helper takes */
static void emit_trap_args(Gen *g, const NumInfo *k, Token at, int with_bits) {
  char b[32];
  if (with_bits) { snprintf(b, sizeof(b), ", %d", k->bits); bemit(&g->out, b); }
  bemit(&g->out, ", \"");
  bemit(&g->out, k->name);
  bemit(&g->out, "\", ");
  emit_trap_loc(g, at);
  bemit(&g->out, ")");
}
/* emit `l op r` in type `k` (sized_binop_ok must hold) */
static void emit_sized_binop(Gen *g, TokenKind op, const NumInfo *k, Node *l,
                             const char *lraw, Node *r, Token at) {
  const char *o = binop_c(op);
  const char *ct = k->c;
  if (is_cmp_op(op)) { /* both sides in the operand type: unsigned stays unsigned */
    bemit(&g->out, "(");
    emit_cast_operand(g, ct, l, lraw);
    bemit(&g->out, " "); bemit(&g->out, o); bemit(&g->out, " ");
    emit_cast_operand(g, ct, r, NULL);
    bemit(&g->out, ")");
    return;
  }
  bemit(&g->out, "(("); bemit(&g->out, ct); bemit(&g->out, ")");
  switch (op) {
    case TOK_SLASH: case TOK_PERCENT: /* operands in range, then divide in 64 bits */
      bemit(&g->out, k->is_signed ? (op == TOK_SLASH ? "opo_sdiv(" : "opo_srem(")
                                  : (op == TOK_SLASH ? "opo_udiv(" : "opo_urem("));
      emit_cast_operand(g, ct, l, lraw);
      bemit(&g->out, ", ");
      emit_cast_operand(g, ct, r, NULL);
      /* only `/` can overflow (MIN / -1), so only it needs the width */
      emit_trap_args(g, k, at, op == TOK_SLASH && k->is_signed);
      bemit(&g->out, ")");
      return;
    case TOK_SHL: case TOK_SHR: {
      /* the count may have any integer type (§6); a signed one is checked for
       * a negative value before it is read as a count */
      const NumInfo *ck = num_of(g, r);
      /* an untyped integer is an i64 (`let n = 0 - 1`); a literal is never
       * negative here, sema having refused a negative constant count */
      int signed_count = ck ? !ck->is_float && ck->is_signed
                            : r->kind != ND_INT && infer(g, r) == TY_INT;
      bemit(&g->out, op == TOK_SHL ? "opo_shl(" : k->is_signed ? "opo_sar(" : "opo_shr(");
      emit_cast_operand(g, op == TOK_SHL ? "uint64_t" : ct, l, lraw);
      bemit(&g->out, ", ");
      if (signed_count) {
        bemit(&g->out, "opo_shn(");
        emit_cast_operand(g, "int64_t", r, NULL);
        emit_trap_args(g, k, at, 1);
      } else {
        emit_cast_operand(g, "uint64_t", r, NULL);
      }
      emit_trap_args(g, k, at, 1);
      bemit(&g->out, ")");
      return;
    }
    case TOK_PLUS: case TOK_MINUS: case TOK_STAR: {
      /* + - * trap when the answer leaves the type (SYNTAX.md 6) */
      static const char *sh[] = {"opo_sadd(", "opo_ssub(", "opo_smul("};
      static const char *uh[] = {"opo_uadd(", "opo_usub(", "opo_umul("};
      int i = op == TOK_PLUS ? 0 : op == TOK_MINUS ? 1 : 2;
      const char *wide = k->is_signed ? "int64_t" : "uint64_t";
      bemit(&g->out, k->is_signed ? sh[i] : uh[i]);
      bemit(&g->out, "("); bemit(&g->out, wide); bemit(&g->out, ")");
      emit_cast_operand(g, ct, l, lraw);
      bemit(&g->out, ", ("); bemit(&g->out, wide); bemit(&g->out, ")");
      emit_cast_operand(g, ct, r, NULL);
      emit_trap_args(g, k, at, 1);
      bemit(&g->out, ")");
      return;
    }
    default: /* +% -% *% & | ^ — the low bits are the same in any width */
      bemit(&g->out, "(");
      emit_cast_operand(g, "uint64_t", l, lraw);
      bemit(&g->out, " "); bemit(&g->out, o); bemit(&g->out, " ");
      emit_cast_operand(g, "uint64_t", r, NULL);
      bemit(&g->out, "))");
      return;
  }
}


/* ------------------------------------------------------------------ */
/* ARC for strings (§11a)                                              */
/* ------------------------------------------------------------------ */
/* Ownership rules the emitted C follows:
 *  - an expression that builds a string (format(), a string method that
 *    makes a new one, a call to a function of this program returning one)
 *    hands over a reference of its own (+1); a literal is immortal; anything
 *    else (a name, a field, an element) is borrowed;
 *  - an owner — a string, `string?` or struct local, a struct field, a List
 *    element, a Map entry, a returned value — holds +1, taken by retaining a
 *    borrowed value, and gives it up where it goes out of scope or is
 *    overwritten;
 *  - a parameter is borrowed: the callee retains what it keeps;
 *  - a fresh string only read by its statement (an argument, an operand) is
 *    a statement temporary, released when the statement ends.
 * A consumer not taught here gets a reference of its own (the default mode),
 * so it leaks rather than dangles. `profile core` has no ARC (§4). */
static int arc_on(Gen *g) { return g->profile_app; }
static int type_is_str(Node *t) {
  return t && t->kind == ND_TYPE_NAME && name_is(t->tok, "string");
}
static int type_is_optstr(Node *t) {
  return t && t->kind == ND_TYPE_OPTIONAL && t->nkids > 0 && type_is_str(t->kids[0]);
}
/* does a struct value hold strings it owns: a `string` or `string?` field, or
 * a struct field (by value) that does? */
static int struct_owns_strs(Gen *g, StructInfo *s, int depth) {
  if (!s || depth > 16) return 0;
  for (int f = 0; f < s->nfields; f++) {
    Node *t = s->fields[f].type;
    if (type_is_str(t) || type_is_optstr(t)) return 1;
    if (t && t->kind == ND_TYPE_NAME && !tok_eq(t->tok, s->name) &&
        struct_owns_strs(g, struct_find(g, t->tok), depth + 1))
      return 1;
  }
  return 0;
}
/* the struct named `sname` when ARC manages strings inside it, else NULL */
static StructInfo *arc_struct(Gen *g, Token sname) {
  if (!arc_on(g) || !sname.len) return NULL;
  StructInfo *s = struct_find(g, sname);
  return s && struct_owns_strs(g, s, 0) ? s : NULL;
}

/* opo_rel_S / opo_ret_S: release / retain every string a struct value owns;
 * opo_retv_S: a copy of a value with its strings retained */
static void gen_struct_arc(Gen *g) {
  if (!arc_on(g)) return;
  for (int i = 0; i < g->nstructs; i++) {
    StructInfo *s = &g->structs[i];
    if (!struct_owns_strs(g, s, 0)) continue;
    const char *fn[2] = {"rel", "ret"};
    for (int k = 0; k < 2; k++) {
      bemit(&g->out, "static void opo_"); bemit(&g->out, fn[k]); bemit(&g->out, "_");
      bemit_tok(&g->out, s->name); bemit(&g->out, "("); bemit_tok(&g->out, s->name);
      bemit(&g->out, " *p);\n");
    }
    bemit(&g->out, "static "); bemit_tok(&g->out, s->name); bemit(&g->out, " opo_retv_");
    bemit_tok(&g->out, s->name); bemit(&g->out, "("); bemit_tok(&g->out, s->name);
    bemit(&g->out, " v);\n");
  }
  for (int i = 0; i < g->nstructs; i++) {
    StructInfo *s = &g->structs[i];
    if (!struct_owns_strs(g, s, 0)) continue;
    const char *fn[2] = {"rel", "ret"};
    const char *op[2] = {"opo_str_release", "opo_str_retain"};
    for (int k = 0; k < 2; k++) {
      bemit(&g->out, "static void opo_"); bemit(&g->out, fn[k]); bemit(&g->out, "_");
      bemit_tok(&g->out, s->name); bemit(&g->out, "("); bemit_tok(&g->out, s->name);
      bemit(&g->out, " *p){");
      for (int f = 0; f < s->nfields; f++) {
        Node *t = s->fields[f].type;
        Token fnm = s->fields[f].name;
        if (type_is_str(t)) {
          bemit(&g->out, " "); bemit(&g->out, op[k]); bemit(&g->out, "(p->");
          bemit_tok(&g->out, fnm); bemit(&g->out, ");");
        } else if (type_is_optstr(t)) {
          bemit(&g->out, " if (p->"); bemit_tok(&g->out, fnm); bemit(&g->out, ".has) ");
          bemit(&g->out, op[k]); bemit(&g->out, "(p->"); bemit_tok(&g->out, fnm);
          bemit(&g->out, ".val);");
        } else if (t && t->kind == ND_TYPE_NAME && arc_struct(g, t->tok) &&
                   !tok_eq(t->tok, s->name)) {
          bemit(&g->out, " opo_"); bemit(&g->out, fn[k]); bemit(&g->out, "_");
          bemit_tok(&g->out, t->tok); bemit(&g->out, "(&p->"); bemit_tok(&g->out, fnm);
          bemit(&g->out, ");");
        }
      }
      bemit(&g->out, " }\n");
    }
    bemit(&g->out, "static "); bemit_tok(&g->out, s->name); bemit(&g->out, " opo_retv_");
    bemit_tok(&g->out, s->name); bemit(&g->out, "("); bemit_tok(&g->out, s->name);
    bemit(&g->out, " v){ opo_ret_"); bemit_tok(&g->out, s->name);
    bemit(&g->out, "(&v); return v; }\n");
  }
  bemit(&g->out, "\n");
}

/* the free function a call reaches directly (one of this program's, not
 * hidden by a local), or NULL */
static FuncInfo *direct_func(Gen *g, Node *call) {
  if (call->kind != ND_CALL || call->kids[0]->kind != ND_IDENT) return NULL;
  if (var_find(g, call->kids[0]->tok)) return NULL;
  FuncInfo *fi = func_info(g, call->kids[0]->tok);
  return fi && fi->decl ? fi : NULL;
}
static MethodInfo *direct_method(Gen *g, Node *call) {
  if (call->kind != ND_CALL || call->kids[0]->kind != ND_MEMBER) return NULL;
  StructInfo *s = recv_struct(g, call->kids[0]->kids[0]);
  return s ? method_find(s, call->kids[0]->tok) : NULL;
}
/* The declared result of a call to a function or method compiled here — it
 * hands its result over with a reference of its own — and whether it throws.
 * An @extern string result is copied into a fresh string where it is called.
 * NULL for a call through a function value or a builtin. */
static Node *own_call_ret(Gen *g, Node *call, int *throws) {
  FuncInfo *fi = direct_func(g, call);
  if (fi) { *throws = fi->throws; return fi->res_type; }
  MethodInfo *m = direct_method(g, call);
  if (m) { *throws = m->throws; return m->ret_type; }
  return NULL;
}
static int is_fs_read(Gen *g, Node *call);
/* `try`/`catch` on this call yields a string of its own */
static int str_fresh_throwing(Gen *g, Node *call) {
  if (is_fs_read(g, call)) return 1;
  int th = 0;
  Node *rt = own_call_ret(g, call, &th);
  return rt && th && type_is_str(rt);
}
/* does this string expression hand over a reference of its own? (see above;
 * an if/switch/loop/orelse/catch value of type string is emitted with every
 * arm owned, so it is one too) */
static int str_fresh(Gen *g, Node *e) {
  switch (e->kind) {
    case ND_CALL: {
      Node *c = e->kids[0];
      if (c->kind == ND_IDENT && name_is(c->tok, "format") && !var_find(g, c->tok)) return 1;
      if (c->kind == ND_MEMBER) {
        if (name_is(c->tok, "fromBytesLossy") && c->kids[0]->kind == ND_IDENT &&
            name_is(c->kids[0]->tok, "string"))
          return 1;
        if (is_string(g, c->kids[0]) &&
            (name_is(c->tok, "trim") || name_is(c->tok, "trimStart") ||
             name_is(c->tok, "trimEnd") || name_is(c->tok, "replace") ||
             name_is(c->tok, "toUpper") || name_is(c->tok, "toLower") ||
             name_is(c->tok, "repeat") || name_is(c->tok, "dropPrefix")))
          return 1;
        if (is_string_join(g, e)) return 1;
      }
      int th = 0;
      Node *rt = own_call_ret(g, e, &th);
      if (rt) return !th && type_is_str(rt);
      /* a call through a lambda or function value: every lambda and every
       * function of ours returns a string with a reference of its own */
      if (c->kind == ND_IDENT) {
        Binding *lb = var_find(g, c->tok);
        return lb && lb->ty == TY_STR && !lb->opt_elem.len && !lb->sname.len &&
               !lb->slice_elem.len;
      }
      return 0;
    }
    case ND_INDEX: /* s[lo..<hi] copies */
      return e->kids[1]->kind == ND_RANGE && is_string(g, e->kids[0]);
    case ND_MEMBER: /* console.out copies what was captured */
      if (name_is(e->tok, "out") && e->kids[0]->kind == ND_IDENT) {
        Binding *cb = var_find(g, e->kids[0]->tok);
        return cb && name_is(cb->sname, "Console");
      }
      return 0;
    case ND_UNARY: /* a received value: the sender handed it over */
      return e->tok.kind == TOK_CHANARROW;
    case ND_IF: case ND_SWITCH: /* every arm is emitted owned */
      return str_value(g, e);
    case ND_LOOP: /* every `break v` hands its reference over */
      return infer(g, e) == TY_STR;
    case ND_ORELSE: /* the payload is retained, the default owned */
      return str_value(g, e) && name_is(opt_elem_of(g, e->kids[0]), "string");
    case ND_TRY:
      return str_fresh_throwing(g, e->kids[0]);
    case ND_CATCH:
      return e->kids[e->nkids - 1]->kind != ND_NULLLIT && infer(g, e) == TY_STR &&
             str_fresh_throwing(g, e->kids[0]);
    default:
      return 0;
  }
}
/* does this struct expression hand over references of its own? */
static int struct_fresh(Gen *g, Node *e) {
  if (e->kind == ND_STRUCTLIT) return 1;
  if (e->kind == ND_CALL) {
    int th = 0;
    Node *rt = own_call_ret(g, e, &th);
    return rt && !th && rt->kind == ND_TYPE_NAME && struct_find(g, rt->tok);
  }
  return 0;
}

static void gen_expr_node(Gen *g, Node *n);
static void gen_stmt_node(Gen *g, Node *n);
/* an expression whose kind can be a string or a struct value worth a look */
static int arc_candidate(NodeKind k) {
  return k == ND_IDENT || k == ND_MEMBER || k == ND_INDEX || k == ND_CALL || k == ND_IF ||
         k == ND_SWITCH || k == ND_ORELSE || k == ND_TRY || k == ND_CATCH ||
         k == ND_LOOP || k == ND_UNARY;
}
/* a statement temporary: `__st[k]` holds the string until the statement ends */
static int tmp_open(Gen *g) {
  if (!g->tmps_ok || g->npend >= (int)(sizeof(g->pend) / sizeof(g->pend[0]))) return 0;
  int k = g->nslot++;
  g->pend[g->npend++] = k;
  char b[48];
  snprintf(b, sizeof(b), "opo_str_tmp(&__st[%d], ", k);
  bemit(&g->out, b);
  return 1;
}
/* a plain string value (a `string?` binding infers as its payload's type) */
static int str_value(Gen *g, Node *n) {
  return infer(g, n) == TY_STR && !opt_elem_of(g, n).len;
}
static void gen_expr(Gen *g, Node *n) {
  int mode = g->smode;
  g->smode = SM_OWN; /* sub-expressions start from the default */
  if (mode != SM_RAW && arc_on(g) && arc_candidate(n->kind)) {
    if (str_value(g, n)) {
      int fresh = str_fresh(g, n);
      if (mode == SM_OWN && !fresh) {
        bemit(&g->out, "opo_str_retain(");
        gen_expr_node(g, n);
        bemit(&g->out, ")");
        return;
      }
      if (mode == SM_BORROW && fresh && tmp_open(g)) {
        gen_expr_node(g, n);
        bemit(&g->out, ")");
        return;
      }
    } else if (mode == SM_OWN && (n->kind == ND_IDENT || n->kind == ND_MEMBER ||
                                  n->kind == ND_INDEX)) {
      StructInfo *s = arc_struct(g, expr_struct_name(g, n));
      if (s) { /* a struct copied somewhere: its strings get a reference each */
        bemit(&g->out, "opo_retv_");
        bemit_tok(&g->out, s->name);
        bemit(&g->out, "(");
        gen_expr_node(g, n);
        bemit(&g->out, ")");
        return;
      }
    }
  }
  gen_expr_node(g, n);
}
/* the expression exactly as written: an lvalue, an address-of operand, or a
 * caller that adds the reference itself */
static void gen_raw(Gen *g, Node *n) { g->smode = SM_RAW; gen_expr(g, n); }
/* a value only read until the statement ends */
static void gen_borrow(Gen *g, Node *n) { g->smode = SM_BORROW; gen_expr(g, n); }
/* a string the consumer keeps (it knows the value is a string, whatever
 * inference says): retain it unless it hands over a reference of its own */
static void gen_str_own(Gen *g, Node *e) {
  if (!arc_on(g) || e->kind == ND_STRING || str_fresh(g, e)) { gen_raw(g, e); return; }
  bemit(&g->out, "opo_str_retain(");
  gen_raw(g, e);
  bemit(&g->out, ")");
}
/* a struct value the consumer keeps */
static void gen_struct_own(Gen *g, Node *e, StructInfo *s) {
  if (!s || struct_fresh(g, e)) { gen_raw(g, e); return; }
  bemit(&g->out, "opo_retv_");
  bemit_tok(&g->out, s->name);
  bemit(&g->out, "(");
  gen_raw(g, e);
  bemit(&g->out, ")");
}
/* a value of declared type `t` that the consumer keeps */
static void gen_own_as(Gen *g, Node *e, Node *t) {
  if (arc_on(g) && type_is_str(t)) { gen_str_own(g, e); return; }
  StructInfo *s = (t && t->kind == ND_TYPE_NAME) ? arc_struct(g, t->tok) : NULL;
  if (s) { gen_struct_own(g, e, s); return; }
  gen_expr(g, e);
}
/* An argument to a function of this program: the callee borrows it. A fresh
 * string is a statement temporary; a name stays as it is; anything else (a
 * field, an element) is retained for the statement, since the callee could
 * overwrite the place it was read from while it still uses the value. */
static void gen_str_arg(Gen *g, Node *e) {
  if (!arc_on(g) || !str_value(g, e) || e->kind == ND_STRING ||
      e->kind == ND_IDENT) {
    gen_borrow(g, e);
    return;
  }
  if (str_fresh(g, e)) { gen_borrow(g, e); return; }
  if (tmp_open(g)) {
    bemit(&g->out, "opo_str_retain(");
    gen_raw(g, e);
    bemit(&g->out, "))");
    return;
  }
  gen_expr(g, e); /* no temporaries here: keep a reference (a leak, not a dangle) */
}

/* --- releasing owners ----------------------------------------------- */
/* is binding i hidden in C by a later one of the same name? */
static int binding_hidden(Gen *g, int i) {
  for (int j = i + 1; j < g->nvars; j++)
    if (tok_eq(g->vars[j].name, g->vars[i].name)) return 1;
  return 0;
}
/* release what bindings [from, nvars) own, innermost first. A binding a later
 * one hides cannot be named here, so it keeps its reference (a leak). */
static void emit_releases(Gen *g, int from) {
  if (!arc_on(g)) return;
  for (int i = g->nvars - 1; i >= from && i >= 0; i--) {
    Binding *b = &g->vars[i];
    if (!b->owns) continue;
    int hid = binding_hidden(g, i);
    if (hid && !b->alias[0]) continue;
    /* by name, or through the pointer declared where a later name hid it */
    char pre[24], self[24];
    if (hid) { snprintf(pre, sizeof(pre), "(*%s)", b->alias); snprintf(self, sizeof(self), "%s", b->alias); }
    if (b->owns == OWN_STR) {
      bemit(&g->out, "opo_str_release(");
      if (hid) bemit(&g->out, pre); else bemit_tok(&g->out, b->name);
      bemit(&g->out, ");\n");
    } else if (b->owns == OWN_OPTSTR) {
      bemit(&g->out, "if (");
      if (hid) bemit(&g->out, pre); else bemit_tok(&g->out, b->name);
      bemit(&g->out, ".has) opo_str_release(");
      if (hid) bemit(&g->out, pre); else bemit_tok(&g->out, b->name);
      bemit(&g->out, ".val);\n");
    } else if (b->owns == OWN_STRUCT && b->sname.len) {
      bemit(&g->out, "opo_rel_"); bemit_tok(&g->out, b->sname); bemit(&g->out, "(");
      if (hid) bemit(&g->out, self); else { bemit(&g->out, "&"); bemit_tok(&g->out, b->name); }
      bemit(&g->out, ");\n");
    }
  }
}
/* every statement temporary of the function (an early exit leaves some set) */
static void emit_tmps_release(Gen *g) {
  if (!arc_on(g) || !g->nslot) return;
  char b[64];
  snprintf(b, sizeof(b), "opo_str_tmps_end(__st, %d);\n", g->nslot);
  bemit(&g->out, b);
}
/* mark the binding just made for `name` as an owner of kind `k` */
static void own_last(Gen *g, Token name, int k) {
  if (arc_on(g) && g->nvars > 0 && tok_eq(g->vars[g->nvars - 1].name, name))
    g->vars[g->nvars - 1].owns = k;
}
/* Does the storage an lvalue names own the references in it — a local that
 * owns, an element of a List, a field of such a place, or what a pointer
 * points at? A parameter, an array element or a global does not: assigning
 * to one leaves the old value alone (a leak, not a dangle). */
static int place_owned(Gen *g, Node *e) {
  switch (e->kind) {
    case ND_IDENT: {
      Binding *b = var_find(g, e->tok);
      return b && b->owns;
    }
    case ND_MEMBER: {
      Node *base = e->kids[0];
      if (base->kind == ND_SELF) return g->self_ptr;
      if (base->kind == ND_IDENT) {
        Binding *b = var_find(g, base->tok);
        return b && (b->is_ptr || b->owns == OWN_STRUCT);
      }
      FieldInfo *bf = base->kind == ND_MEMBER ? member_field(g, base) : NULL;
      if (bf && bf->type && bf->type->kind == ND_TYPE_PTR) return 1;
      return place_owned(g, base);
    }
    case ND_INDEX:
      return e->kids[1]->kind != ND_RANGE && name_is(coll_name(g, e->kids[0]), "List");
    case ND_UNARY:
      return e->tok.kind == TOK_STAR;
    default:
      return 0;
  }
}
/* a statement releases the temporaries it made */
static void gen_stmt(Gen *g, Node *n) {
  int pm = g->npend;
  gen_stmt_node(g, n);
  for (int i = g->npend - 1; i >= pm; i--) {
    char b[48];
    snprintf(b, sizeof(b), "opo_str_tmp_end(&__st[%d]);\n", g->pend[i]);
    bemit(&g->out, b);
  }
  g->npend = pm;
}
/* the start and end of a C function body: hoisted storage and temporaries */
static void fn_begin(Gen *g, int temps) {
  hoist_begin(g);
  g->nslot = 0;
  g->npend = 0;
  g->tmps_ok = temps && arc_on(g);
}
static void fn_end(Gen *g) {
  if (g->nslot) {
    char b[64];
    snprintf(b, sizeof(b), "const char *__st[%d] = {0};\n", g->nslot);
    Buf keep = g->out;
    g->out = g->hoist;
    bemit(&g->out, b);
    g->hoist = g->out;
    g->out = keep;
  }
  hoist_end(g);
  g->nslot = 0;
  g->npend = 0;
  g->tmps_ok = 0;
}

/* ------------------------------------------------------------------ */
/* Expressions                                                          */
/* ------------------------------------------------------------------ */

static void gen_expr_node(Gen *g, Node *n) {
  /* comptime: a `comp <expr>` folds to its constant value */
  if ((n->flags & F_COMP) && n->kind != ND_INT) {
    CTVal c = cteval(g->root, n);
    if (c.ok) {
      char b[32];
      /* C has no literal for the i64 minimum: -9223372036854775808 is read as
       * an unsigned literal that is then negated, which draws a warning */
      if (c.v == (-9223372036854775807LL - 1)) snprintf(b, sizeof(b), "(-9223372036854775807LL-1)");
      else snprintf(b, sizeof(b), "%lld", c.v);
      bemit(&g->out, b);
      return;
    }
  }
  switch (n->kind) {
    case ND_IDENT:
      /* inside a capturing lambda body, a captured variable lives in `__e` */
      if (g->cur_ncap && tokset_has(g->cur_caps, g->cur_ncap, n->tok)) {
        bemit(&g->out, "__e->");
        bemit_tok(&g->out, n->tok);
        return;
      }
      /* a function returning `[N]T` takes a hidden storage parameter, so a
       * pointer to it does not have the type its declaration spells */
      if (!var_find(g, n->tok) && !gconst_find(g, n->tok) && func_info(g, n->tok) &&
          fn_sret_len(g, func_info(g, n->tok)->decl)) {
        unsupported(g, n->tok, "a function that returns an array, used as a value");
        return;
      }
      /* a capturing lambda is its environment's pointer, which only a call of
       * it threads through: passed as a `func(…)` it was called as code and
       * crashed, and copied into another local it did not compile */
      if (var_find(g, n->tok) && var_find(g, n->tok)->clos > 0) {
        unsupported(g, n->tok, "a capturing lambda used as a value (only a call of it)");
        return;
      }
      bemit_tok(&g->out, n->tok);
      return;
    case ND_INT: case ND_FLOAT: {
      char nb[96];
      if (!norm_num_lit(n->tok, nb, sizeof nb)) {
        unsupported(g, n->tok, "an integer literal wider than 64 bits");
        return;
      }
      bemit(&g->out, nb);
      return;
    }
    case ND_BOOL:
      bemit_tok(&g->out, n->tok);
      return;
    case ND_CHAR: { /* 'a' / '\n' / '\u{1F600}' / 'é' → its Unicode scalar value */
      char b[16];
      snprintf(b, sizeof(b), "%u", (unsigned)lex_char_value(n->tok));
      bemit(&g->out, b);
      return;
    }
    case ND_SELF: bemit(&g->out, "self"); return;
    case ND_STRING: /* escapes decoded; a """ block is raw */
      gen_str_lit_tok(g, n->tok);
      return;
    case ND_BINARY: {
      if (f32_meet_op(n->tok.kind)) {
        f32_literal_meets(g, n->kids[0], n->kids[1]);
        f32_literal_meets(g, n->kids[1], n->kids[0]);
      }
      /* channel send: `ch <- value` */
      if (n->tok.kind == TOK_CHANARROW) {
        Token elem = chan_elem_of(g, n->kids[0]);
        bemit(&g->out, "({ ");
        emit_elem_ctype(g, elem);
        bemit(&g->out, " __sv = (");
        gen_expr(g, n->kids[1]);
        bemit(&g->out, "); opo_chan_send(");
        gen_expr(g, n->kids[0]);
        bemit(&g->out, ", &__sv); })");
        return;
      }
      /* `opt == null` / `opt != null` — test the optional's presence flag */
      if (n->tok.kind == TOK_EQEQ || n->tok.kind == TOK_BANGEQ) {
        Node *nn = NULL, *other = NULL;
        if (n->kids[0]->kind == ND_NULLLIT) { nn = n->kids[0]; other = n->kids[1]; }
        else if (n->kids[1]->kind == ND_NULLLIT) { nn = n->kids[1]; other = n->kids[0]; }
        if (nn) {
          bemit(&g->out, n->tok.kind == TOK_EQEQ ? "(!(" : "((");
          gen_expr(g, other);
          bemit(&g->out, ").has)");
          return;
        }
        /* optional <op> value: present-and-equal (==) / absent-or-differ (!=) */
        Node *opt = NULL, *val = NULL;
        if (opt_elem_of(g, n->kids[0]).len) { opt = n->kids[0]; val = n->kids[1]; }
        else if (opt_elem_of(g, n->kids[1]).len) { opt = n->kids[1]; val = n->kids[0]; }
        if (opt) {
          Token e = opt_elem_of(g, opt);
          int is_str = name_is(e, "string");
          int eq = n->tok.kind == TOK_EQEQ;
          /* evaluate the optional once (it may have side effects, e.g. pop()) */
          char o[32];
          snprintf(o, sizeof(o), "__oc%d", g->tmp++);
          bemit(&g->out, "({ __auto_type ");
          bemit(&g->out, o);
          bemit(&g->out, " = ");
          gen_expr(g, opt);
          bemit(&g->out, "; ");
          /* `!=` is `!has || !(val == v)`: it emitted `!(has || !(val == v))`,
           * so `o != 8081` was false for a present 8080 */
          bemit(&g->out, eq ? "(" : "(!");
          bemit(&g->out, o);
          bemit(&g->out, ".has ");
          bemit(&g->out, eq ? "&& " : "|| !(");
          if (is_str) {
            bemit(&g->out, "opo_streq(");
            bemit(&g->out, o);
            bemit(&g->out, ".val, ");
            gen_borrow(g, val);
            bemit(&g->out, ")");
          } else {
            bemit(&g->out, o);
            bemit(&g->out, ".val == ");
            gen_expr(g, val);
          }
          bemit(&g->out, eq ? "); })" : ")); })");
          return;
        }
      }
      /* struct equality is structural: compare every field, recursing into
       * nested structs and comparing string fields by content */
      if (n->tok.kind == TOK_EQEQ || n->tok.kind == TOK_BANGEQ) {
        int pa = 0, pb = 0;
        Token sa = eq_struct_operand(g, n->kids[0], &pa);
        Token sb = eq_struct_operand(g, n->kids[1], &pb);
        StructInfo *si = sa.len && sb.len && tok_eq(sa, sb) ? struct_find(g, sa) : NULL;
        if (si) {
          Token bad = (Token){0};
          if (!struct_eq_ok(g, si, 0, &bad)) {
            char msg[160];
            snprintf(msg, sizeof(msg),
                     "comparing `%.*s` values (field `%.*s` has no structural equality)",
                     sa.len, sa.start, bad.len, bad.start);
            unsupported(g, n->tok, msg);
            return;
          }
          char va[32], vb[32];
          snprintf(va, sizeof(va), "__se%d", g->tmp++);
          snprintf(vb, sizeof(vb), "__se%d", g->tmp++);
          bemit(&g->out, "({ ");
          bemit_tok(&g->out, sa);
          bemit(&g->out, " ");
          bemit(&g->out, va);
          bemit(&g->out, " = ");
          if (pa) bemit(&g->out, "(*");
          gen_raw(g, n->kids[0]);
          if (pa) bemit(&g->out, ")");
          bemit(&g->out, "; ");
          bemit_tok(&g->out, sa);
          bemit(&g->out, " ");
          bemit(&g->out, vb);
          bemit(&g->out, " = ");
          if (pb) bemit(&g->out, "(*");
          gen_raw(g, n->kids[1]);
          if (pb) bemit(&g->out, ")");
          bemit(&g->out, "; ");
          bemit(&g->out, n->tok.kind == TOK_EQEQ ? "(" : "!(");
          emit_struct_eq(g, si, va, vb, 0);
          bemit(&g->out, "); })");
          return;
        }
      }
      /* string ordering compares contents bytewise (UTF-8 → code point order) */
      if ((n->tok.kind == TOK_LT || n->tok.kind == TOK_LE || n->tok.kind == TOK_GT ||
           n->tok.kind == TOK_GE) &&
          is_string(g, n->kids[0]) && is_string(g, n->kids[1])) {
        bemit(&g->out, "(opo_str_cmp(");
        gen_borrow(g, n->kids[0]);
        bemit(&g->out, ", ");
        gen_borrow(g, n->kids[1]);
        bemit(&g->out, ") ");
        bemit(&g->out, binop_c(n->tok.kind));
        bemit(&g->out, " 0)");
        return;
      }
      /* string equality compares contents, not pointers */
      if ((n->tok.kind == TOK_EQEQ || n->tok.kind == TOK_BANGEQ) &&
          is_string(g, n->kids[0]) && is_string(g, n->kids[1])) {
        if (n->tok.kind == TOK_BANGEQ) bemit(&g->out, "(!");
        bemit(&g->out, "opo_streq(");
        gen_borrow(g, n->kids[0]);
        bemit(&g->out, ", ");
        gen_borrow(g, n->kids[1]);
        bemit(&g->out, ")");
        if (n->tok.kind == TOK_BANGEQ) bemit(&g->out, ")");
        return;
      }
      /* sized integers keep their width and signedness */
      {
        const NumInfo *k = binop_num(g, n->tok.kind, n->kids[0], n->kids[1]);
        if (sized_binop_ok(k, n->tok.kind)) {
          emit_sized_binop(g, n->tok.kind, k, n->kids[0], NULL, n->kids[1], n->tok);
          return;
        }
      }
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
      /* channel receive: `<- ch` (blocking) */
      if (n->tok.kind == TOK_CHANARROW) {
        Token elem = chan_elem_of(g, n->kids[0]);
        bemit(&g->out, "({ ");
        emit_elem_ctype(g, elem);
        bemit(&g->out, " __rv; opo_chan_recv(");
        gen_expr(g, n->kids[0]);
        bemit(&g->out, ", &__rv); __rv; })");
        return;
      }
      /* negating / complementing a sized integer stays in its width; `~` is a
       * bit pattern, but `-` is arithmetic and traps when the result has no
       * representation (the minimum of a signed type, anything non-zero in an
       * unsigned one). Write `0 -% x` for the wrapping negation. */
      if (n->tok.kind == TOK_TILDE) {
        const NumInfo *k = num_of(g, n->kids[0]);
        if (k && !k->is_float) {
          bemit(&g->out, "(("); bemit(&g->out, k->c);
          bemit(&g->out, ")~((uint64_t)(");
          gen_expr(g, n->kids[0]);
          bemit(&g->out, ")))");
          return;
        }
      }
      if (n->tok.kind == TOK_MINUS && n->kids[0]->kind != ND_INT) {
        const NumInfo *k = num_of(g, n->kids[0]);
        /* an untyped integer negates as an i64 — same traps as a declared one.
         * A literal is exempt: `-9223372036854775808` is the i64 minimum, a
         * value rather than an operation. */
        if (!k && infer(g, n->kids[0]) == TY_INT) k = num_info(mk_tok("i64"));
        if (k && !k->is_float) {
          bemit(&g->out, "(("); bemit(&g->out, k->c); bemit(&g->out, ")");
          bemit(&g->out, k->is_signed ? "opo_sneg((int64_t)" : "opo_uneg((uint64_t)");
          emit_cast_operand(g, k->c, n->kids[0], NULL);
          emit_trap_args(g, k, n->tok, k->is_signed);
          bemit(&g->out, ")");
          return;
        }
      }
      const char *op = unop_c(n->tok.kind);
      if (!op) { unsupported(g, n->tok, "this operator"); return; }
      bemit(&g->out, op);
      /* `&x` takes an address and `*p` reads through one: the operand is
       * the place itself, never a retained copy */
      if (n->tok.kind == TOK_AMP || n->tok.kind == TOK_STAR) gen_raw(g, n->kids[0]);
      else gen_expr(g, n->kids[0]);
      return;
    }
    case ND_INDEX: {
      Node *base = n->kids[0], *idx = n->kids[1];
      /* `m[i]` through a many-item pointer (§11d) is C's own pointer index:
       * raw memory, with no length to check it against */
      if (manyptr_elem(g, n)) {
        bemit(&g->out, "(");
        gen_raw(g, base);
        bemit(&g->out, ")[");
        gen_expr(g, idx);
        bemit(&g->out, "]");
        return;
      }
      /* string[lo..<hi] -> substring; a range outside the string traps as an
       * array's does (it was clamped: "abc"[1..<40] answered "bc") */
      if (idx->kind == ND_RANGE && is_string(g, base)) {
        bemit(&g->out, "opo_str_slice(");
        gen_borrow(g, base);
        bemit(&g->out, ", ");
        gen_expr(g, idx->kids[0]);
        bemit(&g->out, ", ");
        if (idx->tok.kind == TOK_RANGE_CLOSED) gen_incl_end(g, idx->kids[1]);
        else gen_expr(g, idx->kids[1]);
        bemit(&g->out, ", "); emit_trap_loc(g, n->tok);
        bemit(&g->out, ")");
        return;
      }
      /* string[i] -> the byte at i as an integer (0..255), checked against
       * the string's length (it read past the end: "abc"[10]) */
      if (idx->kind != ND_RANGE && is_string(g, base)) {
        bemit(&g->out, "opo_str_at(");
        gen_borrow(g, base);
        bemit(&g->out, ", ");
        gen_expr(g, idx);
        bemit(&g->out, ", "); emit_trap_loc(g, n->tok);
        bemit(&g->out, ")");
        return;
      }
      /* slice/array[lo..<hi] -> a sub-slice sharing the same backing store */
      if (idx->kind == ND_RANGE) {
        Token selem = slice_elem_of(g, base);
        if (!selem.len) { unsupported(g, n->tok, "slicing this value"); return; }
        char sv[24], lo[24], hi[24], lb[24];
        int id = g->tmp++;
        snprintf(sv, sizeof(sv), "__sb%d", id);
        snprintf(lo, sizeof(lo), "__sl%d", id);
        snprintf(hi, sizeof(hi), "__sh%d", id);
        snprintf(lb, sizeof(lb), "__lb%d", id);
        bemit(&g->out, "({ ");
        /* a List is {p,len,cap,esz}, not {ptr,len}: view its buffer as a slice
         * (`OpoSlice __sb = xs;` used to be a clang type error) */
        if (name_is(coll_name(g, base), "List")) {
          bemit(&g->out, "OpoList "); bemit(&g->out, lb); bemit(&g->out, " = ");
          gen_expr(g, base);
          bemit(&g->out, "; OpoSlice "); bemit(&g->out, sv);
          bemit(&g->out, " = (OpoSlice){ "); bemit(&g->out, lb);
          bemit(&g->out, ".p, "); bemit(&g->out, lb); bemit(&g->out, ".len }");
        } else {
          bemit(&g->out, "OpoSlice "); bemit(&g->out, sv); bemit(&g->out, " = ");
          gen_expr(g, base);
        }
        bemit(&g->out, "; long long "); bemit(&g->out, lo); bemit(&g->out, " = ");
        gen_expr(g, idx->kids[0]);
        bemit(&g->out, "; long long "); bemit(&g->out, hi); bemit(&g->out, " = ");
        if (idx->tok.kind == TOK_RANGE_CLOSED) gen_incl_end(g, idx->kids[1]);
        else gen_expr(g, idx->kids[1]);
        /* a sub-slice may not reach outside its backing store */
        bemit(&g->out, "; opo_slice_chk("); bemit(&g->out, lo);
        bemit(&g->out, ", "); bemit(&g->out, hi);
        bemit(&g->out, ", (long long)"); bemit(&g->out, sv);
        bemit(&g->out, ".len, "); emit_trap_loc(g, n->tok); bemit(&g->out, ")");
        bemit(&g->out, "; (OpoSlice){ (void*)((char*)"); bemit(&g->out, sv);
        bemit(&g->out, ".ptr + (size_t)"); bemit(&g->out, lo);
        bemit(&g->out, " * sizeof("); emit_elem_ctype(g, selem);
        bemit(&g->out, ")), (size_t)("); bemit(&g->out, hi);
        bemit(&g->out, " - "); bemit(&g->out, lo); bemit(&g->out, ") }; })");
        return;
      }
      /* List[i] -> OPO_LIST_AT(elem, list, i) (list local OR struct field) */
      Token lcoll = coll_name(g, base);
      if (name_is(lcoll, "List")) {
        Token elem = coll_elem_of(g, base); /* works for idents and fields */
        bemit(&g->out, "OPO_LIST_AT(");
        emit_elem_ctype(g, elem);
        bemit(&g->out, ", ");
        gen_expr(g, base);
        bemit(&g->out, ", ");
        gen_expr(g, idx);
        bemit(&g->out, ", "); emit_trap_loc(g, n->tok);
        bemit(&g->out, ")");
        return;
      }
      /* a Map is a {k,v} pair of arrays, not an indexable buffer: `m[k]` used
       * to fall through to the slice case below and emit OPO_AT on an OpoMap,
       * which clang rejects for having no `.ptr` */
      if (name_is(lcoll, "Map")) {
        unsupported(g, n->tok, "indexing a Map");
        return;
      }
      /* slice[i] -> OPO_AT(elem, slice, i) */
      Token elem = slice_elem_of(g, base);
      if (!elem.len) { unsupported(g, n->tok, "indexing this value"); return; }
      /* OPO_AT reads its slice twice: a call is evaluated once, first */
      if (base->kind == ND_CALL) {
        char ix[32];
        snprintf(ix, sizeof(ix), "__ix%d", g->tmp++);
        bemit(&g->out, "({ OpoSlice "); bemit(&g->out, ix); bemit(&g->out, " = ");
        gen_arr_use(g, base);
        bemit(&g->out, "; OPO_AT(");
        emit_elem_ctype(g, elem);
        bemit(&g->out, ", "); bemit(&g->out, ix); bemit(&g->out, ", ");
        gen_expr(g, idx);
        bemit(&g->out, ", "); emit_trap_loc(g, n->tok);
        bemit(&g->out, "); })");
        return;
      }
      bemit(&g->out, "OPO_AT(");
      emit_elem_ctype(g, elem);
      bemit(&g->out, ", ");
      gen_expr(g, base);
      bemit(&g->out, ", ");
      gen_expr(g, idx);
      bemit(&g->out, ", "); emit_trap_loc(g, n->tok);
      bemit(&g->out, ")");
      return;
    }
    case ND_LOOP: { /* `loop { ... break v ... }` as a value (§8) */
      Node *bv = ast_loop_break_value(n);
      Ty lt = infer(g, n);
      const char *ct = c_from_ty(lt);
      Token lnt = lt == TY_INT ? num_ty(g, n) : (Token){0};
      if (lnt.len && c_prim(lnt)) ct = c_prim(lnt); /* a sized integer keeps its width */
      if (!bv || !ct) {
        unsupported(g, n->tok, "a `loop` value of this type");
        return;
      }
      int fi = gen_loop_push(g, n);
      if (fi < 0) return;
      g->loops[fi].sown = arc_on(g) && lt == TY_STR; /* see str_fresh */
      char slot[24];
      snprintf(slot, sizeof(slot), "__lv%d", g->tmp++);
      snprintf(g->loops[fi].slot, sizeof(g->loops[fi].slot), "%s", slot);
      bemit(&g->out, "({ ");
      bemit(&g->out, ct);
      bemit(&g->out, " ");
      bemit(&g->out, slot);
      bemit(&g->out, " = 0;\nfor (;;) ");
      gen_loop_body(g, n->kids[0], fi);
      gen_loop_pop(g, fi); /* places the label every `break v` jumps to */
      bemit(&g->out, slot);
      bemit(&g->out, "; })");
      return;
    }
    case ND_IF: { /* if cond { a } else { b } in value position -> (cond?a:b) */
      /* a block branch runs its statements, in order, before its value; taking
       * only the last expression skipped them (`hits += 1; 10` never counted) */
      Node *then = n->kids[1], *els = n->nkids > 2 ? n->kids[2] : NULL;
      int sown = arc_on(g) && str_value(g, n); /* each arm owns its string */
      bemit(&g->out, "(");
      gen_expr(g, n->kids[0]);
      bemit(&g->out, " ? (");
      gen_arm_value_k(g, then, sown);
      bemit(&g->out, ") : (");
      if (els) gen_arm_value_k(g, els, sown); else bemit(&g->out, "0");
      bemit(&g->out, "))");
      return;
    }
    case ND_OPTMEMBER: { /* a?.v → present ? (field as optional) : absent */
      Node *recv = n->kids[0];
      Token E = opt_elem_of(g, recv);          /* struct inside the optional */
      Token ft = optmember_field_type(g, n);   /* the field's type */
      if (!E.len || !ft.len) { unsupported(g, n->tok, "this optional chain"); return; }
      char t[32]; snprintf(t, sizeof(t), "__oc%d", g->tmp++);
      bemit(&g->out, "({ Opt_"); bemit_tok(&g->out, E); bemit(&g->out, " ");
      bemit(&g->out, t); bemit(&g->out, " = "); gen_expr(g, recv); bemit(&g->out, "; ");
      bemit(&g->out, t); bemit(&g->out, ".has ? (Opt_"); bemit_tok(&g->out, ft);
      bemit(&g->out, "){ .has = true, .val = "); bemit(&g->out, t); bemit(&g->out, ".val.");
      bemit_tok(&g->out, n->tok); bemit(&g->out, " } : (Opt_"); bemit_tok(&g->out, ft);
      bemit(&g->out, "){ .has = false, .val = 0 }; })");
      return;
    }
    case ND_MEMBER: gen_member(g, n); return;
    case ND_CALL: gen_call(g, n); return;
    case ND_ARRAYLIT: { /* [a,b,c] -> ((OpoSlice){ (Elem[]){a,b,c}, N }) */
      /* the backing array has the declared element type when there is one, so
       * a `[]u8` literal is stored as bytes, not as 8-byte words. The whole
       * literal is parenthesised: its commas are no macro's argument
       * separators, so `[10, 20, 30][1]` is one argument of OPO_AT (it was
       * five, and clang refused the program) */
      Token elem = g->lit_elem.len ? g->lit_elem : arraylit_elem(g, n);
      g->lit_elem = (Token){0};
      int cnt = 0;
      bemit(&g->out, "((OpoSlice){ (");
      emit_elem_ctype(g, elem);
      bemit(&g->out, "[]){ ");
      for (int i = 0; i < n->nkids; i++) {
        if (cnt++) bemit(&g->out, ", ");
        gen_expr(g, n->kids[i]);
      }
      bemit(&g->out, " }, ");
      char nb[16];
      snprintf(nb, sizeof(nb), "%d })", n->nkids);
      bemit(&g->out, nb);
      return;
    }
    case ND_STRUCTLIT: gen_structlit(g, n); return;
    case ND_SWITCH: emit_switch_ternary(g, n); return;
    case ND_ORELSE: { /* a orelse b -> present ? a.val : b (b may divert control) */
      Node *def = n->kids[1];
      int diverts = def->kind == ND_UNREACHABLE || def->kind == ND_THROW ||
                    def->kind == ND_RETURN;
      char o[32];
      snprintf(o, sizeof(o), "__or%d", g->tmp++);
      /* a string result is owned (see str_fresh): the payload is retained
       * unless the optional handed over its own reference, the default is
       * owned like any kept string */
      if (arc_on(g) && str_value(g, n) && name_is(opt_elem_of(g, n->kids[0]), "string")) {
        int ofresh = optstr_fresh(g, n->kids[0]);
        bemit(&g->out, "({ Opt_string ");
        bemit(&g->out, o);
        bemit(&g->out, " = ");
        gen_raw(g, n->kids[0]);
        bemit(&g->out, "; ");
        if (diverts) {
          bemit(&g->out, "if (!"); bemit(&g->out, o); bemit(&g->out, ".has) { ");
          if (def->kind == ND_UNREACHABLE) gen_unreachable(g, def, ";");
          else gen_stmt(g, def);
          bemit(&g->out, " } ");
          bemit(&g->out, ofresh ? "" : "opo_str_retain(");
          bemit(&g->out, o);
          bemit(&g->out, ofresh ? ".val; })" : ".val); })");
        } else {
          bemit(&g->out, o);
          bemit(&g->out, ofresh ? ".has ? " : ".has ? opo_str_retain(");
          bemit(&g->out, o);
          bemit(&g->out, ofresh ? ".val : (" : ".val) : (");
          gen_str_own(g, n->kids[1]);
          bemit(&g->out, "); })");
        }
        return;
      }
      bemit(&g->out, "({ __auto_type ");
      bemit(&g->out, o);
      bemit(&g->out, " = ");
      gen_expr(g, n->kids[0]);
      bemit(&g->out, "; ");
      if (diverts) {
        /* a diverting default (`throw`/`unreachable`) runs as a statement */
        bemit(&g->out, "if (!");
        bemit(&g->out, o);
        bemit(&g->out, ".has) { ");
        if (def->kind == ND_UNREACHABLE) gen_unreachable(g, def, ";");
        else gen_stmt(g, def);
        bemit(&g->out, " } ");
        bemit(&g->out, o);
        bemit(&g->out, ".val; })");
      } else {
        bemit(&g->out, o);
        bemit(&g->out, ".has ? ");
        bemit(&g->out, o);
        bemit(&g->out, ".val : (");
        gen_expr(g, n->kids[1]);
        bemit(&g->out, "); })");
      }
      return;
    }
    case ND_TRY: {
      /* `try call` in expression position: propagate the error via a `return`
       * inside a statement-expression, then yield the unwrapped value. */
      if (g->cur_throw_kind == 0) {
        unsupported(g, n->tok, "`try` outside a throwing function");
        return;
      }
      char tmp[32];
      bemit(&g->out, "({ ");
      FuncInfo *fi = emit_guard(g, n->kids[0], tmp);
      if (!fi) { bemit(&g->out, "0; })"); return; }
      bemit(&g->out, "if (");
      emit_err_test(g, tmp, fi->res_void);
      bemit(&g->out, ") {\n");
      emit_defers(g, 1);
      emit_releases(g, 0);
      emit_tmps_release(g);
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
      bemit(&g->out, tmp);
      bemit(&g->out, ".value; })");
      return;
    }
    case ND_CATCH: {
      /* `call catch null` → an optional (absent on error); `call catch VALUE`
       * → the value or the fallback. Expression position only. */
      char tmp[32];
      bemit(&g->out, "({ ");
      FuncInfo *fi = emit_guard(g, n->kids[0], tmp);
      if (!fi) { bemit(&g->out, "0; })"); return; }
      Node *handler = n->kids[n->nkids - 1];
      if (handler->kind == ND_NULLLIT) {
        Token ve = fi->res_type ? fi->res_type->tok : mk_tok("i64");
        bemit(&g->out, "(");
        emit_err_test(g, tmp, fi->res_void);
        bemit(&g->out, ") ? (Opt_");
        bemit_tok(&g->out, ve);
        bemit(&g->out, "){ .has = false, .val = 0 } : (Opt_");
        bemit_tok(&g->out, ve);
        bemit(&g->out, "){ .has = true, .val = ");
        bemit(&g->out, tmp);
        bemit(&g->out, ".value }; })");
      } else {
        bemit(&g->out, "(");
        emit_err_test(g, tmp, fi->res_void);
        bemit(&g->out, ") ? (");
        gen_catch_value(g, n, fi, tmp);
        bemit(&g->out, ") : (");
        bemit(&g->out, tmp);
        bemit(&g->out, ".value); })");
      }
      return;
    }
    case ND_UNREACHABLE:
      /* as a value (`x orelse unreachable`): trap, then yield 0 so C typechecks */
      bemit(&g->out, "(");
      gen_unreachable(g, n, ",");
      bemit(&g->out, " 0)");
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

/* a throwing *method* call → a synthetic FuncInfo, or NULL if not throwing */
static FuncInfo *method_target(Gen *g, Node *call) {
  if (call->kind != ND_CALL || call->kids[0]->kind != ND_MEMBER) return NULL;
  Node *callee = call->kids[0];
  StructInfo *s = recv_struct(g, callee->kids[0]);
  MethodInfo *mi = s ? method_find(s, callee->tok) : NULL;
  if (!mi || !mi->throws) return NULL;
  static FuncInfo fi;
  fi.name = callee->tok;
  fi.ret = mi->ret;
  fi.throws = 1;
  fi.res_type = mi->ret_type;
  fi.res_name = mi->res_name;
  fi.res_void = mi->res_void;
  return &fi;
}

/* is this call `<string>.toInt()` — a throwing string→int builtin? */
static int is_str_toInt(Gen *g, Node *call) {
  return call->kind == ND_CALL && call->kids[0]->kind == ND_MEMBER &&
         name_is(call->kids[0]->tok, "toInt") &&
         is_string(g, call->kids[0]->kids[0]);
}
/* `<string>.toFloat()` — the throwing string→f64 builtin */
static int is_str_toFloat(Gen *g, Node *call) {
  return call->kind == ND_CALL && call->kids[0]->kind == ND_MEMBER &&
         name_is(call->kids[0]->tok, "toFloat") &&
         is_string(g, call->kids[0]->kids[0]);
}

/* `fs.readAll(path)` — a throwing FileSystem builtin returning a string */
static int is_fs_read(Gen *g, Node *call) {
  return call->kind == ND_CALL && call->kids[0]->kind == ND_MEMBER &&
         name_is(call->kids[0]->tok, "readAll") &&
         is_fs_recv(g, call->kids[0]->kids[0]);
}
static FuncInfo *fs_read_funcinfo(void) {
  static char nm[] = "string";
  static char sn[] = "string";
  static Token rtok, restok;
  static Node rtype;
  static FuncInfo fi;
  rtok.kind = TOK_IDENT; rtok.start = nm; rtok.len = 6;
  rtype.kind = ND_TYPE_NAME; rtype.tok = rtok; rtype.kids = NULL; rtype.nkids = 0;
  restok.kind = TOK_IDENT; restok.start = sn; restok.len = 6;
  fi.name = restok; fi.ret = TY_STR; fi.throws = 1;
  fi.res_type = &rtype; fi.res_name = restok; fi.res_void = 0;
  return &fi;
}

/* `net.fetch(url)` — a throwing Net builtin returning a Response (Res_resp) */
static int is_net_fetch(Node *call) {
  return call->kind == ND_CALL && call->kids[0]->kind == ND_MEMBER &&
         name_is(call->kids[0]->tok, "fetch");
}
static FuncInfo *net_funcinfo(void) {
  static char rn[] = "Response";
  static char sn[] = "resp";
  static Token rtok, restok;
  static Node rtype;
  static FuncInfo fi;
  rtok.kind = TOK_IDENT; rtok.start = rn; rtok.len = 8;
  rtype.kind = ND_TYPE_NAME; rtype.tok = rtok; rtype.kids = NULL; rtype.nkids = 0;
  restok.kind = TOK_IDENT; restok.start = sn; restok.len = 4;
  fi.name = restok; fi.ret = TY_UNK; fi.throws = 1;
  fi.res_type = &rtype; fi.res_name = restok; fi.res_void = 0;
  return &fi;
}

/* `alloc.alloc(T, n)` — a throwing allocator builtin returning []T (Res_slice) */
static int is_alloc_call(Node *call) {
  return call->kind == ND_CALL && call->kids[0]->kind == ND_MEMBER &&
         name_is(call->kids[0]->tok, "alloc") && call_argc(call) == 2;
}
static FuncInfo *alloc_funcinfo(void) {
  static Node slice; /* an ND_TYPE_SLICE so the bind emits OpoSlice */
  static char nm[] = "slice";
  static Token restok;
  static FuncInfo fi;
  slice.kind = ND_TYPE_SLICE; slice.kids = NULL; slice.nkids = 0;
  restok.kind = TOK_IDENT; restok.start = nm; restok.len = 5;
  fi.name = restok; fi.ret = TY_UNK; fi.throws = 1;
  fi.res_type = &slice; fi.res_name = restok; fi.res_void = 0;
  return &fi;
}

/* a synthetic FuncInfo describing the throwing `toInt` builtin (Res_toInt). */
static FuncInfo *toInt_funcinfo(void) {
  static char nm[] = "toInt";
  static Token rtok; /* "i64" for the success-value C type */
  static char i64[] = "i64";
  static Node rtype;
  static Token restok;
  static FuncInfo fi;
  rtok.kind = TOK_IDENT; rtok.start = i64; rtok.len = 3;
  rtype.kind = ND_TYPE_NAME; rtype.tok = rtok; rtype.kids = NULL; rtype.nkids = 0;
  restok.kind = TOK_IDENT; restok.start = nm; restok.len = 5;
  fi.name = restok; fi.ret = TY_INT; fi.throws = 1;
  fi.res_type = &rtype; fi.res_name = restok; fi.res_void = 0;
  return &fi;
}

/* a synthetic FuncInfo describing the throwing `toFloat` builtin (Res_toFloat). */
static FuncInfo *toFloat_funcinfo(void) {
  static char nm[] = "toFloat";
  static char f64[] = "f64";
  static Token rtok, restok;
  static Node rtype;
  static FuncInfo fi;
  rtok.kind = TOK_IDENT; rtok.start = f64; rtok.len = 3;
  rtype.kind = ND_TYPE_NAME; rtype.tok = rtok; rtype.kids = NULL; rtype.nkids = 0;
  restok.kind = TOK_IDENT; restok.start = nm; restok.len = 7;
  fi.name = restok; fi.ret = TY_FLOAT; fi.throws = 1;
  fi.res_type = &rtype; fi.res_name = restok; fi.res_void = 0;
  return &fi;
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
  FuncInfo *fi = is_str_toInt(g, call)   ? toInt_funcinfo()
               : is_str_toFloat(g, call) ? toFloat_funcinfo()
               : is_alloc_call(call)     ? alloc_funcinfo()
               : is_fs_read(g, call)   ? fs_read_funcinfo()
               : is_net_fetch(call)    ? net_funcinfo()
                                       : call_target(g, call);
  if (!fi) fi = method_target(g, call);
  if (!fi || !fi->throws) {
    unsupported(g, call->tok, "try/catch on a non-throwing call");
    return NULL;
  }
  snprintf(tmp, 32, "__r%d", g->tmp++);
  if (fi->res_void) bemit(&g->out, "int ");
  else { bemit(&g->out, "Res_"); bemit_tok(&g->out, fi->res_name); bemit(&g->out, " "); }
  bemit(&g->out, tmp);
  bemit(&g->out, " = ");
  gen_raw(g, call); /* a Res_<T>, whatever its value's type */
  bemit(&g->out, ";\n");
  return fi;
}

/* emit the err test for a guard temp (`tmp` or `tmp.err`) */
static void emit_err_test(Gen *g, const char *tmp, int res_void) {
  bemit(&g->out, tmp);
  if (!res_void) bemit(&g->out, ".err");
}

/* a statement that leaves the enclosing code instead of finishing it */
static int stmt_diverts(Node *n) {
  return n->kind == ND_RETURN || n->kind == ND_THROW || n->kind == ND_BREAK ||
         n->kind == ND_CONTINUE;
}

/* does a block end in a value — an expression, or an `if`/`switch` that
 * produces one (the forms gen_arm_value yields)? */
static int block_yields_value(Node *b) {
  if (b->kind != ND_BLOCK || b->nkids == 0) return 0;
  Node *last = b->kids[b->nkids - 1];
  return last->kind == ND_EXPRSTMT || last->kind == ND_SWITCH ||
         (last->kind == ND_IF && last->nkids > 2);
}

/* The handler of `call catch [(e)] handler` in value position, as one GNU
 * statement-expression: the capture names the error code, a block runs its
 * statements in order and yields its last expression. A handler that leaves
 * (`return`, `throw`) never yields, so the guard's own value types it. A block
 * handler here was E9001, and the capture was never declared. */
static void gen_catch_value(Gen *g, Node *n, FuncInfo *fi, const char *tmp) {
  Node *cap = n->nkids == 3 ? n->kids[1] : NULL;
  Node *handler = n->kids[n->nkids - 1];
  int save = g->nvars;
  bemit(&g->out, "({\n");
  if (cap) {
    bemit(&g->out, "int ");
    bemit_tok(&g->out, cap->tok);
    bemit(&g->out, " = ");
    emit_err_test(g, tmp, fi->res_void);
    bemit(&g->out, "; (void)");
    bemit_tok(&g->out, cap->tok);
    bemit(&g->out, ";\n");
    var_set_err(g, cap->tok);
  }
  /* a fresh string result (str_fresh): the fallback is owned as well */
  int sown = arc_on(g) && str_fresh(g, n);
  if (handler->kind != ND_BLOCK) {
    if (sown) gen_str_own(g, handler); else gen_expr(g, handler);
  } else if (handler->nkids > 0 && stmt_diverts(handler->kids[handler->nkids - 1])) {
    for (int i = 0; i < handler->nkids; i++) gen_stmt(g, handler->kids[i]);
    bemit(&g->out, tmp);
    bemit(&g->out, ".value");
  } else if (block_yields_value(handler)) {
    for (int i = 0; i + 1 < handler->nkids; i++) gen_stmt(g, handler->kids[i]);
    if (sown) gen_str_own(g, block_value(handler)); else gen_expr(g, block_value(handler));
  } else {
    unsupported(g, handler->tok, "a `catch` handler block that ends without a value");
  }
  bemit(&g->out, ";\n})");
  g->nvars = save;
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
  emit_releases(g, 0);
  emit_tmps_release(g);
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
    int bstr = arc_on(g) && type_is_str(fi->res_type);
    int fresh = bstr && str_fresh_throwing(g, tryNode->kids[0]);
    bemit(&g->out, bstr && !fresh ? " = opo_str_retain(" : " = ");
    bemit(&g->out, tmp);
    bemit(&g->out, bstr && !fresh ? ".value);\n" : ".value;\n");
    Token bsn = fi->res_name.len && struct_find(g, fi->res_name) ? fi->res_name : (Token){0};
    var_set_n(g, bind->tok, fi->ret, bsn, 0, fi->res_name);
    if (bstr) own_last(g, bind->tok, OWN_STR);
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
  int save = g->nvars; /* the capture and the handler's locals end with it */
  if (cap) {
    bemit(&g->out, "int ");
    bemit_tok(&g->out, cap->tok);
    bemit(&g->out, " = ");
    emit_err_test(g, tmp, fi->res_void);
    bemit(&g->out, ";\n");
    var_set_err(g, cap->tok); /* an error code; printed by name, compared as int */
  }
  if (handler->kind == ND_BLOCK) {
    /* every statement runs, in order; when the binding is read, the last
     * one is the value it takes (it was run as a statement and dropped, so
     * the binding kept whatever its uninitialized C variable held) */
    int last = handler->nkids - 1;
    int binds = bind && ast_catch_value_read(g->root, catchNode);
    for (int i = 0; i < last; i++) gen_stmt(g, handler->kids[i]);
    if (last >= 0 && (!binds || stmt_diverts(handler->kids[last]))) {
      gen_stmt(g, handler->kids[last]);
    } else if (binds && block_yields_value(handler)) {
      bemit_tok(&g->out, bind->tok);
      bemit(&g->out, " = ");
      gen_own_as(g, block_value(handler), fi->res_type);
      bemit(&g->out, ";\n");
    } else if (binds) {
      unsupported(g, handler->tok, "a `catch` handler block that ends without a value");
    }
  } else if (bind) {
    bemit_tok(&g->out, bind->tok);
    bemit(&g->out, " = ");
    gen_own_as(g, handler, fi->res_type);
    bemit(&g->out, ";\n");
  } else {
    gen_borrow(g, handler);
    bemit(&g->out, ";\n");
  }
  emit_releases(g, save);
  g->nvars = save;
  bemit(&g->out, "}");
  if (bind) {
    /* the binding owns a string: the call's result is its reference when
     * the function is one of ours, and the handler's value was owned above */
    int bstr = arc_on(g) && type_is_str(fi->res_type);
    int fresh = bstr && str_fresh_throwing(g, catchNode->kids[0]);
    bemit(&g->out, " else { ");
    bemit_tok(&g->out, bind->tok);
    bemit(&g->out, bstr && !fresh ? " = opo_str_retain(" : " = ");
    bemit(&g->out, tmp);
    bemit(&g->out, bstr && !fresh ? ".value); }" : ".value; }");
    var_set_n(g, bind->tok, fi->ret, (Token){0}, 0, fi->res_name);
    if (bstr) own_last(g, bind->tok, OWN_STR);
  }
  bemit(&g->out, "\n");
}

/* does the subtree reference the identifier `name`? */
static int node_refs_ident(Node *n, Token name) {
  if (!n) return 0;
  if (n->kind == ND_IDENT && tok_eq(n->tok, name)) return 1;
  for (int i = 0; i < n->nkids; i++)
    if (node_refs_ident(n->kids[i], name)) return 1;
  return 0;
}
/* does `n` use the collection `name` itself as a value — not an element of
 * it (`xs[i]`), its `.len` or a method on it, all of which leave it where it
 * is? (`xs[a..<b]` is a view into it, so that counts) */
static int coll_value_use(Node *n, Token name) {
  if (!n) return 0;
  if (n->kind == ND_IDENT) return tok_eq(n->tok, name);
  if (n->kind == ND_INDEX && n->nkids > 1 && n->kids[1]->kind != ND_RANGE &&
      n->kids[0]->kind == ND_IDENT && tok_eq(n->kids[0]->tok, name))
    return coll_value_use(n->kids[1], name);
  if (n->kind == ND_MEMBER && n->kids[0]->kind == ND_IDENT && tok_eq(n->kids[0]->tok, name))
    return 0;
  for (int i = 0; i < n->nkids; i++)
    if (coll_value_use(n->kids[i], name)) return 1;
  return 0;
}
/* conservatively: does collection local `name` ESCAPE its scope? (returned,
 * stored in a struct literal, an array or another place, aliased by another
 * let, passed to a call, sent, or captured) */
static int coll_escapes(Node *n, Token name) {
  if (!n) return 0;
  if (n->kind == ND_RETURN) { for (int i=0;i<n->nkids;i++) if (coll_value_use(n->kids[i], name)) return 1; }
  if (n->kind == ND_STRUCTLIT)
    for (int i = 1; i < n->nkids; i++) {
      Node *f = n->kids[i];
      Node *v = f->kind == ND_FIELDINIT ? f->kids[0] : f;
      if (coll_value_use(v, name)) return 1;
    }
  if (n->kind == ND_VARDECL)
    for (int i = 0; i < n->nkids; i++)
      if (!type_node(n->kids[i]->kind) && coll_value_use(n->kids[i], name)) return 1;
  if (n->kind == ND_ARG && coll_value_use(arg_value(n), name)) return 1;
  if (n->kind == ND_ASSIGN && n->nkids > 1 && coll_value_use(n->kids[1], name)) return 1;
  if (n->kind == ND_ARRAYLIT && coll_value_use(n, name)) return 1;
  if (n->kind == ND_BINARY && n->tok.kind == TOK_CHANARROW && coll_value_use(n->kids[1], name))
    return 1;
  if (n->kind == ND_LAMBDA && node_refs_ident(n, name)) return 1;
  for (int i = 0; i < n->nkids; i++) if (coll_escapes(n->kids[i], name)) return 1;
  return 0;
}
/* a VARDECL that introduces a List/Map local; returns the local name or {0} */
static Token vardecl_coll_name(Node *vd) {
  Node *type = NULL, *init = NULL;
  for (int i = 0; i < vd->nkids; i++) {
    if (type_node(vd->kids[i]->kind)) type = vd->kids[i]; else init = vd->kids[i];
  }
  /* only a collection this local created: one initialized from another
   * (a name, a field, a call that may hand back a stored one) shares that
   * one's backing, and freeing it would free the other's too */
  int fresh = !init || (init->kind == ND_STRUCTLIT && init->kids[0]->kind == ND_GENERIC);
  if (fresh && type && type->kind == ND_TYPE_NAME &&
      (name_is(type->tok, "List") || name_is(type->tok, "Map"))) return vd->tok;
  if (init && init->kind == ND_STRUCTLIT && init->kids[0]->kind == ND_GENERIC &&
      (name_is(init->kids[0]->tok, "List") || name_is(init->kids[0]->tok, "Map")))
    return vd->tok;
  return (Token){0};
}
/* find non-escaping List/Map locals in `body` → free them at scope exit */
static void collect_free_colls(Gen *g, Node *body, Node *root) {
  if (!body) return;
  if (body->kind == ND_VARDECL) {
    Token nm = vardecl_coll_name(body);
    if (nm.len && !coll_escapes(root, nm) && g->nfreecoll < 64)
      g->freecolls[g->nfreecoll++] = nm;
  }
  for (int i = 0; i < body->nkids; i++) collect_free_colls(g, body->kids[i], root);
}
/* free the non-escaping collection locals' heap backing at a scope exit */
static void emit_coll_frees(Gen *g) {
  if (!g->profile_app) return;
  for (int i = 0; i < g->nfreecoll; i++) {
    Binding *b = var_find(g, g->freecolls[i]);
    if (!b) continue;
    /* a List owns its elements (§11a): their strings go with it */
    StructInfo *es = name_is(b->sname, "List") ? arc_struct(g, b->slice_elem) : NULL;
    if (es) {
      bemit(&g->out, "for (size_t __fi = 0; __fi < ");
      bemit_tok(&g->out, g->freecolls[i]);
      bemit(&g->out, ".len; __fi++) opo_rel_");
      bemit_tok(&g->out, es->name);
      bemit(&g->out, "(&((");
      bemit_tok(&g->out, es->name);
      bemit(&g->out, " *)");
      bemit_tok(&g->out, g->freecolls[i]);
      bemit(&g->out, ".p)[__fi]);\n");
    }
    bemit(&g->out, name_is(b->sname, "Map") ? "opo_map_free(&"
                   : (arc_on(g) && name_is(b->sname, "List") && name_is(b->slice_elem, "string"))
                       ? "opo_list_free_str(&" : "opo_list_free(&");
    bemit_tok(&g->out, g->freecolls[i]);
    bemit(&g->out, ");\n");
  }
}

/* emit registered defers in reverse (LIFO) order at a scope exit.
 * on_error: regular `defer`s always run; `errdefer`s run only on error. */
/* ARC: at a scope exit, release every box local. If the exit returns a box
 * local, retain it first so it survives the releases (ownership transfers to
 * the caller). App profile only — `core` frees are manual (§11b). */
static void emit_box_releases(Gen *g, Node *retval) {
  if (!g->profile_app) return;
  if (retval && retval->kind == ND_IDENT && is_box_local(g, retval->tok)) {
    bemit(&g->out, "opo_retain(");
    gen_expr(g, retval);
    bemit(&g->out, ");\n");
  }
  /* returning a struct literal that captures box locals: retain its box fields
   * before the locals are released so ownership transfers to the caller. A weak
   * field only bumps the weak count, so its box's value still dies here (and the
   * caller's weak ref reads as nil-on-dealloc). */
  if (retval && retval->kind == ND_STRUCTLIT && retval->nkids > 0) {
    StructInfo *s = struct_find(g, retval->kids[0]->tok);
    if (s)
      for (int i = 1; i < retval->nkids; i++) {
        Node *fi = retval->kids[i];
        if (fi->kind != ND_FIELDINIT || fi->nkids < 1) continue;
        Node *val = fi->kids[0];
        if (val->kind != ND_IDENT || !is_box_local(g, val->tok)) continue;
        for (int f = 0; f < s->nfields; f++)
          if (s->fields[f].is_box && tok_eq(s->fields[f].name, fi->tok)) {
            bemit(&g->out, s->fields[f].is_weak ? "opo_weak_retain(" : "opo_retain(");
            bemit_tok(&g->out, val->tok);
            bemit(&g->out, ");\n");
          }
      }
  }
  for (int i = 0; i < g->nbox; i++) {
    bemit(&g->out, "opo_release(");
    bemit_tok(&g->out, g->boxes[i]);
    bemit(&g->out, ");\n");
  }
  /* release the Box fields of struct-box-holder locals: strong fields drop a
   * value co-owner; weak fields drop the box-struct keep-alive. */
  for (int i = 0; i < g->nboxholder; i++) {
    Binding *b = var_find(g, g->boxholders[i]);
    StructInfo *s = b && b->sname.len ? struct_find(g, b->sname) : NULL;
    if (!s) continue;
    for (int f = 0; f < s->nfields; f++)
      if (s->fields[f].is_box) {
        bemit(&g->out, s->fields[f].is_weak ? "opo_weak_release(" : "opo_release(");
        bemit_tok(&g->out, g->boxholders[i]);
        bemit(&g->out, ".");
        bemit_tok(&g->out, s->fields[f].name);
        bemit(&g->out, ");\n");
      }
  }
}

/* A deferred statement is emitted as text at each exit, so its names resolve
 * where it runs, not where it was written: at a `return` inside a block that
 * declares its own `x`, `defer println(x)` would print the inner one. Refuse
 * that rather than read the wrong variable. */
static int defer_names_hidden(Gen *g, Node *n, int depth) {
  if (!n || n->kind == ND_LAMBDA) return 0;
  if (n->kind == ND_IDENT) {
    int then = -1;
    for (int k = depth - 1; k >= 0; k--)
      if (tok_eq(g->vars[k].name, n->tok)) { then = k; break; }
    Binding *b = var_find(g, n->tok);
    int now = b ? (int)(b - g->vars) : -1;
    if (now != then) {
      unsupported(g, n->tok, "a defer that runs where an inner declaration hides a name it reads");
      return 1;
    }
  }
  for (int i = 0; i < n->nkids; i++)
    if (defer_names_hidden(g, n->kids[i], depth)) return 1;
  return 0;
}
static void emit_defers(Gen *g, int on_error) {
  for (int i = g->ndefer - 1; i >= 0; i--) {
    if (g->defer_err[i] && !on_error) continue;
    if (defer_names_hidden(g, g->defers[i]->kids[0], g->defer_nvars[i])) continue;
    gen_stmt(g, g->defers[i]->kids[0]);
  }
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

/* ---- loops, labels, and `loop` as a value (§8) -------------------------- */

/* does this subtree contain a node of kind `k`? (a lambda body is its own
 * function, so the walk stops there) */
static int subtree_has(Node *n, NodeKind k) {
  if (!n || n->kind == ND_LAMBDA) return 0;
  if (n->kind == k) return 1;
  for (int i = 0; i < n->nkids; i++)
    if (subtree_has(n->kids[i], k)) return 1;
  return 0;
}

/* Open a loop frame. `goto` labels are allocated only where a plain C
 * `break`/`continue` could not do the job: a labeled jump from a deeper loop, a
 * `loop` whose value has to be captured, or a jump out of a `select` (whose
 * lowering is itself a C loop). */
static int gen_loop_push(Gen *g, Node *n) {
  if (g->nloops >= 32) { unsupported(g, n->tok, "loops nested this deeply"); return -1; }
  int i = g->nloops++;
  Node *body = ast_loop_body(n);
  int cross = subtree_has(body, ND_SELECT);
  g->loops[i].label = n->label;
  g->loops[i].isval = (n->kind == ND_LOOP) && (n->flags & F_LOOPVAL) != 0;
  g->loops[i].nsel = g->nsel;
  g->loops[i].nvars0 = g->nvars;
  g->loops[i].sown = 0;
  g->loops[i].slot[0] = 0;
  g->loops[i].brk_id =
      (g->loops[i].isval || cross || ast_loop_has_labeled_jump(n, ND_BREAK))
          ? g->tmp++ : -1;
  g->loops[i].cont_id =
      (cross || ast_loop_has_labeled_jump(n, ND_CONTINUE)) ? g->tmp++ : -1;
  return i;
}

/* the loop body, braced by us so the `continue` label lands at its end — where
 * falling off it re-runs the C loop's increment, exactly like `continue` */
static void gen_loop_body(Gen *g, Node *body, int fi) {
  char buf[48];
  int save = g->nvars; /* the body is a scope */
  bemit(&g->out, "{\n");
  if (body->kind == ND_BLOCK)
    for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
  else gen_stmt(g, body);
  /* an iteration's end releases what the body and the loop variable own
   * (a `continue` released them before it jumped here) */
  emit_releases(g, fi >= 0 ? g->loops[fi].nvars0 : save);
  g->nvars = save;
  if (fi >= 0 && g->loops[fi].cont_id >= 0) {
    snprintf(buf, sizeof(buf), "__opo_c%d: ;\n", g->loops[fi].cont_id);
    bemit(&g->out, buf);
  }
  bemit(&g->out, "}\n");
}

/* Close a loop frame, emitting the `break` label just past the loop. */
static void gen_loop_pop(Gen *g, int fi) {
  char buf[48];
  if (fi < 0) return;
  if (g->loops[fi].brk_id >= 0) {
    snprintf(buf, sizeof(buf), "__opo_b%d: ;\n", g->loops[fi].brk_id);
    bemit(&g->out, buf);
  }
  g->nloops = fi;
}

/* the frame a `break`/`continue` leaves (sema has already rejected a label that
 * names no enclosing loop, so an unresolved one here only means a broken tree) */
static int gen_loop_target(Gen *g, Node *n) {
  if (n->label.len == 0) return g->nloops - 1;
  for (int i = g->nloops - 1; i >= 0; i--)
    if (tok_eq(g->loops[i].label, n->label)) return i;
  return -1;
}

/* Is plain C `break`/`continue` enough to reach frame `ti`? Only when it is the
 * innermost loop and no other C loop (a `select`) has been opened inside it. */
static int gen_plain_jump_ok(Gen *g, int ti) {
  return ti == g->nloops - 1 && g->nsel == g->loops[ti].nsel;
}

static void gen_break(Gen *g, Node *n) {
  char buf[64];
  int ti = gen_loop_target(g, n);
  if (ti < 0) { unsupported(g, n->tok, "this `break`"); return; }
  if (n->nkids > 0) { /* `break v` out of a loop used as a value */
    if (!g->loops[ti].isval || !g->loops[ti].slot[0] || g->loops[ti].brk_id < 0) {
      unsupported(g, n->tok, "`break` with a value here");
      return;
    }
    bemit(&g->out, "{ ");
    bemit(&g->out, g->loops[ti].slot);
    bemit(&g->out, " = (");
    if (g->loops[ti].sown) gen_str_own(g, n->kids[0]); /* handed over */
    else gen_expr(g, n->kids[0]);
    bemit(&g->out, ");\n");
    emit_releases(g, g->loops[ti].nvars0);
    snprintf(buf, sizeof(buf), "goto __opo_b%d; }\n", g->loops[ti].brk_id);
    bemit(&g->out, buf);
    return;
  }
  emit_releases(g, g->loops[ti].nvars0); /* what the loop's iteration owns */
  if (gen_plain_jump_ok(g, ti)) { bemit(&g->out, "break;\n"); return; }
  if (g->loops[ti].brk_id < 0) { unsupported(g, n->tok, "this `break`"); return; }
  snprintf(buf, sizeof(buf), "goto __opo_b%d;\n", g->loops[ti].brk_id);
  bemit(&g->out, buf);
}

static void gen_continue(Gen *g, Node *n) {
  char buf[64];
  int ti = gen_loop_target(g, n);
  if (ti < 0) { unsupported(g, n->tok, "this `continue`"); return; }
  emit_releases(g, g->loops[ti].nvars0); /* what the loop's iteration owns */
  if (gen_plain_jump_ok(g, ti)) { bemit(&g->out, "continue;\n"); return; }
  if (g->loops[ti].cont_id < 0) { unsupported(g, n->tok, "this `continue`"); return; }
  snprintf(buf, sizeof(buf), "goto __opo_c%d;\n", g->loops[ti].cont_id);
  bemit(&g->out, buf);
}

static void gen_for(Gen *g, Node *n, int fi);

/* A `[N]T` parameter is the caller's array by value (§5): copy it in at
 * entry, so the callee never sees, nor makes, a change through the caller's
 * storage. Its view pointed at the caller's array. */
static void emit_array_param_copies(Gen *g, Node *fn) {
  Node *ps = find_kid(fn, ND_PARAMS);
  for (int i = 0; ps && i < ps->nkids; i++) {
    Node *pt = param_type(ps->kids[i]);
    long long alen = array_type_len(g, pt);
    Node *et = seq_elem_type(pt);
    if (!alen || !et || et->kind != ND_TYPE_NAME) continue;
    char st[32], nb[160];
    snprintf(st, sizeof(st), "__pa%d", g->tmp++);
    emit_elem_ctype(g, et->tok);
    snprintf(nb, sizeof(nb), " %s[%lld] = {0};\n", st, alen);
    bemit(&g->out, nb);
    Token pn = ps->kids[i]->tok;
    snprintf(nb, sizeof(nb), "memcpy(%s, %.*s.ptr, sizeof %s[0] * (%.*s.len < %lld ? %.*s.len : %lld));\n",
             st, pn.len, pn.start, st, pn.len, pn.start, alen, pn.len, pn.start, alen);
    bemit(&g->out, nb);
    snprintf(nb, sizeof(nb), "%.*s = (OpoSlice){ (void*)%s, %lld };\n", pn.len, pn.start, st, alen);
    bemit(&g->out, nb);
  }
}

/* is `name` a top-level const? */
static int gconst_find(Gen *g, Token name) {
  for (int i = 0; i < g->ngconst; i++)
    if (tok_eq(g->gconst[i], name)) return 1;
  return 0;
}

/* Evaluate a shadowing local's initializer into a fresh temporary and return
 * an identifier naming it, typed like the initializer. See ND_VARDECL. */
static Node *shadow_temp(Gen *g, Node *init) {
  Ty t = infer(g, init);
  Token sn = expr_struct_name(g, init);
  if (!sn.len) sn = expr_enum_name(g, init);
  Token oe = opt_elem_of(g, init);
  Token se = slice_elem_of(g, init);
  if (t == TY_UNK && !sn.len && !oe.len && !se.len) {
    unsupported(g, init->tok, "an initializer of this kind that reads the outer name it shadows");
    return NULL;
  }
  char *nm = malloc(24); /* the token points at it for the rest of the compile */
  snprintf(nm, 24, "__sh%d", g->tmp++);
  Token tk = init->tok;
  tk.kind = TOK_IDENT;
  tk.start = nm;
  tk.len = (int)strlen(nm);
  Node *id = node_new(ND_IDENT, tk);
  bemit(&g->out, "__auto_type ");
  bemit(&g->out, nm);
  bemit(&g->out, " = ");
  gen_expr(g, init);
  bemit(&g->out, ";\n");
  if (g->nvars < 256) {
    Binding b = {0};
    b.name = tk;
    b.ty = t;
    b.sname = sn;
    b.opt_elem = oe;
    b.slice_elem = se;
    b.nty = num_ty(g, init);
    g->vars[g->nvars++] = b;
  }
  return id;
}

/* a `return`'s value. A `[N]T` result is copied to the heap: the view of a
 * local array pointed into the frame being popped. */
static void gen_ret_value(Gen *g, Node *e) {
  Node *rt = g->cur_ret_type;
  Node *et = rt && rt->kind == ND_TYPE_ARRAY ? seq_elem_type(rt) : NULL;
  if (et && et->kind == ND_TYPE_NAME && g->cur_sret) {
    /* copied into the caller's storage: nothing is allocated */
    char nb[48];
    bemit(&g->out, "opo_arr_into(__opo_sret, ");
    gen_arr_use(g, e);
    bemit(&g->out, ", sizeof(");
    emit_elem_ctype(g, et->tok);
    snprintf(nb, sizeof(nb), "), %lld)", g->cur_sret);
    bemit(&g->out, nb);
    return;
  }
  if (et && et->kind == ND_TYPE_NAME) {
    bemit(&g->out, "opo_arr_dup(");
    gen_arr_use(g, e);
    bemit(&g->out, ", sizeof(");
    emit_elem_ctype(g, et->tok);
    bemit(&g->out, "))");
    return;
  }
  gen_own_as(g, e, rt); /* a returned string/struct hands the caller a reference */
}

static void gen_stmt_node(Gen *g, Node *n) {
  switch (n->kind) {
    case ND_BLOCK: { /* a block is a scope: its bindings end with it */
      int save = g->nvars;
      bemit(&g->out, "{\n");
      for (int i = 0; i < n->nkids; i++) gen_stmt(g, n->kids[i]);
      emit_releases(g, save);
      bemit(&g->out, "}\n");
      g->nvars = save;
      return;
    }
    case ND_VARDECL: {
      Node *type = NULL, *init = NULL;
      for (int i = 0; i < n->nkids; i++) {
        NodeKind k = n->kids[i]->kind;
        if (k == ND_TYPE_NAME || k == ND_TYPE_PTR || k == ND_TYPE_OPTIONAL ||
            k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY || k == ND_TYPE_FUNC ||
            k == ND_TYPE_MANYPTR)
          type = n->kids[i];
        else init = n->kids[i];
      }
      /* `let y = y + 1` in an inner scope reads the OUTER y. In C the new y is
       * already in scope inside its own initializer, where it is still
       * uninitialized, so evaluate the initializer into a temporary first. */
      if (init && init->kind != ND_TRY && init->kind != ND_CATCH &&
          init->kind != ND_LAMBDA && (var_find(g, n->tok) || gconst_find(g, n->tok)) &&
          node_refs_ident(init, n->tok)) {
        int ki = -1;
        for (int j = 0; j < n->nkids; j++) if (n->kids[j] == init) ki = j;
        Node *tmpid = ki >= 0 ? shadow_temp(g, init) : NULL;
        if (!tmpid) return;
        n->kids[ki] = tmpid;
        gen_stmt(g, n);
        n->kids[ki] = init;
        return;
      }
      /* an owner this declaration hides keeps a pointer to it, so a return
       * from in here can still release it */
      {
        Binding *hb = arc_on(g) ? var_find(g, n->tok) : NULL;
        if (hb && hb->owns && (hb->owns != OWN_STRUCT || hb->sname.len)) {
          snprintf(hb->alias, sizeof(hb->alias), "__hid%d", g->tmp++);
          if (hb->owns == OWN_STR) bemit(&g->out, "const char **");
          else if (hb->owns == OWN_OPTSTR) bemit(&g->out, "Opt_string *");
          else { bemit_tok(&g->out, hb->sname); bemit(&g->out, " *"); }
          bemit(&g->out, hb->alias);
          bemit(&g->out, " = &");
          bemit_tok(&g->out, n->tok);
          bemit(&g->out, ";\n");
        }
      }
      /* error-handling initializers: `let x = try f()` / `let x = f() catch ...` */
      if (init && init->kind == ND_TRY) { gen_try(g, init, n); return; }
      if (init && init->kind == ND_CATCH) { gen_catch(g, init, n); return; }
      /* capability variables: Console / FileSystem (real or fake) */
      {
        Node *head = (init && init->kind == ND_STRUCTLIT) ? init->kids[0] : NULL;
        Token tn = (type && type->kind == ND_TYPE_NAME) ? type->tok
                 : head ? head->tok : (Token){0};
        const char *cty = NULL, *ctor = NULL, *mark = NULL;
        if (name_is(tn, "FakeConsole")) { cty = "OpoConsole"; ctor = "opo_console_fake()"; mark = "Console"; }
        else if (name_is(tn, "Console")) { cty = "OpoConsole"; ctor = "opo_console_real()"; mark = "Console"; }
        else if (name_is(tn, "FakeFileSystem")) { cty = "OpoFS"; ctor = "opo_fs_fake()"; mark = "FileSystem"; }
        else if (name_is(tn, "FileSystem")) { cty = "OpoFS"; ctor = "opo_fs_real()"; mark = "FileSystem"; }
        if (cty) {
          bemit(&g->out, cty);
          bemit(&g->out, " ");
          bemit_tok(&g->out, n->tok);
          bemit(&g->out, " = ");
          if (init && init->kind == ND_STRUCTLIT) bemit(&g->out, ctor);
          else if (init) gen_expr(g, init);
          else bemit(&g->out, ctor);
          bemit(&g->out, ";\n");
          var_set(g, n->tok, TY_UNK, mk_tok(mark), 0);
          return;
        }
      }
      /* the built-in allocator value (std.testing.allocator / std.mem …) */
      if (init && init->kind == ND_MEMBER && name_is(init->tok, "allocator")) {
        bemit(&g->out, "OpoAllocator ");
        bemit_tok(&g->out, n->tok);
        bemit(&g->out, " = 0;\n");
        var_set(g, n->tok, TY_UNK, (Token){0}, 0);
        return;
      }
      /* lambda-as-value: `let f = (params) => body`. A non-capturing lambda
       * becomes a plain function pointer; a capturing one becomes a pointer to
       * a heap environment holding the captured values (calls thread `__e`). */
      if (init && init->kind == ND_LAMBDA) {
        const char *ln = lambda_name(g, init);
        int li = -1;
        for (int k = 0; k < g->nlam; k++) if (g->lambdas[k] == init) { li = k; break; }
        int ncap = li >= 0 ? g->lamncap[li] : 0;
        Node *params = find_kid(init, ND_PARAMS);
        Node *bodyexpr = init->kids[init->nkids - 1];
        /* infer the lambda's return type with its params (and captures) in scope */
        int save = g->nvars;
        if (params)
          for (int p = 0; p < params->nkids; p++)
            var_set_n(g, params->kids[p]->tok, ty_from_typename(param_type(params->kids[p])), (Token){0}, 0,
                      param_type(params->kids[p]) && param_type(params->kids[p])->kind == ND_TYPE_NAME
                          ? param_type(params->kids[p])->tok : (Token){0});
        for (int c = 0; c < ncap; c++) var_set(g, g->lamcap[li][c], TY_INT, (Token){0}, 0);
        Ty rt = infer(g, bodyexpr);
        g->nvars = save;
        /* the result type sema gave it (a captured bool printed 1, and a u8
         * result added past 255 without a trap): a call through the local
         * has it, as one through a `func(…) -> R` binding does */
        Node *lret = find_kid(init, ND_RET);
        Node *lrt = lret && lret->nkids ? lret->kids[0] : NULL;
        Token lnty = lrt && lrt->kind == ND_TYPE_NAME ? lrt->tok : (Token){0};
        if (lrt && ty_from_typename(lrt) != TY_UNK) rt = ty_from_typename(lrt);

        /* what C cannot hoist: a body that reads `self` (it is not in
         * scope there), calls a local (a lambda or function value of the
         * enclosing body), or makes a struct (returned as a `long long`) —
         * each was invalid C */
        Ty lty = lrt ? ty_from_typename(lrt) : TY_INT;
        int lscalar = !lrt || (lrt->kind == ND_TYPE_NAME && !find_kid(lrt, ND_TYPE_ARGS) &&
                               (lty == TY_INT || lty == TY_FLOAT || lty == TY_BOOL ||
                                lty == TY_STR || enum_find(g, lrt->tok)));
        if (lam_reads_self(bodyexpr) || lam_calls_local(g, bodyexpr) ||
            expr_struct_name(g, bodyexpr).len) {
          g->nvars = save;
          unsupported(g, init->tok, "this lambda (it reads `self`, calls a local or makes a struct)");
          return;
        }
        /* guard: captured values are held as long long — scalars only */
        for (int c = 0; c < ncap; c++) {
          Binding *cb = var_find(g, g->lamcap[li][c]);
          if (cb && (cb->ty == TY_FLOAT || cb->ty == TY_STR || cb->sname.len ||
                     cb->opt_elem.len || cb->slice_elem.len || cb->clos || cb->tnode)) {
            unsupported(g, n->tok, "closures capture only integer/bool values");
            return;
          }
        }
        /* its result travels as a `long long` (or a double, a string): a
         * struct, slice, optional or pointer one did not compile */
        if (!lscalar) {
          unsupported(g, init->tok, "a lambda whose result is not a number, bool, string or enum");
          return;
        }
        if (ncap) {
          /* __Env<li> *f = ({ __Env<li> *__t = malloc(...); __t->cap = cap; …; __t; }); */
          char idx[16]; snprintf(idx, sizeof(idx), "%d", li);
          bemit(&g->out, "__Env"); bemit(&g->out, idx); bemit(&g->out, " *");
          bemit_tok(&g->out, n->tok);
          bemit(&g->out, " = ({ __Env"); bemit(&g->out, idx);
          bemit(&g->out, " *__t = malloc(sizeof *__t); ");
          for (int c = 0; c < ncap; c++) {
            bemit(&g->out, "__t->"); bemit_tok(&g->out, g->lamcap[li][c]);
            bemit(&g->out, " = "); bemit_tok(&g->out, g->lamcap[li][c]); bemit(&g->out, "; ");
          }
          bemit(&g->out, "__t; });\n");
          int ci = -1;
          if (g->nclos < 64) {
            ci = g->nclos;
            g->closloc[g->nclos] = n->tok;
            g->closlam[g->nclos] = li;
            /* the env pointer is the local itself */
            int len = n->tok.len < 39 ? n->tok.len : 39;
            memcpy(g->closenv[g->nclos], n->tok.start, (size_t)len);
            g->closenv[g->nclos][len] = '\0';
            g->nclos++;
          } else {
            unsupported(g, n->tok, "more than 64 capturing lambdas in one function");
          }
          var_set_n(g, n->tok, rt, (Token){0}, 0, lnty);
          if (g->nvars > 0 && tok_eq(g->vars[g->nvars - 1].name, n->tok))
            g->vars[g->nvars - 1].clos = ci + 1;
          return;
        }

        const char *rc = c_from_ty(rt); if (!rc) rc = "long long";
        bemit(&g->out, rc);
        bemit(&g->out, " (*");
        bemit_tok(&g->out, n->tok);
        bemit(&g->out, ")(");
        if (params && params->nkids)
          for (int p = 0; p < params->nkids; p++) {
            if (p) bemit(&g->out, ", ");
            emit_ctype(g, param_type(params->kids[p]));
          }
        else bemit(&g->out, "void");
        bemit(&g->out, ") = ");
        bemit(&g->out, ln ? ln : "0");
        bemit(&g->out, ";\n");
        var_set_n(g, n->tok, rt, (Token){0}, 0, lnty); /* the lambda's result type */
        return;
      }
      /* ARC box local: `let x = Box.new(v)` / a function returning Box (both
       * transfer ownership, no retain) or `let y = x` (retain a co-owner) */
      if (is_box_new(init) || call_returns_box(g, init) ||
          (init && init->kind == ND_IDENT && is_box_local(g, init->tok)) ||
          (type && type->kind == ND_TYPE_NAME && name_is(type->tok, "Box"))) {
        bemit(&g->out, "OpoBox* ");
        bemit_tok(&g->out, n->tok);
        bemit(&g->out, " = ");
        if (init && init->kind == ND_IDENT && is_box_local(g, init->tok)) {
          bemit(&g->out, "opo_retain("); gen_expr(g, init); bemit(&g->out, ")"); /* co-own */
        } else if (init) {
          gen_expr(g, init); /* Box.new(...) — fresh, rc=1 */
        } else {
          bemit(&g->out, "0");
        }
        bemit(&g->out, ";\n");
        var_set(g, n->tok, TY_UNK, (Token){0}, 0);
        box_add(g, n->tok);
        return;
      }
      /* arena value: `var arena = Arena.init(parent)` (or a typed `: Arena`) */
      if ((type && type->kind == ND_TYPE_NAME && name_is(type->tok, "Arena")) ||
          (init && init->kind == ND_CALL && init->kids[0]->kind == ND_MEMBER &&
           init->kids[0]->kids[0]->kind == ND_IDENT &&
           name_is(init->kids[0]->kids[0]->tok, "Arena") &&
           name_is(init->kids[0]->tok, "init"))) {
        bemit(&g->out, "OpoArena ");
        bemit_tok(&g->out, n->tok);
        if (init) { bemit(&g->out, " = "); gen_expr(g, init); }
        bemit(&g->out, ";\n");
        var_set(g, n->tok, TY_UNK, mk_tok("Arena"), 0);
        return;
      }
      /* an unannotated `let` of an optional value (`let v = f()` with `f`
       * declared `-> T?`, or a copy of another optional) is that optional */
      if (!type && init && opt_elem_of(g, init).len) {
        Token elem = opt_elem_of(g, init);
        bemit(&g->out, "Opt_");
        bemit_tok(&g->out, elem);
        bemit(&g->out, " ");
        bemit_tok(&g->out, n->tok);
        bemit(&g->out, " = ");
        gen_opt_rhs(g, elem, init); /* a `string?` local owns its string */
        bemit(&g->out, ";\n");
        var_set_opt(g, n->tok, ty_from_name(elem), elem);
        if (name_is(elem, "string")) own_last(g, n->tok, OWN_OPTSTR);
        return;
      }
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
        if (name_is(elem, "string")) own_last(g, n->tok, OWN_OPTSTR);
        return;
      }
      /* channel variable: let ch = Channel<T>(buffer: n) */
      if (init && init->kind == ND_CALL && init->kids[0]->kind == ND_GENERIC &&
          name_is(init->kids[0]->tok, "Channel")) {
        Node *cargs = find_kid(init->kids[0], ND_TYPE_ARGS);
        Token elem = (cargs && cargs->nkids > 0) ? cargs->kids[0]->tok : (Token){0};
        Node *cap = NULL;
        for (int j = 1; j < init->nkids; j++)
          if (init->kids[j]->kind == ND_ARG) { cap = arg_value(init->kids[j]); break; }
        bemit(&g->out, "OpoChan *");
        bemit_tok(&g->out, n->tok);
        bemit(&g->out, " = opo_chan_new(sizeof(");
        emit_elem_ctype(g, elem);
        bemit(&g->out, "), ");
        if (cap) gen_expr(g, cap); else bemit(&g->out, "1");
        bemit(&g->out, ");\n");
        var_set_chan(g, n->tok, elem);
        return;
      }
      /* collection variable: Map / List */
      {
        Token coll = (Token){0};
        Node *cargs = NULL; /* TYPE_ARGS node, for the element type */
        Node *ctype = NULL; /* the `List<...>` node itself, for a nested element */
        if (type && type->kind == ND_TYPE_NAME &&
            (name_is(type->tok, "Map") || name_is(type->tok, "List"))) {
          coll = type->tok;
          ctype = type;
          cargs = find_kid(type, ND_TYPE_ARGS);
        } else if (init && init->kind == ND_STRUCTLIT &&
                   init->kids[0]->kind == ND_GENERIC &&
                   (name_is(init->kids[0]->tok, "Map") ||
                    name_is(init->kids[0]->tok, "List"))) {
          coll = init->kids[0]->tok;
          ctype = init->kids[0];
          cargs = find_kid(init->kids[0], ND_TYPE_ARGS);
        } else if (init && init->kind == ND_CALL) {
          Token c = coll_name(g, init); /* a call returning Map/List */
          if (c.len) {
            coll = c;
            ctype = call_ret_type_node(g, init);
            cargs = ctype ? find_kid(ctype, ND_TYPE_ARGS) : NULL;
          }
        }
        if (coll.len) {
          int is_list = name_is(coll, "List");
          Token elem = (cargs && cargs->nkids > 0) ? cargs->kids[cargs->nkids - 1]->tok
                                                    : (Token){0};
          bemit(&g->out, is_list ? "OpoList " : "OpoMap ");
          bemit_tok(&g->out, n->tok);
          bemit(&g->out, " = ");
          if (init && init->kind == ND_STRUCTLIT) {
            /* a fresh literal: Map<..>{} / List<..>{} */
            if (is_list) {
              bemit(&g->out, "opo_list_new(sizeof(");
              if (cargs && cargs->nkids > 0) emit_elem_ctype(g, elem);
              else bemit(&g->out, "long long");
              bemit(&g->out, "))");
            } else {
              bemit(&g->out, "opo_map_new()");
            }
          } else if (init) {
            gen_expr(g, init); /* a call returning the collection */
          } else if (is_list) {
            bemit(&g->out, "opo_list_new(sizeof(long long))");
          } else {
            bemit(&g->out, "opo_map_new()");
          }
          bemit(&g->out, ";\n");
          /* record it: sname marks the collection kind, slice_elem its element,
           * and tnode the whole `List<...>` so a nested element resolves */
          if (g->nvars < 256)
            g->vars[g->nvars++] = (Binding){n->tok, TY_UNK, coll,       0,
                                            (Token){0}, elem, 0, (Token){0},
                                            ctype, 0, 0, 0, {0}};
          return;
        }
      }
      /* struct/tagged-union/enum variable (declared type, struct-literal, ctor,
       * or an enum-valued initializer such as an if-expression over variants) */
      Token sname = (Token){0};
      if (type && type->kind == ND_TYPE_NAME &&
          (struct_find(g, type->tok) || tagged_find(g, type->tok) ||
           enum_find(g, type->tok)))
        sname = type->tok;
      else if (init && init->kind == ND_STRUCTLIT)
        sname = init->kids[0]->tok;
      else if (tagged_ctor_enum(g, init).len)
        sname = tagged_ctor_enum(g, init);
      else if (init && expr_struct_name(g, init).len)
        sname = expr_struct_name(g, init);
      else if (init && expr_enum_name(g, init).len)
        sname = expr_enum_name(g, init);
      if (sname.len) {
        /* a struct local owns the strings inside it (§11a) */
        StructInfo *as = arc_struct(g, sname);
        bemit_tok(&g->out, sname);
        bemit(&g->out, " ");
        bemit_tok(&g->out, n->tok);
        if (init) {
          bemit(&g->out, " = ");
          if (as) gen_struct_own(g, init, as);
          else gen_expr(g, init);
        }
        else bemit(&g->out, enum_find(g, sname) ? " = 0" : " = {0}"); /* zero-init (§3) */
        bemit(&g->out, ";\n");
        var_set(g, n->tok, TY_UNK, sname, 0);
        if (as) own_last(g, n->tok, OWN_STRUCT);
        /* ARC: a struct local co-owns its strong Box fields — retain them now,
         * and register the holder so they're released at scope exit. */
        StructInfo *si = g->profile_app ? struct_find(g, sname) : NULL;
        int has_box = 0;
        if (si)
          for (int f = 0; f < si->nfields; f++)
            if (si->fields[f].is_box) {
              /* strong fields co-own the value; weak fields keep only the box
               * struct alive (weak count) so they can observe deallocation. */
              bemit(&g->out, si->fields[f].is_weak ? "opo_weak_retain(" : "opo_retain(");
              bemit_tok(&g->out, n->tok);
              bemit(&g->out, ".");
              bemit_tok(&g->out, si->fields[f].name);
              bemit(&g->out, ");\n");
              has_box = 1;
            }
        if (has_box && g->nboxholder < 64) g->boxholders[g->nboxholder++] = n->tok;
        return;
      }
      /* slice/array variable: `let xs = [..]` or `var xs: []T = ..` */
      if ((type && (type->kind == ND_TYPE_SLICE || type->kind == ND_TYPE_ARRAY)) ||
          (init && init->kind == ND_ARRAYLIT) ||
          (init && slice_elem_of(g, init).len)) {
        Node *et = seq_elem_type(type); /* `[N]T` holds its length first */
        Token elem = (et && et->kind == ND_TYPE_NAME)
                         ? et->tok
                         : (init ? slice_elem_of(g, init) : (Token){0});
        /* `var buf: [8]u8` is N elements of storage, zeroed (§17) — not an
         * empty {0} slice whose first index dereferences NULL. The storage is
         * declared alongside the view, and a literal that sets fewer than N
         * elements leaves the rest zero, so `buf.len` is always N. */
        long long alen = array_type_len(g, type);
        if (alen && elem.len && (!init || init->kind == ND_ARRAYLIT)) {
          char st[32], nb[40];
          snprintf(st, sizeof(st), "__ab%d", g->tmp++);
          emit_elem_ctype(g, elem);
          bemit(&g->out, " ");
          bemit(&g->out, st);
          snprintf(nb, sizeof(nb), "[%lld] = ", alen);
          bemit(&g->out, nb);
          if (init && init->nkids > 0) {
            if (init->nkids > alen) {
              unsupported(g, n->tok, "more values than this array holds");
              return;
            }
            bemit(&g->out, "{ ");
            for (int k = 0; k < init->nkids; k++) {
              if (k) bemit(&g->out, ", ");
              gen_expr(g, init->kids[k]);
            }
            bemit(&g->out, " }");
          } else {
            bemit(&g->out, "{0}");
          }
          bemit(&g->out, ";\n");
          bemit(&g->out, "OpoSlice ");
          bemit_tok(&g->out, n->tok);
          bemit(&g->out, " = { (void*)");
          bemit(&g->out, st);
          snprintf(nb, sizeof(nb), ", %lld };\n", alen);
          bemit(&g->out, nb);
          var_set_slice_t(g, n->tok, elem, type);
          var_mark_array(g, n->tok, alen);
          return;
        }
        /* an array initialized from another array value — or a `[N]T` from
         * any sequence — gets storage of its own and a copy of the elements
         * (§5). Taking the source's view made `var ys = xs; ys[0] = 9` change
         * xs too. */
        long long clen = alen ? alen
                       : (init && init->kind != ND_ARRAYLIT) ? array_value_len(g, init) : 0;
        if (init && init->kind != ND_ARRAYLIT && clen && elem.len) {
          char st[32], sv[32], nb[96];
          snprintf(st, sizeof(st), "__ab%d", g->tmp++);
          snprintf(sv, sizeof(sv), "__as%d", g->tmp++);
          bemit(&g->out, "OpoSlice ");
          bemit(&g->out, sv);
          bemit(&g->out, " = ");
          gen_arr_use(g, init);
          bemit(&g->out, ";\n");
          emit_elem_ctype(g, elem);
          snprintf(nb, sizeof(nb), " %s[%lld] = {0};\n", st, clen);
          bemit(&g->out, nb);
          snprintf(nb, sizeof(nb), "memcpy(%s, %s.ptr, sizeof %s[0] * (%s.len < %lld ? %s.len : %lld));\n",
                   st, sv, st, sv, clen, sv, clen);
          bemit(&g->out, nb);
          bemit(&g->out, "OpoSlice ");
          bemit_tok(&g->out, n->tok);
          snprintf(nb, sizeof(nb), " = { (void*)%s, %lld };\n", st, clen);
          bemit(&g->out, nb);
          var_set_slice_t(g, n->tok, elem, type);
          var_mark_array(g, n->tok, clen);
          return;
        }
        bemit(&g->out, "OpoSlice ");
        bemit_tok(&g->out, n->tok);
        if (init && init->kind == ND_ARRAYLIT && type && elem.len) g->lit_elem = elem;
        if (init) { bemit(&g->out, " = "); gen_expr(g, init); }
        else bemit(&g->out, " = {0}"); /* zero-init (§3): an empty slice */
        g->lit_elem = (Token){0};
        bemit(&g->out, ";\n");
        var_set_slice_t(g, n->tok, elem, type);
        /* `let xs = [1, 2, 3]` holds an array value, `[3]T` */
        if (!type && init && init->kind == ND_ARRAYLIT) var_mark_array(g, n->tok, init->nkids);
        return;
      }
      /* a `comp { … }` with no value: it overflowed, divided by zero, or ran
       * something the interpreter does not (its compound assignments used to
       * wrap silently instead) */
      if (init && init->kind == ND_BLOCK && (init->flags & F_COMP) && !cteval(g->root, init).ok) {
        unsupported(g, init->tok, "a `comp` block with no value at compile time (an "
                                  "overflow, a zero divisor, or code the interpreter does not run)");
        return;
      }
      /* a comp-folded initializer (`let x = comp {…}` / `comp expr`) → int local */
      if (!type && init && (init->flags & F_COMP) && cteval(g->root, init).ok) {
        bemit(&g->out, "long long ");
        bemit_tok(&g->out, n->tok);
        bemit(&g->out, " = ");
        gen_expr(g, init);
        bemit(&g->out, ";\n");
        var_set(g, n->tok, TY_INT, (Token){0}, 0);
        return;
      }
      Ty ty = type ? ty_from_typename(type) : (init ? infer(g, init) : TY_UNK);
      const char *ct = (type && type->kind == ND_TYPE_NAME) ? c_prim(type->tok) : NULL;
      /* an untyped `let` takes the sized type of its initializer (`let d = a - 1`
       * with `a: u64` is a u64, not a long long) */
      Token nty = (type && type->kind == ND_TYPE_NAME) ? type->tok
                : (!type && init && ty == TY_INT) ? num_ty(g, init)
                : (Token){0};
      if (!ct && nty.len && num_info(nty)) ct = num_info(nty)->c;
      if (!ct) ct = c_from_ty(ty);
      /* local bound to a call returning an enum/tagged type → emit that C type
       * (structs are handled by the sname path above; this covers `let k =
       * self.curKind()` where the method returns an enum). */
      if (!ct && !type && init) {
        Node *rt = call_ret_type_node(g, init);
        if (rt && rt->kind == ND_TYPE_NAME &&
            (enum_find(g, rt->tok) || tagged_find(g, rt->tok))) {
          emit_elem_ctype(g, rt->tok);
          bemit(&g->out, " ");
          bemit_tok(&g->out, n->tok);
          bemit(&g->out, " = ");
          gen_expr(g, init);
          bemit(&g->out, ";\n");
          var_set(g, n->tok, TY_INT, rt->tok, 0);
          return;
        }
      }
      /* `let p = ptrFromInt(n)` with no annotation is still a pointer */
      if (!type && init && init->kind == ND_CALL &&
          init->kids[0]->kind == ND_IDENT && name_is(init->kids[0]->tok, "ptrFromInt")) {
        bemit(&g->out, "void *");
        bemit_tok(&g->out, n->tok);
        bemit(&g->out, " = ");
        gen_expr(g, init);
        bemit(&g->out, ";\n");
        var_set(g, n->tok, TY_INT, (Token){0}, 0);
        return;
      }
      /* a function-typed local (`let h: func(i64) -> i64 = dbl`): a C
       * function pointer, and a call through it has the declared result */
      if (type && type->kind == ND_TYPE_FUNC && init) {
        emit_ctype(g, type);
        bemit(&g->out, " ");
        bemit_tok(&g->out, n->tok);
        bemit(&g->out, " = ");
        gen_expr(g, init);
        bemit(&g->out, ";\n");
        Node *r = find_kid(type, ND_RET);
        Node *rt = r && r->nkids ? r->kids[0] : NULL;
        var_set_n(g, n->tok, ty_from_typename(rt), (Token){0}, 0,
                  rt && rt->kind == ND_TYPE_NAME ? rt->tok : (Token){0});
        return;
      }
      /* pointer-typed local: *T, *const T, *volatile T, [*]T */
      if (type && (type->kind == ND_TYPE_PTR || type->kind == ND_TYPE_MANYPTR)) {
        emit_ctype(g, type);
        bemit(&g->out, " ");
        bemit_tok(&g->out, n->tok);
        if (init) { bemit(&g->out, " = "); gen_expr(g, init); }
        else bemit(&g->out, " = 0"); /* zero-init (§3) */
        bemit(&g->out, ";\n");
        /* a `*Point` reads its fields through the pointer (`q.x` is `(*q).x`,
         * as for a pointer parameter), and `*q` knows what it points at */
        Node *pte = type->nkids ? type->kids[0] : NULL;
        int sp = type->kind == ND_TYPE_PTR && pte && pte->kind == ND_TYPE_NAME &&
                 (struct_find(g, pte->tok) || tagged_find(g, pte->tok));
        var_set(g, n->tok, TY_INT, sp ? pte->tok : (Token){0}, sp);
        if (g->nvars > 0 && tok_eq(g->vars[g->nvars - 1].name, n->tok))
          g->vars[g->nvars - 1].tnode = type;
        return;
      }
      if (!ct) { unsupported(g, n->tok, "this variable type"); return; }
      bemit(&g->out, ct);
      bemit(&g->out, " ");
      bemit_tok(&g->out, n->tok);
      /* a string local owns its string (§11a): a reference of its own */
      int sown = arc_on(g) && ty == TY_STR && !strcmp(ct, "const char*");
      if (init && sown) { bemit(&g->out, " = "); gen_str_own(g, init); }
      else if (init) { bemit(&g->out, " = "); gen_expr(g, init); }
      else if (sown) { bemit(&g->out, " = "); gen_str_lit(g, "", 0); } /* zero-init (§3) */
      else bemit(&g->out, " = 0"); /* zero-init (§3) */
      bemit(&g->out, ";\n");
      var_set_n(g, n->tok, ty, (Token){0}, 0, nty);
      if (sown) own_last(g, n->tok, OWN_STR);
      return;
    }
    case ND_ASSIGN: {
      if (f32_meet_op(n->tok.kind)) f32_literal_meets(g, n->kids[1], n->kids[0]);
      /* discard: `_ = expr` evaluates the rhs for effect and drops the value */
      if (n->tok.kind == TOK_EQ && n->kids[0]->kind == ND_IDENT &&
          name_is(n->kids[0]->tok, "_")) {
        /* `_ = f() catch {}` is the statement `f() catch {}`: a handler with
         * no value is fine when nothing reads one (it was E9001) */
        if (n->kids[1]->kind == ND_CATCH) { gen_catch(g, n->kids[1], NULL); return; }
        if (n->kids[1]->kind == ND_TRY) { gen_try(g, n->kids[1], NULL); return; }
        bemit(&g->out, "(void)(");
        gen_borrow(g, n->kids[1]);
        bemit(&g->out, ");\n");
        return;
      }
      /* a capturing lambda's local is its environment: a function stored
       * there was called with the environment's captures (or crashed) */
      if (n->kids[0]->kind == ND_IDENT && var_find(g, n->kids[0]->tok) &&
          var_find(g, n->kids[0]->tok)->clos > 0) {
        unsupported(g, n->kids[0]->tok, "assigning to a capturing lambda");
        return;
      }
      /* plain assignment to an optional var wraps the rhs into Opt_<elem> */
      if (n->tok.kind == TOK_EQ && n->kids[0]->kind == ND_IDENT) {
        Binding *b = var_find(g, n->kids[0]->tok);
        if (b && b->owns == OWN_OPTSTR) {
          /* the new value first (it may be the old one), then the old goes */
          bemit(&g->out, "{ Opt_string __on = ");
          gen_opt_rhs(g, b->opt_elem, n->kids[1]);
          bemit(&g->out, "; if (");
          gen_raw(g, n->kids[0]);
          bemit(&g->out, ".has) opo_str_release(");
          gen_raw(g, n->kids[0]);
          bemit(&g->out, ".val); ");
          gen_raw(g, n->kids[0]);
          bemit(&g->out, " = __on; }\n");
          return;
        }
        if (b && b->opt_elem.len) {
          gen_raw(g, n->kids[0]);
          bemit(&g->out, " = ");
          gen_opt_rhs(g, b->opt_elem, n->kids[1]);
          bemit(&g->out, ";\n");
          return;
        }
      }
      /* assigning to an optional field wraps the rhs into Opt_<elem> too (it
       * stored a bare value into the Opt struct: invalid C) */
      if (n->tok.kind == TOK_EQ && n->kids[0]->kind == ND_MEMBER) {
        FieldInfo *of = member_field(g, n->kids[0]);
        Node *ot = of ? of->type : NULL;
        if (ot && ot->kind == ND_TYPE_OPTIONAL && ot->nkids > 0 &&
            ot->kids[0]->kind == ND_TYPE_NAME) {
          if (arc_on(g) && type_is_optstr(ot) && place_owned(g, n->kids[0])) {
            bemit(&g->out, "{ Opt_string __on = ");
            gen_opt_rhs(g, ot->kids[0]->tok, n->kids[1]);
            bemit(&g->out, "; Opt_string *__ap = &(");
            gen_raw(g, n->kids[0]);
            bemit(&g->out, "); if (__ap->has) opo_str_release(__ap->val); *__ap = __on; }\n");
            return;
          }
          gen_raw(g, n->kids[0]);
          bemit(&g->out, " = ");
          gen_opt_rhs(g, ot->kids[0]->tok, n->kids[1]);
          bemit(&g->out, ";\n");
          return;
        }
      }
      /* assigning to an array copies the elements into its own storage (§5);
       * assigning the view would alias the two, and to an array field it
       * assigned a temporary and changed nothing */
      if (n->tok.kind == TOK_EQ && array_value_len(g, n->kids[0])) {
        Token elem = slice_elem_of(g, n->kids[0]);
        if (!elem.len) { unsupported(g, n->tok, "assigning to an array of this element type"); return; }
        char d[32], sv[32];
        snprintf(d, sizeof(d), "__ad%d", g->tmp++);
        snprintf(sv, sizeof(sv), "__as%d", g->tmp++);
        bemit(&g->out, "{ OpoSlice "); bemit(&g->out, d); bemit(&g->out, " = ");
        gen_expr(g, n->kids[0]);
        bemit(&g->out, "; OpoSlice "); bemit(&g->out, sv); bemit(&g->out, " = ");
        gen_arr_use(g, n->kids[1]);
        bemit(&g->out, ";\nmemmove("); bemit(&g->out, d); bemit(&g->out, ".ptr, ");
        bemit(&g->out, sv); bemit(&g->out, ".ptr, sizeof(");
        emit_elem_ctype(g, elem);
        bemit(&g->out, ") * ("); bemit(&g->out, sv); bemit(&g->out, ".len < ");
        bemit(&g->out, d); bemit(&g->out, ".len ? "); bemit(&g->out, sv);
        bemit(&g->out, ".len : "); bemit(&g->out, d); bemit(&g->out, ".len)); }\n");
        return;
      }
      /* compound assignment to a sized integer: `x op= y` stores the
       * width-correct `x op y` (the target is evaluated once, by address) */
      {
        TokenKind bop = compound_base(n->tok.kind);
        const NumInfo *k = bop ? binop_num(g, bop, n->kids[0], n->kids[1]) : NULL;
        if (bop && sized_binop_ok(k, bop)) {
          if (n->kids[0]->kind == ND_IDENT) {
            gen_raw(g, n->kids[0]);
            bemit(&g->out, " = ");
            emit_sized_binop(g, bop, k, n->kids[0], NULL, n->kids[1], n->tok);
            bemit(&g->out, ";\n");
            return;
          }
          char p[32], dp[40];
          snprintf(p, sizeof(p), "__cp%d", g->tmp++);
          snprintf(dp, sizeof(dp), "(*%s)", p);
          bemit(&g->out, "{ __typeof__(");
          gen_raw(g, n->kids[0]);
          bemit(&g->out, ") *"); bemit(&g->out, p); bemit(&g->out, " = &(");
          gen_raw(g, n->kids[0]);
          bemit(&g->out, "); "); bemit(&g->out, dp); bemit(&g->out, " = ");
          emit_sized_binop(g, bop, k, NULL, dp, n->kids[1], n->tok);
          bemit(&g->out, "; }\n");
          return;
        }
      }
      /* ARC (§11a): the place takes a reference of its own to the new value
       * and, when it owns what it held, releases the old one after */
      if (arc_on(g) && n->tok.kind == TOK_EQ) {
        Node *lhs = n->kids[0], *rhs = n->kids[1];
        StructInfo *as = NULL;
        int is_s = str_value(g, lhs);
        if (!is_s) as = arc_struct(g, expr_struct_name(g, lhs));
        if (is_s || as) {
          int owned = place_owned(g, lhs);
          if (!owned) { /* the old value is left alone (a leak, not a dangle) */
            gen_raw(g, lhs);
            bemit(&g->out, " = ");
            if (is_s) gen_str_own(g, rhs); else gen_struct_own(g, rhs, as);
            bemit(&g->out, ";\n");
            return;
          }
          bemit(&g->out, "{ ");
          if (is_s) bemit(&g->out, "const char *");
          else { bemit_tok(&g->out, as->name); bemit(&g->out, " "); }
          bemit(&g->out, "*__ap = &(");
          gen_raw(g, lhs);
          bemit(&g->out, "); ");
          if (is_s) {
            bemit(&g->out, "const char *__an = ");
            gen_str_own(g, rhs);
            bemit(&g->out, "; const char *__ao = *__ap; *__ap = __an; opo_str_release(__ao); }\n");
          } else {
            bemit_tok(&g->out, as->name);
            bemit(&g->out, " __an = ");
            gen_struct_own(g, rhs, as);
            bemit(&g->out, "; opo_rel_");
            bemit_tok(&g->out, as->name);
            bemit(&g->out, "(__ap); *__ap = __an; }\n");
          }
          return;
        }
      }
      gen_raw(g, n->kids[0]);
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
        g->defer_nvars[g->ndefer] = g->nvars;
        g->defers[g->ndefer++] = n;
      } else {
        unsupported(g, n->tok, "more than 64 defers in one function");
      }
      return;
    case ND_THROW:
      emit_defers(g, 1); /* error exit: run defers + errdefers */
      emit_releases(g, 0);
      emit_tmps_release(g);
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
      /* success exit. with defers OR ARC box locals, capture the value first so
       * cleanup runs after the return value is computed (no use-after-free). */
      /* the value is computed before anything it may read is released */
      int arc_rel = arc_on(g); /* (its temporaries are only known once it is emitted) */
      if ((g->ndefer > 0 || (g->profile_app && g->nbox > 0) || arc_rel) &&
          g->cur_throw_kind != 1 &&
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
          if (n->nkids > 0) gen_ret_value(g, n->kids[0]); else bemit(&g->out, "0");
          bemit(&g->out, " }");
        } else if (g->ret_opt.len) {
          gen_opt_rhs(g, g->ret_opt, n->nkids > 0 ? n->kids[0] : NULL);
        } else {
          bemit(&g->out, "(");
          if (n->nkids > 0) gen_ret_value(g, n->kids[0]); else bemit(&g->out, "0");
          bemit(&g->out, ")");
        }
        bemit(&g->out, ";\n");
        emit_defers(g, 0);
        emit_box_releases(g, n->nkids > 0 ? n->kids[0] : NULL);
        emit_coll_frees(g);
        emit_releases(g, 0);
        emit_tmps_release(g);
        bemit(&g->out, "return ");
        bemit(&g->out, r);
        bemit(&g->out, ";\n");
        return;
      }
      emit_defers(g, 0); /* no return value depends on the defers */
      emit_box_releases(g, n->nkids > 0 ? n->kids[0] : NULL);
      emit_coll_frees(g);
      emit_releases(g, 0);
      emit_tmps_release(g);
      if (g->cur_throw_kind == 1) { bemit(&g->out, "return 0;\n"); return; }
      if (g->cur_throw_kind == 2) {
        bemit(&g->out, "return (Res_");
        bemit_tok(&g->out, g->cur_res_name);
        bemit(&g->out, "){ .err = 0, .value = ");
        if (n->nkids > 0) gen_ret_value(g, n->kids[0]); else bemit(&g->out, "0");
        bemit(&g->out, " };\n");
        return;
      }
      bemit(&g->out, "return");
      if (n->nkids > 0) {
        bemit(&g->out, " ");
        if (g->ret_opt.len) gen_opt_rhs(g, g->ret_opt, n->kids[0]);
        else gen_ret_value(g, n->kids[0]);
      } else if (g->in_main) {
        bemit(&g->out, " 0");
      }
      bemit(&g->out, ";\n");
      return;
    }
    case ND_EXPRSTMT:
      if (n->kids[0]->kind == ND_TRY) { gen_try(g, n->kids[0], NULL); return; }
      if (n->kids[0]->kind == ND_CATCH) { gen_catch(g, n->kids[0], NULL); return; }
      gen_borrow(g, n->kids[0]); /* a value nobody keeps */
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
      /* if let name = <optional expr> { body } else { ... } */
      Node *subj = n->kids[0], *body = n->kids[1];
      Token elem = opt_elem_of(g, subj);
      if (!elem.len) { unsupported(g, n->tok, "if-let over a non-optional"); return; }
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
      int elem_struct = struct_find(g, elem) || tagged_find(g, elem);
      const char *ct = c_from_ty(ty_from_name(elem));
      const char *cp = c_prim(elem);
      if (elem_struct) bemit_tok(&g->out, elem);
      else bemit(&g->out, cp ? cp : (ct ? ct : "long long"));
      bemit(&g->out, " ");
      bemit_tok(&g->out, n->tok); /* bound name */
      bemit(&g->out, " = ");
      /* a string payload gets a reference of its own: the optional it came
       * from may be overwritten while the body runs */
      int own_s = arc_on(g) && name_is(elem, "string");
      if (own_s) bemit(&g->out, "opo_str_retain(");
      bemit(&g->out, tmp);
      bemit(&g->out, own_s ? ".val);\n" : ".val;\n");
      int save = g->nvars; /* the bound name is in scope in `then` only */
      var_set_n(g, n->tok, ty_from_name(elem), elem_struct ? elem : (Token){0}, 0, elem);
      if (own_s) own_last(g, n->tok, OWN_STR);
      for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
      emit_releases(g, save);
      g->nvars = save;
      bemit(&g->out, "}\n");
      if (n->nkids > 2) { bemit(&g->out, "else "); gen_stmt(g, n->kids[2]); }
      bemit(&g->out, "}\n");
      return;
    }
    case ND_WHILE: {
      int fi = gen_loop_push(g, n);
      bemit(&g->out, "while (");
      gen_expr(g, n->kids[0]);
      bemit(&g->out, ") ");
      gen_loop_body(g, n->kids[1], fi);
      gen_loop_pop(g, fi);
      return;
    }
    case ND_LOOP: {
      /* a `loop` in value position is an expression; see gen_expr */
      int fi = gen_loop_push(g, n);
      bemit(&g->out, "for (;;) ");
      gen_loop_body(g, n->kids[0], fi);
      gen_loop_pop(g, fi);
      return;
    }
    case ND_FOR: {
      int fi = gen_loop_push(g, n);
      {
        int save = g->nvars; /* the loop variable ends with the loop */
        gen_for(g, n, fi);
        g->nvars = save;
      }
      gen_loop_pop(g, fi);
      return;
    }
    case ND_GO: { /* spawn a detached thread running the call */
      Node *call = n->kids[0];
      Token fname = call->kids[0]->tok;
      bemit(&g->out, "{ __goargs_");
      bemit_tok(&g->out, fname);
      bemit(&g->out, " *__a = malloc(sizeof(*__a)); ");
      int ai = 0;
      for (int i = 1; i < call->nkids; i++) {
        if (call->kids[i]->kind != ND_ARG) continue;
        char f[16]; snprintf(f, sizeof(f), "__a->f%d = (", ai++);
        bemit(&g->out, f);
        gen_expr(g, arg_value(call->kids[i]));
        bemit(&g->out, "); ");
      }
      bemit(&g->out, "pthread_t __gt; pthread_create(&__gt, 0, __gothunk_");
      bemit_tok(&g->out, fname);
      bemit(&g->out, ", __a); pthread_detach(__gt); }\n");
      return;
    }
    case ND_SELECT: gen_select(g, n); return;
    case ND_BREAK: gen_break(g, n); return;
    case ND_CONTINUE: gen_continue(g, n); return;
    case ND_SWITCH:
      gen_switch_stmt(g, n);
      return;
    default:
      unsupported(g, n->tok, "this statement");
      return;
  }
}

/* A loop variable bound to an element: it takes a reference of its own to a
 * string (or the strings in a struct), so the body may overwrite the element
 * it came from; the reference goes when the iteration ends. Opens the
 * wrapping call; for_elem_close ends it and marks the binding. */
static int for_elem_open(Gen *g, Token elem) {
  if (arc_on(g) && name_is(elem, "string")) { bemit(&g->out, "opo_str_retain("); return OWN_STR; }
  StructInfo *as = arc_struct(g, elem);
  if (as) {
    bemit(&g->out, "opo_retv_"); bemit_tok(&g->out, as->name); bemit(&g->out, "(");
    return OWN_STRUCT;
  }
  return OWN_NONE;
}
/* `for` in all its shapes. `fi` is the loop frame gen_stmt opened for it. */
static void gen_for(Gen *g, Node *n, int fi) {
    Node *pat = n->kids[0], *iter = n->kids[1], *body = n->kids[2];
    /* destructuring: `for (i, x) in coll.enumerate()` — index + element */
    if (pat->kind == ND_FORPAT) {
      int ok = pat->nkids == 2 && iter->kind == ND_CALL &&
               iter->kids[0]->kind == ND_MEMBER &&
               name_is(iter->kids[0]->tok, "enumerate");
      Node *recv = ok ? iter->kids[0]->kids[0] : NULL;
      Token elem = recv ? slice_elem_of(g, recv) : (Token){0};
      if (!ok || !elem.len) { unsupported(g, n->tok, "destructuring for-loops"); return; }
      Node *iname = pat->kids[0], *ename = pat->kids[1];
      char sv[32], iv[32];
      snprintf(sv, sizeof(sv), "__sl%d", g->tmp++);
      snprintf(iv, sizeof(iv), "__ix%d", g->tmp++);
      bemit(&g->out, "{\nOpoSlice ");
      bemit(&g->out, sv);
      bemit(&g->out, " = ");
      gen_arr_use(g, recv);
      bemit(&g->out, ";\nfor (size_t ");
      bemit(&g->out, iv);
      bemit(&g->out, " = 0; ");
      bemit(&g->out, iv);
      bemit(&g->out, " < ");
      bemit(&g->out, sv);
      bemit(&g->out, ".len; ");
      bemit(&g->out, iv);
      bemit(&g->out, "++) {\n");
      /* bind index (skip if named `_`) */
      if (!name_is(iname->tok, "_")) {
        bemit(&g->out, "size_t ");
        bemit_tok(&g->out, iname->tok);
        bemit(&g->out, " = ");
        bemit(&g->out, iv);
        bemit(&g->out, ";\n");
        var_set(g, iname->tok, TY_INT, (Token){0}, 0);
      }
      emit_elem_ctype(g, elem);
      bemit(&g->out, " ");
      bemit_tok(&g->out, ename->tok);
      bemit(&g->out, " = ");
      int eo = for_elem_open(g, elem);
      bemit(&g->out, "OPO_AT(");
      emit_elem_ctype(g, elem);
      bemit(&g->out, ", ");
      bemit(&g->out, sv);
      bemit(&g->out, ", ");
      bemit(&g->out, iv);
      bemit(&g->out, ", "); emit_trap_loc(g, n->tok);
      bemit(&g->out, eo ? "));\n" : ");\n");
      Token esn = (struct_find(g, elem) || tagged_find(g, elem)) ? elem : (Token){0};
      var_set_n(g, ename->tok, ty_from_name(elem), esn, 0, elem);
      if (eo) own_last(g, ename->tok, eo);
      gen_loop_body(g, body, fi);
      bemit(&g->out, "}\n}\n");
      return;
    }
    if (pat->kind != ND_IDENT) { unsupported(g, n->tok, "destructuring for-loops"); return; }
    /* for x in <Channel> — receive until the channel is closed and drained */
    if (iter->kind != ND_RANGE && is_chan(g, iter)) {
      Token elem = chan_elem_of(g, iter);
      bemit(&g->out, "{\n");
      emit_elem_ctype(g, elem);
      bemit(&g->out, " ");
      bemit_tok(&g->out, pat->tok);
      bemit(&g->out, ";\nwhile (opo_chan_recv(");
      gen_expr(g, iter);
      bemit(&g->out, ", &");
      bemit_tok(&g->out, pat->tok);
      bemit(&g->out, ")) ");
      Token esn = (struct_find(g, elem) || tagged_find(g, elem)) ? elem : (Token){0};
      var_set_n(g, pat->tok, ty_from_name(elem), esn, 0, elem);
      /* a received string is the sender's reference, handed over */
      if (arc_on(g) && name_is(elem, "string")) own_last(g, pat->tok, OWN_STR);
      gen_loop_body(g, body, fi);
      bemit(&g->out, "}\n");
      return;
    }
    /* for c in <string> — the string's bytes, each a u8 (§5: a string is a
     * UTF-8 byte view; code point / grapheme iteration is an open question) */
    if (iter->kind != ND_RANGE && is_string(g, iter)) {
      char sv[32], nv[32], iv[32];
      snprintf(sv, sizeof(sv), "__ss%d", g->tmp++);
      snprintf(nv, sizeof(nv), "__sn%d", g->tmp++);
      snprintf(iv, sizeof(iv), "__si%d", g->tmp++);
      bemit(&g->out, "{\nconst char *");
      bemit(&g->out, sv);
      bemit(&g->out, " = ");
      gen_borrow(g, iter); /* read while the loop runs: the statement's temporary */
      bemit(&g->out, ";\nsize_t ");
      bemit(&g->out, nv); bemit(&g->out, " = (size_t)opo_str_blen("); bemit(&g->out, sv);
      bemit(&g->out, ");\nfor (size_t ");
      bemit(&g->out, iv); bemit(&g->out, " = 0; ");
      bemit(&g->out, iv); bemit(&g->out, " < "); bemit(&g->out, nv); bemit(&g->out, "; ");
      bemit(&g->out, iv); bemit(&g->out, "++) {\nuint8_t ");
      bemit_tok(&g->out, pat->tok);
      bemit(&g->out, " = (uint8_t)"); bemit(&g->out, sv);
      bemit(&g->out, "["); bemit(&g->out, iv); bemit(&g->out, "];\n");
      var_set(g, pat->tok, TY_INT, (Token){0}, 0);
      gen_loop_body(g, body, fi);
      bemit(&g->out, "}\n}\n");
      return;
    }
    /* for x in <List> — iterate a growable list */
    if (iter->kind != ND_RANGE && name_is(coll_name(g, iter), "List")) {
      Token elem = coll_elem_of(g, iter);
      char lv[32], iv[32];
      snprintf(lv, sizeof(lv), "__ls%d", g->tmp++);
      snprintf(iv, sizeof(iv), "__li%d", g->tmp++);
      bemit(&g->out, "{\nOpoList ");
      bemit(&g->out, lv);
      bemit(&g->out, " = ");
      gen_expr(g, iter);
      bemit(&g->out, ";\nfor (size_t ");
      bemit(&g->out, iv);
      bemit(&g->out, " = 0; ");
      bemit(&g->out, iv); bemit(&g->out, " < "); bemit(&g->out, lv); bemit(&g->out, ".len; ");
      bemit(&g->out, iv); bemit(&g->out, "++) {\n");
      emit_elem_ctype(g, elem);
      bemit(&g->out, " ");
      bemit_tok(&g->out, pat->tok);
      bemit(&g->out, " = ");
      int eo = for_elem_open(g, elem);
      bemit(&g->out, "OPO_LIST_AT(");
      emit_elem_ctype(g, elem);
      bemit(&g->out, ", "); bemit(&g->out, lv); bemit(&g->out, ", "); bemit(&g->out, iv);
      bemit(&g->out, ", "); emit_trap_loc(g, n->tok);
      bemit(&g->out, eo ? "));\n" : ");\n");
      bind_elem(g, pat->tok, elem, elem_type_node(g, iter));
      if (eo) own_last(g, pat->tok, eo);
      gen_loop_body(g, body, fi);
      bemit(&g->out, "}\n}\n");
      return;
    }
    /* for x in <slice> — index into a runtime slice */
    if (iter->kind != ND_RANGE) {
      Token elem = slice_elem_of(g, iter);
      if (!elem.len) { unsupported(g, n->tok, "for-loops over non-ranges"); return; }
      char sv[32], iv[32];
      snprintf(sv, sizeof(sv), "__sl%d", g->tmp++);
      snprintf(iv, sizeof(iv), "__i%d", g->tmp++);
      bemit(&g->out, "{\nOpoSlice ");
      bemit(&g->out, sv);
      bemit(&g->out, " = ");
      gen_arr_use(g, iter);
      bemit(&g->out, ";\nfor (size_t ");
      bemit(&g->out, iv);
      bemit(&g->out, " = 0; ");
      bemit(&g->out, iv);
      bemit(&g->out, " < ");
      bemit(&g->out, sv);
      bemit(&g->out, ".len; ");
      bemit(&g->out, iv);
      bemit(&g->out, "++) {\n");
      emit_elem_ctype(g, elem);
      bemit(&g->out, " ");
      bemit_tok(&g->out, pat->tok);
      bemit(&g->out, " = ");
      int eo = for_elem_open(g, elem);
      bemit(&g->out, "OPO_AT(");
      emit_elem_ctype(g, elem);
      bemit(&g->out, ", ");
      bemit(&g->out, sv);
      bemit(&g->out, ", ");
      bemit(&g->out, iv);
      bemit(&g->out, ", "); emit_trap_loc(g, n->tok);
      bemit(&g->out, eo ? "));\n" : ");\n");
      bind_elem(g, pat->tok, elem, elem_type_node(g, iter));
      if (eo) own_last(g, pat->tok, eo);
      gen_loop_body(g, body, fi);
      bemit(&g->out, "}\n}\n");
      return;
    }
    /* The loop variable has the range's type (§8): over `u8` bounds it is a
     * `u8`, so `i + 1` traps at 255 (it was a long long, and a u64 printed as
     * negative). Each bound is read once, left to right (`hi` was re-read
     * every turn). An inclusive range stops at `hi` before stepping past it:
     * `i <= hi; i++` never ended when `hi` was the type's maximum. */
    const NumInfo *rk = num_of(g, iter->kids[0]);
    if (!rk) rk = num_of(g, iter->kids[1]);
    if (rk && rk->is_float) rk = NULL;
    const char *rc = rk ? rk->c : "long long";
    var_set_n(g, pat->tok, TY_INT, (Token){0}, 0, rk ? mk_tok(rk->name) : (Token){0});
    char lo[32], hi[32], go[32];
    snprintf(lo, sizeof(lo), "__rl%d", g->tmp++);
    snprintf(hi, sizeof(hi), "__rh%d", g->tmp++);
    snprintf(go, sizeof(go), "__rg%d", g->tmp++);
    bemit(&g->out, "{ ");
    bemit(&g->out, rc); bemit(&g->out, " "); bemit(&g->out, lo); bemit(&g->out, " = (");
    bemit(&g->out, rc); bemit(&g->out, ")("); gen_expr(g, iter->kids[0]); bemit(&g->out, "); ");
    bemit(&g->out, rc); bemit(&g->out, " "); bemit(&g->out, hi); bemit(&g->out, " = (");
    bemit(&g->out, rc); bemit(&g->out, ")("); gen_expr(g, iter->kids[1]); bemit(&g->out, ");\n");
    if (iter->tok.kind == TOK_RANGE_CLOSED) {
      /* for (i = lo, go = lo <= hi; go; go = i != hi, i += go) */
      bemit(&g->out, rc); bemit(&g->out, " "); bemit_tok(&g->out, pat->tok);
      bemit(&g->out, " = "); bemit(&g->out, lo); bemit(&g->out, "; bool ");
      bemit(&g->out, go); bemit(&g->out, " = "); bemit(&g->out, lo);
      bemit(&g->out, " <= "); bemit(&g->out, hi); bemit(&g->out, ";\nfor (; ");
      bemit(&g->out, go); bemit(&g->out, "; "); bemit(&g->out, go); bemit(&g->out, " = ");
      bemit_tok(&g->out, pat->tok); bemit(&g->out, " != "); bemit(&g->out, hi);
      bemit(&g->out, ", "); bemit_tok(&g->out, pat->tok); bemit(&g->out, " += ");
      bemit(&g->out, go); bemit(&g->out, ") ");
    } else {
      /* i < hi, so i + 1 never passes the type's maximum */
      bemit(&g->out, "for ("); bemit(&g->out, rc); bemit(&g->out, " ");
      bemit_tok(&g->out, pat->tok); bemit(&g->out, " = "); bemit(&g->out, lo);
      bemit(&g->out, "; "); bemit_tok(&g->out, pat->tok); bemit(&g->out, " < ");
      bemit(&g->out, hi); bemit(&g->out, "; "); bemit_tok(&g->out, pat->tok);
      bemit(&g->out, "++) ");
    }
    gen_loop_body(g, body, fi);
    bemit(&g->out, "}\n");
    return;
}

/* ------------------------------------------------------------------ */
/* switch lowering (to ?: chains or if/else chains)                    */
/* ------------------------------------------------------------------ */

/* emit a boolean test of `subj` against one pattern */
/* the plain enum a switch subject has, or NULL (for bare-variant patterns) */
static EnumInfo *subject_enum(Gen *g, Node *subj) {
  if (subj->kind == ND_IDENT) {
    Binding *b = var_find(g, subj->tok);
    if (b && b->sname.len) return enum_find(g, b->sname);
  }
  return NULL;
}

/* The subject of a switch is evaluated once, before any arm is tested: each
 * pattern used to re-evaluate it, so `switch next() { 5 => … 6 => … }` called
 * next() once per arm (and a range pattern twice), and each test saw another
 * value. A subject that is a name or a literal is read in place; anything
 * else goes into a temporary, `sv`, which the tests read instead. */
static int switch_subj_simple(Node *subj) {
  switch (subj->kind) {
    case ND_IDENT: case ND_SELF: case ND_INT: case ND_FLOAT: case ND_CHAR:
    case ND_BOOL: case ND_STRING: case ND_RAWSTRING:
      return 1;
    default:
      return 0;
  }
}
/* the switch subject in a test: the temporary when there is one */
static void emit_subj(Gen *g, Node *subj, const char *sv) {
  if (sv) bemit(&g->out, sv);
  else gen_borrow(g, subj);
}
/* `__auto_type <sv> = <subject>;` for a subject that is not read in place
 * (a fresh string borrowed here is a statement temporary, released when the
 * statement ends); `sv` is left empty for one that is */
static void emit_subj_tmp(Gen *g, Node *subj, char *sv, size_t n) {
  sv[0] = 0;
  if (switch_subj_simple(subj)) return;
  snprintf(sv, n, "__sws%d", g->tmp++);
  bemit(&g->out, "__auto_type ");
  bemit(&g->out, sv);
  bemit(&g->out, " = ");
  gen_borrow(g, subj);
  bemit(&g->out, "; ");
}

static void emit_pat_cond(Gen *g, Node *subj, const char *sv, Node *pat) {
  /* `0.1 =>` over an f32 in a generic body (see f32_literal_meets) */
  if (pat->kind == ND_RANGE)
    for (int k = 0; k < pat->nkids; k++) f32_literal_meets(g, pat->kids[k], subj);
  else
    f32_literal_meets(g, pat, subj);
  /* bare enum-variant pattern (`red =>`): qualify against the subject's enum */
  if (pat->kind == ND_IDENT) {
    EnumInfo *e = subject_enum(g, subj);
    if (e && enum_has_variant(e, pat->tok)) {
      bemit(&g->out, "(");
      emit_subj(g, subj, sv);
      bemit(&g->out, " == ");
      bemit_tok(&g->out, e->name);
      bemit(&g->out, "_");
      bemit_tok(&g->out, pat->tok);
      bemit(&g->out, ")");
      return;
    }
  }
  if (pat->kind == ND_RANGE) {
    bemit(&g->out, "(");
    emit_subj(g, subj, sv);
    bemit(&g->out, " >= ");
    gen_expr(g, pat->kids[0]);
    bemit(&g->out, " && ");
    emit_subj(g, subj, sv);
    bemit(&g->out, pat->tok.kind == TOK_RANGE_CLOSED ? " <= " : " < ");
    gen_expr(g, pat->kids[1]);
    bemit(&g->out, ")");
  } else if (is_string(g, subj) && is_string(g, pat)) {
    /* a string pattern matches by contents, as `==` does (F46): comparing
     * the pointers missed every subject that was not the literal itself */
    bemit(&g->out, "opo_streq(");
    emit_subj(g, subj, sv);
    bemit(&g->out, ", ");
    gen_borrow(g, pat);
    bemit(&g->out, ")");
  } else {
    bemit(&g->out, "(");
    emit_subj(g, subj, sv);
    bemit(&g->out, " == ");
    gen_borrow(g, pat);
    bemit(&g->out, ")");
  }
}

/* the disjunction of an arm's patterns: (p0 || p1 || ...) */
static void emit_arm_cond(Gen *g, Node *subj, const char *sv, Node *arm) {
  int npat = arm->nkids - 1; /* last kid is the body */
  bemit(&g->out, "(");
  for (int p = 0; p < npat; p++) {
    if (p) bemit(&g->out, " || ");
    emit_pat_cond(g, subj, sv, arm->kids[p]);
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
  if (subj->kind == ND_SELF)
    return g->cur_struct.len ? tagged_find(g, g->cur_struct) : NULL;
  if (subj->kind == ND_IDENT) {
    Binding *b = var_find(g, subj->tok);
    if (b && b->sname.len) return tagged_find(g, b->sname);
  }
  return NULL;
}

/* bind a tagged pattern's payload names (`rect(w, h)`) to their declared
 * types, without emitting anything */
static void bind_tagged_types(Gen *g, TaggedInfo *ti, Node *pat) {
  if (pat->kind != ND_CALL) return;
  int vi = tagged_variant(ti, pat->kids[0]->tok);
  if (vi < 0) return;
  int f = 0;
  for (int i = 1; i < pat->nkids; i++) {
    if (pat->kids[i]->kind != ND_ARG) continue;
    Node *name = arg_value(pat->kids[i]);
    Node *pft = f < ti->arity[vi] ? ti->ftype[vi][f] : NULL;
    var_set_n(g, name->tok, pft ? ty_from_typename(pft) : TY_UNK, (Token){0}, 0,
              (pft && pft->kind == ND_TYPE_NAME) ? pft->tok : (Token){0});
    f++;
  }
}

/* Bind a `for` loop's own names as gen_for does, ahead of its emission. */
static void bind_for_var(Gen *g, Node *n) {
  Node *pat = n->kids[0], *iter = n->kids[1];
  if (pat->kind == ND_FORPAT) { /* `for (i, x) in coll.enumerate()` */
    if (pat->nkids != 2 || iter->kind != ND_CALL || iter->kids[0]->kind != ND_MEMBER) return;
    Token elem = slice_elem_of(g, iter->kids[0]->kids[0]);
    if (!name_is(pat->kids[0]->tok, "_")) var_set(g, pat->kids[0]->tok, TY_INT, (Token){0}, 0);
    Token esn = (struct_find(g, elem) || tagged_find(g, elem)) ? elem : (Token){0};
    var_set_n(g, pat->kids[1]->tok, ty_from_name(elem), esn, 0, elem);
    return;
  }
  if (pat->kind != ND_IDENT) return;
  if (iter->kind == ND_RANGE) { /* the range's type (§8) */
    const NumInfo *rk = num_of(g, iter->kids[0]);
    if (!rk) rk = num_of(g, iter->kids[1]);
    var_set_n(g, pat->tok, TY_INT, (Token){0}, 0,
              rk && !rk->is_float ? mk_tok(rk->name) : (Token){0});
  } else if (is_chan(g, iter)) {
    Token elem = chan_elem_of(g, iter);
    Token esn = (struct_find(g, elem) || tagged_find(g, elem)) ? elem : (Token){0};
    var_set_n(g, pat->tok, ty_from_name(elem), esn, 0, elem);
  } else if (is_string(g, iter)) {
    var_set(g, pat->tok, TY_INT, (Token){0}, 0); /* a byte */
  } else if (name_is(coll_name(g, iter), "List")) {
    bind_elem(g, pat->tok, coll_elem_of(g, iter), elem_type_node(g, iter));
  } else {
    bind_elem(g, pat->tok, slice_elem_of(g, iter), elem_type_node(g, iter));
  }
}

/* Bind the names in scope at `target` that `root` declares on the way down
 * to it (see ast_scope_path): the `let`s before it, and an if-let, catch,
 * for or tagged-arm name whose body holds it. The caller restores g->nvars. */
static void bind_scope_path(Gen *g, Node *root, Node *target) {
  Node *path[256];
  int np = ast_scope_path(root, target, path, 256);
  TaggedInfo *ti = NULL;
  for (int i = 0; i < np; i++) {
    Node *d = path[i];
    switch (d->kind) {
      case ND_VARDECL: bind_decl(g, d); break;
      case ND_IFLET: {
        Token elem = opt_elem_of(g, d->kids[0]);
        int es = elem.len && (struct_find(g, elem) || tagged_find(g, elem));
        var_set_n(g, d->tok, ty_from_name(elem), es ? elem : (Token){0}, 0, elem);
        break;
      }
      case ND_CATCH: var_set_err(g, d->kids[1]->tok); break;
      case ND_FOR: bind_for_var(g, d); break;
      case ND_SWITCH: ti = subject_tagged(g, d->kids[0]); break;
      case ND_ARM:
        if (ti && d->nkids - 1 == 1) bind_tagged_types(g, ti, d->kids[0]);
        break;
      default: break;
    }
  }
}

/* A switch expression's value type. Every arm has the same type (sema checks
 * it), but not every arm can be typed on its own here: a payload name is not a
 * binding until its arm is emitted, and a block arm's value can read a local
 * the block itself declares. Each arm is typed with its payload and its
 * block's own declarations bound, and the first arm that resolves decides.
 * Without this the C format() took the switch for a string, so an int, bool
 * or float switch was handed to %s; and typed against the outer names, an arm
 * `{ let x = 3.5; x }` under an outer `x: i64` became a long long 3. */
static Ty switch_value_ty(Gen *g, Node *sw) {
  TaggedInfo *ti = subject_tagged(g, sw->kids[0]);
  for (int i = 1; i < sw->nkids; i++) {
    Node *arm = sw->kids[i];
    if (arm->kind != ND_ARM) continue;
    Node *body = arm->kids[arm->nkids - 1];
    int save = g->nvars;
    if (ti && arm->nkids - 1 == 1) bind_tagged_types(g, ti, arm->kids[0]);
    bind_block_decls(g, body);
    Ty t = break_value_ty(g, block_value(body), body, 0);
    g->nvars = save;
    if (t != TY_UNK) return t;
  }
  return TY_UNK;
}
/* ...and its sized numeric type: an untyped literal arm (`0 => 0`) says
 * nothing, so the first arm with a sized type decides (`else => big` on a
 * u64 keeps the switch unsigned) */
static Token switch_value_nty(Gen *g, Node *sw) {
  TaggedInfo *ti = subject_tagged(g, sw->kids[0]);
  for (int i = 1; i < sw->nkids; i++) {
    Node *arm = sw->kids[i];
    if (arm->kind != ND_ARM) continue;
    int save = g->nvars;
    if (ti && arm->nkids - 1 == 1) bind_tagged_types(g, ti, arm->kids[0]);
    bind_block_decls(g, arm->kids[arm->nkids - 1]);
    Token t = num_ty(g, block_value(arm->kids[arm->nkids - 1]));
    g->nvars = save;
    if (t.len) return t;
  }
  return (Token){0};
}

/* a `=>` arm body or an `if` branch in value position: a block runs its
 * statements, then yields its last expression (a GNU statement-expression).
 * Taking only the last expression dropped the statements before it. */
/* the value of an arm; `sown`: the arm's string value is owned (every arm of
 * a string if/switch/loop value is, so the whole is a fresh reference) */
static void gen_arm_value_k(Gen *g, Node *body, int sown) {
  if (body->kind == ND_BLOCK && body->nkids > 1) {
    int save = g->nvars;
    bemit(&g->out, "({\n");
    for (int i = 0; i + 1 < body->nkids; i++) gen_stmt(g, body->kids[i]);
    if (sown) gen_str_own(g, block_value(body)); else gen_expr(g, block_value(body));
    bemit(&g->out, ";\n})");
    g->nvars = save;
    return;
  }
  if (sown) gen_str_own(g, block_value(body)); else gen_expr(g, block_value(body));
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
    Node *pft = f < ti->arity[vi] ? ti->ftype[vi][f] : NULL;
    var_set_n(g, name->tok, pft ? ty_from_typename(pft) : TY_UNK, (Token){0}, 0,
              (pft && pft->kind == ND_TYPE_NAME) ? pft->tok : (Token){0});
    f++;
  }
}

/* condition matching any of an arm's variant patterns: (s.tag==A || s.tag==B).
 * An arm of several patterns binds no payload, so a body that reads one is
 * refused: the name read an outer local of that name, or did not compile. */
static void emit_tagged_cond(Gen *g, Node *subj, TaggedInfo *ti, Node *arm) {
  Node *used = ast_multi_arm_binding_used(arm);
  if (used) unsupported(g, used->tok, "a payload binding in an arm with several patterns");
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
  Ty t = switch_value_ty(g, sw);
  return t == TY_FLOAT ? "double" : t == TY_STR ? "const char*"
       : t == TY_BOOL ? "bool" : "long long";
}

/* the trap a switch expression runs when no arm matched. Sema rejects a
 * switch expression that can fall through (a non-exhaustive enum switch, or no
 * `else` over a non-enum), so this is defence in depth: never fall into the
 * last arm's value. */
static void emit_switch_fail(Gen *g, Node *sw) {
  bemit(&g->out, "opo_fail_at(\"no switch arm matched\", ");
  emit_trap_loc(g, sw->tok);
  bemit(&g->out, ")");
}

/* tagged switch as a statement-expression `({ ... })` (so arms can bind payloads) */
static void emit_tagged_switch(Gen *g, Node *sw, TaggedInfo *ti) {
  Node *subj = sw->kids[0];
  Node *arms[64], *else_arm;
  int na = collect_arms(sw, arms, &else_arm);
  int sown = arc_on(g) && str_value(g, sw); /* each arm owns its string */
  char res[32];
  snprintf(res, sizeof(res), "__sw%d", g->tmp++);
  bemit(&g->out, "({ ");
  bemit(&g->out, tagged_result_ctype(g, sw));
  bemit(&g->out, " ");
  bemit(&g->out, res);
  bemit(&g->out, ";\n");
  for (int k = 0; k < na; k++) {
    bemit(&g->out, k == 0 ? "if " : "else if ");
    emit_tagged_cond(g, subj, ti, arms[k]);
    bemit(&g->out, " {\n");
    int save = g->nvars;
    if (arms[k]->nkids - 1 == 1) emit_tagged_bindings(g, subj, ti, arms[k]->kids[0]);
    bemit(&g->out, res);
    bemit(&g->out, " = (");
    gen_arm_value_k(g, arms[k]->kids[arms[k]->nkids - 1], sown);
    bemit(&g->out, ");\n}\n");
    g->nvars = save; /* the payload names end with their arm */
  }
  if (else_arm) {
    bemit(&g->out, na ? "else {\n" : "{\n");
    bemit(&g->out, res);
    bemit(&g->out, " = (");
    gen_arm_value_k(g, else_arm->kids[else_arm->nkids - 1], sown);
    bemit(&g->out, ");\n}\n");
  } else {
    bemit(&g->out, na ? "else { " : "{ ");
    emit_switch_fail(g, sw);
    bemit(&g->out, "; }\n");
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
  int sown = arc_on(g) && str_value(g, sw); /* each arm owns its string */
  if (else_arm) { fallback = else_arm->kids[else_arm->nkids - 1]; conds = na; }
  else if (na > 0) { fallback = arms[na - 1]->kids[arms[na - 1]->nkids - 1]; conds = na - 1; }
  else { unsupported(g, sw->tok, "empty switch"); return; }

  char svb[32];
  const char *sv = NULL;
  if (!switch_subj_simple(subj)) { /* `({ __auto_type t = subj; <chain>; })` */
    bemit(&g->out, "({ ");
    emit_subj_tmp(g, subj, svb, sizeof(svb));
    sv = svb;
  }
  for (int k = 0; k < conds; k++) {
    emit_arm_cond(g, subj, sv, arms[k]);
    bemit(&g->out, " ? (");
    gen_arm_value_k(g, arms[k]->kids[arms[k]->nkids - 1], sown);
    bemit(&g->out, ") : ");
  }
  if (!else_arm) {
    /* no `else`: the last arm still has to match — trap when it doesn't,
     * rather than handing back its value for a subject no arm names */
    bemit(&g->out, "((");
    emit_arm_cond(g, subj, sv, arms[na - 1]);
    bemit(&g->out, " ? (void)0 : ");
    emit_switch_fail(g, sw);
    bemit(&g->out, "), (");
    gen_arm_value_k(g, fallback, sown);
    bemit(&g->out, "))");
  } else {
    bemit(&g->out, "(");
    gen_arm_value_k(g, fallback, sown);
    bemit(&g->out, ")");
  }
  if (sv) bemit(&g->out, "; })");
}

/* a switch arm body in statement position (block or expression) */
/* a `break`/`continue` arm body is a statement, not a value (§8) */
static int arm_body_is_stmt(Node *body) {
  return body->kind == ND_BREAK || body->kind == ND_CONTINUE;
}

static void gen_arm_body(Gen *g, Node *body) {
  if (body->kind == ND_BLOCK) gen_stmt(g, body);
  else if (arm_body_is_stmt(body)) {
    bemit(&g->out, "{\n"); gen_stmt(g, body); bemit(&g->out, "}\n");
  } else { bemit(&g->out, "{ "); gen_borrow(g, body); bemit(&g->out, "; }\n"); }
}

/* switch as a statement → if / else if / else */
static void gen_switch_stmt(Gen *g, Node *sw) {
  Node *subj = sw->kids[0];
  TaggedInfo *ti = subject_tagged(g, subj);
  Node *arms[64], *else_arm;
  int na = collect_arms(sw, arms, &else_arm);
  char svb[32];
  const char *sv = NULL;
  if (!ti && !switch_subj_simple(subj)) { /* `{ __auto_type t = subj; if … }` */
    bemit(&g->out, "{ ");
    emit_subj_tmp(g, subj, svb, sizeof(svb));
    bemit(&g->out, "\n");
    sv = svb;
  }
  for (int k = 0; k < na; k++) {
    bemit(&g->out, k == 0 ? "if " : "else if ");
    if (ti) emit_tagged_cond(g, subj, ti, arms[k]);
    else emit_arm_cond(g, subj, sv, arms[k]);
    bemit(&g->out, " {\n");
    int save = g->nvars; /* an arm's payload names and locals end with it */
    if (ti && arms[k]->nkids - 1 == 1) emit_tagged_bindings(g, subj, ti, arms[k]->kids[0]);
    Node *body = arms[k]->kids[arms[k]->nkids - 1];
    if (body->kind == ND_BLOCK)
      for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
    else if (arm_body_is_stmt(body)) gen_stmt(g, body);
    else { gen_borrow(g, body); bemit(&g->out, ";\n"); }
    emit_releases(g, save);
    g->nvars = save;
    bemit(&g->out, "}\n");
  }
  if (else_arm) {
    bemit(&g->out, na ? "else " : "");
    gen_arm_body(g, else_arm->kids[else_arm->nkids - 1]);
  }
  if (sv) bemit(&g->out, "}\n");
}

/* select { [name =] <- ch => body ... } — poll each arm's channel; run the
 * first ready arm's body. A simple busy-poll (with a short sleep) is enough for
 * the bootstrap. */
static void gen_select(Gen *g, Node *sel) {
  /* the poll loop is a C loop an enclosing opossum loop knows nothing about, so
   * a `break`/`continue` inside an arm has to leave it by `goto` (§8) */
  g->nsel++;
  bemit(&g->out, "for (;;) {\n");
  for (int i = 0; i < sel->nkids; i++) {
    Node *arm = sel->kids[i];
    if (arm->kind != ND_SELECTARM) continue;
    Node *recv = arm->kids[0];               /* UNARY `<-` */
    Node *chan = recv->kids[0];
    Node *body = arm->kids[arm->nkids - 1];   /* BLOCK */
    Token elem = chan_elem_of(g, chan);
    char sr[32];
    snprintf(sr, sizeof(sr), "__sr%d", g->tmp++);
    bemit(&g->out, "{ ");
    emit_elem_ctype(g, elem);
    bemit(&g->out, " ");
    bemit(&g->out, sr);
    bemit(&g->out, "; if (opo_chan_tryrecv(");
    gen_expr(g, chan);
    bemit(&g->out, ", &");
    bemit(&g->out, sr);
    bemit(&g->out, ")) {\n");
    int save = g->nvars; /* the received name ends with its arm */
    /* a received string is the sender's reference, handed over */
    int rstr = arc_on(g) && name_is(elem, "string");
    if (arm->flags & F_NAMED) {
      emit_elem_ctype(g, elem);
      bemit(&g->out, " ");
      bemit_tok(&g->out, arm->tok);
      bemit(&g->out, " = ");
      bemit(&g->out, sr);
      bemit(&g->out, ";\n");
      Token esn = (struct_find(g, elem) || tagged_find(g, elem)) ? elem : (Token){0};
      var_set_n(g, arm->tok, ty_from_name(elem), esn, 0, elem);
      if (rstr) own_last(g, arm->tok, OWN_STR);
    } else if (rstr) {
      bemit(&g->out, "opo_str_release("); bemit(&g->out, sr); bemit(&g->out, ");\n");
    }
    if (body->kind == ND_BLOCK)
      for (int j = 0; j < body->nkids; j++) gen_stmt(g, body->kids[j]);
    else gen_stmt(g, body);
    emit_releases(g, save);
    g->nvars = save;
    bemit(&g->out, "break;\n} }\n");
  }
  bemit(&g->out, "usleep(200);\n}\n");
  g->nsel--;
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
        k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY || k == ND_TYPE_MANYPTR ||
        k == ND_TYPE_FUNC)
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
  if (g->sig_suffix) bemit(&g->out, g->sig_suffix);
  bemit(&g->out, "(");
  Node *params = find_kid(fn, ND_PARAMS);
  int printed = 0;
  if (fn_sret_len(g, fn)) { /* `[N]T` comes back through the caller's storage */
    emit_elem_ctype(g, seq_elem_type(ret->kids[0])->tok);
    bemit(&g->out, " *__opo_sret");
    printed = 1;
  }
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

/* `@extern func labs(n: i64) -> i64` (F34): a call has to reach the outside
 * symbol, not an empty function of the same name. The declaration takes a
 * private C name bound to the real symbol by an asm label, so a libc header
 * that already declares `labs` with C's own types (`long`) does not conflict;
 * the `#define` routes every later use of the name to it. `#name` does not
 * expand macros, so the label is the name as written. */
static void gen_extern_decl(Gen *g, Node *fn) {
  if (fn->flags & F_THROWS) {
    unsupported(g, fn->tok, "a `throws` @extern function (code outside the "
                            "program cannot throw an opossum error)");
    return;
  }
  bemit(&g->out, "#ifndef OPO_XSTR\n#define OPO_XSTR2(x) #x\n"
                 "#define OPO_XSTR(x) OPO_XSTR2(x)\n#endif\n#define ");
  bemit_tok(&g->out, fn->tok);
  bemit(&g->out, " opo_extern_");
  bemit_tok(&g->out, fn->tok);
  bemit(&g->out, "\n");
  Node *ret = find_kid(fn, ND_RET);
  if (ret && ret->nkids && ret->kids[0]->kind == ND_TYPE_NAME &&
      name_is(ret->kids[0]->tok, "never"))
    bemit(&g->out, "_Noreturn "); /* so C knows a call to it ends the path */
  gen_func_sig(g, fn);
  bemit(&g->out, " __asm__(OPO_XSTR(__USER_LABEL_PREFIX__) \"");
  bemit_tok(&g->out, fn->tok);
  bemit(&g->out, "\");\n");
}

/* method signature: `Ret Struct_method(Struct[*] self, ...)` */
static void gen_method_sig(Gen *g, Token sname, Node *fn) {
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
  bemit_tok(&g->out, sname);
  bemit(&g->out, "_");
  bemit_tok(&g->out, fn->tok);
  if (g->sig_suffix) bemit(&g->out, g->sig_suffix);
  bemit(&g->out, "(");
  Node *params = find_kid(fn, ND_PARAMS);
  int printed = 0;
  if (fn_sret_len(g, fn)) { /* `[N]T` comes back through the caller's storage */
    emit_elem_ctype(g, seq_elem_type(ret->kids[0])->tok);
    bemit(&g->out, " *__opo_sret");
    printed = 1;
  }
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

/* aggregate globals are in scope in every body — a function, a method, a test
 * block or a hoisted lambda. Params and locals declared after them shadow them,
 * since var_find searches backwards. */
static void seed_globals(Gen *g) {
  for (int i = 0; i < g->ngbind && g->nvars < 256; i++)
    g->vars[g->nvars++] = g->gbind[i];
}

static void seed_body(Gen *g, Node *fn, Token sname, int self_is_ptr) {
  g->nvars = 0;
  g->self_ptr = self_is_ptr;
  g->cur_struct = sname;
  Node *ret = find_kid(fn, ND_RET);
  g->ret_opt = (ret && ret->kids[0]->kind == ND_TYPE_OPTIONAL)
                   ? ret->kids[0]->kids[0]->tok
                   : (Token){0};
  g->cur_throw_kind = (fn->flags & F_THROWS) ? (ret ? 2 : 1) : 0;
  g->cur_res_name = (ret && ret->kids[0]->kind == ND_TYPE_NAME)
                        ? ret->kids[0]->tok
                        : (Token){0};
  g->cur_ret_type = ret ? ret->kids[0] : NULL;
  g->cur_sret = fn_sret_len(g, fn);
  g->ndefer = 0;
  g->nloops = 0;
  g->nsel = 0;
  g->nbox = 0;
  g->nboxholder = 0;
  g->nfreecoll = 0;
  g->nclos = 0;
  g->in_main = 0;
  seed_globals(g);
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
    if (pt && (pt->kind == ND_TYPE_SLICE || pt->kind == ND_TYPE_ARRAY)) {
      /* `[N]T` holds its length first, so take the element from the last child;
       * a `[3]i64` parameter used to bind no element type at all, and indexing
       * it was E9001 */
      Node *pet = seq_elem_type(pt);
      Token elem = (pet && pet->kind == ND_TYPE_NAME) ? pet->tok : (Token){0};
      var_set_slice_t(g, p->tok, elem, pt);
      continue;
    }
    /* a List<T>/Map<K,V> parameter — record the collection kind + element type
     * so indexing/append/iteration work on it (mirrors a List/Map local). */
    if (pt && pt->kind == ND_TYPE_NAME &&
        (name_is(pt->tok, "List") || name_is(pt->tok, "Map"))) {
      Node *args = find_kid(pt, ND_TYPE_ARGS);
      Token elem = (args && args->nkids > 0)
                       ? args->kids[args->nkids - 1]->tok : (Token){0};
      if (g->nvars < 256)
        g->vars[g->nvars++] = (Binding){p->tok, TY_UNK,     pt->tok, 0,
                                        (Token){0}, elem, 0, (Token){0}, pt, 0, 0, 0, {0}};
      continue;
    }
    if (pt && pt->kind == ND_TYPE_NAME && name_is(pt->tok, "Channel")) {
      Node *args = find_kid(pt, ND_TYPE_ARGS);
      var_set_chan(g, p->tok, args && args->nkids > 0 ? args->kids[0]->tok : (Token){0});
      continue;
    }
    if (pt && pt->kind == ND_TYPE_FUNC) {
      /* a function value: a call through it has its declared result */
      Node *r = find_kid(pt, ND_RET);
      Node *rt = r && r->nkids ? r->kids[0] : NULL;
      var_set_n(g, p->tok, ty_from_typename(rt), (Token){0}, 0,
                rt && rt->kind == ND_TYPE_NAME ? rt->tok : (Token){0});
      continue;
    }
    int ptr = (pt && pt->kind == ND_TYPE_PTR);
    Node *named = (pt && pt->kind == ND_TYPE_PTR) ? pt->kids[0] : pt;
    if (named && named->kind == ND_TYPE_NAME &&
        (struct_find(g, named->tok) || tagged_find(g, named->tok) ||
         enum_find(g, named->tok))) /* enum name tracked for bare switch patterns */
      ps = named->tok;
    else if (named && named->kind == ND_TYPE_NAME && name_is(named->tok, "Context"))
      ps = mk_tok("Context"); /* opaque capability bundle */
    else if (named && named->kind == ND_TYPE_NAME &&
             (name_is(named->tok, "Console") || name_is(named->tok, "FakeConsole")))
      ps = mk_tok("Console");
    else if (named && named->kind == ND_TYPE_NAME &&
             (name_is(named->tok, "FileSystem") || name_is(named->tok, "FakeFileSystem")))
      ps = mk_tok("FileSystem");
    if (name_is(p->tok, "self") && sname.len) { ps = sname; }
    var_set_n(g, p->tok, ty_from_typename(pt), ps, ptr,
              (pt && pt->kind == ND_TYPE_NAME) ? pt->tok : (Token){0});
    /* a pointer parameter keeps its type: `*p` knows what it points at */
    if (pt && (pt->kind == ND_TYPE_PTR || pt->kind == ND_TYPE_MANYPTR) && g->nvars > 0 &&
        tok_eq(g->vars[g->nvars - 1].name, p->tok))
      g->vars[g->nvars - 1].tnode = pt;
  }
}

/* one `requires`/`ensures` clause (§17): its condition, or a trap naming the
 * clause's kind and its place in the .opo source. A temporary string the
 * condition makes ends with it, as a statement's do. */
static void emit_contract_check(Gen *g, Node *clause) {
  int pm = g->npend;
  bemit(&g->out, "if (!(");
  gen_expr(g, clause->kids[0]);
  bemit(&g->out, clause->kind == ND_REQUIRES ? ")) opo_fail_at(\"requires failed\", "
                                              : ")) opo_fail_at(\"ensures failed\", ");
  emit_trap_loc(g, clause->tok);
  bemit(&g->out, ");\n");
  for (int i = g->npend - 1; i >= pm; i--) {
    char b[48];
    snprintf(b, sizeof(b), "opo_str_tmp_end(&__st[%d]);\n", g->pend[i]);
    bemit(&g->out, b);
  }
  g->npend = pm;
}

/* `requires` preconditions are checked on entry, before the body runs */
static void emit_requires(Gen *g, Node *fn) {
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_REQUIRES) emit_contract_check(g, fn->kids[i]);
}

/* does a lambda body read `self`? (a nested lambda's body is its own) */
static int lam_reads_self(Node *n) {
  if (!n || n->kind == ND_LAMBDA) return 0;
  if (n->kind == ND_SELF) return 1;
  for (int i = 0; i < n->nkids; i++)
    if (lam_reads_self(n->kids[i])) return 1;
  return 0;
}
/* does it call a local of the enclosing body (a lambda or function value)? */
static int lam_calls_local(Gen *g, Node *n) {
  if (!n || n->kind == ND_LAMBDA) return 0;
  if (n->kind == ND_CALL && n->kids[0]->kind == ND_IDENT && var_find(g, n->kids[0]->tok))
    return 1;
  for (int i = 0; i < n->nkids; i++)
    if (lam_calls_local(g, n->kids[i])) return 1;
  return 0;
}

/* the hoisted C name for a lambda node, or NULL if not registered */
static const char *lambda_name(Gen *g, Node *lam) {
  for (int i = 0; i < g->nlam; i++)
    if (g->lambdas[i] == lam) return g->lamname[i];
  return NULL;
}
/* --- capture analysis for closures ---------------------------------------- */

static int tokset_has(const Token *set, int n, Token t) {
  for (int i = 0; i < n; i++) if (tok_eq(set[i], t)) return 1;
  return 0;
}

/* collect the names bound by `let`/`var` anywhere inside `n` (a lambda body). */
static void gather_lets(Node *n, Token *out, int *nout, int cap) {
  if (!n) return;
  if (n->kind == ND_VARDECL && *nout < cap && !tokset_has(out, *nout, n->tok))
    out[(*nout)++] = n->tok;
  for (int i = 0; i < n->nkids; i++) gather_lets(n->kids[i], out, nout, cap);
}

/* collect identifiers that appear as *values* inside `n`: every ND_IDENT except
 * a call's callee (a function name, not a captured value). */
static void gather_value_idents(Node *n, Token *out, int *nout, int cap) {
  if (!n) return;
  if (n->kind == ND_IDENT && *nout < cap && !tokset_has(out, *nout, n->tok))
    out[(*nout)++] = n->tok;
  for (int i = 0; i < n->nkids; i++) {
    if (n->kind == ND_CALL && i == 0) continue; /* skip the callee name */
    gather_value_idents(n->kids[i], out, nout, cap);
  }
}

/* the names bound in the body enclosing a lambda, at the lambda: params, let/var,
 * loop variables, if-let, catch and switch-payload bindings. Any of them that
 * shares a top-level name shadows it there. */
typedef struct {
  Token t[256];
  int n;
  int in_body; /* inside a function, test or lambda — not at top level */
} LamScope;
static void lscope_push(LamScope *s, Token t) {
  if (s->n < 256) s->t[s->n++] = t;
}

/* Compute lambda i's free variables (captures): value identifiers in its body
 * that are neither its parameters, nor locals it declares, nor top-level names
 * (consts, structs). What remains must come from the enclosing function. A
 * local that shadows a top-level name is still a local: reading the global in
 * its place would be a silent wrong answer. */
static void compute_lambda_caps(Gen *g, int i, const LamScope *encl) {
  Node *lam = g->lambdas[i];
  Node *params = find_kid(lam, ND_PARAMS);
  Node *body = lam->kids[lam->nkids - 1];
  Token pnames[16]; int npn = 0;
  if (params)
    for (int p = 0; p < params->nkids && npn < 16; p++) pnames[npn++] = params->kids[p]->tok;
  Token lets[32]; int nlet = 0;
  gather_lets(body, lets, &nlet, 32);
  Token idents[64]; int nid = 0;
  gather_value_idents(body, idents, &nid, 64);

  g->lamncap[i] = 0;
  for (int k = 0; k < nid; k++) {
    Token t = idents[k];
    if (tokset_has(pnames, npn, t) || tokset_has(lets, nlet, t)) continue;
    if (name_is(t, "self") || name_is(t, "true") || name_is(t, "false") ||
        name_is(t, "null"))
      continue;
    int is_const = 0;
    for (int c = 0; c < g->ngconst; c++) if (tok_eq(g->gconst[c], t)) { is_const = 1; break; }
    for (int c = 0; c < g->ngbind; c++) if (tok_eq(g->gbind[c].name, t)) { is_const = 1; break; }
    if (is_const && tokset_has(encl->t, encl->n, t)) is_const = 0;
    if (is_const || struct_find(g, t)) continue;
    /* `Color.green` names an enum, and a function passed on is one of the
     * program's: neither is a value of the enclosing body (each was
     * captured, and the lambda did not compile) */
    if (!tokset_has(encl->t, encl->n, t) &&
        (enum_find(g, t) || tagged_find(g, t) || func_info(g, t)))
      continue;
    if (g->lamncap[i] == 8) { /* the ninth was left out, and read as a name */
      unsupported(g, lam->tok, "a lambda that captures more than 8 values");
      return;
    }
    g->lamcap[i][g->lamncap[i]++] = t;
  }
}

/* register every `let x = (params) => body` lambda for hoisting. `s` holds the
 * names bound so far in the enclosing body; a binding is popped when the
 * construct that scopes it ends. */
static void collect_lambdas(Gen *g, Node *n, LamScope *s) {
  if (!n) return;
  int mark = s->n, in_body = s->in_body;
  switch (n->kind) {
    case ND_FUNC: case ND_TEST: case ND_FUZZ:
      s->n = 0; /* a new body: nothing outside it is a local */
      s->in_body = 1;
      for (int i = 0; i < n->nkids; i++) collect_lambdas(g, n->kids[i], s);
      s->n = mark;
      s->in_body = in_body;
      return;
    case ND_LAMBDA:
      s->in_body = 1;
      for (int i = 0; i < n->nkids; i++) collect_lambdas(g, n->kids[i], s);
      s->n = mark;
      s->in_body = in_body;
      return;
    case ND_PARAMS: /* in scope for the rest of the function or lambda */
      for (int i = 0; i < n->nkids; i++) lscope_push(s, n->kids[i]->tok);
      return;
    case ND_VARDECL:
      for (int i = 0; i < n->nkids; i++) {
        if (n->kids[i]->kind != ND_LAMBDA) continue;
        if (g->nlam >= 64) {
          unsupported(g, n->tok, "this many lambdas in one program");
          continue;
        }
        snprintf(g->lamname[g->nlam], 24, "__lam%d", g->nlam);
        g->lambdas[g->nlam] = n->kids[i];
        compute_lambda_caps(g, g->nlam, s);
        g->nlam++;
      }
      for (int i = 0; i < n->nkids; i++) collect_lambdas(g, n->kids[i], s);
      s->n = mark;
      /* in scope for the rest of its block; a top-level one is not a local */
      if (s->in_body) lscope_push(s, n->tok);
      return;
    case ND_FOR: /* [pattern, iterable, body] */
      if (n->nkids == 3) {
        collect_lambdas(g, n->kids[1], s);
        Node *pat = n->kids[0];
        if (pat->kind == ND_FORPAT)
          for (int i = 0; i < pat->nkids; i++) lscope_push(s, pat->kids[i]->tok);
        else
          lscope_push(s, pat->tok);
        collect_lambdas(g, n->kids[2], s);
        s->n = mark;
        return;
      }
      break;
    case ND_IFLET: /* [value, then, else?]: the name is bound in `then` only */
      collect_lambdas(g, n->kids[0], s);
      lscope_push(s, n->tok);
      if (n->nkids > 1) collect_lambdas(g, n->kids[1], s);
      s->n = mark;
      for (int i = 2; i < n->nkids; i++) collect_lambdas(g, n->kids[i], s);
      return;
    case ND_CATCH: /* [operand, capture?, handler] */
      if (n->nkids == 3 && n->kids[1]->kind == ND_IDENT) {
        collect_lambdas(g, n->kids[0], s);
        lscope_push(s, n->kids[1]->tok);
        collect_lambdas(g, n->kids[2], s);
        s->n = mark;
        return;
      }
      break;
    case ND_SELECTARM:
      if (n->flags & F_NAMED) lscope_push(s, n->tok);
      break;
    case ND_ARM: /* `variant(a, b) => …` binds a and b in the arm's body */
      for (int p = 0; p + 1 < n->nkids; p++) {
        Node *pat = n->kids[p];
        if (pat->kind != ND_CALL) continue;
        for (int i = 1; i < pat->nkids; i++)
          if (pat->kids[i]->kind == ND_ARG && arg_value(pat->kids[i])->kind == ND_IDENT)
            lscope_push(s, arg_value(pat->kids[i])->tok);
      }
      break;
    default:
      break;
  }
  for (int i = 0; i < n->nkids; i++) collect_lambdas(g, n->kids[i], s);
  s->n = mark;
}
/* emit each collected lambda as a top-level static function. A capturing lambda
 * takes a heap-allocated environment as its leading `__e` argument; references
 * to captured variables in the body are rewritten to `__e->name`. */
static void gen_lambda_defs(Gen *g) {
  for (int i = 0; i < g->nlam; i++) {
    Node *lam = g->lambdas[i];
    Node *params = find_kid(lam, ND_PARAMS);
    Node *bodyexpr = lam->kids[lam->nkids - 1];
    int ncap = g->lamncap[i];

    /* the environment struct for a capturing lambda (captured values are held
     * as `long long`; captures are limited to integer/bool scalars). */
    if (ncap) {
      bemit(&g->out, "typedef struct { ");
      for (int c = 0; c < ncap; c++) {
        bemit(&g->out, "long long ");
        bemit_tok(&g->out, g->lamcap[i][c]);
        bemit(&g->out, "; ");
      }
      bemit(&g->out, "} __Env");
      { char b[16]; snprintf(b, sizeof(b), "%d", i); bemit(&g->out, b); }
      bemit(&g->out, ";\n");
    }

    /* seed a tiny scope so the body can reference its params (and captures) by type */
    g->nvars = 0;
    seed_globals(g);
    if (params)
      for (int p = 0; p < params->nkids; p++) {
        Node *pt = param_type(params->kids[p]);
        var_set_n(g, params->kids[p]->tok, ty_from_typename(pt), (Token){0}, 0,
                  (pt && pt->kind == ND_TYPE_NAME) ? pt->tok : (Token){0});
      }
    for (int c = 0; c < ncap; c++) var_set(g, g->lamcap[i][c], TY_INT, (Token){0}, 0);

    g->cur_caps = ncap ? g->lamcap[i] : NULL; /* rewrite captured idents in body */
    g->cur_ncap = ncap;
    Ty rt = infer(g, bodyexpr);
    const char *rc = c_from_ty(rt); if (!rc) rc = "long long";
    bemit(&g->out, "static ");
    bemit(&g->out, rc);
    bemit(&g->out, " ");
    bemit(&g->out, g->lamname[i]);
    bemit(&g->out, "(");
    int printed = 0;
    if (ncap) {
      bemit(&g->out, "__Env");
      { char b[16]; snprintf(b, sizeof(b), "%d", i); bemit(&g->out, b); }
      bemit(&g->out, " *__e");
      printed = 1;
    }
    if (params && params->nkids)
      for (int p = 0; p < params->nkids; p++) {
        if (printed++) bemit(&g->out, ", ");
        emit_ctype(g, param_type(params->kids[p]));
        bemit(&g->out, " ");
        bemit_tok(&g->out, params->kids[p]->tok);
      }
    else if (!ncap) bemit(&g->out, "void");
    bemit(&g->out, ") { ");
    fn_begin(g, 0);
    bemit(&g->out, "return ");
    /* a string result hands over its own reference, as a function's does */
    if (rt == TY_STR) gen_str_own(g, bodyexpr); else gen_expr(g, bodyexpr);
    bemit(&g->out, "; }\n");
    fn_end(g);
    g->cur_caps = NULL;
    g->cur_ncap = 0;
  }
  if (g->nlam) bemit(&g->out, "\n");
  g->nvars = 0;
}

static void gen_body(Gen *g, Node *fn) {
  Node *body = find_kid(fn, ND_BLOCK);
  collect_free_colls(g, body, body); /* non-escaping collections to auto-free */
  bemit(&g->out, " {\n");
  fn_begin(g, 1);
  emit_requires(g, fn);
  /* the body is a scope inside the parameters' (C puts both in one, so a
   * `let x` shadowing parameter `x` was a redefinition) */
  bemit(&g->out, "{\n");
  emit_array_param_copies(g, fn);
  if (body)
    for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
  emit_defers(g, 0); /* defers run on fall-through (success) exit */
  emit_box_releases(g, NULL); /* ARC: release box locals at scope end */
  emit_coll_frees(g);         /* ARC: free non-escaping collection locals */
  emit_releases(g, 0);        /* ARC: strings the locals own */
  bemit(&g->out, "}\n");
  if (g->cur_throw_kind == 1) bemit(&g->out, "return 0;\n"); /* throws-void: ok */
  bemit(&g->out, "}\n\n");
  fn_end(g);
}

static int has_ensures(Node *fn) {
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_ENSURES) return 1;
  return 0;
}

/* A function with `ensures` clauses (§17) becomes two C functions: its body,
 * named with `__ens` appended, and under the real name a wrapper that calls
 * the body and checks each clause on what it returned, bound to `result`.
 * Every return path goes back through the wrapper, so each is checked, after
 * the return value is computed and after the body's defers have run: a
 * clause sees what the caller will see. A `throws` function's clauses are
 * checked only when it returns normally; an error return promises nothing.
 * `requires` stays at the top of the body. */
static void gen_ensured(Gen *g, Node *fn, Token sname, int self_ptr) {
  Node *ret = find_kid(fn, ND_RET);
  Node *rt = ret && ret->nkids ? ret->kids[0] : NULL;
  int throws = (fn->flags & F_THROWS) != 0;
  Node *params = find_kid(fn, ND_PARAMS);
  int np = params ? params->nkids : 0;
  if (fn_sret_len(g, fn)) {
    unsupported(g, fn->tok, "`ensures` on a function returning a fixed-size array");
    return;
  }
  if (throws && rt && rt->kind != ND_TYPE_NAME) {
    unsupported(g, fn->tok, "`ensures` on a throwing function with this return type");
    return;
  }
  for (int i = 0; i < np; i++)
    if (name_is(params->kids[i]->tok, "result")) {
      unsupported(g, params->kids[i]->tok,
                  "a parameter named `result` in a function with `ensures` (`result` "
                  "is the value it returns there)");
      return;
    }

  seed_body(g, fn, sname, self_ptr);
  g->sig_suffix = "__ens";
  bemit(&g->out, "static ");
  if (sname.len) gen_method_sig(g, sname, fn); else gen_func_sig(g, fn);
  g->sig_suffix = NULL;
  gen_body(g, fn);

  /* the wrapper sees the parameters, and `result` as one more of the return
   * type: seeded through a copy of the function whose parameter list has it */
  Node rp = {0}, rps = {0}, wf = {0};
  Node **pk = malloc(sizeof(Node *) * (size_t)(np + 1));
  for (int i = 0; i < np; i++) pk[i] = params->kids[i];
  Node *rpk[1] = {rt};
  rp.kind = ND_PARAM;
  rp.tok = mk_tok("result");
  rp.kids = rpk;
  rp.nkids = rt ? 1 : 0;
  pk[np] = &rp;
  rps.kind = ND_PARAMS;
  rps.kids = pk;
  rps.nkids = np + (rt ? 1 : 0);
  Node *wk[2] = {&rps, ret};
  wf.kind = ND_FUNC;
  wf.tok = fn->tok;
  wf.flags = fn->flags;
  wf.kids = wk;
  wf.nkids = ret ? 2 : 1;
  seed_body(g, &wf, sname, self_ptr);
  if (sname.len) gen_method_sig(g, sname, fn); else gen_func_sig(g, fn);
  bemit(&g->out, " {\n");
  fn_begin(g, 1);
  if (throws && rt) {
    bemit(&g->out, "Res_"); bemit_tok(&g->out, rt->tok); bemit(&g->out, " __opo_r = ");
  } else if (throws) {
    bemit(&g->out, "int __opo_r = ");
  } else if (rt) {
    emit_ctype(g, rt); bemit(&g->out, " result = ");
  }
  if (sname.len) { bemit_tok(&g->out, sname); bemit(&g->out, "_"); }
  bemit_tok(&g->out, fn->tok);
  bemit(&g->out, "__ens(");
  for (int i = 0; i < np; i++) {
    if (i) bemit(&g->out, ", ");
    bemit_tok(&g->out, params->kids[i]->tok);
  }
  bemit(&g->out, ");\n");
  if (throws) {
    bemit(&g->out, rt ? "if (__opo_r.err == 0) {\n" : "if (__opo_r == 0) {\n");
    if (rt) {
      emit_ctype(g, rt);
      bemit(&g->out, " result = __opo_r.value; (void)result;\n");
    }
  }
  for (int i = 0; i < fn->nkids; i++)
    if (fn->kids[i]->kind == ND_ENSURES) emit_contract_check(g, fn->kids[i]);
  if (throws) bemit(&g->out, "}\nreturn __opo_r;\n");
  else if (rt) bemit(&g->out, "return result;\n");
  fn_end(g);
  bemit(&g->out, "}\n\n");
  free(pk);
}

/* collect the distinct free functions spawned with `go` anywhere in the tree */
static void collect_go(Node *n, Token *names, int *nn) {
  if (!n) return;
  if (n->kind == ND_GO && n->nkids > 0 && n->kids[0]->kind == ND_CALL &&
      n->kids[0]->kids[0]->kind == ND_IDENT) {
    Token nm = n->kids[0]->kids[0]->tok;
    int found = 0;
    for (int i = 0; i < *nn; i++) if (tok_eq(names[i], nm)) found = 1;
    if (!found && *nn < 64) names[(*nn)++] = nm;
  }
  for (int i = 0; i < n->nkids; i++) collect_go(n->kids[i], names, nn);
}

/* emit, for each go-spawned function, an argument struct + a pthread thunk */
static void gen_go_thunks(Gen *g, Node *root) {
  Token names[64];
  int nn = 0;
  collect_go(root, names, &nn);
  for (int k = 0; k < nn; k++) {
    Node *fn = NULL;
    for (int i = 0; i < root->nkids; i++)
      if (root->kids[i]->kind == ND_FUNC && tok_eq(root->kids[i]->tok, names[k])) fn = root->kids[i];
    if (!fn) continue;
    Node *params = find_kid(fn, ND_PARAMS);
    int np = params ? params->nkids : 0;
    bemit(&g->out, "typedef struct {");
    for (int i = 0; i < np; i++) {
      bemit(&g->out, " ");
      emit_ctype(g, param_type(params->kids[i]));
      char f[8]; snprintf(f, sizeof(f), " f%d;", i);
      bemit(&g->out, f);
    }
    bemit(&g->out, " } __goargs_");
    bemit_tok(&g->out, names[k]);
    bemit(&g->out, ";\nstatic void *__gothunk_");
    bemit_tok(&g->out, names[k]);
    bemit(&g->out, "(void *p){ __goargs_");
    bemit_tok(&g->out, names[k]);
    bemit(&g->out, " *a=p; ");
    long long srn = fn_sret_len(g, fn); /* a discarded `[N]T` result still needs storage */
    if (srn) {
      char nb[48];
      emit_elem_ctype(g, seq_elem_type(find_kid(fn, ND_RET)->kids[0])->tok);
      snprintf(nb, sizeof(nb), " __rs[%lld]; ", srn);
      bemit(&g->out, nb);
    }
    bemit_tok(&g->out, names[k]);
    bemit(&g->out, "(");
    if (srn) bemit(&g->out, np ? "__rs, " : "__rs");
    for (int i = 0; i < np; i++) {
      if (i) bemit(&g->out, ", ");
      char f[8]; snprintf(f, sizeof(f), "a->f%d", i);
      bemit(&g->out, f);
    }
    bemit(&g->out, "); free(p); return 0; }\n");
  }
  if (nn) bemit(&g->out, "\n");
}

static void gen_free_func(Gen *g, Node *fn) {
  if (name_is(fn->tok, "main")) {
    seed_body(g, fn, (Token){0}, 0);
    g->in_main = 1;
    bemit(&g->out, "int main(int argc, char **argv) {\n");
    bemit(&g->out, "  opo_argc = argc; opo_argv = argv; (void)argc; (void)argv;\n");
    fn_begin(g, 1);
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
    if (has_ensures(fn)) unsupported(g, fn->tok, "`ensures` on `main`");
    emit_requires(g, fn);
    Node *body = find_kid(fn, ND_BLOCK);
    collect_free_colls(g, body, body);
    bemit(&g->out, "{\n"); /* the body's own scope, inside the parameters' */
    if (body)
      for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
    emit_defers(g, 0);
    emit_box_releases(g, NULL);
    emit_coll_frees(g);
    emit_releases(g, 0);
    bemit(&g->out, "}\nreturn 0;\n}\n\n");
    fn_end(g);
    return;
  }
  if (has_ensures(fn)) { gen_ensured(g, fn, (Token){0}, 0); return; }
  seed_body(g, fn, (Token){0}, 0);
  gen_func_sig(g, fn);
  gen_body(g, fn);
}

/* The test runner's own runtime (§18). Each test runs in a child process of
 * its own: a trap or a crash ends that child, not the runner, so the tests
 * after it still run and the failing one is named (a trap has already said
 * why on stderr; a crash is reported here). Before, the first trap aborted
 * the whole runner. Output is flushed around each child so the lines keep
 * their order. waitpid comes in by its symbol rather than <sys/wait.h>, so
 * the program's own names (`wait`, `signal`, `kill` …) stay its own. */
static const char k_test_runtime[] =
    "#ifndef OPO_XSTR\n#define OPO_XSTR2(x) #x\n#define OPO_XSTR(x) OPO_XSTR2(x)\n#endif\n"
    "extern int opo_waitpid_(int, int *, int) __asm__(OPO_XSTR(__USER_LABEL_PREFIX__) \"waitpid\");\n"
    /* the exit status of child `pid`, or -1 when a signal ended it */
    "static int opo_child_wait(int pid){\n"
    "  int st = 0;\n"
    "  if (opo_waitpid_(pid, &st, 0) != pid) return -1;\n"
    "  if ((st & 0x7f) == 0) return (st >> 8) & 0xff; /* it exited */\n"
    "  if ((st & 0x7f) != 6) /* not SIGABRT, which a trap raises after its message */\n"
    "    fprintf(stderr, \"opossum: the test crashed: %s\\n\", strsignal(st & 0x7f));\n"
    "  return -1;\n}\n"
    /* 0: it passed; 1: it threw, trapped or crashed */
    "static int opo_run_test(int (*t)(void)){\n"
    "  fflush(stdout); fflush(stderr);\n"
    "  int pid = fork();\n"
    "  if (pid < 0) return t() != 0; /* no process to spare: run it here */\n"
    "  if (pid == 0){ int r = t(); fflush(stdout); fflush(stderr); _exit(r != 0); }\n"
    "  return opo_child_wait(pid) != 0;\n}\n";

/* What `opo test` runs a fuzz target on (§18): the way `go test` runs a fuzz
 * target's seed corpus, a fixed set of inputs, the same on every run — ten
 * edge cases (empty, a NUL, 0xff, digits, a sign, a newline, a key = value
 * line, plain text, valid and truncated UTF-8), then six byte strings of 1 to
 * 64 bytes from splitmix64 with fixed seeds. A fuzz target may return or
 * throw on any input; a trap or a crash fails it, naming the input. Each
 * input runs in a child process, as each test does. (`opo fuzz`, which would
 * search for new inputs, does not exist yet.) */
static const char k_fuzz_runtime[] =
    "#define OPO_FUZZ_N 16\n"
    "static uint64_t opo_sm64(uint64_t *s){\n"
    "  uint64_t z = (*s += 0x9E3779B97F4A7C15ull);\n"
    "  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;\n"
    "  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;\n"
    "  return z ^ (z >> 31);\n}\n"
    "static size_t opo_fuzz_input(int k, unsigned char *b){ /* b holds 64 */\n"
    "  static const char *fx[] = {\"\", \"\\0\", \"\\xff\", \"0\", \"-1\", \"\\n\", \"a = b\\n\",\n"
    "                            \"hello, world\", \"\\xc3\\xa9\\xe2\\x82\\xac\", \"\\xc3\"};\n"
    "  static const size_t fl[] = {0, 1, 1, 1, 2, 1, 6, 12, 5, 1};\n"
    "  if (k < 10){ memcpy(b, fx[k], fl[k]); return fl[k]; }\n"
    "  uint64_t s = (uint64_t)k;\n"
    "  size_t n = 1 + (size_t)(opo_sm64(&s) % 64);\n"
    "  for (size_t i = 0; i < n; i++) b[i] = (unsigned char)opo_sm64(&s);\n"
    "  return n;\n}\n"
    "static void opo_fuzz_report(int k, const unsigned char *b, size_t n){\n"
    "  fprintf(stderr, \"opossum: fuzz input %d of %d failed: \\\"\", k + 1, OPO_FUZZ_N);\n"
    "  for (size_t i = 0; i < n; i++){\n"
    "    unsigned c = b[i];\n"
    "    if (c == '\"' || c == '\\\\') fprintf(stderr, \"\\\\%c\", c);\n"
    "    else if (c == '\\n') fputs(\"\\\\n\", stderr);\n"
    "    else if (c >= 0x20 && c < 0x7f) fputc((int)c, stderr);\n"
    "    else fprintf(stderr, \"\\\\x%02x\", c);\n"
    "  }\n"
    "  fprintf(stderr, \"\\\" (%zu byte%s)\\n\", n, n == 1 ? \"\" : \"s\");\n}\n"
    /* 0: no input made it trap or crash; 1: one did (reported) */
    "static int opo_run_fuzz(int (*f)(OpoSlice)){\n"
    "  unsigned char b[64];\n"
    "  for (int k = 0; k < OPO_FUZZ_N; k++){\n"
    "    size_t n = opo_fuzz_input(k, b);\n"
    "    OpoSlice in = { b, n };\n"
    "    fflush(stdout); fflush(stderr);\n"
    "    int pid = fork();\n"
    "    if (pid < 0){ (void)f(in); continue; } /* no process to spare: run it here */\n"
    "    if (pid == 0){ (void)f(in); fflush(stdout); fflush(stderr); _exit(0); }\n"
    "    if (opo_child_wait(pid) != 0){ opo_fuzz_report(k, b, n); return 1; }\n"
    "  }\n"
    "  return 0;\n}\n";

/* a `test "name" { ... }` block becomes a function returning 0 on success.
 * Its body is a throws-void context: `try`/`throw`/`catch` work, and a failed
 * assertion aborts (a bug in the code under test). */
static void gen_test_func(Gen *g, Node *t, int idx) {
  if (t->flags & F_FORALL) { /* it reached clang with its parameters undeclared */
    unsupported(g, t->tok, "a property-based `forall` test");
    return;
  }
  g->nvars = 0;
  g->self_ptr = 0;
  g->cur_struct = (Token){0};
  g->ret_opt = (Token){0};
  g->cur_throw_kind = 1; /* propagate errors as a nonzero int */
  g->cur_res_name = (Token){0};
  g->cur_ret_type = NULL;
  g->cur_sret = 0;
  g->ndefer = 0;
  g->nloops = 0;
  g->nsel = 0;
  g->nbox = 0;
  g->nboxholder = 0;
  g->nfreecoll = 0;
  g->nclos = 0;
  g->in_main = 0;
  seed_globals(g);
  char sig[64];
  snprintf(sig, sizeof(sig), "static int opo_test_%d(void) {\n", idx);
  bemit(&g->out, sig);
  fn_begin(g, 1);
  Node *body = find_kid(t, ND_BLOCK);
  collect_free_colls(g, body, body);
  if (body)
    for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
  emit_defers(g, 0);
  emit_box_releases(g, NULL);
  emit_coll_frees(g);
  emit_releases(g, 0);
  bemit(&g->out, "return 0;\n}\n\n");
  fn_end(g);
}

/* a `fuzz "name" (input: []byte) { ... }` target becomes a function of its
 * input, run on the inputs k_fuzz_runtime makes. Its body is a throws-void
 * context, as a test's is: a thrown error is an outcome a fuzz target may
 * have (§18), a trap is not. */
static void gen_fuzz_func(Gen *g, Node *t, int idx) {
  Node *params = find_kid(t, ND_PARAMS);
  Node *p = params && params->nkids == 1 ? params->kids[0] : NULL;
  Node *pt = p ? param_type(p) : NULL;
  Node *et = pt && pt->kind == ND_TYPE_SLICE ? seq_elem_type(pt) : NULL;
  if (!et || et->kind != ND_TYPE_NAME || !(name_is(et->tok, "byte") || name_is(et->tok, "u8"))) {
    unsupported(g, t->tok, "a fuzz target that does not take one `[]byte` input");
    return;
  }
  seed_body(g, t, (Token){0}, 0); /* the input is in scope, as a parameter is */
  g->ret_opt = (Token){0};
  g->cur_throw_kind = 1; /* propagate errors as a nonzero int */
  g->cur_res_name = (Token){0};
  g->cur_ret_type = NULL;
  g->cur_sret = 0;
  char sig[64];
  snprintf(sig, sizeof(sig), "static int opo_fuzz_%d(OpoSlice ", idx);
  bemit(&g->out, sig);
  bemit_tok(&g->out, p->tok);
  bemit(&g->out, ") {\n");
  fn_begin(g, 1);
  Node *body = find_kid(t, ND_BLOCK);
  collect_free_colls(g, body, body);
  if (body)
    for (int i = 0; i < body->nkids; i++) gen_stmt(g, body->kids[i]);
  emit_defers(g, 0);
  emit_box_releases(g, NULL);
  emit_coll_frees(g);
  emit_releases(g, 0);
  bemit(&g->out, "return 0;\n}\n\n");
  fn_end(g);
}

/* `typedef struct Rect Rect;` — declared for every struct and tagged union
 * before any body, so a pointer field may name a type defined later (or its
 * own: `next: *Cell`). */
static void gen_type_fwd(Gen *g, Token name) {
  bemit(&g->out, "typedef struct ");
  bemit_tok(&g->out, name);
  bemit(&g->out, " ");
  bemit_tok(&g->out, name);
  bemit(&g->out, ";\n");
}

static void gen_struct_def(Gen *g, Node *st) {
  bemit(&g->out, "struct ");
  bemit_tok(&g->out, st->tok);
  bemit(&g->out, " {\n");
  for (int i = 0; i < st->nkids; i++) {
    Node *m = st->kids[i];
    if (m->kind != ND_FIELD) continue;
    Node *ft = param_type(m);
    /* `cells: [3]i64` is N elements inline, not a {ptr,len} view of storage
     * that belongs to whoever built the literal (that pointer dangled as soon
     * as the enclosing block returned) */
    if (ft && ft->kind == ND_TYPE_ARRAY) {
      long long alen = array_type_len(g, ft);
      Node *et = seq_elem_type(ft);
      if (!alen || !et || et->kind != ND_TYPE_NAME) {
        unsupported(g, m->tok, "this array field type");
        continue;
      }
      char nb[32];
      snprintf(nb, sizeof(nb), "[%lld];\n", alen);
      bemit(&g->out, "  ");
      emit_elem_ctype(g, et->tok);
      bemit(&g->out, " ");
      bemit_tok(&g->out, m->tok);
      bemit(&g->out, nb);
      continue;
    }
    bemit(&g->out, "  ");
    emit_ctype(g, ft); /* field type lives like a param type */
    bemit(&g->out, " ");
    bemit_tok(&g->out, m->tok);
    bemit(&g->out, ";\n");
  }
  bemit(&g->out, "};\n\n");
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

/* a tagged union's tag enum — no dependencies, so it comes out with the plain
 * enums, ahead of every struct body */
static void gen_tagged_tag(Gen *g, TaggedInfo *ti) {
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
}

/* tagged union body → struct { tag; union { per-variant payload } u; } */
static void gen_tagged_def(Gen *g, TaggedInfo *ti) {
  bemit(&g->out, "struct ");
  bemit_tok(&g->out, ti->name);
  bemit(&g->out, " {\n  ");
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
  bemit(&g->out, "  } u;\n};\n\n");
}

/* ------------------------------------------------------------------ */
/* Table building                                                      */
/* ------------------------------------------------------------------ */

static void record_enum(Gen *g, Node *en) {
  if (g->nenums >= 64) {
    unsupported(g, en->tok, "this many enum types in one program");
    return;
  }
  EnumInfo *ei = &g->enums[g->nenums++];
  ei->name = en->tok;
  ei->nvariants = 0;
  for (int i = 0; i < en->nkids; i++)
    if (en->kids[i]->kind != ND_VARIANT) continue;
    else if (ei->nvariants >= 128) unsupported(g, en->kids[i]->tok, "this many enum variants");
    else ei->variants[ei->nvariants++] = en->kids[i]->tok;
}

static int type_node(NodeKind k) {
  return k == ND_TYPE_NAME || k == ND_TYPE_PTR || k == ND_TYPE_OPTIONAL ||
         k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY || k == ND_TYPE_MANYPTR;
}

static void record_tagged(Gen *g, Node *en) {
  if (g->ntagged >= 32) {
    unsupported(g, en->tok, "this many tagged-union types in one program");
    return;
  }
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

static void record_method(Gen *g, StructInfo *si, Node *m) {
  if (si->nmethods >= 256) {
    unsupported(g, m->tok, "this many methods on one type");
    return;
  }
  MethodInfo *mi = &si->methods[si->nmethods++];
  mi->name = m->tok;
  Node *ret = find_kid(m, ND_RET);
  mi->ret = ret ? ty_from_typename(ret->kids[0]) : TY_UNK;
  mi->ret_type = ret ? ret->kids[0] : NULL;
  mi->throws = (m->flags & F_THROWS) != 0;
  mi->res_void = mi->throws && !ret;
  mi->res_name = (mi->throws && ret && ret->kids[0]->kind == ND_TYPE_NAME)
                     ? ret->kids[0]->tok : (Token){0};
  /* a throwing value-method needs a Res_<T> result struct */
  if (mi->throws && ret && ret->kids[0]->kind == ND_TYPE_NAME)
    res_add(g, ret->kids[0]->tok, ret->kids[0]);
  Node *params = find_kid(m, ND_PARAMS);
  mi->has_self = mi->self_ptr = 0;
  if (params && params->nkids > 0 && name_is(params->kids[0]->tok, "self")) {
    mi->has_self = 1;
    Node *pt = param_type(params->kids[0]);
    mi->self_ptr = (pt && pt->kind == ND_TYPE_PTR);
  }
  mi->nargs = params ? params->nkids - mi->has_self : 0;
}

static void record_struct(Gen *g, Node *st) {
  if (g->nstructs >= 64) {
    unsupported(g, st->tok, "this many struct types in one program");
    return;
  }
  StructInfo *si = &g->structs[g->nstructs++];
  memset(si, 0, sizeof(*si));
  si->name = st->tok;
  for (int i = 0; i < st->nkids; i++) {
    Node *m = st->kids[i];
    if (m->kind == ND_FIELD && si->nfields >= GEN_MAX_FIELDS) {
      unsupported(g, m->tok, "this many fields in one struct");
    } else if (m->kind == ND_FIELD) {
      Node *ft = param_type(m);
      si->fields[si->nfields].name = m->tok;
      si->fields[si->nfields].ty = ty_from_typename(ft);
      si->fields[si->nfields].type = ft;
      si->fields[si->nfields].is_box = ft && ft->kind == ND_TYPE_NAME && name_is(ft->tok, "Box");
      si->fields[si->nfields].is_weak = (m->flags & F_WEAK) != 0;
      si->nfields++;
    } else if (m->kind == ND_FUNC) {
      record_method(g, si, m);
    }
  }
}

/* `extend Type: Proto { methods }` — attach methods to Type's method holder */
static void record_extend(Gen *g, Node *ext) {
  StructInfo *si = struct_find_or_add(g, ext->tok);
  if (!si) return;
  for (int i = 0; i < ext->nkids; i++)
    if (ext->kids[i]->kind == ND_FUNC) record_method(g, si, ext->kids[i]);
}

/* collect every primitive optional element type used anywhere in the tree */
static void opt_add(Gen *g, Token elem) {
  /* primitive or struct/enum/tagged element types are supported */
  if (!c_prim(elem) && !struct_find(g, elem) && !enum_find(g, elem) &&
      !tagged_find(g, elem))
    return;
  /* usize/isize optionals are pre-defined in the runtime (string helpers use
   * them) — don't emit a duplicate typedef. */
  if (name_is(elem, "usize") || name_is(elem, "isize") || name_is(elem, "string") ||
      name_is(elem, "i32") || name_is(elem, "i64") || name_is(elem, "f32") ||
      name_is(elem, "f64"))
    return; /* pre-defined in the runtime */
  for (int i = 0; i < g->nopt; i++)
    if (tok_eq(g->opt_elems[i], elem)) return;
  if (g->nopt >= 64) { unsupported(g, elem, "this many distinct optional types"); return; }
  g->opt_elems[g->nopt++] = elem;
}
static void collect_optionals(Gen *g, Node *n) {
  if (!n) return;
  if (n->kind == ND_TYPE_OPTIONAL && n->nkids > 0 &&
      n->kids[0]->kind == ND_TYPE_NAME)
    opt_add(g, n->kids[0]->tok);
  /* optional chaining `a?.v` yields Opt_<fieldtype> — make sure it's defined */
  if (n->kind == ND_OPTMEMBER) {
    Token ft = optmember_field_type(g, n);
    if (ft.len) opt_add(g, ft);
  }
  for (int i = 0; i < n->nkids; i++) collect_optionals(g, n->kids[i]);
}
/* one `Opt_<T>`; it holds a T by value, so T's body must already be out */
static void gen_opt_def(Gen *g, Token elem) {
  bemit(&g->out, "typedef struct { bool has; ");
  const char *c = c_prim(elem);
  if (c) bemit(&g->out, c);
  else bemit_tok(&g->out, elem); /* struct/enum element */
  bemit(&g->out, " val; } Opt_");
  bemit_tok(&g->out, elem);
  bemit(&g->out, ";\n");
}

/* ------------------------------------------------------------------ */
/* Type bodies in dependency order                                     */
/* ------------------------------------------------------------------ */

/* one aggregate whose C body has yet to be emitted */
enum { TI_STRUCT, TI_TAGGED, TI_OPT };
typedef struct {
  int kind;       /* TI_STRUCT / TI_TAGGED / TI_OPT */
  Node *st;       /* the struct declaration (TI_STRUCT) */
  TaggedInfo *ti; /* the tagged union (TI_TAGGED) */
  Token name;     /* struct/union name, or the element type of an Opt_<T> */
  int done;
} TypeItem;

/* is a body for `kind name` still waiting to be emitted? */
static int ti_pending(TypeItem *items, int n, int kind, Token name) {
  for (int i = 0; i < n; i++)
    if (!items[i].done && items[i].kind == kind && tok_eq(items[i].name, name))
      return 1;
  return 0;
}

/* can a field/payload of this type be written now? A pointer only needs the
 * forward typedef; a value needs the complete body. */
static int ti_type_ready(TypeItem *items, int n, Node *ty) {
  if (!ty) return 1;
  if (ty->kind == ND_TYPE_OPTIONAL && ty->nkids > 0 &&
      ty->kids[0]->kind == ND_TYPE_NAME)
    return !ti_pending(items, n, TI_OPT, ty->kids[0]->tok);
  if (ty->kind == ND_TYPE_NAME)
    return !ti_pending(items, n, TI_STRUCT, ty->tok) &&
           !ti_pending(items, n, TI_TAGGED, ty->tok);
  /* a `[N]T` field holds its elements inline, so T's body must be out first */
  if (ty->kind == ND_TYPE_ARRAY) {
    Node *et = seq_elem_type(ty);
    if (et && et->kind == ND_TYPE_NAME)
      return !ti_pending(items, n, TI_STRUCT, et->tok) &&
             !ti_pending(items, n, TI_TAGGED, et->tok);
    return 1;
  }
  return 1; /* pointers, slices ({ptr,len}), funcs, collections */
}

static int ti_ready(TypeItem *items, int n, TypeItem *it) {
  if (it->kind == TI_STRUCT) {
    for (int i = 0; i < it->st->nkids; i++)
      if (it->st->kids[i]->kind == ND_FIELD &&
          !ti_type_ready(items, n, param_type(it->st->kids[i])))
        return 0;
    return 1;
  }
  if (it->kind == TI_TAGGED) {
    for (int v = 0; v < it->ti->nvariants; v++)
      for (int f = 0; f < it->ti->arity[v]; f++)
        if (!ti_type_ready(items, n, it->ti->ftype[v][f])) return 0;
    return 1;
  }
  /* Opt_<T> holds a T by value */
  return !ti_pending(items, n, TI_STRUCT, it->name) &&
         !ti_pending(items, n, TI_TAGGED, it->name);
}

/* Forward-declare every struct and tagged union, then emit their bodies (and
 * the Opt_<T> typedefs) in an order where every by-value member is already
 * complete. */
static void gen_type_bodies(Gen *g, Node *root) {
  int cap = 0;
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_STRUCT) cap++;
  cap += g->ntagged + g->nopt;
  if (cap == 0) return;
  TypeItem *items = calloc((size_t)cap, sizeof(TypeItem));
  int n = 0;
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_STRUCT) {
      items[n].kind = TI_STRUCT;
      items[n].st = root->kids[i];
      items[n++].name = root->kids[i]->tok;
    }
  for (int i = 0; i < g->ntagged; i++) {
    items[n].kind = TI_TAGGED;
    items[n].ti = &g->tagged[i];
    items[n++].name = g->tagged[i].name;
  }
  for (int i = 0; i < g->nopt; i++) {
    items[n].kind = TI_OPT;
    items[n++].name = g->opt_elems[i];
  }

  for (int i = 0; i < n; i++)
    if (items[i].kind != TI_OPT) gen_type_fwd(g, items[i].name);
  bemit(&g->out, "\n");

  int left = n, progress = 1;
  while (left > 0 && progress) {
    progress = 0;
    for (int i = 0; i < n; i++) {
      if (items[i].done || !ti_ready(items, n, &items[i])) continue;
      if (items[i].kind == TI_STRUCT) gen_struct_def(g, items[i].st);
      else if (items[i].kind == TI_TAGGED) gen_tagged_def(g, items[i].ti);
      else gen_opt_def(g, items[i].name);
      items[i].done = 1;
      left--;
      progress = 1;
    }
  }
  /* whatever is left contains itself by value, at any depth — an infinitely
   * sized type. Say so instead of emitting C that cannot compile. */
  for (int i = 0; i < n; i++)
    if (!items[i].done)
      unsupported(g, items[i].name, "a type that contains itself by value");
  bemit(&g->out, "\n");
  free(items);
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
  if (g->nerr) {
    bemit(&g->out, "typedef enum { OpoErr_ok = 0");
    for (int i = 0; i < g->nerr; i++) {
      bemit(&g->out, ", OpoErr_");
      bemit_tok(&g->out, g->errs[i]);
    }
    bemit(&g->out, " } OpoErr;\n");
  }
  /* opo_err_name is always defined — a caught error may come from a builtin
   * (e.g. fs.readAll) even when the program declares no error sets. */
  bemit(&g->out, "static const char *opo_err_name(int c){ switch (c) {\n");
  for (int i = 0; i < g->nerr; i++) {
    bemit(&g->out, "  case OpoErr_");
    bemit_tok(&g->out, g->errs[i]);
    bemit(&g->out, ": return \"");
    bemit_tok(&g->out, g->errs[i]);
    bemit(&g->out, "\";\n");
  }
  bemit(&g->out, "  default: return \"error\";\n} }\n");
  /* an error value printed: its name, as format("{}", e) renders it */
  bemit(&g->out,
        "static void opo_println_err(int c){ printf(\"%s\\n\", opo_err_name(c)); }\n"
        "static void opo_print_err(int c){ fputs(opo_err_name(c), stdout); }\n"
        "static void opo_eprintln_err(int c){ fprintf(stderr, \"%s\\n\", opo_err_name(c)); }\n"
        "static void opo_eprint_err(int c){ fputs(opo_err_name(c), stderr); }\n\n");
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
    "#include <stdarg.h>\n"
    "#include <stdlib.h>\n"
    "#include <string.h>\n"
    "#include <pthread.h>\n"
    "#include <stdatomic.h>\n"
    "#include <unistd.h>\n\n"
    /* volatileLoad/volatileStore (§15) access the pointee at its own width
       through a volatile lvalue; a pointer with no pointee type (`void *`)
       is read and written as a 64-bit word */
    "#define OPO_VOLATILE_PTR(p) _Generic((p), void *: (volatile long long *)(p), \\\n"
    "  default: (__typeof__(*(p)) volatile *)(p))\n"
    /* a symbol named in the source (`@extern`, `@export`) as an asm label */
    "#define OPO_XSTR2(x) #x\n#define OPO_XSTR(x) OPO_XSTR2(x)\n"
    "typedef struct { void *ptr; size_t len; } OpoSlice;\n"
    /* a `[N]T` returned from a function outlives the callee's frame: hand back
       a heap copy (never freed yet, like strings) instead of a view of it */
    "static OpoSlice opo_arr_dup(OpoSlice s, size_t esz){\n"
    "  void *p = malloc(s.len * esz ? s.len * esz : 1);\n"
    "  if (!p){ fputs(\"opossum: out of memory copying an array\\n\", stderr); abort(); }\n"
    "  memcpy(p, s.ptr, s.len * esz); return (OpoSlice){ p, s.len }; }\n"
    /* ...but a `[N]T` result normally goes into storage the caller provides
       (a hidden first parameter), so returning one allocates nothing */
    "static OpoSlice opo_arr_into(void *dst, OpoSlice s, size_t esz, size_t n){\n"
    "  size_t k = s.len < n ? s.len : n;\n"
    "  if (k && dst != s.ptr) memmove(dst, s.ptr, k * esz);\n"
    "  if (k < n) memset((char *)dst + k * esz, 0, (n - k) * esz);\n"
    "  return (OpoSlice){ dst, n }; }\n"
    "#define OPO_AT(T, s, i, at) (((T*)(s).ptr)[opo_idx_chk((long long)(i), (long long)(s).len, at)])\n\n"
    /* --- strings are reference-counted (§11a). A string is a `const char *`
       to NUL-terminated bytes, so every runtime call reads it as before; the
       bytes of a heap string follow a header holding its count, its length
       and a magic word. A literal is immortal: it carries a header too, with
       a flag that makes retain and release no-ops on it. The count is atomic,
       since `go` shares strings between threads. A string is freed when its
       count reaches 0; `strLive()` is how many heap strings are alive. --- */
    "typedef struct { _Atomic long rc; long len; unsigned magic, flags; } OpoStrHdr;\n"
    "#define OPO_STR_MAGIC 0x0957A11Eu\n"
    "#define OPO_STR_IMMORTAL 1u\n"
    "#define OPO_STR_LIT(n) { 0, (n), OPO_STR_MAGIC, OPO_STR_IMMORTAL }\n"
    "static _Atomic long opo_str_live = 0;\n"
    "static long opo_str_live_count(void){ return atomic_load(&opo_str_live); }\n"
    /* a fresh heap string of n bytes (plus the NUL), count 1 */
    "static char *opo_str_alloc(size_t n){\n"
    "  OpoStrHdr *h = (OpoStrHdr *)malloc(sizeof(OpoStrHdr) + n + 1);\n"
    "  if (!h){ fputs(\"opossum: out of memory allocating a string\\n\", stderr); abort(); }\n"
    "  atomic_init(&h->rc, 1); h->len = (long)n; h->magic = OPO_STR_MAGIC; h->flags = 0;\n"
    "  atomic_fetch_add_explicit(&opo_str_live, 1, memory_order_relaxed);\n"
    "  char *s = (char *)(h + 1); s[n] = 0; return s; }\n"
    /* the header of a counted string, or NULL (no string, or an immortal one) */
    "static OpoStrHdr *opo_str_hdr(const char *s){\n"
    "  if (!s) return NULL;\n"
    "  OpoStrHdr *h = (OpoStrHdr *)(void *)s - 1;\n"
    "  return (h->magic == OPO_STR_MAGIC && !(h->flags & OPO_STR_IMMORTAL)) ? h : NULL; }\n"
    /* `profile core` has no ARC (§4): nothing is counted or freed */
    "static const char *opo_str_retain(const char *s){\n"
    "  if (!OPO_ARC) return s;\n"
    "  OpoStrHdr *h = opo_str_hdr(s);\n"
    "  if (h) atomic_fetch_add_explicit(&h->rc, 1, memory_order_relaxed);\n"
    "  return s; }\n"
    "static void opo_str_release(const char *s){\n"
    "  if (!OPO_ARC) return;\n"
    "  OpoStrHdr *h = opo_str_hdr(s);\n"
    "  if (h && atomic_fetch_sub_explicit(&h->rc, 1, memory_order_acq_rel) == 1){\n"
    "    h->magic = 0; free(h);\n"
    "    atomic_fetch_sub_explicit(&opo_str_live, 1, memory_order_relaxed); } }\n"
    /* a statement's temporary: the string stays alive until the statement
       ends and `opo_str_tmp_end` releases it (a re-run in a loop condition
       releases the previous one first) */
    "static const char *opo_str_tmp(const char **slot, const char *s){\n"
    "  const char *old = *slot; *slot = s; opo_str_release(old); return s; }\n"
    "static void opo_str_tmp_end(const char **slot){\n"
    "  const char *old = *slot; *slot = NULL; opo_str_release(old); }\n"
    "static void opo_str_tmps_end(const char **v, int n){\n"
    "  for (int i = 0; i < n; i++) opo_str_tmp_end(&v[i]); }\n"
    /* an immortal copy: never counted, never freed (the program's arguments) */
    "static const char *opo_str_immortal(const char *s){\n"
    "  size_t n = strlen(s); OpoStrHdr *h = (OpoStrHdr *)malloc(sizeof(OpoStrHdr) + n + 1);\n"
    "  if (!h){ fputs(\"opossum: out of memory\\n\", stderr); abort(); }\n"
    "  atomic_init(&h->rc, 0); h->len = (long)n; h->magic = OPO_STR_MAGIC; h->flags = OPO_STR_IMMORTAL;\n"
    "  char *r = (char *)(h + 1); memcpy(r, s, n + 1); return r; }\n"
    /* every format() result is its own heap string of exactly the length it
       needs: a result held across later calls keeps its text, and nothing is
       cut short */
    "static const char *opo_format(const char *fmt, ...){\n"
    "  va_list ap; va_start(ap, fmt); int n = vsnprintf(NULL, 0, fmt, ap); va_end(ap);\n"
    "  if (n < 0) n = 0;\n"
    "  char *buf = opo_str_alloc((size_t)n);\n"
    "  va_start(ap, fmt); vsnprintf(buf, (size_t)n + 1, fmt, ap); va_end(ap);\n"
    "  return buf;\n}\n"
    /* a string prints as all of its bytes, as many as its length (§5): a 0
       byte inside one (read from a file) cut the line short */
    "static long long opo_str_blen(const char *s);\n"
    /* format("{}", s) writes all of s, as many bytes as its length: printf's
       %s stopped at a 0 byte inside it. The conversions are the ones
       gen_format emits: %lld, %llu, %s (a C string: a float's or a bool's
       text, an error's name), %S (a string of ours) and %%. */
    "static size_t opo_fmt_run(char *out, const char *fmt, va_list ap){\n"
    "  size_t n = 0; char nb[32];\n"
    "  for (const char *p = fmt; *p; p++){\n"
    "    const char *piece = p; size_t len = 1;\n"
    "    if (*p == '%'){\n"
    "      p++;\n"
    "      if (*p == 's'){ piece = va_arg(ap, const char *); len = strlen(piece); }\n"
    "      else if (*p == 'S'){ piece = va_arg(ap, const char *); len = (size_t)opo_str_blen(piece); }\n"
    "      else if (p[0] == 'l' && p[1] == 'l' && p[2] == 'd'){\n"
    "        len = (size_t)snprintf(nb, sizeof nb, \"%lld\", va_arg(ap, long long)); piece = nb; p += 2; }\n"
    "      else if (p[0] == 'l' && p[1] == 'l' && p[2] == 'u'){\n"
    "        len = (size_t)snprintf(nb, sizeof nb, \"%llu\", va_arg(ap, unsigned long long)); piece = nb; p += 2; }\n"
    "      else piece = p; /* %% */\n"
    "    }\n"
    "    if (out && len) memcpy(out + n, piece, len);\n"
    "    n += len;\n"
    "  }\n"
    "  return n; }\n"
    "static const char *opo_fmt(const char *fmt, ...){\n"
    "  va_list ap; va_start(ap, fmt); size_t n = opo_fmt_run(NULL, fmt, ap); va_end(ap);\n"
    "  char *buf = opo_str_alloc(n);\n"
    "  va_start(ap, fmt); opo_fmt_run(buf, fmt, ap); va_end(ap);\n"
    "  return buf;\n}\n"
    /* not inlined: a C string with no header (one from outside) must be read
       as memory, not as a literal clang can see the bounds of */
    "static __attribute__((noinline)) void opo_put(const char *s, FILE *f){\n"
    "  if (s) fwrite(s, 1, (size_t)opo_str_blen(s), f); }\n"
    "static void opo_println(const char *s){ opo_put(s, stdout); fputc('\\n', stdout); }\n"
    "static void opo_print(const char *s){ opo_put(s, stdout); }\n"
    "static void opo_eprintln(const char *s){ opo_put(s, stderr); fputc('\\n', stderr); }\n"
    "static void opo_eprint(const char *s){ opo_put(s, stderr); }\n"
    "static void opo_println_int(long long v){ printf(\"%lld\\n\", v); }\n"
    "static void opo_print_int(long long v){ printf(\"%lld\", v); }\n"
    "static void opo_println_u64(unsigned long long v){ printf(\"%llu\\n\", v); }\n"
    "static void opo_print_u64(unsigned long long v){ printf(\"%llu\", v); }\n"
    "static void opo_eprintln_int(long long v){ fprintf(stderr, \"%lld\\n\", v); }\n"
    "static void opo_eprint_int(long long v){ fprintf(stderr, \"%lld\", v); }\n"
    "static void opo_eprintln_u64(unsigned long long v){ fprintf(stderr, \"%llu\\n\", v); }\n"
    "static void opo_eprint_u64(unsigned long long v){ fprintf(stderr, \"%llu\", v); }\n"
    /* --- arithmetic traps (SYNTAX.md 6, 17): a zero divisor, a division that
       has no representable answer and a shift count at or past the width all
       come from a logic error, so they abort with a diagnostic naming the
       opossum source location instead of answering with a wrong number.
       Traps are unconditional: there is no release mode that removes them. --- */
    "static void opo_trap_div0(const char *op, const char *ty, const char *at){\n"
    "  fprintf(stderr, \"opossum: divide by zero in `%s` on %s at %s\\n\", op, ty, at);\n"
    "  abort(); }\n"
    "static void opo_trap_ovf(const char *op, const char *ty, const char *at){\n"
    "  fprintf(stderr, \"opossum: integer overflow in `%s` on %s at %s\\n\", op, ty, at);\n"
    "  abort(); }\n"
    "static void opo_trap_shift(unsigned long long n, int bits, const char *ty, const char *at){\n"
    "  fprintf(stderr, \"opossum: shift count %llu out of range for %s (width %d) at %s\\n\",\n"
    "          n, ty, bits, at);\n"
    "  abort(); }\n"
    /* a count of a signed type: a negative one traps as one past the width
     * does, and says which it was (SYNTAX.md 6) */
    "static uint64_t opo_shn(int64_t n, int bits, const char *ty, const char *at){\n"
    "  if (n < 0) { fprintf(stderr, \"opossum: shift count %lld out of range for %s (width %d) at %s\\n\",\n"
    "                       (long long)n, ty, bits, at); abort(); }\n"
    "  return (uint64_t)n; }\n"
    /* --- sized integer operators: 64-bit helpers with no undefined cases --- */
    "static int opo_sfits(int64_t v, int bits){\n"
    "  return bits >= 64 || (v >= -(((int64_t)1) << (bits - 1)) &&\n"
    "                        v <   (((int64_t)1) << (bits - 1))); }\n"
    "static int opo_ufits(uint64_t v, int bits){ return bits >= 64 || (v >> bits) == 0; }\n"
    /* + - * and unary - trap when the answer is outside the type (SYNTAX.md 6).
       Both operands come into the type first, so the 64-bit sum/difference/
       product is exact for every width below 64 and the range test decides;
       at 64 bits the builtin decides. `+%` `-%` `*%` are the wrapping forms. */
    "static int64_t opo_sadd(int64_t a, int64_t b, int bits, const char *ty, const char *at){\n"
    "  int64_t r;\n"
    "  if (__builtin_add_overflow(a, b, &r) || !opo_sfits(r, bits)) opo_trap_ovf(\"+\", ty, at);\n"
    "  return r; }\n"
    "static int64_t opo_ssub(int64_t a, int64_t b, int bits, const char *ty, const char *at){\n"
    "  int64_t r;\n"
    "  if (__builtin_sub_overflow(a, b, &r) || !opo_sfits(r, bits)) opo_trap_ovf(\"-\", ty, at);\n"
    "  return r; }\n"
    "static int64_t opo_smul(int64_t a, int64_t b, int bits, const char *ty, const char *at){\n"
    "  int64_t r;\n"
    "  if (__builtin_mul_overflow(a, b, &r) || !opo_sfits(r, bits)) opo_trap_ovf(\"*\", ty, at);\n"
    "  return r; }\n"
    "static int64_t opo_sneg(int64_t a, int bits, const char *ty, const char *at){\n"
    "  int64_t r;\n"
    "  if (__builtin_sub_overflow((int64_t)0, a, &r) || !opo_sfits(r, bits))\n"
    "    opo_trap_ovf(\"-\", ty, at);\n"
    "  return r; }\n"
    "static uint64_t opo_uadd(uint64_t a, uint64_t b, int bits, const char *ty, const char *at){\n"
    "  uint64_t r;\n"
    "  if (__builtin_add_overflow(a, b, &r) || !opo_ufits(r, bits)) opo_trap_ovf(\"+\", ty, at);\n"
    "  return r; }\n"
    "static uint64_t opo_usub(uint64_t a, uint64_t b, int bits, const char *ty, const char *at){\n"
    "  uint64_t r;\n"
    "  if (__builtin_sub_overflow(a, b, &r) || !opo_ufits(r, bits)) opo_trap_ovf(\"-\", ty, at);\n"
    "  return r; }\n"
    "static uint64_t opo_umul(uint64_t a, uint64_t b, int bits, const char *ty, const char *at){\n"
    "  uint64_t r;\n"
    "  if (__builtin_mul_overflow(a, b, &r) || !opo_ufits(r, bits)) opo_trap_ovf(\"*\", ty, at);\n"
    "  return r; }\n"
    /* nothing but 0 has a negation inside an unsigned type */
    "static uint64_t opo_uneg(uint64_t a, const char *ty, const char *at){\n"
    "  if (a != 0) opo_trap_ovf(\"-\", ty, at);\n"
    "  return 0; }\n"
    "static int64_t opo_sdiv(int64_t a, int64_t b, int bits, const char *ty, const char *at){\n"
    "  if (b == 0) opo_trap_div0(\"/\", ty, at);\n"
    "  if (b == -1){ int64_t r;\n"
    "    if (__builtin_sub_overflow((int64_t)0, a, &r) || !opo_sfits(r, bits))\n"
    "      opo_trap_ovf(\"/\", ty, at);\n"
    "    return r; }\n"
    "  return a / b; }\n"
    "static int64_t opo_srem(int64_t a, int64_t b, const char *ty, const char *at){\n"
    "  if (b == 0) opo_trap_div0(\"%\", ty, at);\n"
    "  return b == -1 ? 0 : a % b; }\n"
    "static uint64_t opo_udiv(uint64_t a, uint64_t b, const char *ty, const char *at){\n"
    "  if (b == 0) opo_trap_div0(\"/\", ty, at);\n"
    "  return a / b; }\n"
    "static uint64_t opo_urem(uint64_t a, uint64_t b, const char *ty, const char *at){\n"
    "  if (b == 0) opo_trap_div0(\"%\", ty, at);\n"
    "  return a % b; }\n"
    "static uint64_t opo_shl(uint64_t a, uint64_t n, int bits, const char *ty, const char *at){\n"
    "  if (n >= (uint64_t)bits) opo_trap_shift((unsigned long long)n, bits, ty, at);\n"
    "  return a << n; }\n"
    "static uint64_t opo_shr(uint64_t a, uint64_t n, int bits, const char *ty, const char *at){\n"
    "  if (n >= (uint64_t)bits) opo_trap_shift((unsigned long long)n, bits, ty, at);\n"
    "  return a >> n; }\n"
    "static int64_t opo_sar(int64_t a, uint64_t n, int bits, const char *ty, const char *at){\n"
    "  if (n >= (uint64_t)bits) opo_trap_shift((unsigned long long)n, bits, ty, at);\n"
    "  return a >> n; }\n"
    /* --- checked conversions (SYNTAX.md 6): `T(x)` between integer types
       traps unless the value is representable in T, across signedness too, so
       `u8(-1)` and `i64` of the u64 maximum are refusals rather than a new
       number. A conversion that cannot lose the value emits no call at all;
       `wrapTruncate(T, x)` is how truncation is asked for. --- */
    "static void opo_trap_conv(const char *ty, const char *at){\n"
    "  fprintf(stderr, \"opossum: value does not fit in %s at %s\\n\", ty, at);\n"
    "  abort(); }\n"
    "static int64_t opo_i2s(int64_t v, int bits, const char *ty, const char *at){\n"
    "  if (!opo_sfits(v, bits)) opo_trap_conv(ty, at);\n"
    "  return v; }\n"
    "static int64_t opo_i2u(int64_t v, int bits, const char *ty, const char *at){\n"
    "  if (v < 0 || !opo_ufits((uint64_t)v, bits)) opo_trap_conv(ty, at);\n"
    "  return v; }\n"
    "static uint64_t opo_u2s(uint64_t v, int bits, const char *ty, const char *at){\n"
    "  if (v > (uint64_t)INT64_MAX || !opo_sfits((int64_t)v, bits)) opo_trap_conv(ty, at);\n"
    "  return v; }\n"
    "static uint64_t opo_u2u(uint64_t v, int bits, const char *ty, const char *at){\n"
    "  if (!opo_ufits(v, bits)) opo_trap_conv(ty, at);\n"
    "  return v; }\n"
    /* from a float the value truncates toward zero and must then fit: below,
       anything above -2^(b-1) - 1 (at 64 bits that is not a double, so -2^63
       itself is the bound); above, under 2^(b-1). NaN fails every test. */
    "static int64_t opo_f2s(double v, int bits, const char *ty, const char *at){\n"
    "  double hi = bits >= 64 ? 9223372036854775808.0 : (double)(1ULL << (bits - 1));\n"
    "  int lo_ok = bits >= 64 ? v >= -hi : v > -hi - 1.0;\n"
    "  if (!(lo_ok && v < hi)) opo_trap_conv(ty, at);\n"
    "  return (int64_t)v; }\n"
    "static uint64_t opo_f2u(double v, int bits, const char *ty, const char *at){\n"
    "  double hi = bits >= 64 ? 18446744073709551616.0 : (double)(1ULL << bits);\n"
    "  if (!(v > -1.0 && v < hi)) opo_trap_conv(ty, at);\n"
    "  return (uint64_t)v; }\n"
    /* a float prints as %g means: six significant digits, then the trailing
       zeros of the fraction and a bare point dropped. macOS keeps the zeros
       when rounding to six digits is an exact tie (printf("%g", 1000005.0)
       gives 1.00000e+06, not 1e+06), so every float is rendered here: libc's
       correctly rounded digits, then the zeros dropped (F48). */
    "static const char *opo_g(char *b, double v){\n"
    "  snprintf(b, 32, \"%g\", v);\n"
    "  char *e = b; int dot = 0;\n"
    "  for (; *e && *e != 'e'; e++) if (*e == '.') dot = 1;\n"
    "  if (dot){ char *z = e; while (z[-1] == '0') z--; if (z[-1] == '.') z--;\n"
    "    memmove(z, e, strlen(e) + 1); }\n"
    "  return b; }\n"
    "static void opo_println_f64(double v){ char b[32]; printf(\"%s\\n\", opo_g(b, v)); }\n"
    "static void opo_print_f64(double v){ char b[32]; fputs(opo_g(b, v), stdout); }\n"
    "static void opo_println_bool(bool v){ printf(\"%s\\n\", v?\"true\":\"false\"); }\n"
    "static void opo_print_bool(bool v){ fputs(v?\"true\":\"false\", stdout); }\n"
    "static void opo_eprintln_f64(double v){ char b[32]; fprintf(stderr, \"%s\\n\", opo_g(b, v)); }\n"
    "static void opo_eprint_f64(double v){ char b[32]; fputs(opo_g(b, v), stderr); }\n"
    "static void opo_eprintln_bool(bool v){ fprintf(stderr, \"%s\\n\", v?\"true\":\"false\"); }\n"
    "static void opo_eprint_bool(bool v){ fputs(v?\"true\":\"false\", stderr); }\n"
    /* --- traps: a failed assert, a reached `unreachable`, a broken `requires`
       or `ensures`, a switch no arm matched — each a bug, not a recoverable
       error — naming the opossum file:line:col it is for --- */
    "static _Noreturn void opo_fail_at(const char *what, const char *at){\n"
    "  fprintf(stderr, \"opossum: %s at %s\\n\", what, at);\n"
    "  abort();\n}\n"
    "#define opo_assert_at(c, at) do { if (!(c)) opo_fail_at(\"assertion failed\", at); } while (0)\n"
    /* --- bounds checks: an out-of-range index is a bug, so trap rather than
       hand back memory outside the backing store (SYNTAX.md 11d). `at` is the
       opossum file:line:col of the `[`. --- */
    "static long long opo_idx_chk(long long i, long long len, const char *at){\n"
    "  if (i < 0 || i >= len){\n"
    "    fprintf(stderr, \"opossum: index %lld out of bounds for length %lld at %s\\n\",\n"
    "            i, len, at);\n"
    "    abort(); }\n"
    "  return i;\n}\n"
    /* `lo..=hi` ends at hi + 1, except at the largest i64 (or u64, `u`), whose
       successor no 64-bit length reaches: there it is INT64_MIN, which every
       slice check refuses, as the native backend's wrapped add gives */
    "static long long opo_incl_end(long long hi, int u){\n"
    "  return hi == INT64_MAX || (u && hi == -1) ? INT64_MIN : hi + 1; }\n"
    "static void opo_slice_chk(long long lo, long long hi, long long len, const char *at){\n"
    "  if (lo < 0 || hi > len || hi < lo){\n"
    "    fprintf(stderr, \"opossum: slice [%lld..%lld] out of bounds for length %lld at %s\\n\",\n"
    "            lo, hi, len, at);\n"
    "    abort(); }\n}\n"
    /* --- strings (methods return fresh heap copies). A string is as long
       as its header says, a 0 byte inside it included (§5): each of these
       measured with strlen and compared with strcmp, so "a\\0b" == "a\\0c"
       was true and "a\\0b\\0c".contains("c") false --- */
    "#define OPO_SLEN(s) ((size_t)opo_str_blen(s))\n"
    "static bool opo_streq(const char *a, const char *b){\n"
    "  size_t an = OPO_SLEN(a); return an == OPO_SLEN(b) && memcmp(a, b, an) == 0; }\n"
    /* bytewise, as strcmp (unsigned bytes: UTF-8 orders as code points) */
    "static int opo_str_cmp(const char *a, const char *b){\n"
    "  size_t an = OPO_SLEN(a), bn = OPO_SLEN(b);\n"
    "  int c = memcmp(a, b, an < bn ? an : bn);\n"
    "  return c ? c : (an < bn ? -1 : an > bn); }\n"
    /* the first `nd` (nn bytes) in `h` (hn bytes), or NULL */
    "static const char *opo_memfind(const char *h, size_t hn, const char *nd, size_t nn){\n"
    "  if (nn > hn) return NULL;\n"
    "  for (size_t i = 0; i + nn <= hn; i++) if (memcmp(h + i, nd, nn) == 0) return h + i;\n"
    "  return NULL; }\n"
    "static char *opo_str_dup_n(const char *s, size_t n){\n"
    "  char *r = opo_str_alloc(n); memcpy(r,s,n); return r; }\n"
    "static const char *opo_str_trim(const char *s){\n"
    "  size_t n = OPO_SLEN(s), i = 0;\n"
    "  while (i < n && (s[i]==' '||s[i]=='\\t'||s[i]=='\\n'||s[i]=='\\r')) i++;\n"
    "  while (n > i && (s[n-1]==' '||s[n-1]=='\\t'||s[n-1]=='\\n'||s[n-1]=='\\r')) n--;\n"
    "  return opo_str_dup_n(s + i, n - i); }\n"
    "static bool opo_str_starts(const char *s, const char *p){\n"
    "  size_t n = OPO_SLEN(p); return OPO_SLEN(s) >= n && memcmp(s,p,n)==0; }\n"
    "static bool opo_str_contains(const char *s, const char *p){\n"
    "  return opo_memfind(s, OPO_SLEN(s), p, OPO_SLEN(p)) != NULL; }\n"
    "static const char *opo_str_drop_prefix(const char *s, const char *p){\n"
    "  size_t n = OPO_SLEN(p), sn = OPO_SLEN(s);\n"
    "  if (opo_str_starts(s,p)) { s += n; sn -= n; } return opo_str_dup_n(s, sn); }\n"
    /* a string's byte count, for `.len`, a bounds check and a `for` over its
       bytes: its header's, which every literal and every runtime-made string
       carries, so none costs a strlen and a 0 byte inside the string counts;
       a string from outside (no header) is measured */
    "static long long opo_str_blen(const char *s){\n"
    "  if (!s) return 0;\n"
    "  const OpoStrHdr *h = (const OpoStrHdr *)(const void *)s - 1;\n"
    "  return h->magic == OPO_STR_MAGIC ? (long long)h->len : (long long)strlen(s); }\n"
    "static unsigned char opo_str_at(const char *s, long long i, const char *at){\n"
    "  return (unsigned char)s[opo_idx_chk(i, opo_str_blen(s), at)]; }\n"
    "static const char *opo_str_slice(const char *s, long long lo, long long hi, const char *at){\n"
    "  opo_slice_chk(lo, hi, opo_str_blen(s), at);\n"
    "  return opo_str_dup_n(s+lo, (size_t)(hi-lo)); }\n"
    "typedef struct { bool has; long long val; } Opt_isize;\n"
    "typedef struct { bool has; size_t val; } Opt_usize;\n"
    "typedef struct { bool has; const char* val; } Opt_string;\n"
    "static Opt_string opo_optstr_retain(Opt_string o){ if (o.has) opo_str_retain(o.val); return o; }\n"
    "typedef struct { bool has; int32_t val; } Opt_i32;\n"
    "typedef struct { bool has; int64_t val; } Opt_i64;\n"
    "typedef struct { bool has; float val; } Opt_f32;\n"
    "typedef struct { bool has; double val; } Opt_f64;\n"
    /* --- string->string map (linear probe over parallel arrays) --- */
    "typedef struct { const char **k, **v; size_t len, cap; } OpoMap;\n"
    /* bytes, or a string from C: copied into a fresh string of ours */
    "static const char *opo_str_from_bytes(OpoSlice b){\n"
    "  return opo_str_dup_n((const char *)b.ptr, b.len); }\n"
    "static const char *opo_str_from_c(const char *s){ return s ? opo_str_dup_n(s, strlen(s)) : s; }\n"
    "static OpoMap opo_map_new(void){ OpoMap m={0,0,0,0}; return m; }\n"
    "static void opo_coll_born(void);\n"
    /* the map owns its keys and values: a put hands it one reference to
       each, and replacing a value releases the old one (and the spare key) */
    "static void opo_map_put(OpoMap *m, const char *k, const char *v){\n"
    "  for (size_t i=0;i<m->len;i++) if (opo_streq(m->k[i],k)){\n"
    "    const char *old=m->v[i]; m->v[i]=v; opo_str_release(old); opo_str_release(k); return; }\n"
    "  if (m->len==m->cap){ if(!m->k) opo_coll_born(); m->cap=m->cap?m->cap*2:8;\n"
    "    m->k=(const char**)realloc(m->k,m->cap*sizeof(char*));\n"
    "    m->v=(const char**)realloc(m->v,m->cap*sizeof(char*)); }\n"
    "  m->k[m->len]=k; m->v[m->len]=v; m->len++; }\n"
    "static Opt_string opo_map_get(OpoMap m, const char *k){ Opt_string r={false,0};\n"
    "  for (size_t i=0;i<m.len;i++) if (opo_streq(m.k[i],k)){ r.has=true; r.val=m.v[i]; return r; } return r; }\n"
    /* --- generic growable list (type-erased elements of fixed size) --- */
    "typedef struct { void *p; size_t len, cap, esz; } OpoList;\n"
    "static OpoList opo_list_new(size_t esz){ OpoList l={0,0,0,esz}; return l; }\n"
    /* --- allocator: a malloc-backed std.mem.Allocator --- */
    "typedef int OpoAllocator;\n"
    "typedef struct { int err; OpoSlice value; } Res_slice;\n"
    "static Res_slice opo_alloc(size_t n, size_t esz){\n"
    "  Res_slice r; r.value.ptr = calloc(n?n:1, esz); r.value.len = n;\n"
    "  r.err = r.value.ptr ? 0 : 1; return r; }\n"
    "static void opo_free(OpoSlice s){ free(s.ptr); }\n"
    /* --- arena (§11c): bump-allocate into a chain of blocks, free all at once --- */
    "typedef struct OpoArenaBlk { struct OpoArenaBlk *next; size_t used, cap; } OpoArenaBlk;\n"
    "typedef struct { OpoArenaBlk *head; } OpoArena;\n"
    "static OpoArena opo_arena_new(OpoAllocator a){ (void)a; OpoArena r; r.head=0; return r; }\n"
    "static void *opo_arena_bump(OpoArena *ar, size_t sz){\n"
    "  sz = (sz + 15) & ~((size_t)15);\n"
    "  OpoArenaBlk *b = ar->head;\n"
    "  if (!b || b->used + sz > b->cap) {\n"
    "    size_t cap = sz > 65536 ? sz : 65536;\n"
    "    OpoArenaBlk *nb = (OpoArenaBlk*)malloc(sizeof(OpoArenaBlk) + cap);\n"
    "    nb->next = ar->head; nb->used = 0; nb->cap = cap; ar->head = nb; b = nb; }\n"
    "  void *p = (char*)(b+1) + b->used; b->used += sz; return p; }\n"
    "static OpoSlice opo_arena_alloc(OpoArena *ar, size_t n, size_t esz){\n"
    "  size_t total=(n?n:1)*esz; OpoSlice s; s.ptr=opo_arena_bump(ar,total); s.len=n;\n"
    "  memset(s.ptr,0,total); return s; }\n"
    "static void opo_arena_deinit(OpoArena *ar){\n"
    "  OpoArenaBlk *b=ar->head; while(b){ OpoArenaBlk *nx=b->next; free(b); b=nx; } ar->head=0; }\n"
    /* --- ARC (§11a): reference-counted heap boxes; live count proves no leaks.
     * Two counts: `strong` owns the value; `weak` keeps the box struct alive so a
     * weak reference can safely observe deallocation. When strong hits 0 the value
     * is dead (arc_live--, `dead=1`); the struct is freed once weak also hits 0. A
     * weak ref reads as "not alive" after the value dies — nil-on-dealloc, and how
     * a strong/weak cycle avoids both a leak and a dangling read. --- */
    "typedef struct { long strong; long weak; int dead; long long val; } OpoBox;\n"
    "static long opo_arc_live = 0;\n"
    "static OpoBox *opo_box_new(long long v){ OpoBox *b=(OpoBox*)malloc(sizeof(OpoBox));\n"
    "  b->strong=1; b->weak=0; b->dead=0; b->val=v; opo_arc_live++; return b; }\n"
    "static OpoBox *opo_retain(OpoBox *b){ if(b) b->strong++; return b; }\n"
    "static void opo_release(OpoBox *b){ if(b && --b->strong==0){ b->dead=1; opo_arc_live--;\n"
    "  if(b->weak==0) free(b); } }\n"
    "static OpoBox *opo_weak_retain(OpoBox *b){ if(b) b->weak++; return b; }\n"
    "static void opo_weak_release(OpoBox *b){ if(b && --b->weak==0 && b->dead) free(b); }\n"
    "static int opo_weak_alive(OpoBox *b){ return b && !b->dead; }\n"
    "static long long opo_box_get(OpoBox *b){ return b?b->val:0; }\n"
    "static long opo_box_rc(OpoBox *b){ return b?b->strong:0; }\n"
    "static long opo_arc_live_count(void){ return opo_arc_live; }\n"
    /* capabilities: Console / FileSystem / args — one concrete type each, with a
     * runtime flag so a Fake is the same C type as the real one */
    "typedef struct { char *s; size_t len, cap; } OpoStrBuf;\n"
    /* n bytes of s; a string's are its length's worth (opo_str_blen), read
       in a call clang cannot fold, as opo_put's are */
    "static void opo_sbuf_addn(OpoStrBuf *b, const char *s, size_t n){\n"
    "  if (b->len+n+1>b->cap){ b->cap=(b->len+n+1)*2; b->s=realloc(b->s,b->cap);} \n"
    "  memcpy(b->s+b->len,s,n); b->len+=n; b->s[b->len]=0; }\n"
    "static __attribute__((noinline)) void opo_sbuf_add(OpoStrBuf *b, const char *s){\n"
    "  if (s) opo_sbuf_addn(b, s, (size_t)opo_str_blen(s)); }\n"
    "typedef struct { OpoStrBuf *buf; } OpoConsole; /* buf!=NULL => captures (fake) */\n"
    "static OpoConsole opo_console_real(void){ OpoConsole c; c.buf=NULL; return c; }\n"
    "static OpoConsole opo_console_fake(void){ OpoConsole c; c.buf=calloc(1,sizeof(OpoStrBuf)); return c; }\n"
    "static void opo_console_write(OpoConsole c, const char *s, int nl, int err){\n"
    "  if (c.buf){ opo_sbuf_add(c.buf,s); if(nl) opo_sbuf_addn(c.buf,\"\\n\",1); }\n"
    "  else { FILE *f=err?stderr:stdout; opo_put(s,f); if(nl) fputc('\\n',f); } }\n"
    "static const char *opo_console_out(OpoConsole c){\n"
    "  return (c.buf&&c.buf->s) ? opo_str_dup_n(c.buf->s, c.buf->len) : opo_str_dup_n(\"\", 0); }\n"
    "typedef struct { int fake; OpoMap files; } OpoFS;\n"
    "static OpoFS opo_fs_real(void){ OpoFS f; f.fake=0; f.files=opo_map_new(); return f; }\n"
    "static OpoFS opo_fs_fake(void){ OpoFS f; f.fake=1; f.files=opo_map_new(); return f; }\n"
    "static void opo_fs_put(OpoFS *f, const char *name, const char *c){ opo_map_put(&f->files,name,c); }\n"
    "typedef struct { int err; const char *value; } Res_string;\n"
    "static Res_string opo_fs_read(OpoFS f, const char *path){ Res_string r={0,0};\n"
    "  if (f.fake){ Opt_string o=opo_map_get(f.files,path); if(!o.has){r.err=1;return r;} r.value=opo_str_retain(o.val); return r; }\n"
    "  FILE *fp=fopen(path,\"rb\"); if(!fp){r.err=1;return r;}\n"
    "  fseek(fp,0,SEEK_END); long n=ftell(fp); fseek(fp,0,SEEK_SET);\n"
    "  char *b=opo_str_alloc(n<0?0:(size_t)n); size_t rd=fread(b,1,n,fp); b[rd]=0;\n"
    "  ((OpoStrHdr *)(void *)b - 1)->len = (long)rd; fclose(fp); r.value=b; return r; }\n"
    /* write a List of byte values (0-255) to a file — how a compiler emits a binary */
    "static long long opo_fs_write(OpoFS f, const char *path, OpoList b){ (void)f;\n"
    "  FILE *fp=fopen(path,\"wb\"); if(!fp) return 0;\n"
    "  for (size_t i=0;i<b.len;i++) fputc((int)((unsigned char*)b.p)[i*b.esz],fp);\n"
    "  fclose(fp); return (long long)b.len; }\n"
    "static int opo_argc; static char **opo_argv; static const char **opo_args_s;\n"
    "static Opt_string opo_args_get(long long i){ Opt_string r={false,0};\n"
    "  if (i>=0 && i<opo_argc){\n"
    "    if (!opo_args_s){ opo_args_s = (const char **)calloc((size_t)opo_argc, sizeof(char *));\n"
    "      for (int k=0;k<opo_argc;k++) opo_args_s[k] = opo_str_immortal(opo_argv[k]); }\n"
    "    r.has=true; r.val=opo_args_s[i]; } return r; }\n"
    /* concurrency: a bounded channel backed by a mutex + condition variables */
    "typedef struct { char *buf; size_t esz, cap, len, head; int closed;\n"
    "  pthread_mutex_t mu; pthread_cond_t ne, nf; } OpoChan;\n"
    "static OpoChan *opo_chan_new(size_t esz, size_t cap){\n"
    "  OpoChan *c=calloc(1,sizeof(OpoChan)); c->esz=esz; c->cap=cap?cap:1;\n"
    "  c->buf=malloc(c->cap*esz); pthread_mutex_init(&c->mu,0);\n"
    "  pthread_cond_init(&c->ne,0); pthread_cond_init(&c->nf,0); return c; }\n"
    "static void opo_chan_send(OpoChan *c, const void *v){ pthread_mutex_lock(&c->mu);\n"
    "  while(c->len==c->cap && !c->closed) pthread_cond_wait(&c->nf,&c->mu);\n"
    "  if(!c->closed){ size_t t=(c->head+c->len)%c->cap; memcpy(c->buf+t*c->esz,v,c->esz);\n"
    "    c->len++; pthread_cond_signal(&c->ne); } pthread_mutex_unlock(&c->mu); }\n"
    "static int opo_chan_recv(OpoChan *c, void *out){ pthread_mutex_lock(&c->mu);\n"
    "  while(c->len==0 && !c->closed) pthread_cond_wait(&c->ne,&c->mu);\n"
    "  int ok=0; if(c->len>0){ memcpy(out,c->buf+c->head*c->esz,c->esz);\n"
    "    c->head=(c->head+1)%c->cap; c->len--; ok=1; pthread_cond_signal(&c->nf); }\n"
    "  pthread_mutex_unlock(&c->mu); return ok; }\n"
    "static int opo_chan_tryrecv(OpoChan *c, void *out){ pthread_mutex_lock(&c->mu);\n"
    "  int ok=0; if(c->len>0){ memcpy(out,c->buf+c->head*c->esz,c->esz);\n"
    "    c->head=(c->head+1)%c->cap; c->len--; ok=1; pthread_cond_signal(&c->nf); }\n"
    "  pthread_mutex_unlock(&c->mu); return ok; }\n"
    "static void opo_chan_close(OpoChan *c){ pthread_mutex_lock(&c->mu); c->closed=1;\n"
    "  pthread_cond_broadcast(&c->ne); pthread_cond_broadcast(&c->nf); pthread_mutex_unlock(&c->mu); }\n"
    "static OpoChan *opo_never_chan(void){ static OpoChan *c=0; if(!c) c=opo_chan_new(1,1); return c; }\n"
    /* network capability (stub): fetch always succeeds with the url as the body */
    "typedef struct { int _x; } OpoNet;\n"
    "typedef struct { uint32_t status; OpoSlice body; } OpoResp;\n"
    "typedef struct { int err; OpoResp value; } Res_resp;\n"
    "static OpoNet opo_net_real(void){ OpoNet n={0}; return n; }\n"
    "static Res_resp opo_net_fetch(OpoNet n, const char *url){ (void)n; Res_resp r; r.err=0;\n"
    "  r.value.status=200; r.value.body.ptr=(void*)url; r.value.body.len=OPO_SLEN(url); return r; }\n"
    "static void *opo_list_slot(OpoList *l){\n"
    "  if (l->len==l->cap){ if(!l->p) opo_coll_born(); l->cap=l->cap?l->cap*2:8; l->p=realloc(l->p,l->cap*l->esz); }\n"
    "  return (char*)l->p + (l->len++)*l->esz; }\n"
    "#define OPO_LIST_AT(T,l,i,at) (((T*)(l).p)[opo_idx_chk((long long)(i), (long long)(l).len, at)])\n"
    /* pervasive-ARC (collections): free a non-escaping local's backing at scope
     * exit; a live counter proves the leak is gone. */
    "static long opo_coll_live = 0;\n"
    "static void opo_coll_born(void){ opo_coll_live++; }\n"
    "static long opo_coll_live_count(void){ return opo_coll_live; }\n"
    "static void opo_list_free(OpoList *l){ if(l->p){ free(l->p); l->p=0; opo_coll_live--; } }\n"
    "static void opo_map_free(OpoMap *m){ if(m->k){\n"
    "  for (size_t i=0;i<m->len;i++){ opo_str_release(m->k[i]); opo_str_release(m->v[i]); }\n"
    "  free(m->k); free(m->v); m->k=0; m->len=0; opo_coll_live--; } }\n"
    /* a List<string> owns its elements: release them before the backing goes */
    "static void opo_list_free_str(OpoList *l){\n"
    "  for (size_t i=0;i<l->len;i++) opo_str_release(((const char **)l->p)[i]);\n"
    "  l->len=0; opo_list_free(l); }\n"
    "static Opt_i64 opo_str_index(const char *s, const char *p){\n"
    "  const char *at = opo_memfind(s, OPO_SLEN(s), p, OPO_SLEN(p)); Opt_i64 r;\n"
    "  r.has = at!=NULL; r.val = at? (int64_t)(at-s):0; return r; }\n"
    "static OpoSlice opo_str_split(const char *s, const char *sep){\n"
    "  size_t sl = OPO_SLEN(sep); if (!sl) { OpoSlice z={0,0}; return z; }\n"
    "  size_t cap = 8, n = 0; const char **v = (const char**)malloc(cap*sizeof(*v));\n"
    "  const char *p = s, *end = s + OPO_SLEN(s);\n"
    "  for (;;) {\n"
    "    const char *at = opo_memfind(p, (size_t)(end-p), sep, sl);\n"
    "    size_t seg = at ? (size_t)(at-p) : (size_t)(end-p);\n"
    "    if (n==cap) { cap*=2; v=(const char**)realloc(v,cap*sizeof(*v)); }\n"
    "    v[n++] = opo_str_dup_n(p, seg);\n"
    "    if (!at) break; p = at + sl;\n"
    "  }\n"
    "  OpoSlice r; r.ptr = v; r.len = n; return r; }\n"
    "typedef struct { int err; long long value; } Res_toInt;\n"
    "static Res_toInt opo_str_toInt(const char *s){\n"
    "  Res_toInt r = {0,0}; if (!OPO_SLEN(s)) { r.err=1; return r; }\n"
    "  char *end; long long v = strtoll(s,&end,10);\n"
    "  if (end != s + OPO_SLEN(s)) { r.err=1; return r; } r.value=v; return r; }\n"
    /* --- string library (byte-oriented; case mapping is ASCII only) --- */
    "static bool opo_str_ends(const char *s, const char *p){\n"
    "  size_t n=OPO_SLEN(s), m=OPO_SLEN(p); return m<=n && memcmp(s+n-m,p,m)==0; }\n"
    "static Opt_i64 opo_str_last_index(const char *s, const char *p){\n"
    "  Opt_i64 r={false,0}; size_t n=OPO_SLEN(s), m=OPO_SLEN(p);\n"
    "  if (m>n) return r;\n"
    "  for (size_t i=n-m+1; i-- > 0;) if (memcmp(s+i,p,m)==0){ r.has=true; r.val=(int64_t)i; return r; }\n"
    "  return r; }\n"
    "static bool opo_is_ws(char c){ return c==' '||c=='\\t'||c=='\\n'||c=='\\r'; }\n"
    "static const char *opo_str_trim_start(const char *s){\n"
    "  size_t n=OPO_SLEN(s), i=0; while (i<n && opo_is_ws(s[i])) i++; return opo_str_dup_n(s+i, n-i); }\n"
    "static const char *opo_str_trim_end(const char *s){\n"
    "  size_t n=OPO_SLEN(s); while (n && opo_is_ws(s[n-1])) n--; return opo_str_dup_n(s, n); }\n"
    "static const char *opo_str_replace(const char *s, const char *from, const char *to){\n"
    "  size_t fl=OPO_SLEN(from), tl=OPO_SLEN(to), n=OPO_SLEN(s), cnt=0;\n"
    "  const char *end=s+n;\n"
    "  if (!fl) return opo_str_dup_n(s, n);\n"
    "  for (const char *p=s; (p=opo_memfind(p,(size_t)(end-p),from,fl)); p+=fl) cnt++;\n"
    "  char *r=opo_str_alloc(n - cnt*fl + cnt*tl), *w=r; const char *p=s, *at;\n"
    "  while ((at=opo_memfind(p,(size_t)(end-p),from,fl))){ memcpy(w,p,(size_t)(at-p)); w+=at-p; memcpy(w,to,tl); w+=tl; p=at+fl; }\n"
    "  size_t rest=(size_t)(end-p); memcpy(w,p,rest); w[rest]=0; return r; }\n"
    "static const char *opo_str_upper(const char *s){\n"
    "  size_t n=OPO_SLEN(s); char *r=opo_str_dup_n(s,n);\n"
    "  for (size_t i=0;i<n;i++) if (r[i]>='a'&&r[i]<='z') r[i]=(char)(r[i]-'a'+'A'); return r; }\n"
    "static const char *opo_str_lower(const char *s){\n"
    "  size_t n=OPO_SLEN(s); char *r=opo_str_dup_n(s,n);\n"
    "  for (size_t i=0;i<n;i++) if (r[i]>='A'&&r[i]<='Z') r[i]=(char)(r[i]-'A'+'a'); return r; }\n"
    "static const char *opo_str_repeat(const char *s, long long k, const char *at){\n"
    "  size_t n=OPO_SLEN(s);\n"
    "  if (k<0 || (n && (unsigned long long)k > (SIZE_MAX-1)/n)){\n"
    "    fprintf(stderr, \"opossum: repeat count %lld is out of range at %s\\n\", k, at);\n"
    "    abort(); }\n"
    "  size_t tot=n*(size_t)k; char *r=opo_str_alloc(tot);\n"
    "  for (size_t i=0;i<tot;i+=n) memcpy(r+i,s,n);\n"
    "  r[tot]=0; return r; }\n"
    "static const char *opo_str_join_n(const char **v, size_t cnt, const char *sep){\n"
    "  size_t sl=OPO_SLEN(sep), tot=0;\n"
    "  for (size_t i=0;i<cnt;i++) tot+=OPO_SLEN(v[i]);\n"
    "  if (cnt) tot+=sl*(cnt-1);\n"
    "  char *r=opo_str_alloc(tot), *w=r;\n"
    "  for (size_t i=0;i<cnt;i++){ if (i){ memcpy(w,sep,sl); w+=sl; }\n"
    "    size_t l=OPO_SLEN(v[i]); memcpy(w,v[i],l); w+=l; }\n"
    "  *w=0; return r; }\n"
    "static const char *opo_str_join_slice(OpoSlice xs, const char *sep){\n"
    "  return opo_str_join_n((const char**)xs.ptr, xs.len, sep); }\n"
    "static const char *opo_str_join_list(OpoList xs, const char *sep){\n"
    "  return opo_str_join_n((const char**)xs.p, xs.len, sep); }\n"
    "static OpoSlice opo_str_split_lines(const char *s){\n"
    "  size_t cap=8, n=0; const char **v=(const char**)malloc(cap*sizeof(*v));\n"
    "  const char *p=s, *end=s+OPO_SLEN(s);\n"
    "  while (p < end){\n"
    "    const char *nl=(const char *)memchr(p,'\\n',(size_t)(end-p));\n"
    "    size_t seg = nl ? (size_t)(nl-p) : (size_t)(end-p);\n"
    "    size_t keep = (seg && p[seg-1]=='\\r') ? seg-1 : seg;\n"
    "    if (n==cap){ cap*=2; v=(const char**)realloc(v,cap*sizeof(*v)); }\n"
    "    v[n++]=opo_str_dup_n(p,keep);\n"
    "    if (!nl) break; p=nl+1;\n"
    "  }\n"
    "  OpoSlice r; r.ptr=v; r.len=n; return r; }\n"
    "typedef struct { int err; double value; } Res_toFloat;\n"
    "static Res_toFloat opo_str_toFloat(const char *s){\n"
    "  Res_toFloat r={1,0}; const char *p=s; int digits=0;\n"
    "  if (*p=='+'||*p=='-') p++;\n"
    "  while (*p>='0'&&*p<='9'){ p++; digits++; }\n"
    "  if (*p=='.'){ p++; while (*p>='0'&&*p<='9'){ p++; digits++; } }\n"
    "  if (!digits) return r;\n"
    "  if (*p=='e'||*p=='E'){ p++; if (*p=='+'||*p=='-') p++;\n"
    "    if (!(*p>='0'&&*p<='9')) return r; while (*p>='0'&&*p<='9') p++; }\n"
    "  if (p != s + OPO_SLEN(s)) return r;\n"
    "  double v=strtod(s,NULL);\n"
    "  if (v>1.7976931348623157e308 || v< -1.7976931348623157e308) return r;\n"
    "  r.err=0; r.value=v; return r; }\n"
    "\n";

/* comptime conditional compilation: replace each top-level `comp if` with the
 * items of the branch its (compile-time) condition selects. */
void codegen_lower_comptime(Node *root) {
  int changed = 1;
  while (changed) {
    changed = 0;
    int cap = root->nkids;
    for (int i = 0; i < root->nkids; i++)
      if (root->kids[i]->kind == ND_IF && (root->kids[i]->flags & F_COMP))
        cap += root->kids[i]->nkids; /* room for spliced branch items */
    Node **nk = malloc((size_t)(cap + 1) * sizeof(Node *));
    int nn = 0;
    for (int i = 0; i < root->nkids; i++) {
      Node *it = root->kids[i];
      if (it->kind == ND_IF && (it->flags & F_COMP)) {
        changed = 1;
        CTVal c = cteval(root, it->kids[0]);
        Node *branch = (c.ok && c.v) ? it->kids[1] : (it->nkids > 2 ? it->kids[2] : NULL);
        if (branch)
          for (int j = 0; j < branch->nkids; j++) nk[nn++] = branch->kids[j];
      } else {
        nk[nn++] = it;
      }
    }
    free(root->kids);
    root->kids = nk;
    root->nkids = nn;
    root->kid_cap = cap + 1;
  }
}

char *codegen_c(Node *root, Diagnostics *out) {
  Gen *g = calloc(1, sizeof(Gen));
  g->d = out;
  g->root = root;

  /* comptime conditional compilation, then generic specialization */
  codegen_lower_comptime(root);
  monomorphize(root);
  fill_field_defaults(root); /* omitted struct fields → default / zero (F26) */

  /* i128 / u128 / f16 would be computed in 64 bits: refuse before emitting */
  if (codegen_reject_wide_numerics(root, out)) { free(g); return NULL; }
  /* an attribute or `packed` this backend would ignore (F4) */
  if (codegen_reject_attrs(root, out, "code generation", 1)) { free(g); return NULL; }

  /* profile: `profile app` turns ARC on (§11a); default to app if unset */
  g->profile_app = 1;
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_PROFILE)
      g->profile_app = name_is(root->kids[i]->tok, "app");

  /* pre-pass: tables */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind == ND_FUNC && g->nfuncs >= 256) {
      unsupported(g, it->tok, "this many functions in one program");
    } else if (it->kind == ND_FUNC) {
      Node *ret = find_kid(it, ND_RET);
      FuncInfo *fi = &g->funcs[g->nfuncs++];
      fi->name = it->tok;
      fi->decl = it;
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
  /* `extend` blocks (after structs so we attach to existing holders) */
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_EXTEND) record_extend(g, root->kids[i]);
  collect_optionals(g, root);
  collect_errors(g, root);

  bemit(&g->out, g->profile_app ? "#define OPO_ARC 1\n" : "#define OPO_ARC 0\n");
  bemit(&g->out, RUNTIME);
  size_t lit_at = g->out.n; /* the literals' definitions go here, at the end */

  /* errors, plain enums and tag enums first — none of them holds another type.
   * Then struct, tagged-union and Opt_<T> bodies in dependency order: a struct
   * may hold a tagged union or an Opt_<T> by value, a payload may be a struct,
   * and Opt_<T> holds a T, so no fixed order works (a struct payload used to
   * emit `struct { Rect f0; }` before Rect existed). Result typedefs come last;
   * only function signatures name them. */
  gen_err_defs(g);
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_ENUM && is_plain_enum(root->kids[i]))
      gen_enum_def(g, root->kids[i]);
  for (int i = 0; i < g->ntagged; i++) gen_tagged_tag(g, &g->tagged[i]);
  gen_type_bodies(g, root);
  gen_struct_arc(g); /* release/retain the strings inside struct values */
  gen_res_defs(g);

  /* top-level declarations: `const NAME: T = literal` → a file-scope C const;
   * a top-level `var` is mutable, so it gets no const qualifier. An array or a
   * struct gets real storage (and, for an array, the {ptr,len} view over it) so
   * that indexing, `.len`, `for`-in and field access work on it exactly as they
   * do on a local — they used to be "a top-level const of this type". */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind != ND_VARDECL) continue;
    int mutable_global = (it->flags & F_VAR) != 0;
    Node *type = NULL, *init = NULL;
    for (int j = 0; j < it->nkids; j++) {
      NodeKind k = it->kids[j]->kind;
      if (k == ND_TYPE_NAME || k == ND_TYPE_PTR || k == ND_TYPE_OPTIONAL ||
          k == ND_TYPE_SLICE || k == ND_TYPE_ARRAY || k == ND_TYPE_MANYPTR)
        type = it->kids[j];
      else init = it->kids[j];
    }
    if (g->ngconst >= 64 || g->ngbind >= 64) {
      unsupported(g, it->tok, "this many top-level declarations");
      continue;
    }
    /* `const UART0: *volatile u32 = ptrFromInt(0x0900_0000)` (§15): an
     * integer constant cast to a pointer is a C address constant, so the
     * declaration needs no code at run time */
    if (type && (type->kind == ND_TYPE_PTR || type->kind == ND_TYPE_MANYPTR) && type->nkids) {
      Node *v = (init && init->kind == ND_CALL && init->kids[0]->kind == ND_IDENT &&
                 name_is(init->kids[0]->tok, "ptrFromInt") && call_argc(init) == 1)
                    ? call_arg_n(init, 0) : NULL;
      CTVal addr = v ? cteval(g->root, v) : (CTVal){0, 0, 0};
      if (init && !addr.ok) {
        unsupported(g, it->tok, "a top-level pointer whose value is not `ptrFromInt` of a constant");
        continue;
      }
      bemit(&g->out, "static ");
      emit_ctype(g, type);
      bemit(&g->out, mutable_global ? " " : " const ");
      bemit_tok(&g->out, it->tok);
      bemit(&g->out, " = (");
      emit_ctype(g, type);
      char nb[48];
      snprintf(nb, sizeof(nb), ")(uintptr_t)%lluULL;\n", (unsigned long long)addr.v);
      bemit(&g->out, nb);
      Node *pte = type->kids[0];
      int sp = type->kind == ND_TYPE_PTR && pte->kind == ND_TYPE_NAME &&
               (struct_find(g, pte->tok) || tagged_find(g, pte->tok));
      g->gbind[g->ngbind++] = (Binding){it->tok, TY_INT, sp ? pte->tok : (Token){0}, sp,
                                        (Token){0}, (Token){0}, 0, (Token){0}, type, 0, 0, 0, {0}};
      continue;
    }
    /* a C static initializer runs no code: a call, a collection constructor or
     * a reference to another object's value cannot be one. An integer that only
     * names other consts is folded below; everything else is reported. */
    int foldable = init && !const_init_ok(g, init, 0);
    CTVal folded = foldable ? cteval(g->root, init) : (CTVal){0, 0, 0};
    if (foldable && !folded.ok) {
      unsupported(g, it->tok,
                  "a top-level initializer that is not a compile-time constant");
      continue;
    }
    /* `const TABLE = [1, 2, 3]` / `var buf: [8]u8` — N elements of storage plus
     * a view over them. A `[]T` without a literal is an empty slice (§3). */
    long long alen = array_type_len(g, type);
    int is_seq = (type && (type->kind == ND_TYPE_ARRAY || type->kind == ND_TYPE_SLICE)) ||
                 (!type && init && init->kind == ND_ARRAYLIT);
    if (is_seq) {
      if (type && type->kind == ND_TYPE_ARRAY && !alen) {
        unsupported(g, it->tok, "a top-level array whose length is not a constant");
        continue;
      }
      if (init && init->kind != ND_ARRAYLIT) {
        unsupported(g, it->tok, "this value for a top-level array");
        continue;
      }
      Node *et = seq_elem_type(type);
      Token elem = (et && et->kind == ND_TYPE_NAME)
                       ? et->tok
                       : (init ? arraylit_elem(g, init) : (Token){0});
      long long n = alen ? alen : (init ? init->nkids : 0);
      if (init && n < init->nkids) {
        unsupported(g, it->tok, "more values than this array holds");
        continue;
      }
      if (n > 0) {
        /* the backing array is never const-qualified: `(void*)` into OpoSlice
         * would cast the qualifier away, and a `const`'s immutability is
         * enforced in sema (E0002), not by the C type */
        char st[48];
        snprintf(st, sizeof(st), "__gb%d", g->tmp++);
        bemit(&g->out, "static ");
        emit_elem_ctype(g, elem);
        bemit(&g->out, " ");
        bemit(&g->out, st);
        char nb[48];
        snprintf(nb, sizeof(nb), "[%lld] = ", n);
        bemit(&g->out, nb);
        if (init && init->nkids > 0) {
          bemit(&g->out, "{ ");
          for (int k = 0; k < init->nkids; k++) {
            if (k) bemit(&g->out, ", ");
            gen_expr(g, init->kids[k]);
          }
          bemit(&g->out, " }"); /* C zeroes every element the literal omits */
        } else {
          bemit(&g->out, "{0}");
        }
        bemit(&g->out, ";\nstatic OpoSlice ");
        bemit_tok(&g->out, it->tok);
        bemit(&g->out, " = { (void*)");
        bemit(&g->out, st);
        snprintf(nb, sizeof(nb), ", %lld };\n", n);
        bemit(&g->out, nb);
      } else {
        bemit(&g->out, "static OpoSlice ");
        bemit_tok(&g->out, it->tok);
        bemit(&g->out, " = {0};\n");
      }
      g->gbind[g->ngbind++] = (Binding){it->tok, TY_UNK, (Token){0}, 0,
                                        (Token){0}, elem, 0, (Token){0}, type, 0, 0, 0, {0}};
      continue;
    }
    /* a struct-typed global: `const R = Rect{ width: 3.0 }` (a file-scope
     * compound literal has static storage duration, so this is valid C) */
    Token sname = (type && type->kind == ND_TYPE_NAME && struct_find(g, type->tok))
                      ? type->tok
                      : (!type && init ? expr_struct_name(g, init) : (Token){0});
    if (sname.len && struct_find(g, sname)) {
      if (!init) {
        unsupported(g, it->tok, "a top-level struct declared without a value");
        continue;
      }
      bemit(&g->out, "static ");
      bemit_tok(&g->out, sname);
      bemit(&g->out, " ");
      bemit_tok(&g->out, it->tok);
      bemit(&g->out, " = ");
      gen_expr(g, init);
      bemit(&g->out, ";\n");
      g->gbind[g->ngbind++] =
          (Binding){it->tok, TY_UNK, sname, 0, (Token){0}, (Token){0}, 0, (Token){0}, NULL, 0, 0, 0, {0}};
      continue;
    }
    /* the storage type: an annotation wins, else infer it from the value, so
     * `const F = 1.5` is a double and not a long long that truncates it to 1 */
    Ty cty = type ? ty_from_typename(type) : (init ? infer(g, init) : TY_INT);
    if (cty == TY_UNK) cty = TY_INT;
    const char *ct = (type && type->kind == ND_TYPE_NAME) ? c_prim(type->tok) : NULL;
    /* a global of a type with no scalar C form here (a collection, an optional,
     * a tagged union) — say so rather than emit `long long R = (Rect){...}` */
    if (!ct && ((type && (type->kind != ND_TYPE_NAME || !c_prim(type->tok))) ||
                (!type && init &&
                 (init->kind == ND_STRUCTLIT || init->kind == ND_GENERIC)))) {
      unsupported(g, it->tok, "a top-level declaration of this type");
      continue;
    }
    if (!ct) ct = c_from_ty(cty);
    if (!ct) ct = "long long";
    /* `const char*` is already const-qualified — don't emit `const const` */
    bemit(&g->out, (mutable_global || strncmp(ct, "const ", 6) == 0)
                       ? "static "
                       : "static const ");
    bemit(&g->out, ct);
    bemit(&g->out, " ");
    bemit_tok(&g->out, it->tok);
    if (folded.ok) { /* `const B = A * 2` — the value, not a reference to A */
      char nb[32];
      snprintf(nb, sizeof(nb), " = %lldLL", folded.v);
      bemit(&g->out, nb);
    } else if (init) {
      bemit(&g->out, " = ");
      gen_expr(g, init);
    } else if (cty == TY_STR) {
      bemit(&g->out, " = "); /* zero-init (§3): the empty string, not NULL */
      gen_str_lit(g, "", 0);
    } else {
      bemit(&g->out, " = 0");
    }
    bemit(&g->out, ";\n");
    /* remember its type so references infer correctly (e.g. in format) */
    g->gconst[g->ngconst] = it->tok;
    g->gconst_nty[g->ngconst] = (type && type->kind == ND_TYPE_NAME) ? num_canon(type->tok) : (Token){0};
    g->gconst_ty[g->ngconst++] = cty;
  }
  bemit(&g->out, "\n");

  /* `@extern func` declarations (F34), ahead of anything that may call them */
  for (int i = 0; i < root->nkids; i++)
    if (codegen_is_extern_decl(root->kids[i])) gen_extern_decl(g, root->kids[i]);

  /* forward declarations: free funcs (non-main) + methods */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind == ND_FUNC && !name_is(it->tok, "main") && !codegen_is_extern_decl(it)) {
      gen_func_sig(g, it);
      for (int k = 0; k < it->nkids; k++) /* `@export("sym")`: the symbol is sym */
        if (attr_is(it->kids[k], "export")) {
          Token sym = export_symbol(it->kids[k]);
          bemit(&g->out, " __asm__(OPO_XSTR(__USER_LABEL_PREFIX__) \"");
          bemit_tok(&g->out, sym);
          bemit(&g->out, "\")");
        }
      bemit(&g->out, ";\n");
    } else if (it->kind == ND_STRUCT || it->kind == ND_EXTEND) {
      for (int j = 0; j < it->nkids; j++)
        if (it->kids[j]->kind == ND_FUNC) {
          gen_method_sig(g, it->tok, it->kids[j]);
          bemit(&g->out, ";\n");
        }
    }
  }
  bemit(&g->out, "\n");

  /* hoist lambdas assigned to locals into top-level static functions, after
   * the prototypes: a lambda that called a function of the program called an
   * undeclared one in clang */
  {
    LamScope ls = {.n = 0, .in_body = 0};
    collect_lambdas(g, root, &ls);
  }
  gen_lambda_defs(g);

  /* `go` thunks (argument structs + pthread trampolines) */
  gen_go_thunks(g, root);

  /* method definitions (struct methods + `extend` methods) */
  for (int i = 0; i < root->nkids; i++) {
    Node *it = root->kids[i];
    if (it->kind != ND_STRUCT && it->kind != ND_EXTEND) continue;
    for (int j = 0; j < it->nkids; j++) {
      Node *m = it->kids[j];
      if (m->kind != ND_FUNC) continue;
      Node *params = find_kid(m, ND_PARAMS);
      int self_ptr = 0;
      if (params && params->nkids > 0 && name_is(params->kids[0]->tok, "self")) {
        Node *pt = param_type(params->kids[0]);
        self_ptr = (pt && pt->kind == ND_TYPE_PTR);
      }
      if (has_ensures(m)) { gen_ensured(g, m, it->tok, self_ptr); continue; }
      seed_body(g, m, it->tok, self_ptr);
      gen_method_sig(g, it->tok, m);
      gen_body(g, m);
    }
  }

  /* free function definitions (an `@extern` one is defined elsewhere) */
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind == ND_FUNC && !name_is(root->kids[i]->tok, "main") &&
        !codegen_is_extern_decl(root->kids[i]))
      gen_free_func(g, root->kids[i]);

  /* test blocks → test functions */
  int ntests = 0, nfuzz = 0, has_main = 0;
  for (int i = 0; i < root->nkids; i++) {
    if (root->kids[i]->kind == ND_TEST) gen_test_func(g, root->kids[i], ntests++);
    else if (root->kids[i]->kind == ND_FUZZ) nfuzz++;
    else if (root->kids[i]->kind == ND_FUNC && name_is(root->kids[i]->tok, "main"))
      has_main = 1;
  }
  /* the runner `main` is synthesized in test mode, and for a file with tests
   * or fuzz targets and no `main` of its own */
  int runner = g_test_mode || (!has_main && ntests + nfuzz > 0);
  /* fuzz targets → functions of their input; only the runner calls them, so
   * only it compiles them (a program's `main` never did) */
  if (runner)
    for (int i = 0, k = 0; i < root->nkids; i++)
      if (root->kids[i]->kind == ND_FUZZ) gen_fuzz_func(g, root->kids[i], k++);

  /* user main, if any (skipped in test mode so the runner owns `main`) */
  if (!g_test_mode)
    for (int i = 0; i < root->nkids; i++)
      if (root->kids[i]->kind == ND_FUNC && name_is(root->kids[i]->tok, "main"))
        gen_free_func(g, root->kids[i]);

  /* `opo test` of a file with no tests says so (it failed to link: no main) */
  if (g_test_mode && ntests + nfuzz == 0)
    bemit(&g->out, "int main(void) {\n  printf(\"no tests to run\\n\");\n  return 0;\n}\n");
  /* the runner: each test, and each fuzz target, in source order */
  else if (runner) {
    bemit(&g->out, k_test_runtime);
    if (nfuzz) bemit(&g->out, k_fuzz_runtime);
    bemit(&g->out, "int main(void) {\n  int __fail = 0;\n");
    int kt = 0, kf = 0;
    for (int i = 0; i < root->nkids; i++) {
      int fz = root->kids[i]->kind == ND_FUZZ;
      if (root->kids[i]->kind != ND_TEST && !fz) continue;
      char line[128];
      Token nm = root->kids[i]->tok; /* the quoted test name */
      /* the name is passed as an ARGUMENT, never as the format string — a test
         named "…%s…" would otherwise read garbage off the varargs list */
      if (fz)
        snprintf(line, sizeof(line),
                 "  if (opo_run_fuzz(opo_fuzz_%d)) { fprintf(stderr, \"FAIL %%s\\n\", ", kf++);
      else
        snprintf(line, sizeof(line),
                 "  if (opo_run_test(opo_test_%d)) { fprintf(stderr, \"FAIL %%s\\n\", ", kt++);
      bemit(&g->out, line);
      bemit_strlit(&g->out, nm);
      bemit(&g->out, fz ? "); __fail++; }\n  else printf(\"ok   %s (fuzz: %d inputs)\\n\", "
                        : "); __fail++; }\n  else printf(\"ok   %s\\n\", ");
      bemit_strlit(&g->out, nm);
      bemit(&g->out, fz ? ", OPO_FUZZ_N);\n" : ");\n");
    }
    bemit(&g->out,
          "  fflush(stdout);\n"
          "  if (__fail) { fprintf(stderr, \"%d test(s) failed\\n\", __fail); return 1; }\n"
          "  printf(\"all %d tests passed\\n\", " );
    char cnt[16];
    snprintf(cnt, sizeof(cnt), "%d);\n", ntests + nfuzz);
    bemit(&g->out, cnt);
    bemit(&g->out, "  return 0;\n}\n");
  }

  buf_insert(&g->out, lit_at, g->lits.s ? g->lits.s : "", g->lits.n);
  char *result = g->out.s;
  int had_errors = out->error_count > 0;
  free(g);
  if (had_errors) { free(result); return NULL; }
  return result;
}
