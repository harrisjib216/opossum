/* opossum compiler — exact compile-time numbers (SYNTAX.md §6)
 *
 * An untyped constant — a literal, a `const`, or arithmetic over them — is
 * evaluated exactly, with no width, and only checked against a type when it
 * gets one. An integer constant is exact to NUM_INT_BITS bits of magnitude; a
 * float constant is an exact fraction whose numerator and denominator each
 * have up to NUM_BITS bits. A value past either is an error, never a wrap.
 */
#ifndef OPO_NUM_H
#define OPO_NUM_H

#include <stdint.h>

#define NUM_INT_BITS 512 /* the precision of an integer constant */
#define NUM_BITS 4096    /* of a float constant's numerator and denominator */
/* room for a temporary: the product of two such values, or one shifted to
 * the width of an f64 denormal */
#define NUM_LIMBS ((2 * NUM_BITS + 2048) / 32)

/* a magnitude: little-endian 32-bit limbs, `n` of them significant (0 is 0) */
typedef struct {
  uint32_t d[NUM_LIMBS];
  int n;
} Big;

/* why an expression has no constant value */
enum {
  NUM_OK = 0,
  NUM_NONE,     /* not a constant (or not one this module folds) */
  NUM_OVERFLOW, /* past the precision above */
  NUM_DIVZERO,  /* a constant divided by zero */
  NUM_NEGSHIFT, /* a negative constant shift count */
  NUM_NOTINT,   /* an integer operation (`%`, `&`, a shift) on a fraction */
};

typedef struct {
  int st;       /* NUM_OK, or why there is no value */
  int is_float; /* an untyped float constant (`1.5`, `1.0 * 3`), else integer */
  int neg;
  Big num, den; /* |value| = num / den in lowest terms; den is 1 for an integer */
} Num;

void num_none(Num *r, int st);
void num_u64(Num *r, uint64_t v);

/* `42`, `0xFF`, `0o755`, `0b1010`, `1_000_000`, of any length: NUM_OK, or
 * NUM_OVERFLOW past NUM_INT_BITS, or NUM_NONE when it is no integer literal */
void num_parse_int(Num *r, const char *s, int len);
/* `3.14`, `6.02e23`, `1_000.5`, exactly when it fits, else rounded to the
 * nearest f64 (so a literal of any length reads correctly) */
void num_parse_float(Num *r, const char *s, int len);

/* arithmetic; an operand that is not NUM_OK passes its status on */
void num_neg(Num *r, const Num *a);
void num_not(Num *r, const Num *a); /* `~a`: -a - 1, integers only */
void num_add(Num *r, const Num *a, const Num *b);
void num_sub(Num *r, const Num *a, const Num *b);
void num_mul(Num *r, const Num *a, const Num *b);
/* `/`: truncates toward zero when both are integers, exact otherwise */
void num_quo(Num *r, const Num *a, const Num *b);
void num_rem(Num *r, const Num *a, const Num *b); /* sign of `a`, as Go */
/* `&` `|` `^` over the two's complement of integers of any sign */
void num_bits(Num *r, int op, const Num *a, const Num *b); /* op: '&' '|' '^' */
void num_shl(Num *r, const Num *a, const Num *count);
void num_shr(Num *r, const Num *a, const Num *count); /* floors, as Go */

int num_cmp(const Num *a, const Num *b); /* -1, 0, 1; both NUM_OK */
int num_is_int(const Num *a);            /* NUM_OK with a whole value */
int num_is_zero(const Num *a);

/* does the whole value `a` fit a `bits`-wide integer of that signedness? */
int num_fits_int(const Num *a, int is_signed, int bits);
/* the low 64 bits of a whole value's two's complement */
uint64_t num_low64(const Num *a);
/* `a` rounded to nearest-even in a binary float with `prec` significand bits
 * and exponents emin..emax (f64: 53, -1022, 1023; f32: 24, -126, 127). Sets
 * *overflow when the result is past the largest finite value. */
double num_round(const Num *a, int prec, int emin, int emax, int *overflow);
/* the value of a finite double, exactly */
void num_from_double(Num *r, double v);

/* decimal digits of |a| for a whole value (malloc'd) */
char *num_int_text(const Num *a);
/* the shortest decimal that reads back as `v` (always with a `.` or an `e`),
 * into `out` (at least 40 bytes) */
void num_float_text(double v, char *out, int cap);

/* A backend's reading of an integer-literal token: its value when it fits in
 * 64 bits (returns 1), or 0 when it does not. Any length, `_` separators and
 * the 0x/0o/0b prefixes are understood. */
int num_lit_u64(const char *s, int len, uint64_t *out);
/* a float-literal token, `_` separators and all, correctly rounded */
double num_lit_f64(const char *s, int len);
/* the same, rounded once to the nearest f32 (an infinity past its range) */
double num_lit_f32(const char *s, int len);

#endif /* OPO_NUM_H */
