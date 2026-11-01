#include "macho.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* growable byte buffer                                                 */
/* ------------------------------------------------------------------ */

typedef struct { unsigned char *b; size_t n, cap; } Bytes;
static void bgrow(Bytes *o, size_t extra) {
  if (o->n + extra > o->cap) {
    while (o->n + extra > o->cap) o->cap = o->cap ? o->cap * 2 : 4096;
    o->b = realloc(o->b, o->cap);
  }
}
static void b8(Bytes *o, unsigned v) { bgrow(o, 1); o->b[o->n++] = (unsigned char)(v & 0xff); }
static void b16(Bytes *o, unsigned v) { b8(o, v); b8(o, v >> 8); }
static void b32(Bytes *o, uint32_t v) { b8(o, v); b8(o, v >> 8); b8(o, v >> 16); b8(o, v >> 24); }
static void b64(Bytes *o, uint64_t v) { b32(o, (uint32_t)v); b32(o, (uint32_t)(v >> 32)); }
static void bpad(Bytes *o, size_t to) { while (o->n < to) b8(o, 0); }

/* ------------------------------------------------------------------ */
/* assembler tables                                                    */
/* ------------------------------------------------------------------ */

/* The longest label or symbol name accepted, plus one. A longer one is refused
 * by name: cutting it short could make two names collide and bind a reference
 * to the wrong one. The tables keep each name on the heap at its own length;
 * NAMEMAX bounds only the buffers a line is split into. It was 256, so a
 * function name past about 250 characters, which clang links, was refused. */
#define NAMEMAX 4096
#define NAMEMAX_STR "4095"

typedef struct { char *name; int sect; /* 1=text 2=cstr 3=data */ uint64_t off; int global; } Label;
typedef struct { uint32_t addr; char *sym; int type; int pcrel; } Reloc; /* type: 2 B26,3 PAGE21,4 PAGEOFF12 */
/* a branch to a local label, patched once every label offset is known.
 * kind: 'b' B, 'c' B.cond, 'z' CBZ, 'n' CBNZ */
typedef struct { uint32_t addr; int kind; int cond; int rt; int sf; char *target; } Branch;

static char *xstrdup(const char *s) {
  size_t n = strlen(s) + 1;
  char *d = malloc(n);
  memcpy(d, s, n);
  return d;
}

typedef struct {
  Bytes text, cstr, data;
  Label *labels; int nlabels, caplabels;
  Reloc *relocs; int nrelocs, caprelocs;     /* __text relocations */
  Reloc *drelocs; int ndrelocs, capdrelocs;  /* __data relocations (.quad of a label) */
  Branch *branches; int nbr, capbr;
  int text_align; /* the largest .p2align in __text (0 = none past 4 bytes) */
  int failed;
} Asm;

static void asm_free(Asm *a) {
  for (int i = 0; i < a->nlabels; i++) free(a->labels[i].name);
  for (int i = 0; i < a->nrelocs; i++) free(a->relocs[i].sym);
  for (int i = 0; i < a->ndrelocs; i++) free(a->drelocs[i].sym);
  for (int i = 0; i < a->nbr; i++) free(a->branches[i].target);
  free(a->text.b); free(a->cstr.b); free(a->data.b);
  free(a->labels); free(a->relocs); free(a->drelocs); free(a->branches);
  free(a);
}

/* grow a table by one slot; returns the new element */
#define PUSH(arr, n, cap) \
  (((n) >= (cap) ? ((cap) = (cap) ? (cap) * 2 : 64, (arr) = realloc((arr), sizeof(*(arr)) * (size_t)(cap))) : 0), \
   memset(&(arr)[(n)], 0, sizeof(*(arr))), &(arr)[(n)++])

/* Every refusal goes through here: the line it could not encode and why. The
 * first one is reported; any failure makes the whole object fail, so nothing
 * half-encoded is ever written. */
static void failr(Asm *a, const char *line, const char *why) {
  int len = (int)strlen(line), cut = len > 300; /* a line with a huge name: its start */
  if (!a->failed)
    fprintf(stderr, "opo: native object emitter can't encode: %.*s%s (%s)\n", cut ? 300 : len, line,
            cut ? "..." : "", why);
  a->failed = 1;
}

static Label *find_label(Asm *a, const char *name) {
  for (int i = 0; i < a->nlabels; i++)
    if (strcmp(a->labels[i].name, name) == 0) return &a->labels[i];
  return NULL;
}

/* a symbol name: letters, digits, `_`, `.` and `$`, not starting with a digit */
static int valid_name(const char *s, size_t len) {
  if (len == 0 || len >= NAMEMAX) return 0;
  if (s[0] >= '0' && s[0] <= '9') return 0;
  for (size_t i = 0; i < len; i++) {
    char c = s[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
          c == '_' || c == '.' || c == '$'))
      return 0;
  }
  return 1;
}

static void add_label(Asm *a, const char *line, const char *name, int sect, uint64_t off) {
  if (strlen(name) >= NAMEMAX) { failr(a, line, "a label name longer than " NAMEMAX_STR " characters"); return; }
  if (!valid_name(name, strlen(name))) { failr(a, line, "bad label name"); return; }
  if (find_label(a, name)) { failr(a, line, "label defined twice"); return; }
  Label *l = PUSH(a->labels, a->nlabels, a->caplabels);
  l->name = xstrdup(name);
  l->sect = sect; l->off = off; l->global = 0;
}

/* ------------------------------------------------------------------ */
/* operand parsing — exact, so anything unexpected is refused          */
/* ------------------------------------------------------------------ */

#define MAXOPS 6
#define OPLEN (NAMEMAX + 32)
typedef struct { char op[MAXOPS][OPLEN]; int n; } Ops;

/* copy s[0..len) without its surrounding blanks; a result too long for `cap`
 * comes back empty, which every caller rejects, rather than cut short */
static void trim_into(char *dst, size_t cap, const char *s, size_t len) {
  while (len && (*s == ' ' || *s == '\t')) { s++; len--; }
  while (len && (s[len - 1] == ' ' || s[len - 1] == '\t')) len--;
  if (len >= cap) len = 0;
  memcpy(dst, s, len); dst[len] = 0;
}

/* split at top-level commas (a comma inside [ ] belongs to the memory operand).
 * Returns 0 for too many operands or one too long to hold. */
static int split_ops(const char *s, Ops *o) {
  o->n = 0;
  while (*s == ' ' || *s == '\t') s++;
  if (!*s) return 1;
  int depth = 0;
  const char *start = s;
  for (const char *p = s;; p++) {
    if (*p == '[') depth++;
    if (*p == ']') depth--;
    if ((*p == ',' && depth == 0) || *p == 0) {
      if (o->n >= MAXOPS || (size_t)(p - start) >= OPLEN) return 0;
      trim_into(o->op[o->n], OPLEN, start, (size_t)(p - start));
      if (!o->op[o->n][0]) return 0;
      o->n++;
      if (!*p) break;
      start = p + 1;
    }
  }
  return depth == 0;
}

typedef struct {
  int n;  /* 0..31 */
  char k; /* 'x' / 'w' general purpose, 'd' / 's' floating point */
  int sp; /* sp / wsp (n == 31) */
  int zr; /* xzr / wzr (n == 31) */
} Reg;

static int parse_reg(const char *t, Reg *r) {
  memset(r, 0, sizeof(*r));
  if (!strcmp(t, "sp"))  { r->n = 31; r->k = 'x'; r->sp = 1; return 1; }
  if (!strcmp(t, "wsp")) { r->n = 31; r->k = 'w'; r->sp = 1; return 1; }
  if (!strcmp(t, "xzr")) { r->n = 31; r->k = 'x'; r->zr = 1; return 1; }
  if (!strcmp(t, "wzr")) { r->n = 31; r->k = 'w'; r->zr = 1; return 1; }
  size_t len = strlen(t);
  if (len < 2 || len > 3) return 0;
  char k = t[0];
  if (k != 'x' && k != 'w' && k != 'd' && k != 's') return 0;
  if (len == 3 && t[1] == '0') return 0;
  int v = 0;
  for (size_t i = 1; i < len; i++) {
    if (t[i] < '0' || t[i] > '9') return 0;
    v = v * 10 + (t[i] - '0');
  }
  if ((k == 'x' || k == 'w') ? v > 30 : v > 31) return 0;
  r->n = v; r->k = k;
  return 1;
}
/* a general-purpose register; `sp_ok` / `zr_ok` say whether register 31 may be
 * the stack pointer / the zero register in this operand position */
static int gpr(const char *t, Reg *r, int sp_ok, int zr_ok) {
  if (!parse_reg(t, r) || (r->k != 'x' && r->k != 'w')) return 0;
  if (r->sp && !sp_ok) return 0;
  if (r->zr && !zr_ok) return 0;
  return 1;
}
static int fpr(const char *t, Reg *r, char k) { return parse_reg(t, r) && r->k == k; }
static uint32_t sf(Reg r) { return r.k == 'x' ? 0x80000000u : 0; }

