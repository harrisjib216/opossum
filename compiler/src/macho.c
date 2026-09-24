#include "macho.h"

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

#define MAXLBL 4096
#define MAXREL 8192

typedef struct { char name[64]; int sect; /* 1=text 2=cstr */ uint64_t off; int global; } Label;
typedef struct { uint32_t addr; char sym[64]; int type; int pcrel; } Reloc; /* type: 2 B26,3 PAGE21,4 PAGEOFF12 */

typedef struct {
  Bytes text, cstr, data;
  Label labels[MAXLBL];
  int nlabels;
  Reloc relocs[MAXREL];   /* __text relocations */
  int nrelocs;
  Reloc drelocs[MAXREL];  /* __data relocations (.quad of a label) */
  int ndrelocs;
  int failed;
} Asm;

static Label *find_label(Asm *a, const char *name) {
  for (int i = 0; i < a->nlabels; i++)
    if (strcmp(a->labels[i].name, name) == 0) return &a->labels[i];
  return NULL;
}
static Label *add_label(Asm *a, const char *name, int sect, uint64_t off) {
  Label *l = find_label(a, name);
  if (l) { l->sect = sect; l->off = off; return l; }
  if (a->nlabels >= MAXLBL) { a->failed = 1; return NULL; }
  l = &a->labels[a->nlabels++];
  snprintf(l->name, sizeof(l->name), "%s", name);
  l->sect = sect; l->off = off; l->global = 0;
  return l;
}

static void fail(Asm *a, const char *line) {
  if (!a->failed) fprintf(stderr, "opo: native object emitter can't encode: %s\n", line);
  a->failed = 1;
}

/* ------------------------------------------------------------------ */
/* operand parsing                                                     */
/* ------------------------------------------------------------------ */

/* parse a register token (x0..x30, sp, xzr, wN); returns number, *is32 set */
static int reg(const char *t, int *is32) {
  while (*t == ' ' || *t == '\t' || *t == ',') t++;
  if (is32) *is32 = 0;
  if (t[0] == 's' && t[1] == 'p') return 31;
  if (t[0] == 'x' && t[1] == 'z' && t[2] == 'r') return 31;
  if (t[0] == 'w' && t[1] == 'z' && t[2] == 'r') { if (is32) *is32 = 1; return 31; }
  if (t[0] == 'w') { if (is32) *is32 = 1; return atoi(t + 1); }
  if (t[0] == 'x') return atoi(t + 1);
  return -1;
}
/* the immediate after '#': supports decimal, negative, 0x */
static long imm_after_hash(const char *s) {
  const char *h = strchr(s, '#');
  if (!h) return 0;
  return strtol(h + 1, NULL, 0);
}
/* condition code number for a mnemonic suffix like "ge","lt","eq" */
static int cond_code(const char *c) {
  const char *n[] = {"eq","ne","cs","cc","mi","pl","vs","vc","hi","ls","ge","lt","gt","le","al"};
  const char *alt[] = {"","","hs","lo","","","","","","","","","","",""};
  for (int i = 0; i < 15; i++)
    if (strcmp(c, n[i]) == 0 || (alt[i][0] && strcmp(c, alt[i]) == 0)) return i;
  return -1;
}

/* The AND-immediate bits (N, immr, imms) for a mask of k consecutive low ones
 * — 0xff, 0xffff, 0xffffffff …, which is every mask the backends emit (they
 * narrow an unsigned value to its width). N=1 selects a 64-bit element, immr=0
 * no rotation, imms=k-1 the run length. Any other bit pattern would need the
 * general logical-immediate encoder, so it fails loudly instead. */
static int low_ones_imm(unsigned long long v, uint32_t *bits) {
  if (v == 0 || v == ~0ULL) return 0;
  if ((v & (v + 1)) != 0) return 0; /* not 0b0…01…1 */
  int k = 0;
  while (v) { v >>= 1; k++; }
  *bits = (1u << 22) | ((uint32_t)(k - 1) << 10);
  return 1;
}

/* extract a @PAGE / @PAGEOFF label name from an operand string into `out` */
static int page_label(const char *ops, char *out, size_t cap) {
  const char *at = strstr(ops, "@PAGE");
  if (!at) return 0;
  const char *s = at;
  while (s > ops && s[-1] != ' ' && s[-1] != ',' && s[-1] != '\t') s--;
  size_t len = (size_t)(at - s);
  if (len >= cap) len = cap - 1;
  memcpy(out, s, len); out[len] = 0;
  return 1;
}

/* ------------------------------------------------------------------ */
/* instruction encoders (return the 32-bit word)                       */
/* ------------------------------------------------------------------ */

static void add_reloc(Asm *a, const char *sym, int type, int pcrel) {
  if (a->nrelocs >= MAXREL) { a->failed = 1; return; }
  Reloc *r = &a->relocs[a->nrelocs++];
  r->addr = (uint32_t)a->text.n;
  snprintf(r->sym, sizeof(r->sym), "%s", sym);
  r->type = type; r->pcrel = pcrel;
}

/* parse "[Xn, #imm]" / "[Xn]" / "[Xn, #imm]!" / "[Xn], #imm" */
static void parse_mem(const char *ops, int *rn, long *off, int *mode) {
  const char *lb = strchr(ops, '['), *rb = strchr(ops, ']');
  *rn = 0; *off = 0; *mode = 0; /* 0 offset, 1 preidx, 2 postidx */
  if (!lb || !rb) return;
  char inside[64];
  size_t l = (size_t)(rb - lb - 1);
  if (l >= sizeof(inside)) l = sizeof(inside) - 1;
  memcpy(inside, lb + 1, l); inside[l] = 0;
  char *comma = strchr(inside, ',');
  *rn = reg(inside, NULL);
  if (comma) *off = imm_after_hash(comma);
  if (rb[1] == '!') { *mode = 1; }
  else if (rb[1] == ',') { *mode = 2; *off = imm_after_hash(rb + 1); }
}

