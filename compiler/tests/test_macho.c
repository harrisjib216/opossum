/* Unit tests for our own aarch64 encoder (src/macho.c). Built and run by
 * tests/run.sh.
 *
 * Two halves. Every form the native backend emits must encode to exactly the
 * word clang's assembler produces (the expected words below were taken from
 * `clang -c` + otool). And every operand the encoder cannot represent must be
 * refused — the object is not produced at all — instead of being masked into
 * range: `stp x29, x30, [sp, #-672]!` used to come out as `[sp, #352]!`, and
 * `opo elf` reported success with an image that corrupted its caller's stack. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/macho.h"

static int failures = 0;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      printf("  FAIL  encoder: %s\n", msg);                                    \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static uint32_t rd32(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* assemble `body` (instructions under a global _t) into a Mach-O object and copy
 * its __text words out. Returns the word count, or -1 if the encoder refused. */
static int text_words(const char *body, uint32_t *out, int max) {
  size_t bl = strlen(body);
  char *src = malloc(bl + 64);
  snprintf(src, bl + 64, "\t.text\n\t.p2align 2\n\t.globl\t_t\n_t:\n%s", body);
  size_t len = 0;
  char *o = opo_assemble_macho(src, &len);
  free(src);
  if (!o) return -1;
  const unsigned char *b = (const unsigned char *)o;
  /* the first section header follows the 32-byte mach header and the 72-byte
   * segment command: size at +40, file offset at +48 */
  uint32_t size = (uint32_t)(rd32(b + 104 + 40));
  uint32_t off = rd32(b + 104 + 48);
  int n = (int)(size / 4);
  for (int i = 0; i < n && i < max; i++) out[i] = rd32(b + off + 4 * (uint32_t)i);
  free(o);
  return n;
}

static int refused(const char *body) {
  uint32_t w[8];
  return text_words(body, w, 8) < 0;
}