/* "#<int>" exactly: decimal or 0x hex, optionally negative */
static int parse_imm(const char *t, long long *v) {
  if (t[0] != '#') return 0;
  const char *s = t + 1;
  if (!*s) return 0;
  char *end;
  errno = 0;
  long long x = strtoll(s, &end, 0);
  if (errno || end == s || *end) return 0;
  *v = x;
  return 1;
}
/* "<kind> #<int>", e.g. "lsl #12" */
static int parse_shift(const char *t, const char *kind, long long *amt) {
  size_t k = strlen(kind);
  if (strncmp(t, kind, k) != 0) return 0;
  t += k;
  if (*t != ' ' && *t != '\t') return 0;
  while (*t == ' ' || *t == '\t') t++;
  return parse_imm(t, amt);
}
/* "<name><suffix>" exactly, e.g. "Lstr3@PAGEOFF" */
static int sym_suffix(const char *t, const char *suffix, char *out) {
  size_t tl = strlen(t), sl = strlen(suffix);
  if (tl <= sl || strcmp(t + tl - sl, suffix) != 0) return 0;
  if (!valid_name(t, tl - sl)) return 0;
  memcpy(out, t, tl - sl); out[tl - sl] = 0;
  return 1;
}

/* condition code number for a mnemonic suffix like "ge","lt","eq" */
static int cond_code(const char *c) {
  const char *n[] = {"eq","ne","cs","cc","mi","pl","vs","vc","hi","ls","ge","lt","gt","le","al"};
  const char *alt[] = {"","","hs","lo","","","","","","","","","","",""};
  for (int i = 0; i < 15; i++)
    if (strcmp(c, n[i]) == 0 || (alt[i][0] && strcmp(c, alt[i]) == 0)) return i;
  return -1;
}

/* a system register the bare-metal boot stub names, as MSR/MRS's bits 20:5
 * (o0 = op0 - 2, op1, CRn, CRm, op2). Any other name is refused: guessing its
 * numbers would write some other register. */
static int sysreg(const char *t, uint32_t *bits) {
  static const struct { const char *name; uint32_t op0, op1, crn, crm, op2; } r[] = {
      {"cpacr_el1", 3, 0, 1, 0, 2}, /* FPEN: the FP/SIMD unit on */
      {"vbar_el1", 3, 0, 12, 0, 0}, /* the exception vector base */
      {"esr_el1", 3, 0, 5, 2, 0},   /* why the exception was taken */
      {"elr_el1", 3, 0, 4, 0, 1},   /* where it was taken */
  };
  for (size_t i = 0; i < sizeof(r) / sizeof(r[0]); i++)
    if (!strcmp(t, r[i].name)) {
      *bits = ((r[i].op0 - 2) << 19) | (r[i].op1 << 16) | (r[i].crn << 12) | (r[i].crm << 8) | (r[i].op2 << 5);
      return 1;
    }
  return 0;
}

/* A memory operand: "[Xn]", "[Xn, #imm]", "[Xn, #imm]!", or "[Xn, Xm{, lsl #s}]";
 * a post-index immediate is the next top-level operand. */
typedef struct {
  Reg base;
  long long off; /* immediate offset (0 when absent) */
  int mode;      /* 0 offset, 1 pre-index, 2 post-index */
  int has_idx;   /* register offset */
  Reg idx;
  int has_lsl;
  long long lsl;
} Mem;

/* parse operands[at] (and a post-index operands[at+1]); returns 0 if malformed */
static int parse_mem(Ops *o, int at, Mem *m) {
  memset(m, 0, sizeof(*m));
  if (at >= o->n) return 0;
  const char *t = o->op[at];
  size_t len = strlen(t);
  if (t[0] != '[') return 0;
  int pre = 0;
  if (len >= 2 && t[len - 1] == '!') { pre = 1; len--; }
  if (len < 3 || t[len - 1] != ']') return 0;
  Ops in;
  char inner[OPLEN];
  trim_into(inner, sizeof(inner), t + 1, len - 2);
  if (!split_ops(inner, &in) || in.n < 1 || in.n > 3) return 0;
  if (!gpr(in.op[0], &m->base, 1, 0) || m->base.k != 'x') return 0;
  if (in.n >= 2) {
    if (in.op[1][0] == '#') {
      if (in.n != 2 || !parse_imm(in.op[1], &m->off)) return 0;
    } else {
      if (pre || !gpr(in.op[1], &m->idx, 0, 0) || m->idx.k != 'x') return 0;
      m->has_idx = 1;
      if (in.n == 3) {
        if (!parse_shift(in.op[2], "lsl", &m->lsl)) return 0;
        m->has_lsl = 1;
      }
    }
  }
  if (pre) {
    if (in.n != 2 || m->has_idx) return 0;
    m->mode = 1;
  }
  if (at + 1 < o->n) { /* post-index: "[Xn], #imm" */
    if (pre || in.n != 1 || at + 2 != o->n || !parse_imm(o->op[at + 1], &m->off)) return 0;
    m->mode = 2;
  }
  return 1;
}

/* the AND-immediate bits (N, immr, imms) for a mask of k consecutive low ones —
 * 0xff, 0xffff, 0xffffffff …, which is every mask the backends emit (they narrow
 * an unsigned value to its width). Any other bit pattern would need the general
 * logical-immediate encoder, so it fails loudly instead. */
static int low_ones_imm(unsigned long long v, int is64, uint32_t *bits) {
  if (v == 0 || v == ~0ULL) return 0;
  if ((v & (v + 1)) != 0) return 0; /* not 0b0…01…1 */
  int k = 0;
  while (v) { v >>= 1; k++; }
  if (!is64 && k >= 32) return 0;
  *bits = (is64 ? (1u << 22) : 0) | ((uint32_t)(k - 1) << 10);
  return 1;
}

/* ------------------------------------------------------------------ */
/* instruction encoders                                                */
/* ------------------------------------------------------------------ */

static void add_reloc(Asm *a, const char *sym, int type, int pcrel) {
  Reloc *r = PUSH(a->relocs, a->nrelocs, a->caprelocs);
  r->addr = (uint32_t)a->text.n;
  r->sym = xstrdup(sym);
  r->type = type; r->pcrel = pcrel;
}

#define OUT(word) do { b32(&a->text, (word)); return; } while (0)
#define BAD(why) do { failr(a, line, (why)); return; } while (0)

/* one load/store of a single register (ldr/str/ldrb/strb). `size` is the
 * access size in bytes: it scales the unsigned offset and picks the encoding. */
static void enc_ldst(Asm *a, const char *line, Ops *o, int isldr, int byte) {
  Reg t;
  if (o->n < 2 || !parse_reg(o->op[0], &t) || t.sp) BAD("bad transfer register");
  int size;
  uint32_t uoff, pre, post, roff; /* unsigned-offset, pre/post-index and register-offset bases */
  if (byte == 2) { /* ldrh/strh: a pointer to a 16-bit pointee (F2) */
    if (t.k != 'w') BAD("ldrh/strh take a W register");
    size = 2;
    uoff = isldr ? 0x79400000u : 0x79000000u;
    pre  = isldr ? 0x78400C00u : 0x78000C00u;
    post = isldr ? 0x78400400u : 0x78000400u;
    roff = 0; /* not emitted: refused below */
  } else if (byte) {
    if (t.k != 'w') BAD("ldrb/strb take a W register");
    size = 1;
    uoff = isldr ? 0x39400000u : 0x39000000u;
    pre  = isldr ? 0x38400C00u : 0x38000C00u;
    post = isldr ? 0x38400400u : 0x38000400u;
    roff = 0; /* not emitted: refused below */
  } else if (t.k == 'x') {
    size = 8;
    uoff = isldr ? 0xF9400000u : 0xF9000000u;
    pre  = isldr ? 0xF8400C00u : 0xF8000C00u;
    post = isldr ? 0xF8400400u : 0xF8000400u;
    roff = isldr ? 0xF8606800u : 0xF8206800u;
  } else if (t.k == 'w') {
    size = 4;
    uoff = isldr ? 0xB9400000u : 0xB9000000u;
    pre  = isldr ? 0xB8400C00u : 0xB8000C00u;
    post = isldr ? 0xB8400400u : 0xB8000400u;
    roff = isldr ? 0xB8606800u : 0xB8206800u;
  } else if (t.k == 'd') {
    size = 8;
    uoff = isldr ? 0xFD400000u : 0xFD000000u;
    pre  = isldr ? 0xFC400C00u : 0xFC000C00u;
    post = isldr ? 0xFC400400u : 0xFC000400u;
    roff = isldr ? 0xFC606800u : 0xFC206800u;
  } else if (t.k == 's') { /* an f32 pointee, read and written in single precision */
    size = 4;
    uoff = isldr ? 0xBD400000u : 0xBD000000u;
    pre  = isldr ? 0xBC400C00u : 0xBC000C00u;
    post = isldr ? 0xBC400400u : 0xBC000400u;
    roff = isldr ? 0xBC606800u : 0xBC206800u;
  } else {
    BAD("only X, W, D and S transfer registers are encoded");
  }
  Mem m;
  if (!parse_mem(o, 1, &m)) BAD("memory operand must be [Xn], [Xn, #imm], [Xn, #imm]!, [Xn], #imm or [Xn, Xm{, lsl #s}]");
  uint32_t rt = (uint32_t)t.n, rn = (uint32_t)m.base.n;
  if (m.has_idx) {
    if (!roff) BAD("register offset not supported for byte loads/stores");
    int sh = size == 8 ? 3 : 2;
    if (m.has_lsl && m.lsl != sh) BAD("index shift must equal the access size");
    OUT(roff | (m.has_lsl ? 0x1000u : 0) | ((uint32_t)m.idx.n << 16) | (rn << 5) | rt);
  }
  if (m.mode == 0) {
    if (m.off < 0 || m.off % size != 0 || m.off / size > 4095)
      BAD("offset out of range for an unsigned scaled immediate");
    OUT(uoff | ((uint32_t)(m.off / size) << 10) | (rn << 5) | rt);
  }
  if (m.off < -256 || m.off > 255) BAD("pre/post-index offset out of range [-256, 255]");
  if (!m.base.sp && m.base.n == t.n && t.k != 'd') BAD("writeback to the transfer register");
  OUT((m.mode == 1 ? pre : post) | (((uint32_t)m.off & 0x1ff) << 12) | (rn << 5) | rt);
}