/* encode one instruction line (already past the leading tab). text.n is the
 * address of this instruction. Appends 4 bytes to text (+ maybe a reloc). */
static void encode(Asm *a, const char *line) {
  char mn[16] = {0};
  const char *p = line;
  int i = 0;
  while (*p && *p != ' ' && *p != '\t' && i < 15) mn[i++] = *p++;
  mn[i] = 0;
  while (*p == ' ' || *p == '\t') p++;
  const char *ops = p;
  uint32_t w = 0;

  if (!strcmp(mn, "ret")) { w = 0xD65F03C0; b32(&a->text, w); return; }

  if (!strcmp(mn, "mov")) {
    /* mov Rd, #imm | mov Rd, Rn(/sp) */
    char d[16] = {0}; sscanf(ops, "%15[^,]", d);
    int is32; int rd = reg(d, &is32);
    const char *c = strchr(ops, ','); c = c ? c + 1 : ops;
    while (*c == ' ') c++;
    if (*c == '#') { /* MOVZ */
      long v = strtol(c + 1, NULL, 0);
      w = (is32 ? 0x52800000u : 0xD2800000u) | ((uint32_t)(v & 0xffff) << 5) | (uint32_t)rd;
    } else {
      int rn = reg(c, NULL);
      int d_is_sp = (!strncmp(d, "sp", 2));
      int n_is_sp = (!strncmp(c, "sp", 2));
      if (d_is_sp || n_is_sp) /* mov to/from sp → ADD Rd,Rn,#0 */
        w = 0x91000000u | ((uint32_t)rn << 5) | (uint32_t)rd;
      else /* ORR Rd, XZR, Rn */
        w = 0xAA0003E0u | ((uint32_t)rn << 16) | (uint32_t)rd;
    }
    b32(&a->text, w); return;
  }

  if (!strcmp(mn, "add") || !strcmp(mn, "sub")) {
    int isadd = mn[0] == 'a';
    char d[16] = {0}, n[16] = {0};
    sscanf(ops, "%15[^,], %15[^,]", d, n);
    int rd = reg(d, NULL), rn = reg(n, NULL);
    const char *third = ops;
    for (int k = 0; k < 2 && third; k++) third = strchr(third + 1, ',');
    while (third && (*third == ',' || *third == ' ')) third++;
    if (third && strstr(third, "@PAGEOFF")) { /* add Rd,Rn,label@PAGEOFF */
      char lbl[64]; page_label(third, lbl, sizeof(lbl));
      add_reloc(a, lbl, 4, 0);
      w = 0x91000000u | ((uint32_t)rn << 5) | (uint32_t)rd; /* ADD imm, imm=0 */
    } else if (third && *third == '#') {
      long v = strtol(third + 1, NULL, 0);
      uint32_t base = isadd ? 0x91000000u : 0xD1000000u;
      w = base | ((uint32_t)(v & 0xfff) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
    } else if (third) { /* shifted-register form: add Rd, Rn, Rm[, lsl #imm] */
      int rm = reg(third, NULL);
      uint32_t base = isadd ? 0x8B000000u : 0xCB000000u;
      /* `add x0, x1, x0, lsl #3` scales a slice index. Dropping the shift used
       * to leave the wrong address behind with no complaint. */
      const char *sh = strstr(third, "lsl");
      uint32_t imm6 = 0;
      if (sh) {
        const char *h = strchr(sh, '#');
        if (!h) { fail(a, line); return; }
        imm6 = (uint32_t)strtol(h + 1, NULL, 0) & 0x3f;
      } else if (strstr(third, "lsr") || strstr(third, "asr") || strstr(third, "sxt") ||
                 strstr(third, "uxt")) {
        fail(a, line); return; /* other shifts/extends are not emitted */
      }
      w = base | ((uint32_t)rm << 16) | (imm6 << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
    } else { fail(a, line); return; }
    b32(&a->text, w); return;
  }

  if (!strcmp(mn, "adrp")) { /* adrp Rd, label@PAGE */
    char d[16] = {0}; sscanf(ops, "%15[^,]", d);
    int rd = reg(d, NULL);
    char lbl[64]; if (!page_label(ops, lbl, sizeof(lbl))) { fail(a, line); return; }
    add_reloc(a, lbl, 3, 1);
    w = 0x90000000u | (uint32_t)rd;
    b32(&a->text, w); return;
  }

  if (!strcmp(mn, "strb") || !strcmp(mn, "ldrb")) {
    int isldr = mn[0] == 'l';
    char rt[16] = {0}; sscanf(ops, "%15[^,]", rt);
    int t = reg(rt, NULL); /* Wt */
    int rn, mode; long off; parse_mem(ops, &rn, &off, &mode);
    uint32_t base;
    if (mode == 1) base = isldr ? 0x38400C00u : 0x38000C00u;      /* pre-index */
    else if (mode == 2) base = isldr ? 0x38400400u : 0x38000400u; /* post-index */
    else base = isldr ? 0x39400000u : 0x39000000u;                /* unsigned off (byte, unscaled) */
    if (mode == 0) w = base | ((uint32_t)(off & 0xfff) << 10) | ((uint32_t)rn << 5) | (uint32_t)t;
    else           w = base | ((uint32_t)(off & 0x1ff) << 12) | ((uint32_t)rn << 5) | (uint32_t)t;
    b32(&a->text, w); return;
  }

  if (!strcmp(mn, "str") || !strcmp(mn, "ldr")) {
    int isldr = mn[0] == 'l';
    char rt[16] = {0}; sscanf(ops, "%15[^,]", rt);
    int isf = rt[0] == 'd';                 /* float (d) register */
    int t = isf ? atoi(rt + 1) : reg(rt, NULL);
    /* register-offset form: [Xn, Xm{, lsl #s}] */
    const char *lb = strchr(ops, '['), *rb = strchr(ops, ']');
    char inside[64] = {0};
    if (lb && rb) { size_t l = (size_t)(rb - lb - 1); if (l >= sizeof(inside)) l = sizeof(inside)-1; memcpy(inside, lb+1, l); inside[l]=0; }
    char *comma = strchr(inside, ',');
    const char *sec = comma ? comma + 1 : NULL;
    while (sec && (*sec == ' ' || *sec == '\t')) sec++;
    if (sec && (*sec == 'x' || *sec == 'w')) {
      /* second operand is a register → scaled register offset */
      int rn = reg(inside, NULL);
      int rm = reg(comma + 1, NULL);
      const char *ls = strstr(inside, "lsl");
      uint32_t Sbit = ls ? 1u : 0u; /* our loads use lsl #3 → scale by 8 */
      uint32_t base = isf ? (isldr ? 0xFC607800u : 0xFC207800u)
                          : (isldr ? 0xF8607800u : 0xF8207800u);
      base &= ~0x1000u; base |= (Sbit << 12);
      w = base | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)t;
      b32(&a->text, w); return;
    }
    int rn, mode; long off; parse_mem(ops, &rn, &off, &mode);
    uint32_t base;
    if (isf) {
      if (mode == 1) base = isldr ? 0xFC400C00u : 0xFC000C00u;       /* pre-index */
      else if (mode == 2) base = isldr ? 0xFC400400u : 0xFC000400u;  /* post-index */
      else base = isldr ? 0xFD400000u : 0xFD000000u;                 /* unsigned off */
    } else {
      if (mode == 1) base = isldr ? 0xF8400C00u : 0xF8000C00u;
      else if (mode == 2) base = isldr ? 0xF8400400u : 0xF8000400u;
      else base = isldr ? 0xF9400000u : 0xF9000000u;
    }
    if (mode == 0) {
      uint32_t scaled = (uint32_t)((off / 8) & 0xfff);
      w = base | (scaled << 10) | ((uint32_t)rn << 5) | (uint32_t)t;
    } else {
      uint32_t simm9 = (uint32_t)(off & 0x1ff);
      w = base | (simm9 << 12) | ((uint32_t)rn << 5) | (uint32_t)t;
    }
    b32(&a->text, w); return;
  }

  if (!strcmp(mn, "stp") || !strcmp(mn, "ldp")) {
    int isldp = mn[0] == 'l';
    char t1[16] = {0}, t2[16] = {0};
    sscanf(ops, "%15[^,], %15[^,]", t1, t2);
    int rt1 = reg(t1, NULL), rt2 = reg(t2, NULL);
    int rn, mode; long off; parse_mem(ops, &rn, &off, &mode);
    uint32_t base;
    if (mode == 1) base = isldp ? 0xA8C00000u : 0xA9800000u;       /* pre-index */
    else if (mode == 2) base = isldp ? 0xA8C00000u : 0xA8800000u;  /* post-index */
    else base = isldp ? 0xA9400000u : 0xA9000000u;                 /* signed off */
    uint32_t imm7 = (uint32_t)((off / 8) & 0x7f);
    w = base | (imm7 << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt1;
    b32(&a->text, w); return;
  }

  if (!strcmp(mn, "mul")) { /* MADD Rd,Rn,Rm,XZR */
    char d[16]={0},n[16]={0},m[16]={0}; sscanf(ops,"%15[^,], %15[^,], %15s",d,n,m);
    w = 0x9B007C00u | ((uint32_t)reg(m,NULL)<<16) | ((uint32_t)reg(n,NULL)<<5) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }
  /* the high half of a 64x64 product — how the overflow check on `*` sees the
     bits that do not fit in the low word */
  if (!strcmp(mn, "smulh") || !strcmp(mn, "umulh")) { /* SMULH/UMULH Rd,Rn,Rm */
    char d[16]={0},n[16]={0},m[16]={0}; sscanf(ops,"%15[^,], %15[^,], %15s",d,n,m);
    w = (mn[0]=='s' ? 0x9B407C00u : 0x9BC07C00u) |
        ((uint32_t)reg(m,NULL)<<16) | ((uint32_t)reg(n,NULL)<<5) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }
  if (!strcmp(mn, "msub")) { /* MSUB Rd,Rn,Rm,Ra */
    char d[16]={0},n[16]={0},m[16]={0},ra[16]={0}; sscanf(ops,"%15[^,], %15[^,], %15[^,], %15s",d,n,m,ra);
    w = 0x9B008000u | ((uint32_t)reg(m,NULL)<<16) | ((uint32_t)reg(ra,NULL)<<10) | ((uint32_t)reg(n,NULL)<<5) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }
  if (!strcmp(mn, "sdiv") || !strcmp(mn, "udiv")) {
    char d[16]={0},n[16]={0},m[16]={0}; sscanf(ops,"%15[^,], %15[^,], %15s",d,n,m);
    w = (mn[0]=='s' ? 0x9AC00C00u : 0x9AC00800u) |
        ((uint32_t)reg(m,NULL)<<16) | ((uint32_t)reg(n,NULL)<<5) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }
  /* sign-extend a narrow value to 64 bits: SXTB/SXTH/SXTW are SBFM Xd,Xn,#0,#N */
  if (!strcmp(mn, "sxtb") || !strcmp(mn, "sxth") || !strcmp(mn, "sxtw")) {
    char d[16]={0},n[16]={0}; sscanf(ops,"%15[^,], %15s",d,n);
    uint32_t imms = mn[3]=='b' ? 7u : mn[3]=='h' ? 15u : 31u;
    w = 0x93400000u | (imms<<10) | ((uint32_t)reg(n,NULL)<<5) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }
  if (!strcmp(mn, "and") || !strcmp(mn, "orr") || !strcmp(mn, "eor")) {
    char d[16]={0},n[16]={0},m[16]={0}; sscanf(ops,"%15[^,], %15[^,], %15s",d,n,m);
    if (m[0] == '#') { /* and Xd, Xn, #mask — narrowing an unsigned value */
      uint32_t enc;
      if (strcmp(mn, "and") || !low_ones_imm(strtoull(m + 1, NULL, 0), &enc)) { fail(a, line); return; }
      w = 0x92000000u | enc | ((uint32_t)reg(n,NULL)<<5) | (uint32_t)reg(d,NULL);
      b32(&a->text, w); return;
    }
    uint32_t base = 0xAA000000u;                      /* orr */
    if (!strcmp(mn, "and")) base = 0x8A000000u;
    else if (!strcmp(mn, "eor")) base = 0xCA000000u;
    w = base | ((uint32_t)reg(m,NULL)<<16) | ((uint32_t)reg(n,NULL)<<5) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }
  /* register-form variable shifts: LSLV / LSRV / ASRV */
  if (!strcmp(mn, "lsl") || !strcmp(mn, "lsr") || !strcmp(mn, "asr")) {
    char d[16]={0},n[16]={0},m[16]={0}; sscanf(ops,"%15[^,], %15[^,], %15s",d,n,m);
    /* only the register form is emitted today; an immediate would need UBFM
       and must fail loudly rather than encode reg(-1) garbage */
    if (m[0] == '#') { fail(a, line); return; }
    uint32_t base = 0x9AC02000u;                      /* lslv */
    if (!strcmp(mn, "lsr")) base = 0x9AC02400u;
    else if (!strcmp(mn, "asr")) base = 0x9AC02800u;
    w = base | ((uint32_t)reg(m,NULL)<<16) | ((uint32_t)reg(n,NULL)<<5) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }
  if (!strcmp(mn, "mvn")) { /* ORN Rd, XZR, Rm */
    char d[16]={0},m[16]={0}; sscanf(ops,"%15[^,], %15s",d,m);
    w = 0xAA2003E0u | ((uint32_t)reg(m,NULL)<<16) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }
  if (!strcmp(mn, "neg")) { /* SUB Rd, XZR, Rm */
    char d[16]={0},m[16]={0}; sscanf(ops,"%15[^,], %15s",d,m);
    w = 0xCB0003E0u | ((uint32_t)reg(m,NULL)<<16) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }
  if (!strcmp(mn, "movz") || !strcmp(mn, "movk")) {
    char d[16]={0}; sscanf(ops,"%15[^,]",d);
    long v = imm_after_hash(ops);
    const char *ls = strstr(ops, "lsl"); int hw = 0;
    if (ls) { long sh = strtol(strchr(ls,'#')+1, NULL, 0); hw = (int)(sh/16); }
    uint32_t base = mn[3]=='z' ? 0xD2800000u : 0xF2800000u;
    w = base | ((uint32_t)hw<<21) | (((uint32_t)v & 0xffff)<<5) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }
  if (!strcmp(mn, "csel")) {
    char d[16]={0},n[16]={0},m[16]={0},c[16]={0}; sscanf(ops,"%15[^,], %15[^,], %15[^,], %15s",d,n,m,c);
    int cc = cond_code(c); if (cc<0) { fail(a,line); return; }
    w = 0x9A800000u | ((uint32_t)reg(m,NULL)<<16) | ((uint32_t)cc<<12) | ((uint32_t)reg(n,NULL)<<5) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }

  /* floating point (double) */
  if (!strcmp(mn, "fmov")) {
    char d[16]={0}, n[16]={0}; sscanf(ops, "%15[^,], %15s", d, n);
    if (d[0]=='d' && n[0]=='d')      w = 0x1E604000u | ((uint32_t)atoi(n+1)<<5) | (uint32_t)atoi(d+1);
    else if (d[0]=='d')              w = 0x9E670000u | ((uint32_t)reg(n,NULL)<<5) | (uint32_t)atoi(d+1); /* Xn→Dd */
    else                             w = 0x9E660000u | ((uint32_t)atoi(n+1)<<5) | (uint32_t)reg(d,NULL);  /* Dn→Xd */
    b32(&a->text, w); return;
  }
  if (!strcmp(mn,"fadd")||!strcmp(mn,"fsub")||!strcmp(mn,"fmul")||!strcmp(mn,"fdiv")) {
    char d[16]={0},n[16]={0},m[16]={0}; sscanf(ops,"%15[^,], %15[^,], %15s",d,n,m);
    uint32_t base = !strcmp(mn,"fadd")?0x1E602800u : !strcmp(mn,"fsub")?0x1E603800u :
                    !strcmp(mn,"fmul")?0x1E600800u : 0x1E601800u;
    w = base | ((uint32_t)atoi(m+1)<<16) | ((uint32_t)atoi(n+1)<<5) | (uint32_t)atoi(d+1);
    b32(&a->text, w); return;
  }
  if (!strcmp(mn,"fneg")) {
    char d[16]={0},n[16]={0}; sscanf(ops,"%15[^,], %15s",d,n);
    w = 0x1E614000u | ((uint32_t)atoi(n+1)<<5) | (uint32_t)atoi(d+1);
    b32(&a->text, w); return;
  }
  if (!strcmp(mn,"fcmp")) {
    char n[16]={0},m[16]={0}; sscanf(ops,"%15[^,], %15s",n,m);
    w = 0x1E602000u | ((uint32_t)atoi(m+1)<<16) | ((uint32_t)atoi(n+1)<<5);
    b32(&a->text, w); return;
  }
  if (!strcmp(mn,"scvtf")) { /* Xn → Dd */
    char d[16]={0},n[16]={0}; sscanf(ops,"%15[^,], %15s",d,n);
    w = 0x9E620000u | ((uint32_t)reg(n,NULL)<<5) | (uint32_t)atoi(d+1);
    b32(&a->text, w); return;
  }
  if (!strcmp(mn,"fcvtzs")) { /* Dn → Xd (toward zero) */
    char d[16]={0},n[16]={0}; sscanf(ops,"%15[^,], %15s",d,n);
    w = 0x9E780000u | ((uint32_t)atoi(n+1)<<5) | (uint32_t)reg(d,NULL);
    b32(&a->text, w); return;
  }
  /* FCVT between precisions: `fcvt s0, d0` then `fcvt d0, s0` rounds an f32
     value through single precision (the backend keeps floats in d-registers) */
  if (!strcmp(mn,"fcvt")) {
    char d[16]={0},n[16]={0}; sscanf(ops,"%15[^,], %15s",d,n);
    if (d[0]=='s' && n[0]=='d')      w = 0x1E624000u; /* double → single */
    else if (d[0]=='d' && n[0]=='s') w = 0x1E22C000u; /* single → double */
    else { fail(a, line); return; }
    w |= ((uint32_t)atoi(n+1)<<5) | (uint32_t)atoi(d+1);
    b32(&a->text, w); return;
  }

  if (!strcmp(mn, "cmp")) {
    char n[16] = {0}, m[16] = {0}; sscanf(ops, "%15[^,], %15s", n, m);
    int rn = reg(n, NULL);
    if (m[0] == '#') { /* SUBS XZR, Xn, #imm */
      long v = imm_after_hash(ops);
      w = 0xF100001Fu | ((uint32_t)(v & 0xfff) << 10) | ((uint32_t)rn << 5);
    } else { /* SUBS XZR, Xn, Xm */
      w = 0xEB00001Fu | ((uint32_t)reg(m, NULL) << 16) | ((uint32_t)rn << 5);
    }
    b32(&a->text, w); return;
  }

  if (!strcmp(mn, "cset")) { /* CSINC Rd, XZR, XZR, invert(cond) */
    char d[16] = {0}, c[16] = {0}; sscanf(ops, "%15[^,], %15s", d, c);
    int rd = reg(d, NULL), cc = cond_code(c);
    if (cc < 0) { fail(a, line); return; }
    uint32_t inv = (uint32_t)(cc ^ 1);
    w = 0x9A9F07E0u | (inv << 12) | (uint32_t)rd;
    b32(&a->text, w); return;
  }

  if (!strcmp(mn, "bl")) { /* BL sym (BRANCH26 reloc) */
    char s[64] = {0}; sscanf(ops, "%63s", s);
    add_reloc(a, s, 2, 1);
    w = 0x94000000u;
    b32(&a->text, w); return;
  }

  /* control flow to local labels — resolved in a second pass; emit placeholder
   * and record via a reloc-like note by encoding the base and patching later.
   * We stash the target label name in a side list keyed by text offset. */
  if (!strcmp(mn, "b") || !strcmp(mn, "cbz") || mn[0] == 'b') {
    /* handled in pass 2 (needs label offsets); emit 0 for now */
    b32(&a->text, 0);
    return;
  }

  fail(a, line);
}

/* ------------------------------------------------------------------ */
/* branch patching (pass 2 over text-local control flow)               */
/* ------------------------------------------------------------------ */

typedef struct { uint32_t addr; char mn[16]; char target[64]; int rt; } Branch;

/* ------------------------------------------------------------------ */
/* driver                                                              */
/* ------------------------------------------------------------------ */

static void patch32(Bytes *t, uint32_t at, uint32_t w) {
  t->b[at] = w & 0xff; t->b[at+1] = (w>>8)&0xff; t->b[at+2] = (w>>16)&0xff; t->b[at+3] = (w>>24)&0xff;
}

/* assemble our asm text into sections + labels + relocs (passes 1-3). Returns 0 on success, -1 on an unsupported instruction. */
static int assemble(const char *asm_text, Asm *a) {
  Branch branches[MAXREL]; int nbr = 0;
  size_t sl = strlen(asm_text);
  char *buf = malloc(sl + 1); memcpy(buf, asm_text, sl + 1);

  /* ---- pass 1: assign label offsets, size sections ---- */
  int sect = 1; /* 1=text 2=cstr */
  for (char *ln = strtok(buf, "\n"); ln; ln = strtok(NULL, "\n")) {
    char *s = ln; while (*s == ' ' || *s == '\t') s++;
    if (!*s) continue;
    if (s[0] == '.') { /* directive */
      if (!strncmp(s, ".section", 8) && strstr(s, "__cstring")) sect = 2;
      else if (!strncmp(s, ".section", 8) && strstr(s, "__data")) sect = 3;
      else if (!strncmp(s, ".text", 5)) sect = 1;
      /* .globl / .p2align handled elsewhere / ignored for sizing */
      if (!strncmp(s, ".asciz", 6)) {
        const char *q = strchr(s, '"'); if (q) { q++;
          while (*q && *q != '"') { if (*q == '\\') { q++; } q++; a->cstr.n++; }
          a->cstr.n++; /* NUL */
        }
      } else if (!strncmp(s, ".byte", 5)) {
        const char *c = s + 5;
        while (*c) { while (*c==' '||*c==',') c++; if (!*c) break; strtol(c,(char**)&c,0); a->cstr.n++; }
      } else if (!strncmp(s, ".space", 6)) {
        a->data.n += (size_t)strtol(s + 6, NULL, 0);
      } else if (!strncmp(s, ".quad", 5)) {
        a->data.n += 8;
      }
      continue;
    }
    char *colon = strchr(s, ':');
    if (colon && colon[1] == 0) { *colon = 0; /* label def */
      uint64_t off = sect == 1 ? a->text.n : sect == 2 ? a->cstr.n : a->data.n;
      add_label(a, s, sect, off);
      continue;
    }
    /* instruction — 4 bytes in text */
    if (sect == 1) a->text.n += 4;
  }
  /* mark globals */
  free(buf); buf = malloc(sl + 1); memcpy(buf, asm_text, sl + 1);
  for (char *ln = strtok(buf, "\n"); ln; ln = strtok(NULL, "\n")) {
    char *s = ln; while (*s==' '||*s=='\t') s++;
    if (!strncmp(s, ".globl", 6)) { char nm[64]={0}; sscanf(s+6, "%63s", nm); Label *l=find_label(a,nm); if (l) l->global=1; }
  }

  /* reset section buffers (pass 1 only counted); pass 2 emits bytes */
  a->text.n = 0; a->cstr.n = 0; a->data.n = 0;
  free(buf); buf = malloc(sl + 1); memcpy(buf, asm_text, sl + 1);

  /* ---- pass 2: encode ---- */
  sect = 1;
  for (char *ln = strtok(buf, "\n"); ln; ln = strtok(NULL, "\n")) {
    char *s = ln; while (*s == ' ' || *s == '\t') s++;
    if (!*s) continue;
    if (s[0] == '.') {
      if (!strncmp(s, ".section", 8) && strstr(s, "__cstring")) sect = 2;
      else if (!strncmp(s, ".section", 8) && strstr(s, "__data")) sect = 3;
      else if (!strncmp(s, ".text", 5)) sect = 1;
      else if (!strncmp(s, ".space", 6)) { long nsp = strtol(s+6, NULL, 0); for (long k=0;k<nsp;k++) b8(&a->data, 0); }
      else if (!strncmp(s, ".quad", 5)) {
        char lbl[64] = {0}; sscanf(s + 5, "%63s", lbl);
        if (a->ndrelocs < MAXREL) { Reloc *dr = &a->drelocs[a->ndrelocs++]; dr->addr = (uint32_t)a->data.n; snprintf(dr->sym, sizeof(dr->sym), "%s", lbl); dr->type = 0; dr->pcrel = 0; }
        b64(&a->data, 0);
      }
      else if (!strncmp(s, ".asciz", 6)) {
        const char *q = strchr(s, '"'); if (q) { q++;
          while (*q && *q != '"') {
            unsigned char c = (unsigned char)*q;
            if (c == '\\') { q++; char e=*q; c = e=='n'?'\n':e=='t'?'\t':e=='0'?'\0':e=='\\'?'\\':e=='"'?'"':e; }
            b8(&a->cstr, c); q++;
          }
          b8(&a->cstr, 0);
        }
      } else if (!strncmp(s, ".byte", 5)) {
        const char *c = s + 5;
        while (*c) { while (*c==' '||*c==',') c++; if (!*c) break; long v=strtol(c,(char**)&c,0); b8(&a->cstr,(unsigned)v); }
      }
      continue;
    }
    char *colon = strchr(s, ':');
    if (colon && colon[1] == 0) continue; /* label: already recorded */
    if (sect != 1) continue;

    /* record branch-to-local for pass 3 patching */
    char mn[16] = {0}; int i = 0; const char *pp = s;
    while (*pp && *pp != ' ' && *pp != '\t' && i < 15) mn[i++] = *pp++;
    mn[i] = 0;
    int is_local_branch = 0;
    if (!strcmp(mn, "b") || !strcmp(mn, "cbz") ||
        (mn[0] == 'b' && strcmp(mn, "bl") && cond_code(mn[1]=='.'?mn+2:mn+1) >= 0)) {
      /* target label is the last token */
      char tgt[64] = {0};
      const char *q = s + strlen(s);
      while (q > s && q[-1] != ' ' && q[-1] != '\t' && q[-1] != ',') q--;
      sscanf(q, "%63s", tgt);
      if (find_label(a, tgt)) {
        branches[nbr].addr = (uint32_t)a->text.n;
        snprintf(branches[nbr].mn, sizeof(branches[nbr].mn), "%s", mn);
        snprintf(branches[nbr].target, sizeof(branches[nbr].target), "%s", tgt);
        branches[nbr].rt = 0;
        if (!strcmp(mn, "cbz")) { /* capture Rt (first operand) */
          const char *o = s + strlen(mn); while (*o==' '||*o=='\t') o++;
          branches[nbr].rt = reg(o, NULL);
        }
        nbr++;
        is_local_branch = 1;
      }
    }
    encode(a, s);
    (void)is_local_branch;
  }
  free(buf);

  if (a->failed) { free(buf); return -1; }

  /* ---- pass 3: patch text-local branches (PC-relative, same section) ---- */
  for (int bi = 0; bi < nbr; bi++) {
    Branch *br = &branches[bi];
    Label *l = find_label(a, br->target);
    if (!l) continue;
    long rel = (long)l->off - (long)br->addr; /* bytes */
    long words = rel / 4;
    uint32_t w;
    if (!strcmp(br->mn, "b")) {
      w = 0x14000000u | ((uint32_t)words & 0x3FFFFFF);
    } else if (!strcmp(br->mn, "cbz")) {
      /* cbz Xt, label — Rt is first operand; re-read from text? encode fresh */
      /* find Rt: we stored nothing; recover from the placeholder is impossible,
       * so re-derive: cbz always uses x0 in our backend. */
      w = 0xB4000000u | (((uint32_t)words & 0x7FFFF) << 5) | (uint32_t)br->rt;
    } else { /* conditional b.cc / bcc */
      const char *cc = br->mn[1] == '.' ? br->mn + 2 : br->mn + 1;
      int c = cond_code(cc);
      w = 0x54000000u | (((uint32_t)words & 0x7FFFF) << 5) | (uint32_t)c;
    }
    patch32(&a->text, br->addr, w);
  }
  return 0;
}

char *opo_assemble_macho(const char *asm_text, size_t *out_len) {
  Asm a; memset(&a, 0, sizeof(a));
  if (assemble(asm_text, &a) != 0) { free(a.text.b); free(a.cstr.b); free(a.data.b); return NULL; }

  /* ---- build symbol table ---- */
  /* order: locals (cstr/data labels referenced), then extdef (text globals),
   * then undef (bl targets not defined). */
  char locals[MAXLBL][64]; int nloc = 0;
  char extdef[256][64]; int next = 0;
  char undef[256][64]; int nund = 0;

  /* any defined non-global label targeted by a reloc → local symbol */
  for (int r = 0; r < a.nrelocs; r++) {
    if (a.relocs[r].type == 2) continue; /* bl → text/undef, handled below */
    Label *l = find_label(&a, a.relocs[r].sym);
    if (l && (l->sect == 2 || l->sect == 3) && !l->global) {
      int seen = 0; for (int k = 0; k < nloc; k++) if (!strcmp(locals[k], l->name)) seen = 1;
      if (!seen) snprintf(locals[nloc++], 64, "%s", l->name);
    }
  }
  for (int r = 0; r < a.ndrelocs; r++) { /* .quad target labels */
    Label *l = find_label(&a, a.drelocs[r].sym);
    if (l && (l->sect == 2 || l->sect == 3) && !l->global) {
      int seen = 0; for (int k = 0; k < nloc; k++) if (!strcmp(locals[k], l->name)) seen = 1;
      if (!seen) snprintf(locals[nloc++], 64, "%s", l->name);
    }
  }
  /* global text labels → extdef */
  for (int i = 0; i < a.nlabels; i++)
    if (a.labels[i].global && a.labels[i].sect == 1)
      snprintf(extdef[next++], 64, "%s", a.labels[i].name);
  /* bl targets not defined here → undef external */
  for (int r = 0; r < a.nrelocs; r++) {
    if (a.relocs[r].type != 2) continue;
    const char *nm = a.relocs[r].sym;
    Label *l = find_label(&a, nm);
    if (l && l->global) continue; /* defined here (extdef) */
    int found = 0;
    for (int k = 0; k < nund; k++) if (!strcmp(undef[k], nm)) found = 1;
    if (!found) snprintf(undef[nund++], 64, "%s", nm);
  }

  int nsyms = nloc + next + nund;

  /* string table */
  Bytes strtab = {0};
  b8(&strtab, 0);
  uint32_t strx_local[MAXLBL], strx_ext[256], strx_und[256];
  for (int i = 0; i < nloc; i++) { strx_local[i] = (uint32_t)strtab.n; for (const char *c = locals[i]; *c; c++) b8(&strtab, *c); b8(&strtab, 0); }
  for (int i = 0; i < next; i++) { strx_ext[i] = (uint32_t)strtab.n; for (const char *c = extdef[i]; *c; c++) b8(&strtab, *c); b8(&strtab, 0); }
  for (int i = 0; i < nund; i++) { strx_und[i] = (uint32_t)strtab.n; for (const char *c = undef[i]; *c; c++) b8(&strtab, *c); b8(&strtab, 0); }

  #define SYMIDX(nm, out) do { out = -1; \
    for (int _i=0;_i<nloc;_i++) if(!strcmp(locals[_i],nm)){out=_i;break;} \
    if(out<0) for(int _i=0;_i<next;_i++) if(!strcmp(extdef[_i],nm)){out=nloc+_i;break;} \
    if(out<0) for(int _i=0;_i<nund;_i++) if(!strcmp(undef[_i],nm)){out=nloc+next+_i;break;} \
  } while(0)

  /* ---- layout ---- */
  uint64_t text_sz = a.text.n, cstr_sz = a.cstr.n, data_sz = a.data.n;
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
  uint32_t nreloc = (uint32_t)a.nrelocs;
  uint32_t dreloff = reloff + nreloc * 8;
  uint32_t ndreloc = (uint32_t)a.ndrelocs;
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
  b64(&o, 0); b64(&o, text_sz); b32(&o, text_off); b32(&o, 2);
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
  for (size_t k = 0; k < a.text.n; k++) b8(&o, a.text.b[k]);
  for (size_t k = 0; k < a.cstr.n; k++) b8(&o, a.cstr.b[k]);
  if (have_data) { bpad(&o, data_off); for (size_t k = 0; k < a.data.n; k++) b8(&o, a.data.b[k]); }

  /* __text relocations */
  for (int r = 0; r < a.nrelocs; r++) {
    int idx; SYMIDX(a.relocs[r].sym, idx); if (idx < 0) idx = 0;
    b32(&o, a.relocs[r].addr);
    b32(&o, ((uint32_t)idx & 0xFFFFFF) | ((uint32_t)a.relocs[r].pcrel << 24) |
            (2u << 25) | (1u << 27) | ((uint32_t)a.relocs[r].type << 28));
  }
  /* __data relocations (.quad → UNSIGNED, 8-byte) */
  for (int r = 0; r < a.ndrelocs; r++) {
    int idx; SYMIDX(a.drelocs[r].sym, idx); if (idx < 0) idx = 0;
    b32(&o, a.drelocs[r].addr);
    b32(&o, ((uint32_t)idx & 0xFFFFFF) | (0u << 24) | (3u << 25) | (1u << 27) | (0u << 28));
  }

  /* symbol table */
  for (int i = 0; i < nloc; i++) {
    Label *l = find_label(&a, locals[i]);
    uint8_t nsect = l && l->sect == 3 ? 3 : 2;
    uint64_t val = l ? ((l->sect == 3 ? data_addr : text_sz) + l->off) : 0;
    b32(&o, strx_local[i]); b8(&o, 0x0E); b8(&o, nsect); b16(&o, 0); b64(&o, val);
  }
  for (int i = 0; i < next; i++) {
    Label *l = find_label(&a, extdef[i]);
    b32(&o, strx_ext[i]); b8(&o, 0x0F); b8(&o, 1); b16(&o, 0); b64(&o, l ? l->off : 0);
  }
  for (int i = 0; i < nund; i++) { b32(&o, strx_und[i]); b8(&o, 0x01); b8(&o, 0); b16(&o, 0); b64(&o, 0); }

  /* string table */
  for (size_t k = 0; k < strtab.n; k++) b8(&o, strtab.b[k]);

  free(a.text.b); free(a.cstr.b); free(a.data.b); free(strtab.b);
  *out_len = o.n;
  return (char *)o.b;
}

/* ------------------------------------------------------------------ */
/* ELF static executable (phase C linker)                              */
/* ------------------------------------------------------------------ */

/* the final virtual address of a label given the section base addresses */
static uint64_t label_vaddr(Label *l, uint64_t text_va, uint64_t cstr_va, uint64_t data_va) {
  if (!l) return 0;
  if (l->sect == 1) return text_va + l->off;
  if (l->sect == 2) return cstr_va + l->off;
  return data_va + l->off;
}

char *opo_assemble_elf(const char *asm_text, unsigned long long load_vaddr, size_t *out_len) {
  Asm a; memset(&a, 0, sizeof(a));
  if (assemble(asm_text, &a) != 0) { free(a.text.b); free(a.cstr.b); free(a.data.b); return NULL; }

  /* section virtual addresses: text | cstr (4-align) | data (8-align) */
  uint64_t text_va = load_vaddr;
  uint64_t cstr_va = (text_va + a.text.n + 3) & ~(uint64_t)3;
  uint64_t data_va = (cstr_va + a.cstr.n + 7) & ~(uint64_t)7;
  uint64_t img_end = data_va + a.data.n;

  /* resolve every __text relocation against the final addresses (the linker) */
  for (int r = 0; r < a.nrelocs; r++) {
    Reloc *R = &a.relocs[r];
    Label *l = find_label(&a, R->sym);
    if (!l) { fprintf(stderr, "opo: ELF has an undefined symbol '%s' (freestanding programs can't use libc)\n", R->sym); free(a.text.b); free(a.cstr.b); free(a.data.b); return NULL; }
    uint64_t tgt = label_vaddr(l, text_va, cstr_va, data_va);
    uint64_t here = text_va + R->addr;
    uint32_t w = (uint32_t)a.text.b[R->addr] | ((uint32_t)a.text.b[R->addr+1]<<8) |
                 ((uint32_t)a.text.b[R->addr+2]<<16) | ((uint32_t)a.text.b[R->addr+3]<<24);
    if (R->type == 2) {                 /* BRANCH26 */
      int64_t rel = ((int64_t)tgt - (int64_t)here) >> 2;
      w = (w & 0xFC000000u) | ((uint32_t)rel & 0x03FFFFFFu);
    } else if (R->type == 3) {          /* ADRP PAGE21 */
      int64_t pd = ((int64_t)(tgt & ~(uint64_t)0xFFF)) - ((int64_t)(here & ~(uint64_t)0xFFF));
      int64_t imm = pd >> 12;
      uint32_t immlo = (uint32_t)(imm & 3), immhi = (uint32_t)((imm >> 2) & 0x7FFFF);
      w = (w & 0x9F00001Fu) | (immlo << 29) | (immhi << 5);
    } else if (R->type == 4) {          /* ADD PAGEOFF12 */
      w = (w & ~(0xFFFu << 10)) | (((uint32_t)(tgt & 0xFFF)) << 10);
    }
    a.text.b[R->addr] = w & 0xff; a.text.b[R->addr+1] = (w>>8)&0xff;
    a.text.b[R->addr+2] = (w>>16)&0xff; a.text.b[R->addr+3] = (w>>24)&0xff;
  }
  /* resolve __data .quad relocations (absolute pointer = label vaddr) */
  for (int r = 0; r < a.ndrelocs; r++) {
    Reloc *R = &a.drelocs[r];
    Label *l = find_label(&a, R->sym);
    uint64_t tgt = label_vaddr(l, text_va, cstr_va, data_va);
    for (int k = 0; k < 8; k++) a.data.b[R->addr + k] = (unsigned char)(tgt >> (8*k));
  }

  Label *start = find_label(&a, "_start");
  if (!start) { fprintf(stderr, "opo: freestanding ELF needs a _start entry\n"); free(a.text.b); free(a.cstr.b); free(a.data.b); return NULL; }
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
  for (size_t k=0;k<a.text.n;k++) b8(&o, a.text.b[k]);
  bpad(&o, img_off + (cstr_va - text_va));
  for (size_t k=0;k<a.cstr.n;k++) b8(&o, a.cstr.b[k]);
  bpad(&o, img_off + (data_va - text_va));
  for (size_t k=0;k<a.data.n;k++) b8(&o, a.data.b[k]);

  free(a.text.b); free(a.cstr.b); free(a.data.b);
  *out_len = o.n;
  return (char *)o.b;
}