static void test_matches_clang(void) {
  static const struct { const char *line; uint32_t word; } t[] = {
      {"mov x0, #7", 0xD28000E0u},
      {"blr x9", 0xD63F0120u}, /* a call through a function value */
      {"mov w0, #0", 0x52800000u},
      {"mov x0, #-1", 0x92800000u},
      {"mov x0, #-65536", 0x929FFFE0u},
      {"mov x29, sp", 0x910003FDu},
      {"mov sp, x29", 0x910003BFu},
      {"mov x1, x0", 0xAA0003E1u},
      {"mov x0, xzr", 0xAA1F03E0u},
      {"add x0, x29, #16", 0x910043A0u},
      {"add x16, x29, #2, lsl #12", 0x91400BB0u},
      {"sub sp, sp, #1, lsl #12", 0xD14007FFu},
      {"sub sp, sp, #4095", 0xD13FFFFFu},
      {"add sp, sp, #16", 0x910043FFu},
      {"add x0, x1, x0, lsl #3", 0x8B000C20u},
      {"sub x2, x0, x1", 0xCB010002u},
      {"add w0, w1, #3", 0x11000C20u},
      {"ldr x0, [x29, #32760]", 0xF97FFFA0u},
      {"str x0, [x29, #16]", 0xF9000BA0u},
      {"ldr d0, [x29, #24]", 0xFD400FA0u},
      {"str xzr, [x2, #24]", 0xF9000C5Fu},
      {"ldr w0, [x1, #8]", 0xB9400820u},
      {"str x0, [sp, #-16]!", 0xF81F0FE0u},
      {"ldr x0, [sp], #16", 0xF84107E0u},
      {"ldr x0, [x1, x2, lsl #3]", 0xF8627820u},
      {"ldr x0, [x1, x2]", 0xF8626820u},
      {"ldrb w0, [x2]", 0x39400040u},
      {"ldrb w2, [x0], #1", 0x38401402u},
      {"strb w2, [x1, #4095]", 0x393FFC22u},
      {"stp x29, x30, [sp, #-512]!", 0xA9A07BFDu},
      {"stp x29, x30, [sp]", 0xA9007BFDu},
      {"ldp x29, x30, [sp], #504", 0xA8DFFBFDu},
      {"ldp x29, x30, [sp, #16]!", 0xA9C17BFDu},
      {"ldp x29, x30, [sp]", 0xA9407BFDu},
      {"movz x1, #0x0900, lsl #16", 0xD2A12001u},
      {"movz w2, #10", 0x52800142u},
      {"movk x0, #65535, lsl #48", 0xF2FFFFE0u},
      {"cmp x0, #4095", 0xF13FFC1Fu},
      {"cmp x0, x1", 0xEB01001Fu},
      {"cmp w0, w1", 0x6B01001Fu},
      {"and x0, x0, #0xff", 0x92401C00u},
      {"and w0, w0, #0xffff", 0x12003C00u},
      {"cset x0, eq", 0x9A9F17E0u},
      {"cset w0, lt", 0x1A9FA7E0u},
      {"mul w0, w1, w2", 0x1B027C20u},
      {"sdiv x0, x0, x1", 0x9AC10C00u},
      {"neg x0, x0", 0xCB0003E0u},
      {"mvn w0, w1", 0x2A2103E0u},
      {"fmov d0, x9", 0x9E670120u},
      {"fcmp d0, d1", 0x1E612000u},
      {"scvtf d0, x0", 0x9E620000u},
      {"ucvtf d0, x0", 0x9E630000u},
      {"ucvtf d1, x9", 0x9E630121u},
      {"fcvtzs x0, d0", 0x9E780000u},
      {"fcvtzu x0, d0", 0x9E790000u},
      {"fcvtzu x3, d7", 0x9E7900E3u},
      /* the bare-metal boot stub: the FP/SIMD unit on */
      {"movz x0, #0x30, lsl #16", 0xD2A00600u},
      {"msr cpacr_el1, x0", 0xD5181040u},
      {"isb", 0xD5033FDFu},
      /* a pointer's pointee at its own width (F2): 16-bit, 32-bit and f32
       * accesses, and `fence()` */
      {"ldrh w0, [x0]", 0x79400000u},
      {"strh w0, [x1]", 0x79000020u},
      {"ldrh w2, [x3, #4094]", 0x795FFC62u},
      {"strh w4, [x5, #2]", 0x790004A4u},
      {"ldr s0, [x0]", 0xBD400000u},
      {"str s0, [x1]", 0xBD000020u},
      {"ldr s1, [x2, #16380]", 0xBD7FFC41u},
      {"ldr s0, [sp], #16", 0xBC4107E0u},
      {"str s0, [sp, #-16]!", 0xBC1F0FE0u},
      {"str w0, [sp, #-16]!", 0xB81F0FE0u},
      {"ldr w0, [sp], #16", 0xB84107E0u},
      {"ldr w0, [x0]", 0xB9400000u},
      {"str w0, [x1]", 0xB9000020u},
      {"dmb ish", 0xD5033BBFu},
      /* ...and the exception vectors and their handler */
      {"msr vbar_el1, x0", 0xD518C000u},
      {"mrs x10, esr_el1", 0xD538520Au},
      {"mrs x11, elr_el1", 0xD538402Bu},
      {"lsr x12, x10, x13", 0x9ACD254Cu},
      {"and x12, x12, #63", 0x9240158Cu},
      {"and x13, x9, #3", 0x9240052Du},
      /* the stack probe and the bare-metal stack check */
      {"str xzr, [sp]", 0xF90003FFu},
      {"sub x16, sp, #4095", 0xD13FFFF0u},
      {"sub x16, sp, #1, lsl #12", 0xD14007F0u},
      {"sub x16, x16, #16", 0xD1004210u},
      {"cmp x16, x17", 0xEB11021Fu},
      {"mov x16, #9", 0xD2800130u},
      {"cbnz x16, L1", 0xB5000110u},
      {"cbnz w2, L1", 0x350000E2u},
      {"b.lo L1", 0x540000C3u},
      {"cbz w2, L1", 0x340000A2u},
      {"cbz x0, L1", 0xB4000080u},
      {"b.ne L1", 0x54000061u},
      {"bgt L1", 0x5400004Cu},
      {"b L1", 0x14000001u},
  };
  int n = (int)(sizeof(t) / sizeof(t[0]));
  char body[8192] = {0};
  for (int i = 0; i < n; i++) {
    strcat(body, "\t");
    strcat(body, t[i].line);
    strcat(body, "\n");
  }
  strcat(body, "L1:\n\tret\n");
  uint32_t w[128];
  int got = text_words(body, w, 128);
  CHECK(got == n + 1, "the clang-checked program assembles, one word per line");
  int bad = 0;
  for (int i = 0; i < n && i < got; i++)
    if (w[i] != t[i].word) {
      printf("  FAIL  encoder: %s -> %08X, clang says %08X\n", t[i].line, w[i], t[i].word);
      bad++;
    }
  failures += bad;
  if (got == n + 1 && !bad)
    printf("  ok    our encoder matches clang word for word on %d emitted forms\n", n + 1);
}