static void enc_pair(Asm *a, const char *line, Ops *o, int isldp) {
  Reg t1, t2;
  if (o->n < 3 || !gpr(o->op[0], &t1, 0, 0) || !gpr(o->op[1], &t2, 0, 0) ||
      t1.k != 'x' || t2.k != 'x')
    BAD("ldp/stp take two X registers");
  if (isldp && t1.n == t2.n) BAD("ldp into the same register twice");
  Mem m;
  if (!parse_mem(o, 2, &m) || m.has_idx) BAD("memory operand must be [Xn{, #imm}]{!} or [Xn], #imm");
  if (m.off % 8 != 0 || m.off < -512 || m.off > 504)
    BAD("offset must be a multiple of 8 in [-512, 504]");
  if (m.mode != 0 && !m.base.sp && (m.base.n == t1.n || m.base.n == t2.n))
    BAD("writeback to a transfer register");
  uint32_t base;
  if (m.mode == 1) base = isldp ? 0xA9C00000u : 0xA9800000u;      /* pre-index */
  else if (m.mode == 2) base = isldp ? 0xA8C00000u : 0xA8800000u; /* post-index */
  else base = isldp ? 0xA9400000u : 0xA9000000u;                  /* signed offset */
  OUT(base | (((uint32_t)(m.off / 8) & 0x7f) << 15) | ((uint32_t)t2.n << 10) |
      ((uint32_t)m.base.n << 5) | (uint32_t)t1.n);
}

/* three same-width registers, none of them sp (31 is the zero register) */
static int gpr3(Ops *o, Reg *d, Reg *n, Reg *m) {
  return o->n == 3 && gpr(o->op[0], d, 0, 1) && gpr(o->op[1], n, 0, 1) && gpr(o->op[2], m, 0, 1) &&
         d->k == n->k && n->k == m->k;
}

/* the cbz/cbnz/b/b.cond family: record the branch, emit a placeholder for pass 3 */
static void enc_branch(Asm *a, const char *line, Ops *o, int kind, int cond) {
  Reg rt = {0};
  const char *tgt;
  if (kind == 'z' || kind == 'n') {
    if (o->n != 2 || !gpr(o->op[0], &rt, 0, 1)) BAD("cbz/cbnz take a register and a label");
    tgt = o->op[1];
  } else {
    if (o->n != 1) BAD("branch takes one label");
    tgt = o->op[0];
  }
  if (!valid_name(tgt, strlen(tgt))) BAD("bad branch target");
  Label *l = find_label(a, tgt);
  if (!l) BAD("branch to an undefined label");
  if (l->sect != 1) BAD("branch to a label outside __text");
  Branch *br = PUSH(a->branches, a->nbr, a->capbr);
  br->addr = (uint32_t)a->text.n;
  br->kind = kind; br->cond = cond; br->rt = rt.n; br->sf = rt.k == 'x';
  br->target = xstrdup(tgt);
  OUT(0);
}

/* encode one instruction line (already past the leading tab). text.n is the
 * address of this instruction. Appends 4 bytes to text (+ maybe a reloc). */
static void encode(Asm *a, const char *line) {
  char mn[16] = {0};
  const char *p = line;
  int i = 0;
  while (*p && *p != ' ' && *p != '\t') { if (i >= 15) BAD("unknown mnemonic"); mn[i++] = *p++; }
  mn[i] = 0;
  Ops o;
  if (!split_ops(p, &o))
    BAD(strlen(p) >= OPLEN ? "an operand longer than " NAMEMAX_STR " characters (a symbol name?)" : "malformed operands");
  Reg d, n, m;
  long long v;

  if (!strcmp(mn, "ret")) {
    if (o.n == 0) OUT(0xD65F03C0u);
    if (o.n == 1 && gpr(o.op[0], &n, 0, 0) && n.k == 'x') OUT(0xD65F0000u | ((uint32_t)n.n << 5));
    BAD("ret takes no operand or an X register");
  }

  if (!strcmp(mn, "mov")) {
    if (o.n != 2) BAD("mov takes two operands");
    if (o.op[1][0] == '#') { /* MOVZ / MOVN */
      if (!gpr(o.op[0], &d, 0, 0) || !parse_imm(o.op[1], &v)) BAD("bad mov immediate");
      if (v >= 0 && v <= 0xffff) OUT(0x52800000u | sf(d) | ((uint32_t)v << 5) | (uint32_t)d.n);
      if (v < 0 && v >= -65536) OUT(0x12800000u | sf(d) | ((uint32_t)(~v & 0xffff) << 5) | (uint32_t)d.n);
      BAD("mov immediate out of range [-65536, 65535] (build it with movz/movk)");
    }
    if (!gpr(o.op[0], &d, 1, 1) || !gpr(o.op[1], &n, 1, 1) || d.k != n.k) BAD("bad mov registers");
    if (d.sp || n.sp) { /* mov to/from sp → ADD Rd, Rn, #0 */
      if (d.zr || n.zr) BAD("mov between sp and the zero register");
      OUT(0x11000000u | sf(d) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
    }
    OUT(0x2A0003E0u | sf(d) | ((uint32_t)n.n << 16) | (uint32_t)d.n); /* ORR Rd, ZR, Rn */
  }

  if (!strcmp(mn, "add") || !strcmp(mn, "sub")) {
    int isadd = mn[0] == 'a';
    if (o.n < 3 || o.n > 4) BAD("add/sub take three or four operands");
    char lbl[NAMEMAX];
    if (strstr(o.op[2], "@PAGEOFF")) { /* add Rd, Rn, label@PAGEOFF */
      if (!isadd || o.n != 3 || !gpr(o.op[0], &d, 1, 0) || !gpr(o.op[1], &n, 1, 0) ||
          d.k != 'x' || n.k != 'x' || !sym_suffix(o.op[2], "@PAGEOFF", lbl))
        BAD("bad @PAGEOFF operand");
      add_reloc(a, lbl, 4, 0);
      OUT(0x91000000u | ((uint32_t)n.n << 5) | (uint32_t)d.n); /* ADD imm, imm=0 */
    }
    if (o.op[2][0] == '#') { /* ADD/SUB (immediate): sp allowed, no zero register */
      if (!gpr(o.op[0], &d, 1, 0) || !gpr(o.op[1], &n, 1, 0) || d.k != n.k || !parse_imm(o.op[2], &v))
        BAD("bad add/sub immediate operands");
      uint32_t sh = 0;
      if (o.n == 4) {
        long long amt;
        if (!parse_shift(o.op[3], "lsl", &amt) || (amt != 0 && amt != 12)) BAD("immediate shift must be lsl #0 or lsl #12");
        sh = amt == 12;
      }
      if (v < 0 || v > 4095) BAD("immediate out of range [0, 4095]");
      OUT((isadd ? 0x11000000u : 0x51000000u) | sf(d) | (sh << 22) | ((uint32_t)v << 10) |
          ((uint32_t)n.n << 5) | (uint32_t)d.n);
    }
    /* shifted-register form: add Rd, Rn, Rm{, lsl #imm}. `add x0, x1, x0, lsl #3`
     * scales a slice index; dropping the shift used to leave the wrong address
     * behind with no complaint. */
    if (!gpr(o.op[0], &d, 0, 1) || !gpr(o.op[1], &n, 0, 1) || !gpr(o.op[2], &m, 0, 1) ||
        d.k != n.k || n.k != m.k)
      BAD("bad add/sub register operands (sp needs the extended-register form)");
    uint32_t imm6 = 0;
    if (o.n == 4) {
      long long amt;
      if (!parse_shift(o.op[3], "lsl", &amt)) BAD("only an lsl shift is encoded");
      if (amt < 0 || amt > (d.k == 'x' ? 63 : 31)) BAD("shift amount out of range");
      imm6 = (uint32_t)amt;
    }
    OUT((isadd ? 0x0B000000u : 0x4B000000u) | sf(d) | ((uint32_t)m.n << 16) | (imm6 << 10) |
        ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }

  if (!strcmp(mn, "adrp")) { /* adrp Rd, label@PAGE */
    char lbl[NAMEMAX];
    if (o.n != 2 || !gpr(o.op[0], &d, 0, 0) || d.k != 'x' || !sym_suffix(o.op[1], "@PAGE", lbl))
      BAD("adrp takes an X register and label@PAGE");
    add_reloc(a, lbl, 3, 1);
    OUT(0x90000000u | (uint32_t)d.n);
  }

  if (!strcmp(mn, "strb") || !strcmp(mn, "ldrb")) { enc_ldst(a, line, &o, mn[0] == 'l', 1); return; }
  if (!strcmp(mn, "strh") || !strcmp(mn, "ldrh")) { enc_ldst(a, line, &o, mn[0] == 'l', 2); return; }
  if (!strcmp(mn, "str") || !strcmp(mn, "ldr")) { enc_ldst(a, line, &o, mn[0] == 'l', 0); return; }
  if (!strcmp(mn, "stp") || !strcmp(mn, "ldp")) { enc_pair(a, line, &o, mn[0] == 'l'); return; }

  if (!strcmp(mn, "mul")) { /* MADD Rd,Rn,Rm,ZR */
    if (!gpr3(&o, &d, &n, &m)) BAD("bad mul operands");
    OUT(0x1B007C00u | sf(d) | ((uint32_t)m.n << 16) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }
  /* the high half of a 64x64 product — how the overflow check on `*` sees the
     bits that do not fit in the low word */
  if (!strcmp(mn, "smulh") || !strcmp(mn, "umulh")) {
    if (!gpr3(&o, &d, &n, &m) || d.k != 'x') BAD("smulh/umulh take three X registers");
    OUT((mn[0] == 's' ? 0x9B407C00u : 0x9BC07C00u) | ((uint32_t)m.n << 16) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }
  if (!strcmp(mn, "msub")) { /* MSUB Rd,Rn,Rm,Ra */
    Reg ra;
    if (o.n != 4 || !gpr(o.op[0], &d, 0, 1) || !gpr(o.op[1], &n, 0, 1) || !gpr(o.op[2], &m, 0, 1) ||
        !gpr(o.op[3], &ra, 0, 1) || d.k != n.k || n.k != m.k || m.k != ra.k)
      BAD("bad msub operands");
    OUT(0x1B008000u | sf(d) | ((uint32_t)m.n << 16) | ((uint32_t)ra.n << 10) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }
  if (!strcmp(mn, "sdiv") || !strcmp(mn, "udiv")) {
    if (!gpr3(&o, &d, &n, &m)) BAD("bad divide operands");
    OUT((mn[0] == 's' ? 0x1AC00C00u : 0x1AC00800u) | sf(d) | ((uint32_t)m.n << 16) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }
  /* sign-extend a narrow value to 64 bits: SXTB/SXTH/SXTW are SBFM Xd,Xn,#0,#N */
  if (!strcmp(mn, "sxtb") || !strcmp(mn, "sxth") || !strcmp(mn, "sxtw")) {
    if (o.n != 2 || !gpr(o.op[0], &d, 0, 0) || !gpr(o.op[1], &n, 0, 0) || d.k != 'x' || n.k != 'w')
      BAD("sxt* take an X destination and a W source");
    uint32_t imms = mn[3] == 'b' ? 7u : mn[3] == 'h' ? 15u : 31u;
    OUT(0x93400000u | (imms << 10) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }
  if (!strcmp(mn, "and") || !strcmp(mn, "orr") || !strcmp(mn, "eor")) {
    if (o.n == 3 && o.op[2][0] == '#') { /* and Xd, Xn, #mask — narrowing an unsigned value */
      uint32_t enc;
      if (strcmp(mn, "and") || !gpr(o.op[0], &d, 0, 0) || !gpr(o.op[1], &n, 0, 0) || d.k != n.k ||
          !parse_imm(o.op[2], &v) || v <= 0 || !low_ones_imm((unsigned long long)v, d.k == 'x', &enc))
        BAD("only and with a low-ones mask is encoded");
      OUT(0x12000000u | sf(d) | enc | ((uint32_t)n.n << 5) | (uint32_t)d.n);
    }
    if (!gpr3(&o, &d, &n, &m)) BAD("bad logical operands");
    uint32_t base = 0x2A000000u;                      /* orr */
    if (!strcmp(mn, "and")) base = 0x0A000000u;
    else if (!strcmp(mn, "eor")) base = 0x4A000000u;
    OUT(base | sf(d) | ((uint32_t)m.n << 16) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }
  /* register-form variable shifts: LSLV / LSRV / ASRV. Only the register form is
     emitted today; an immediate would need UBFM and must fail loudly. */
  if (!strcmp(mn, "lsl") || !strcmp(mn, "lsr") || !strcmp(mn, "asr")) {
    if (!gpr3(&o, &d, &n, &m)) BAD("only the register form of a shift is encoded");
    uint32_t base = 0x1AC02000u;                      /* lslv */
    if (!strcmp(mn, "lsr")) base = 0x1AC02400u;
    else if (!strcmp(mn, "asr")) base = 0x1AC02800u;
    OUT(base | sf(d) | ((uint32_t)m.n << 16) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }
  if (!strcmp(mn, "mvn") || !strcmp(mn, "neg")) { /* ORN / SUB Rd, ZR, Rm */
    if (o.n != 2 || !gpr(o.op[0], &d, 0, 1) || !gpr(o.op[1], &m, 0, 1) || d.k != m.k) BAD("bad operands");
    OUT((mn[0] == 'm' ? 0x2A2003E0u : 0x4B0003E0u) | sf(d) | ((uint32_t)m.n << 16) | (uint32_t)d.n);
  }
  if (!strcmp(mn, "movz") || !strcmp(mn, "movk")) {
    if (o.n < 2 || o.n > 3 || !gpr(o.op[0], &d, 0, 1) || !parse_imm(o.op[1], &v)) BAD("bad movz/movk operands");
    if (v < 0 || v > 0xffff) BAD("immediate out of range [0, 65535]");
    long long sh = 0;
    if (o.n == 3 && !parse_shift(o.op[2], "lsl", &sh)) BAD("bad movz/movk shift");
    if (sh % 16 != 0 || sh < 0 || sh > (d.k == 'x' ? 48 : 16)) BAD("shift must be lsl #0/16/32/48 (#0/16 for W)");
    OUT((mn[3] == 'z' ? 0x52800000u : 0x72800000u) | sf(d) | ((uint32_t)(sh / 16) << 21) |
        ((uint32_t)v << 5) | (uint32_t)d.n);
  }
  if (!strcmp(mn, "csel")) {
    int cc;
    if (o.n != 4 || !gpr(o.op[0], &d, 0, 1) || !gpr(o.op[1], &n, 0, 1) || !gpr(o.op[2], &m, 0, 1) ||
        d.k != n.k || n.k != m.k || (cc = cond_code(o.op[3])) < 0)
      BAD("bad csel operands");
    OUT(0x1A800000u | sf(d) | ((uint32_t)m.n << 16) | ((uint32_t)cc << 12) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }

  /* floating point (double) */
  if (!strcmp(mn, "fmov")) {
    if (o.n != 2) BAD("fmov takes two registers");
    if (fpr(o.op[0], &d, 'd') && fpr(o.op[1], &n, 'd')) OUT(0x1E604000u | ((uint32_t)n.n << 5) | (uint32_t)d.n);
    if (fpr(o.op[0], &d, 'd') && gpr(o.op[1], &n, 0, 1) && n.k == 'x')
      OUT(0x9E670000u | ((uint32_t)n.n << 5) | (uint32_t)d.n); /* Xn → Dd */
    if (gpr(o.op[0], &d, 0, 1) && d.k == 'x' && fpr(o.op[1], &n, 'd'))
      OUT(0x9E660000u | ((uint32_t)n.n << 5) | (uint32_t)d.n); /* Dn → Xd */
    BAD("only fmov between D registers and X registers is encoded");
  }
  if (!strcmp(mn, "fadd") || !strcmp(mn, "fsub") || !strcmp(mn, "fmul") || !strcmp(mn, "fdiv")) {
    if (o.n != 3 || !fpr(o.op[0], &d, 'd') || !fpr(o.op[1], &n, 'd') || !fpr(o.op[2], &m, 'd'))
      BAD("float arithmetic takes three D registers");
    uint32_t base = !strcmp(mn, "fadd") ? 0x1E602800u : !strcmp(mn, "fsub") ? 0x1E603800u :
                    !strcmp(mn, "fmul") ? 0x1E600800u : 0x1E601800u;
    OUT(base | ((uint32_t)m.n << 16) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }
  if (!strcmp(mn, "fneg")) {
    if (o.n != 2 || !fpr(o.op[0], &d, 'd') || !fpr(o.op[1], &n, 'd')) BAD("fneg takes two D registers");
    OUT(0x1E614000u | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }
  if (!strcmp(mn, "fcmp")) {
    if (o.n != 2 || !fpr(o.op[0], &n, 'd') || !fpr(o.op[1], &m, 'd')) BAD("fcmp takes two D registers");
    OUT(0x1E602000u | ((uint32_t)m.n << 16) | ((uint32_t)n.n << 5));
  }
  /* integer → double: SCVTF reads Xn as signed, UCVTF (a u64 source) as unsigned */
  if (!strcmp(mn, "scvtf") || !strcmp(mn, "ucvtf")) { /* Xn → Dd */
    if (o.n != 2 || !fpr(o.op[0], &d, 'd') || !gpr(o.op[1], &n, 0, 1) || n.k != 'x') BAD("scvtf/ucvtf take Dd, Xn");
    OUT((mn[0] == 's' ? 0x9E620000u : 0x9E630000u) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }
  /* double → integer, toward zero: FCVTZS to a signed result, FCVTZU (a u64
     target) to an unsigned one */
  if (!strcmp(mn, "fcvtzs") || !strcmp(mn, "fcvtzu")) { /* Dn → Xd */
    if (o.n != 2 || !gpr(o.op[0], &d, 0, 1) || d.k != 'x' || !fpr(o.op[1], &n, 'd')) BAD("fcvtzs/fcvtzu take Xd, Dn");
    OUT((mn[5] == 's' ? 0x9E780000u : 0x9E790000u) | ((uint32_t)n.n << 5) | (uint32_t)d.n);
  }
  /* FCVT between precisions: `fcvt s0, d0` then `fcvt d0, s0` rounds an f32
     value through single precision (the backend keeps floats in d-registers) */
  if (!strcmp(mn, "fcvt")) {
    if (o.n == 2 && fpr(o.op[0], &d, 's') && fpr(o.op[1], &n, 'd')) OUT(0x1E624000u | ((uint32_t)n.n << 5) | (uint32_t)d.n);
    if (o.n == 2 && fpr(o.op[0], &d, 'd') && fpr(o.op[1], &n, 's')) OUT(0x1E22C000u | ((uint32_t)n.n << 5) | (uint32_t)d.n);
    BAD("fcvt converts between an S and a D register");
  }

  if (!strcmp(mn, "cmp")) {
    if (o.n == 2 && o.op[1][0] == '#') { /* SUBS ZR, Rn, #imm */
      if (!gpr(o.op[0], &n, 1, 0) || !parse_imm(o.op[1], &v)) BAD("bad cmp immediate operands");
      if (v < 0 || v > 4095) BAD("immediate out of range [0, 4095]");
      OUT(0x7100001Fu | sf(n) | ((uint32_t)v << 10) | ((uint32_t)n.n << 5));
    }
    if (o.n != 2 || !gpr(o.op[0], &n, 0, 1) || !gpr(o.op[1], &m, 0, 1) || n.k != m.k) BAD("bad cmp operands");
    OUT(0x6B00001Fu | sf(n) | ((uint32_t)m.n << 16) | ((uint32_t)n.n << 5)); /* SUBS ZR, Rn, Rm */
  }

  /* the bare-metal boot stub's system-register reads and writes, and barrier */
  if (!strcmp(mn, "mrs")) { /* MRS Xt, <sysreg> */
    uint32_t sr;
    if (o.n != 2 || !gpr(o.op[0], &d, 0, 1) || d.k != 'x' || !sysreg(o.op[1], &sr))
      BAD("mrs takes an X register and a system register this encoder knows");
    OUT(0xD5300000u | sr | (uint32_t)d.n);
  }
  if (!strcmp(mn, "msr")) { /* MSR <sysreg>, Xt */
    uint32_t sr;
    if (o.n != 2 || !sysreg(o.op[0], &sr) || !gpr(o.op[1], &n, 0, 1) || n.k != 'x')
      BAD("msr takes a system register this encoder knows and an X register");
    OUT(0xD5100000u | sr | (uint32_t)n.n);
  }
  if (!strcmp(mn, "isb")) {
    if (o.n != 0) BAD("isb takes no operand");
    OUT(0xD5033FDFu);
  }
  if (!strcmp(mn, "dmb")) { /* `fence()` (§15): a full barrier, as C's __sync_synchronize */
    if (o.n != 1 || strcmp(o.op[0], "ish")) BAD("only dmb ish is encoded");
    OUT(0xD5033BBFu);
  }

  if (!strcmp(mn, "cset")) { /* CSINC Rd, ZR, ZR, invert(cond) */
    int cc;
    if (o.n != 2 || !gpr(o.op[0], &d, 0, 1) || (cc = cond_code(o.op[1])) < 0 || cc == 14) BAD("bad cset operands");
    OUT(0x1A9F07E0u | sf(d) | ((uint32_t)(cc ^ 1) << 12) | (uint32_t)d.n);
  }

  if (!strcmp(mn, "blr")) { /* BLR Xn: a call through a function value */
    if (o.n != 1 || !gpr(o.op[0], &n, 0, 0) || n.k != 'x') BAD("blr takes an X register");
    OUT(0xD63F0000u | ((uint32_t)n.n << 5));
  }
  if (!strcmp(mn, "bl")) { /* BL sym (BRANCH26 reloc) */
    if (o.n == 1 && strlen(o.op[0]) >= NAMEMAX) BAD("a symbol name longer than " NAMEMAX_STR " characters");
    if (o.n != 1 || !valid_name(o.op[0], strlen(o.op[0]))) BAD("bl takes one symbol");
    add_reloc(a, o.op[0], 2, 1);
    OUT(0x94000000u);
  }

  /* control flow to local labels — resolved in pass 3 */
  if (!strcmp(mn, "b")) { enc_branch(a, line, &o, 'b', 0); return; }
  if (!strcmp(mn, "cbz")) { enc_branch(a, line, &o, 'z', 0); return; }
  if (!strcmp(mn, "cbnz")) { enc_branch(a, line, &o, 'n', 0); return; }
  if (mn[0] == 'b' && mn[1]) { /* b.cond, or the older bcond spelling */
    int cc = cond_code(mn[1] == '.' ? mn + 2 : mn + 1);
    if (cc >= 0) { enc_branch(a, line, &o, 'c', cc); return; }
  }

  BAD("unknown mnemonic");
}

#undef OUT
#undef BAD

/* ------------------------------------------------------------------ */
/* directives                                                          */
/* ------------------------------------------------------------------ */

/* decode an .asciz body into `out` (or only count it when out is NULL).
 * Returns the byte count including the NUL, or -1 for an escape we would have
 * to guess at (octal, hex, \b …) or an unterminated string. */
static long asciz_bytes(const char *s, Bytes *out) {
  const char *q = strchr(s, '"');
  if (!q) return -1;
  q++;
  long n = 0;
  while (*q && *q != '"') {
    unsigned char c = (unsigned char)*q;
    if (c == '\\') {
      q++;
      char e = *q;
      if (e == 'n') c = '\n';
      else if (e == 't') c = '\t';
      else if (e == 'r') c = '\r';
      else if (e == '\\' || e == '"') c = (unsigned char)e;
      else if (e == '0' && !(q[1] >= '0' && q[1] <= '7')) c = 0;
      else return -1;
    }
    if (out) b8(out, c);
    n++; q++;
  }
  if (*q != '"') return -1;
  for (q++; *q == ' ' || *q == '\t'; q++) {}
  if (*q) return -1;
  if (out) b8(out, 0);
  return n + 1;
}

/* ".byte 1, 2, 3": the values into `out` (or only count them) */
static long byte_list(const char *s, Bytes *out) {
  long n = 0;
  const char *c = s;
  for (;;) {
    while (*c == ' ' || *c == '\t') c++;
    if (!*c) return n ? n : -1;
    char *end;
    errno = 0;
    long v = strtol(c, &end, 0);
    if (errno || end == c || v < -128 || v > 255) return -1;
    if (out) b8(out, (unsigned)v);
    n++;
    c = end;
    while (*c == ' ' || *c == '\t') c++;
    if (*c == ',') c++;
    else if (*c) return -1;
  }
}

/* the single non-negative integer argument of a directive */
static long dir_count(const char *s, long max) {
  while (*s == ' ' || *s == '\t') s++;
  char *end;
  errno = 0;
  long v = strtol(s, &end, 0);
  if (errno || end == s || v < 0 || v > max) return -1;
  while (*end == ' ' || *end == '\t') end++;
  return *end ? -1 : v;
}

static int dir_is(const char *s, const char *d) {
  size_t l = strlen(d);
  return !strncmp(s, d, l) && (s[l] == 0 || s[l] == ' ' || s[l] == '\t');
}

static Bytes *sect_bytes(Asm *a, int sect) { return sect == 1 ? &a->text : sect == 2 ? &a->cstr : &a->data; }

/* One directive, in either pass. In pass 1 (`emit` 0) it only sizes the
 * sections; in pass 2 it writes the bytes. Unknown directives, and data in a
 * section that cannot hold it, are refused rather than skipped. */
static void directive(Asm *a, const char *s, int *sect, int emit) {
  if (dir_is(s, ".text")) { *sect = 1; return; }
  if (dir_is(s, ".section")) {
    if (strstr(s, "__TEXT,__cstring")) *sect = 2;
    else if (strstr(s, "__DATA,__data")) *sect = 3;
    else if (strstr(s, "__TEXT,__text")) *sect = 1;
    else failr(a, s, "unsupported section");
    return;
  }
  if (dir_is(s, ".globl")) return; /* marked after pass 1 */
  Bytes *b = sect_bytes(a, *sect);
  if (dir_is(s, ".p2align")) {
    long k = dir_count(s + 8, 12);
    /* no more than the section itself is aligned to: __cstring 1, __data 8,
     * and __text up to 2 KB, for the bare-metal exception vector table. A
     * __text alignment past 4 raises the section's own (text_align); its
     * padding is zero words, which are UDF: never reached, and a trap if they
     * were (see the section headers below) */
    if (k < 0 || k > (*sect == 1 ? 11 : *sect == 2 ? 0 : 3)) { failr(a, s, "alignment beyond the section's"); return; }
    size_t al = (size_t)1 << k;
    if (*sect == 1 && k > a->text_align) a->text_align = (int)k;
    size_t to = (b->n + al - 1) & ~(al - 1);
    if (emit) bpad(b, to); else b->n = to;
    return;
  }
  if (dir_is(s, ".asciz") || dir_is(s, ".byte")) {
    /* __data holds bytes too: a string literal's header precedes its bytes */
    if (*sect != 2 && *sect != 3) { failr(a, s, "string data outside __cstring or __data"); return; }
    long n = dir_is(s, ".asciz") ? asciz_bytes(s + 6, emit ? b : NULL) : byte_list(s + 5, emit ? b : NULL);
    if (n < 0) { failr(a, s, "malformed string or byte data"); return; }
    if (!emit) b->n += (size_t)n;
    return;
  }
  if (dir_is(s, ".space")) {
    long n = dir_count(s + 6, 1L << 30);
    if (*sect != 3 || n < 0) { failr(a, s, "bad .space"); return; }
    if (emit) bpad(b, b->n + (size_t)n); else b->n += (size_t)n;
    return;
  }
  if (dir_is(s, ".quad")) { /* an absolute pointer to a label */
    char lbl[OPLEN];
    trim_into(lbl, sizeof(lbl), s + 5, strlen(s + 5));
    if (*sect != 3 || !valid_name(lbl, strlen(lbl))) { failr(a, s, ".quad takes one label, in __data"); return; }
    if (emit) {
      Reloc *dr = PUSH(a->drelocs, a->ndrelocs, a->capdrelocs);
      dr->addr = (uint32_t)a->data.n;
      dr->sym = xstrdup(lbl);
      b64(&a->data, 0);
    } else {
      b->n += 8;
    }
    return;
  }
  failr(a, s, "unsupported directive");
}

/* ------------------------------------------------------------------ */
/* driver                                                              */
/* ------------------------------------------------------------------ */

static void patch32(Bytes *t, uint32_t at, uint32_t w) {
  t->b[at] = w & 0xff; t->b[at+1] = (w>>8)&0xff; t->b[at+2] = (w>>16)&0xff; t->b[at+3] = (w>>24)&0xff;
}

/* the lines of the text, each trimmed of leading blanks, with labels split off */
static char *next_line(char **cur) {
  char *s = *cur;
  if (!s) return NULL;
  char *nl = strchr(s, '\n');
  if (nl) { *nl = 0; *cur = nl + 1; } else *cur = NULL;
  while (*s == ' ' || *s == '\t') s++;
  size_t l = strlen(s);
  while (l && (s[l - 1] == ' ' || s[l - 1] == '\t' || s[l - 1] == '\r')) s[--l] = 0;
  return s;
}

/* assemble our asm text into sections + labels + relocs (passes 1-3). Returns
 * 0 on success, -1 on anything it cannot encode exactly (message on stderr). */
static int assemble(const char *asm_text, Asm *a) {
  size_t sl = strlen(asm_text);
  char *buf = malloc(sl + 1);

  /* ---- pass 1: assign label offsets, size sections ---- */
  memcpy(buf, asm_text, sl + 1);
  int sect = 1;
  char *cur = buf;
  for (char *s; (s = next_line(&cur));) {
    if (!*s) continue;
    if (s[0] == '.') { directive(a, s, &sect, 0); continue; }
    size_t l = strlen(s);
    if (s[l - 1] == ':') { /* label def */
      s[l - 1] = 0;
      add_label(a, s, s, sect, sect == 1 ? a->text.n : sect == 2 ? a->cstr.n : a->data.n);
      continue;
    }
    if (sect == 1) a->text.n += 4; /* instruction — 4 bytes in text */
  }
  /* mark globals */
  memcpy(buf, asm_text, sl + 1);
  cur = buf;
  for (char *s; (s = next_line(&cur));) {
    if (!dir_is(s, ".globl")) continue;
    char nm[OPLEN];
    trim_into(nm, sizeof(nm), s + 6, strlen(s + 6));
    Label *l = find_label(a, nm);
    if (!l) { failr(a, s, ".globl of an undefined label"); continue; }
    l->global = 1;
  }
  if (a->failed) { free(buf); return -1; }

  /* reset section buffers (pass 1 only counted); pass 2 emits bytes */
  a->text.n = 0; a->cstr.n = 0; a->data.n = 0;

  /* ---- pass 2: encode ---- */
  memcpy(buf, asm_text, sl + 1);
  sect = 1;
  cur = buf;
  for (char *s; (s = next_line(&cur));) {
    if (!*s) continue;
    if (s[0] == '.') { directive(a, s, &sect, 1); continue; }
    if (s[strlen(s) - 1] == ':') continue; /* label: already recorded */
    if (sect != 1) { failr(a, s, "instruction outside __text"); continue; }
    encode(a, s);
    if (a->failed) break;
  }
  if (a->failed) { free(buf); return -1; }

  /* ---- pass 3: patch text-local branches (PC-relative, same section) ---- */
  for (int bi = 0; bi < a->nbr; bi++) {
    Branch *br = &a->branches[bi];
    Label *l = find_label(a, br->target);
    long words = ((long)l->off - (long)br->addr) / 4;
    uint32_t w;
    if (br->kind == 'b') {
      if (words < -(1L << 25) || words >= (1L << 25)) { failr(a, br->target, "branch out of range (+/-128MB)"); break; }
      w = 0x14000000u | ((uint32_t)words & 0x3FFFFFF);
    } else {
      if (words < -(1L << 18) || words >= (1L << 18)) { failr(a, br->target, "conditional branch out of range (+/-1MB)"); break; }
      if (br->kind == 'z' || br->kind == 'n') /* X → 0xB4/0xB5, W → 0x34/0x35; bit 24 is "not zero" */
        w = (br->sf ? 0xB4000000u : 0x34000000u) | (br->kind == 'n' ? 0x01000000u : 0) |
            (((uint32_t)words & 0x7FFFF) << 5) | (uint32_t)br->rt;
      else
        w = 0x54000000u | (((uint32_t)words & 0x7FFFF) << 5) | (uint32_t)br->cond;
    }
    patch32(&a->text, br->addr, w);
  }
  free(buf);
  return a->failed ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Mach-O relocatable object                                           */
/* ------------------------------------------------------------------ */

typedef struct { char **v; int n, cap; } Names;
static int names_find(Names *t, const char *nm) {
  for (int i = 0; i < t->n; i++) if (!strcmp(t->v[i], nm)) return i;
  return -1;
}
static void names_add(Names *t, const char *nm) {
  if (names_find(t, nm) >= 0) return;
  if (t->n >= t->cap) { t->cap = t->cap ? t->cap * 2 : 64; t->v = realloc(t->v, sizeof(*t->v) * (size_t)t->cap); }
  t->v[t->n++] = xstrdup(nm);
}
static void names_free(Names *t) {
  for (int i = 0; i < t->n; i++) free(t->v[i]);
  free(t->v);
}

char *opo_assemble_macho(const char *asm_text, size_t *out_len) {
  Asm *a = calloc(1, sizeof(Asm));
  if (assemble(asm_text, a) != 0) { asm_free(a); return NULL; }

  /* ---- build symbol table ---- */
  /* order: locals (cstr/data labels referenced), then extdef (text globals),
   * then undef (bl targets not defined). */
  Names locals = {0}, extdef = {0}, undef = {0};

  /* any defined non-global label targeted by a reloc → local symbol */
  for (int r = 0; r < a->nrelocs + a->ndrelocs; r++) {
    Reloc *R = r < a->nrelocs ? &a->relocs[r] : &a->drelocs[r - a->nrelocs];
    if (r < a->nrelocs && R->type == 2) continue; /* bl → text/undef, handled below */
    Label *l = find_label(a, R->sym);
    if (l && (l->sect == 2 || l->sect == 3) && !l->global) names_add(&locals, l->name);
  }
  /* global text labels → extdef */
  for (int i = 0; i < a->nlabels; i++)
    if (a->labels[i].global && a->labels[i].sect == 1) names_add(&extdef, a->labels[i].name);
  /* bl targets not defined here → undef external */
  for (int r = 0; r < a->nrelocs; r++) {
    if (a->relocs[r].type != 2) continue;
    Label *l = find_label(a, a->relocs[r].sym);
    if (l && l->global) continue; /* defined here (extdef) */
    names_add(&undef, a->relocs[r].sym);
  }
  int nloc = locals.n, next = extdef.n, nund = undef.n;
  int nsyms = nloc + next + nund;

  /* every relocation must name a symbol in the table: an unmatched one used to
   * fall back to symbol 0 and quietly point at the wrong thing */
  int *relidx = calloc((size_t)(a->nrelocs + a->ndrelocs + 1), sizeof(int));
  for (int r = 0; r < a->nrelocs + a->ndrelocs; r++) {
    const char *nm = r < a->nrelocs ? a->relocs[r].sym : a->drelocs[r - a->nrelocs].sym;
    int idx = names_find(&locals, nm);
    if (idx < 0 && (idx = names_find(&extdef, nm)) >= 0) idx += nloc;
    if (idx < 0 && (idx = names_find(&undef, nm)) >= 0) idx += nloc + next;
    if (idx < 0) {
      fprintf(stderr, "opo: native object emitter can't encode a reference to '%s' "
                      "(not a data label, a global function or an external call)\n", nm);
      free(relidx); names_free(&locals); names_free(&extdef); names_free(&undef); asm_free(a);
      return NULL;
    }
    relidx[r] = idx;
  }

  /* string table */
  Bytes strtab = {0};
  b8(&strtab, 0);
  uint32_t *strx = calloc((size_t)nsyms + 1, sizeof(uint32_t));
  for (int i = 0; i < nsyms; i++) {
    const char *nm = i < nloc ? locals.v[i] : i < nloc + next ? extdef.v[i - nloc] : undef.v[i - nloc - next];
    strx[i] = (uint32_t)strtab.n;
    for (const char *c = nm; *c; c++) b8(&strtab, (unsigned char)*c);
    b8(&strtab, 0);
  }

  /* ---- layout ---- */
  uint64_t text_sz = a->text.n, cstr_sz = a->cstr.n, data_sz = a->data.n;
  int have_data = data_sz > 0;
  int nsects = have_data ? 3 : 2;
  uint64_t data_addr = ((text_sz + cstr_sz) + 7) & ~((uint64_t)7);
  uint32_t hdr = 32;
  uint32_t seg = 72 + (uint32_t)nsects * 80;
  uint32_t lc_bv = 24, lc_sym = 24, lc_dsym = 80;
  uint32_t sizeofcmds = seg + lc_bv + lc_sym + lc_dsym;
  uint32_t ncmds = 4;
  uint32_t text_off = hdr + sizeofcmds;
  uint32_t cstr_off = text_off + (uint32_t)text_sz;
  uint32_t data_off = text_off + (uint32_t)data_addr;
  uint32_t data_end = have_data ? data_off + (uint32_t)data_sz : cstr_off + (uint32_t)cstr_sz;
  uint32_t reloff = data_end;
  uint32_t nreloc = (uint32_t)a->nrelocs;
  uint32_t dreloff = reloff + nreloc * 8;
  uint32_t ndreloc = (uint32_t)a->ndrelocs;
  uint32_t symoff = dreloff + ndreloc * 8;
  uint32_t stroff = symoff + (uint32_t)nsyms * 16;
  uint32_t strsize = (uint32_t)strtab.n;

  Bytes o = {0};
  /* mach_header_64 */
  b32(&o, 0xFEEDFACF); b32(&o, 0x0100000C); b32(&o, 0x00000000);
  b32(&o, 1); b32(&o, ncmds); b32(&o, sizeofcmds); b32(&o, 0); b32(&o, 0);

  /* LC_SEGMENT_64 */
  b32(&o, 0x19); b32(&o, seg);
  for (int k = 0; k < 16; k++) b8(&o, 0);
  b64(&o, 0);
  b64(&o, have_data ? data_addr + data_sz : text_sz + cstr_sz);
  b64(&o, text_off);
  b64(&o, have_data ? (uint64_t)data_end - text_off : text_sz + cstr_sz);
  b32(&o, 7); b32(&o, 7);
  b32(&o, (uint32_t)nsects); b32(&o, 0);
  /* __text */
  { char nm[16] = "__text"; for (int k=0;k<16;k++) b8(&o, nm[k]); }
  { char sg[16] = "__TEXT"; for (int k=0;k<16;k++) b8(&o, sg[k]); }
  b64(&o, 0); b64(&o, text_sz); b32(&o, text_off); b32(&o, a->text_align > 2 ? (uint32_t)a->text_align : 2);
  b32(&o, nreloc ? reloff : 0); b32(&o, nreloc);
  b32(&o, 0x80000400); b32(&o, 0); b32(&o, 0); b32(&o, 0);
  /* __cstring */
  { char nm[16] = "__cstring"; for (int k=0;k<16;k++) b8(&o, nm[k]); }
  { char sg[16] = "__TEXT"; for (int k=0;k<16;k++) b8(&o, sg[k]); }
  b64(&o, text_sz); b64(&o, cstr_sz); b32(&o, cstr_off); b32(&o, 0);
  b32(&o, 0); b32(&o, 0); b32(&o, 0x00000002); b32(&o, 0); b32(&o, 0); b32(&o, 0);
  /* __data (only if present) */
  if (have_data) {
    { char nm[16] = "__data"; for (int k=0;k<16;k++) b8(&o, nm[k]); }
    { char sg[16] = "__DATA"; for (int k=0;k<16;k++) b8(&o, sg[k]); }
    b64(&o, data_addr); b64(&o, data_sz); b32(&o, data_off); b32(&o, 3);
    b32(&o, ndreloc ? dreloff : 0); b32(&o, ndreloc);
    b32(&o, 0); b32(&o, 0); b32(&o, 0); b32(&o, 0);
  }

  /* LC_BUILD_VERSION */
  b32(&o, 0x32); b32(&o, lc_bv);
  b32(&o, 1); b32(&o, 0x000B0000); b32(&o, 0x000B0000); b32(&o, 0);
  /* LC_SYMTAB */
  b32(&o, 0x02); b32(&o, lc_sym);
  b32(&o, symoff); b32(&o, (uint32_t)nsyms); b32(&o, stroff); b32(&o, strsize);
  /* LC_DYSYMTAB */
  b32(&o, 0x0B); b32(&o, lc_dsym);
  b32(&o, 0); b32(&o, (uint32_t)nloc);
  b32(&o, (uint32_t)nloc); b32(&o, (uint32_t)next);
  b32(&o, (uint32_t)(nloc+next)); b32(&o, (uint32_t)nund);
  for (int k = 0; k < 12; k++) b32(&o, 0);

  /* section data */
  bpad(&o, text_off);
  for (size_t k = 0; k < a->text.n; k++) b8(&o, a->text.b[k]);
  for (size_t k = 0; k < a->cstr.n; k++) b8(&o, a->cstr.b[k]);
  if (have_data) { bpad(&o, data_off); for (size_t k = 0; k < a->data.n; k++) b8(&o, a->data.b[k]); }

  /* __text relocations */
  for (int r = 0; r < a->nrelocs; r++) {
    b32(&o, a->relocs[r].addr);
    b32(&o, ((uint32_t)relidx[r] & 0xFFFFFF) | ((uint32_t)a->relocs[r].pcrel << 24) |
            (2u << 25) | (1u << 27) | ((uint32_t)a->relocs[r].type << 28));
  }
  /* __data relocations (.quad → UNSIGNED, 8-byte) */
  for (int r = 0; r < a->ndrelocs; r++) {
    b32(&o, a->drelocs[r].addr);
    b32(&o, ((uint32_t)relidx[a->nrelocs + r] & 0xFFFFFF) | (0u << 24) | (3u << 25) | (1u << 27) | (0u << 28));
  }

  /* symbol table */
  for (int i = 0; i < nloc; i++) {
    Label *l = find_label(a, locals.v[i]);
    uint8_t nsect = l->sect == 3 ? 3 : 2;
    uint64_t val = (l->sect == 3 ? data_addr : text_sz) + l->off;
    b32(&o, strx[i]); b8(&o, 0x0E); b8(&o, nsect); b16(&o, 0); b64(&o, val);
  }
  for (int i = 0; i < next; i++) {
    Label *l = find_label(a, extdef.v[i]);
    b32(&o, strx[nloc + i]); b8(&o, 0x0F); b8(&o, 1); b16(&o, 0); b64(&o, l->off);
  }
  for (int i = 0; i < nund; i++) { b32(&o, strx[nloc + next + i]); b8(&o, 0x01); b8(&o, 0); b16(&o, 0); b64(&o, 0); }

  /* string table */
  for (size_t k = 0; k < strtab.n; k++) b8(&o, strtab.b[k]);

  free(strtab.b); free(strx); free(relidx);
  names_free(&locals); names_free(&extdef); names_free(&undef);
  asm_free(a);
  *out_len = o.n;
  return (char *)o.b;
}

/* ------------------------------------------------------------------ */
/* ELF static executable (phase C linker)                              */
/* ------------------------------------------------------------------ */

/* the final virtual address of a label given the section base addresses */
static uint64_t label_vaddr(Label *l, uint64_t text_va, uint64_t cstr_va, uint64_t data_va) {
  if (l->sect == 1) return text_va + l->off;
  if (l->sect == 2) return cstr_va + l->off;
  return data_va + l->off;
}

char *opo_assemble_elf(const char *asm_text, unsigned long long load_vaddr, size_t *out_len) {
  Asm *a = calloc(1, sizeof(Asm));
  if (assemble(asm_text, a) != 0) { asm_free(a); return NULL; }

  /* section virtual addresses: text | cstr (4-align) | data (8-align) */
  uint64_t text_va = load_vaddr;
  if (text_va & (((uint64_t)1 << a->text_align) - 1)) {
    fprintf(stderr, "opo: ELF load address %#llx is not aligned for a .p2align %d in __text\n",
            load_vaddr, a->text_align);
    asm_free(a);
    return NULL;
  }
  uint64_t cstr_va = (text_va + a->text.n + 3) & ~(uint64_t)3;
  uint64_t data_va = (cstr_va + a->cstr.n + 7) & ~(uint64_t)7;
  uint64_t img_end = data_va + a->data.n;

  /* resolve every __text relocation against the final addresses (the linker) */
  for (int r = 0; r < a->nrelocs; r++) {
    Reloc *R = &a->relocs[r];
    Label *l = find_label(a, R->sym);
    if (!l) { fprintf(stderr, "opo: ELF has an undefined symbol '%s' (freestanding programs can't use libc)\n", R->sym); asm_free(a); return NULL; }
    uint64_t tgt = label_vaddr(l, text_va, cstr_va, data_va);
    uint64_t here = text_va + R->addr;
    uint32_t w = (uint32_t)a->text.b[R->addr] | ((uint32_t)a->text.b[R->addr+1]<<8) |
                 ((uint32_t)a->text.b[R->addr+2]<<16) | ((uint32_t)a->text.b[R->addr+3]<<24);
    if (R->type == 2) {                 /* BRANCH26 */
      int64_t rel = ((int64_t)tgt - (int64_t)here) >> 2;
      if (l->sect != 1 || rel < -(1LL << 25) || rel >= (1LL << 25)) {
        fprintf(stderr, "opo: ELF call to '%s' is not code within branch range\n", R->sym); asm_free(a); return NULL;
      }
      w = (w & 0xFC000000u) | ((uint32_t)rel & 0x03FFFFFFu);
    } else if (R->type == 3) {          /* ADRP PAGE21 */
      int64_t pd = ((int64_t)(tgt & ~(uint64_t)0xFFF)) - ((int64_t)(here & ~(uint64_t)0xFFF));
      int64_t imm = pd >> 12;
      if (imm < -(1LL << 20) || imm >= (1LL << 20)) {
        fprintf(stderr, "opo: ELF reference to '%s' is out of adrp range\n", R->sym); asm_free(a); return NULL;
      }
      uint32_t immlo = (uint32_t)(imm & 3), immhi = (uint32_t)((imm >> 2) & 0x7FFFF);
      w = (w & 0x9F00001Fu) | (immlo << 29) | (immhi << 5);
    } else if (R->type == 4) {          /* ADD PAGEOFF12 */
      w = (w & ~(0xFFFu << 10)) | (((uint32_t)(tgt & 0xFFF)) << 10);
    }
    a->text.b[R->addr] = w & 0xff; a->text.b[R->addr+1] = (w>>8)&0xff;
    a->text.b[R->addr+2] = (w>>16)&0xff; a->text.b[R->addr+3] = (w>>24)&0xff;
  }
  /* resolve __data .quad relocations (absolute pointer = label vaddr) */
  for (int r = 0; r < a->ndrelocs; r++) {
    Reloc *R = &a->drelocs[r];
    Label *l = find_label(a, R->sym);
    if (!l) { fprintf(stderr, "opo: ELF .quad names an undefined label '%s'\n", R->sym); asm_free(a); return NULL; }
    uint64_t tgt = label_vaddr(l, text_va, cstr_va, data_va);
    for (int k = 0; k < 8; k++) a->data.b[R->addr + k] = (unsigned char)(tgt >> (8*k));
  }

  Label *start = find_label(a, "_start");
  if (!start) { fprintf(stderr, "opo: freestanding ELF needs a _start entry\n"); asm_free(a); return NULL; }
  uint64_t entry = label_vaddr(start, text_va, cstr_va, data_va);

  /* layout: ehdr(64) + phdr(56), image padded to a page (file off = vaddr mod page) */
  uint64_t page = 0x1000;
  uint64_t img_off = page;                  /* image at file offset 0x1000 */
  /* require (img_off - text_va) ≡ 0 mod page; load_vaddr is page-aligned */

  Bytes o = {0};
  /* Elf64_Ehdr */
  b8(&o,0x7f); b8(&o,'E'); b8(&o,'L'); b8(&o,'F');
  b8(&o,2); b8(&o,1); b8(&o,1); b8(&o,0);   /* 64-bit, LE, version, sysv */
  for (int k=0;k<8;k++) b8(&o,0);           /* pad */
  b16(&o,2);                                /* e_type ET_EXEC */
  b16(&o,183);                              /* e_machine EM_AARCH64 */
  b32(&o,1);                                /* e_version */
  b64(&o,entry);                            /* e_entry */
  b64(&o,64);                               /* e_phoff */
  b64(&o,0);                                /* e_shoff */
  b32(&o,0);                                /* e_flags */
  b16(&o,64);                               /* e_ehsize */
  b16(&o,56);                               /* e_phentsize */
  b16(&o,1);                                /* e_phnum */
  b16(&o,0); b16(&o,0); b16(&o,0);          /* shentsize, shnum, shstrndx */
  /* Elf64_Phdr — one PT_LOAD, RWX */
  b32(&o,1);                                /* p_type PT_LOAD */
  b32(&o,7);                                /* p_flags R|W|X */
  b64(&o,img_off);                          /* p_offset */
  b64(&o,text_va);                          /* p_vaddr */
  b64(&o,text_va);                          /* p_paddr */
  b64(&o,img_end - text_va);                /* p_filesz */
  b64(&o,img_end - text_va);                /* p_memsz */
  b64(&o,page);                             /* p_align */

  /* image */
  bpad(&o, img_off);
  for (size_t k=0;k<a->text.n;k++) b8(&o, a->text.b[k]);
  bpad(&o, img_off + (cstr_va - text_va));
  for (size_t k=0;k<a->cstr.n;k++) b8(&o, a->cstr.b[k]);
  bpad(&o, img_off + (data_va - text_va));
  for (size_t k=0;k<a->data.n;k++) b8(&o, a->data.b[k]);

  asm_free(a);
  *out_len = o.n;
  return (char *)o.b;
}