static void test_refuses_unencodable(void) {
  static const char *bad[] = {
      /* the F36 frame: out of the signed, scaled 7-bit range */
      "\tstp\tx29, x30, [sp, #-672]!\n",
      "\tldp\tx29, x30, [sp], #736\n",
      "\tstp\tx29, x30, [sp, #-20]!\n",
      /* unsigned scaled offsets: too far, misaligned, negative */
      "\tldr\tx0, [x29, #32768]\n",
      "\tldr\tx0, [x29, #12]\n",
      "\tldr\tx0, [x29, #-8]\n",
      "\tstr\td0, [x29, #40000]\n",
      "\tldrb\tw0, [x0, #4096]\n",
      /* pre/post index is a signed 9-bit byte offset */
      "\tstr\tx0, [sp, #-272]!\n",
      "\tldr\tx0, [sp], #256\n",
      /* add/sub imm12 and its shift */
      "\tadd\tx0, x29, #4096\n",
      "\tsub\tsp, sp, #-16\n",
      "\tadd\tx0, x0, #1, lsl #3\n",
      "\tadd\tx0, x0, x1, lsl #64\n",
      "\tcmp\tx0, #4096\n",
      "\tcmp\tx0, #-1\n",
      /* mov / movz / movk imm16 and its shift */
      "\tmov\tx0, #65536\n",
      "\tmov\tx0, #-65537\n",
      "\tmovz\tx0, #65536\n",
      "\tmovk\tx0, #1, lsl #8\n",
      "\tmovz\tw0, #1, lsl #32\n",
      /* logical immediate that is not a run of low ones */
      "\tand\tx0, x0, #0xf0\n",
      /* addressing we do not encode: label offsets, literals, wrong scale, S regs */
      "\tldr\tx0, [x0, Lfoo@PAGEOFF]\n",
      "\tldr\tx0, =5\n",
      "\tldr\tx0, [x1, x2, lsl #2]\n",
      "\tldr\tq0, [x0]\n",
      "\tldp\td0, d1, [sp]\n",
      /* halfword accesses: misaligned or too far, an X register, a register
       * offset; and a barrier other than `dmb ish` */
      "\tldrh\tw0, [x0, #4095]\n",
      "\tstrh\tw0, [x0, #8192]\n",
      "\tldrh\tx0, [x0]\n",
      "\tldrh\tw0, [x0, x1]\n",
      "\tdmb\tsy\n",
      /* branches: undefined target, register forms we do not encode */
      "\tb\tLnowhere\n",
      "\tb.eq\tLnowhere\n",
      "\tcbz\tx0, Lnowhere\n",
      "\tcbnz\tx0, Lnowhere\n",
      "\tcbnz\tsp, L1\nL1:\n",
      "\tblr\tw8\n",
      "\tbr\tx16\n",
      /* other masks and garbage registers */
      "\tfcmp\td0, #0.0\n",
      "\tfmov\td0, #1.0\n",
      "\tucvtf\td0, w0\n",
      "\tfcvtzu\tw0, d0\n",
      "\tmov\tx31, x0\n",
      "\tadd\tx0, sp, x1\n",
      "\tlsl\tx0, x0, #3\n",
      /* system registers it has no numbers for, and the wrong operand kinds */
      "\tmsr\tsctlr_el1, x0\n",
      "\tmsr\tcpacr_el1, w0\n",
      "\tmsr\tcpacr_el1, #3\n",
      "\tmrs\tx0, sctlr_el1\n",
      "\tmrs\tw0, esr_el1\n",
      "\tmrs\tesr_el1, x0\n",
      "\t.p2align 12\n",
      /* directives and sections */
      "\t.word\t5\n",
      "\t.section __TEXT,__const\n",
      "\t.section __TEXT,__cstring,cstring_literals\nLs:\n\t.asciz \"\\033\"\n",
      "\t.section __DATA,__data\nLq:\n\t.quad Lmissing\n",
      "\t.section __DATA,__data\n\t.p2align 4\n",
      "Ldup:\n\tret\nLdup:\n\tret\n",
      /* a reference to a code label that is not a symbol of the object */
      "Lcode:\n\tadrp\tx0, Lcode@PAGE\n",
  };
  int n = (int)(sizeof(bad) / sizeof(bad[0]));
  int ok = 0;
  for (int i = 0; i < n; i++) {
    if (refused(bad[i])) ok++;
    else printf("  FAIL  encoder accepted an operand it cannot encode: %s", bad[i]);
  }
  failures += n - ok;
  if (ok == n) printf("  ok    our encoder refuses all %d unencodable operands instead of masking them\n", n);
}

/* b.cond and cbz reach +/-1MB: one word past that must be refused, one word
 * inside it must not be */
static void test_branch_range(void) {
  int fits = (1 << 18) - 1, past = 1 << 18; /* words between the branch and its target */
  int ok = 1;
  for (int k = 0; k < 2; k++) {
    int fill = (k == 0 ? fits : past) - 1;
    size_t cap = (size_t)fill * 16 + 64;
    char *body = malloc(cap), *p = body;
    p += sprintf(p, "\tb.eq\tLfar\n");
    for (int i = 0; i < fill; i++) p += sprintf(p, "\tmov\tx0, x0\n");
    sprintf(p, "Lfar:\n\tret\n");
    int r = refused(body);
    free(body);
    if (r != k) { ok = 0; printf("  FAIL  encoder: b.eq over %d words was %s\n", fill + 1, r ? "refused" : "accepted"); }
  }
  if (ok) printf("  ok    our encoder refuses a conditional branch beyond +/-1MB and keeps one inside it\n");
  else failures++;
}

/* the bare-metal vector table needs __text aligned to 2 KB: the padding is
 * zero words, the Mach-O section records the alignment, and in an ELF image
 * (loaded page-aligned) the label lands on a 2 KB boundary */
static void test_text_align(void) {
  int ok = 1;
  size_t len = 0;
  char *o = opo_assemble_macho("\t.globl\t_t\n_t:\n\tret\n\t.p2align 11\nLv:\n\tret\n", &len);
  if (!o) {
    ok = 0;
    printf("  FAIL  encoder: refused .p2align 11 in __text\n");
  } else {
    const unsigned char *b = (const unsigned char *)o;
    uint32_t size = rd32(b + 104 + 40), off = rd32(b + 104 + 48), align = rd32(b + 104 + 52);
    int zeros = 1;
    for (uint32_t i = 4; i < 2048; i++) zeros &= b[off + i] == 0;
    if (size != 2052 || align != 11 || !zeros || rd32(b + off + 2048) != 0xD65F03C0u) {
      ok = 0;
      printf("  FAIL  encoder: .p2align 11 gave size %u, align %u, zero padding %d\n", size, align, zeros);
    }
    free(o);
  }
  char *e = opo_assemble_elf("\t.globl\t_start\n_start:\n\tadrp\tx0, Lv@PAGE\n\tadd\tx0, x0, Lv@PAGEOFF\n"
                             "\tret\n\t.p2align 11\nLv:\n\tret\n", 0x40080000ULL, &len);
  /* the image is at file offset 0x1000; the add's imm12 is Lv's page offset */
  if (!e || ((rd32((const unsigned char *)e + 0x1004) >> 10) & 0xfff) != 0x800) {
    ok = 0;
    printf("  FAIL  encoder: the ELF label after .p2align 11 is not at load + 0x800\n");
  }
  free(e);
  if (ok) printf("  ok    our encoder aligns __text to 2 KB for the bare-metal vector table\n");
  else failures++;
}

static void test_elf_refuses(void) {
  size_t len;
  char *e = opo_assemble_elf("\t.globl\t_start\n_start:\n\tstp\tx29, x30, [sp, #-672]!\n\tret\n", 0x40080000ULL, &len);
  CHECK(e == NULL, "the ELF writer refuses the F36 frame too");
  free(e);
  e = opo_assemble_elf("\t.globl\t_start\n_start:\n\tret\n\t.section __DATA,__data\nLq:\n\t.quad Lmissing\n",
                       0x40080000ULL, &len);
  CHECK(e == NULL, "the ELF writer refuses a .quad of an undefined label");
  free(e);
  e = opo_assemble_elf("\t.globl\t_start\n_start:\n\tsub\tsp, sp, #1, lsl #12\n\tret\n", 0x40080000ULL, &len);
  CHECK(e != NULL, "the ELF writer accepts a shifted sub");
  free(e);
}

int main(void) {
  test_matches_clang();
  test_refuses_unencodable();
  test_branch_range();
  test_text_align();
  test_elf_refuses();
  if (failures == 0) return 0;
  printf("  %d encoder check(s) failed\n", failures);
  return 1;
}
