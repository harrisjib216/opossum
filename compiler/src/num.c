/* opossum compiler — exact compile-time numbers. See num.h. */
#include "num.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Magnitudes                                                          */
/* ------------------------------------------------------------------ */

static void big_norm(Big *a) {
  while (a->n > 0 && a->d[a->n - 1] == 0) a->n--;
}
static void big_set(Big *a, uint64_t v) {
  a->n = 0;
  while (v) {
    a->d[a->n++] = (uint32_t)v;
    v >>= 32;
  }
}
static int big_is_one(const Big *a) { return a->n == 1 && a->d[0] == 1; }
static int big_bitlen(const Big *a) {
  if (!a->n) return 0;
  return (a->n - 1) * 32 + (32 - __builtin_clz(a->d[a->n - 1]));
}
static int big_bit(const Big *a, int i) {
  int l = i / 32;
  return l < a->n ? (int)((a->d[l] >> (i % 32)) & 1u) : 0;
}
static int big_ctz(const Big *a) {
  for (int i = 0; i < a->n; i++)
    if (a->d[i]) return i * 32 + __builtin_ctz(a->d[i]);
  return 0;
}
static int big_cmp(const Big *a, const Big *b) {
  if (a->n != b->n) return a->n < b->n ? -1 : 1;
  for (int i = a->n - 1; i >= 0; i--)
    if (a->d[i] != b->d[i]) return a->d[i] < b->d[i] ? -1 : 1;
  return 0;
}
/* r = a + b; 0 when it does not fit (r may alias either) */
static int big_add(Big *r, const Big *a, const Big *b) {
  int n = a->n > b->n ? a->n : b->n;
  uint64_t carry = 0;
  for (int i = 0; i < n; i++) {
    uint64_t s = (uint64_t)(i < a->n ? a->d[i] : 0) + (i < b->n ? b->d[i] : 0) + carry;
    r->d[i] = (uint32_t)s;
    carry = s >> 32;
  }
  if (carry) {
    if (n == NUM_LIMBS) return 0;
    r->d[n++] = (uint32_t)carry;
  }
  r->n = n;
  return 1;
}
/* r = a - b, for a >= b (r may alias either) */
static void big_sub(Big *r, const Big *a, const Big *b) {
  int64_t borrow = 0;
  for (int i = 0; i < a->n; i++) {
    int64_t s = (int64_t)a->d[i] - (i < b->n ? b->d[i] : 0) - borrow;
    borrow = s < 0;
    r->d[i] = (uint32_t)(s + (borrow ? ((int64_t)1 << 32) : 0));
  }
  r->n = a->n;
  big_norm(r);
}
/* r = a * b; 0 when it does not fit (r may alias either) */
static int big_mul(Big *r, const Big *a, const Big *b) {
  if (!a->n || !b->n) {
    r->n = 0;
    return 1;
  }
  int n = a->n + b->n;
  if (n > NUM_LIMBS + 1) return 0;
  uint32_t t[NUM_LIMBS + 1];
  memset(t, 0, sizeof(uint32_t) * (size_t)n);
  for (int i = 0; i < a->n; i++) {
    uint64_t carry = 0;
    for (int j = 0; j < b->n; j++) {
      uint64_t p = (uint64_t)a->d[i] * b->d[j] + t[i + j] + carry;
      t[i + j] = (uint32_t)p;
      carry = p >> 32;
    }
    t[i + b->n] = (uint32_t)carry;
  }
  while (n > 0 && t[n - 1] == 0) n--;
  if (n > NUM_LIMBS) return 0;
  memcpy(r->d, t, sizeof(uint32_t) * (size_t)n);
  r->n = n;
  return 1;
}
/* r = a * m + add, small factors (r may alias a); 0 when it does not fit */
static int big_mul_small(Big *r, const Big *a, uint32_t m, uint32_t add) {
  uint64_t carry = add;
  int n = a->n;
  for (int i = 0; i < n; i++) {
    uint64_t p = (uint64_t)a->d[i] * m + carry;
    r->d[i] = (uint32_t)p;
    carry = p >> 32;
  }
  if (carry) {
    if (n == NUM_LIMBS) return 0;
    r->d[n++] = (uint32_t)carry;
  }
  r->n = n;
  big_norm(r);
  return 1;
}
/* r = a << k; 0 when it does not fit (r may alias a) */
static int big_shl(Big *r, const Big *a, int k) {
  if (!a->n) {
    r->n = 0;
    return 1;
  }
  if (big_bitlen(a) + k > NUM_LIMBS * 32) return 0;
  Big t = *a;
  int ls = k / 32, bs = k % 32;
  int n = t.n + ls + 1;
  for (int i = n - 1; i >= 0; i--) {
    int s = i - ls;
    uint64_t hi = (s >= 0 && s < t.n) ? t.d[s] : 0;
    uint64_t lo = (s - 1 >= 0 && s - 1 < t.n) ? t.d[s - 1] : 0;
    r->d[i] = bs ? (uint32_t)((hi << bs) | (lo >> (32 - bs))) : (uint32_t)hi;
  }
  r->n = n;
  big_norm(r);
  return 1;
}
/* r = a >> k (r may alias a) */
static void big_shr(Big *r, const Big *a, int k) {
  int ls = k / 32, bs = k % 32;
  if (ls >= a->n) {
    r->n = 0;
    return;
  }
  int n = a->n - ls;
  for (int i = 0; i < n; i++) {
    uint64_t lo = a->d[i + ls];
    uint64_t hi = i + ls + 1 < a->n ? a->d[i + ls + 1] : 0;
    r->d[i] = bs ? (uint32_t)((lo >> bs) | (hi << (32 - bs))) : (uint32_t)lo;
  }
  r->n = n;
  big_norm(r);
}
/* q = a / b, rem = a % b, for b != 0 (q and rem distinct from a and b) */
static void big_divmod(Big *q, Big *rem, const Big *a, const Big *b) {
  if (b->n == 1) { /* one-limb divisor: schoolbook short division */
    uint64_t r = 0;
    q->n = a->n;
    for (int i = a->n - 1; i >= 0; i--) {
      uint64_t cur = (r << 32) | a->d[i];
      q->d[i] = (uint32_t)(cur / b->d[0]);
      r = cur % b->d[0];
    }
    big_norm(q);
    big_set(rem, r);
    return;
  }
  q->n = a->n;
  memset(q->d, 0, sizeof(uint32_t) * (size_t)a->n);
  rem->n = 0;
  for (int i = big_bitlen(a) - 1; i >= 0; i--) {
    uint32_t carry = (uint32_t)big_bit(a, i); /* rem = rem * 2 + bit: rem < b fits */
    for (int j = 0; j < rem->n; j++) {
      uint32_t top = rem->d[j] >> 31;
      rem->d[j] = (rem->d[j] << 1) | carry;
      carry = top;
    }
    if (carry) rem->d[rem->n++] = carry;
    if (big_cmp(rem, b) >= 0) {
      big_sub(rem, rem, b);
      q->d[i / 32] |= 1u << (i % 32);
    }
  }
  big_norm(q);
}
/* r = gcd(a, b), binary (r may alias either) */
static void big_gcd(Big *r, const Big *a, const Big *b) {
  if (!a->n) { *r = *b; return; }
  if (!b->n) { *r = *a; return; }
  static Big bu, bv; /* too big to copy around on every step */
  Big *u = &bu, *v = &bv;
  *u = *a;
  *v = *b;
  int za = big_ctz(u), zb = big_ctz(v);
  int shift = za < zb ? za : zb;
  big_shr(u, u, za);
  do {
    big_shr(v, v, big_ctz(v));
    if (big_cmp(u, v) > 0) {
      Big *t = u;
      u = v;
      v = t;
    }
    big_sub(v, v, u);
  } while (v->n);
  big_shl(r, u, shift);
}
static uint64_t big_low64(const Big *a) {
  uint64_t v = 0;
  if (a->n > 0) v = a->d[0];
  if (a->n > 1) v |= (uint64_t)a->d[1] << 32;
  return v;
}

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

void num_none(Num *r, int st) {
  r->st = st;
  r->is_float = 0;
  r->neg = 0;
  r->num.n = 0;
  big_set(&r->den, 1);
}
void num_u64(Num *r, uint64_t v) {
  num_none(r, NUM_OK);
  big_set(&r->num, v);
}
static int bad(Num *r, const Num *a, const Num *b) {
  int st = a->st != NUM_OK ? a->st : (b && b->st != NUM_OK) ? b->st : NUM_OK;
  if (st != NUM_OK) num_none(r, st);
  return st != NUM_OK;
}
/* lowest terms, one zero, and the precision checked */
static void num_fin(Num *r) {
  if (r->st != NUM_OK) return;
  if (!r->num.n) {
    r->neg = 0;
    big_set(&r->den, 1);
    return;
  }
  if (!big_is_one(&r->den)) {
    Big g, q, rem;
    big_gcd(&g, &r->num, &r->den);
    if (!big_is_one(&g)) {
      big_divmod(&q, &rem, &r->num, &g);
      r->num = q;
      big_divmod(&q, &rem, &r->den, &g);
      r->den = q;
    }
  }
  int cap = r->is_float ? NUM_BITS : NUM_INT_BITS;
  if (big_bitlen(&r->num) > cap || big_bitlen(&r->den) > NUM_BITS) num_none(r, NUM_OVERFLOW);
}

int num_is_int(const Num *a) { return a->st == NUM_OK && big_is_one(&a->den); }
int num_is_zero(const Num *a) { return a->st == NUM_OK && !a->num.n; }

/* digits in `base` → a magnitude; 0 when it does not fit */
static int big_digits(Big *r, const char *s, int len, int base, int *ok_digits) {
  r->n = 0;
  int any = 0;
  for (int i = 0; i < len; i++) {
    char ch = s[i];
    int d;
    if (ch == '_') continue;
    if (ch >= '0' && ch <= '9') d = ch - '0';
    else if (ch >= 'a' && ch <= 'f') d = ch - 'a' + 10;
    else if (ch >= 'A' && ch <= 'F') d = ch - 'A' + 10;
    else { *ok_digits = 0; return 1; }
    if (d >= base) { *ok_digits = 0; return 1; }
    any = 1;
    if (!big_mul_small(r, r, (uint32_t)base, (uint32_t)d)) return 0;
  }
  *ok_digits = any;
  return 1;
}

void num_parse_int(Num *r, const char *s, int len) {
  int base = 10;
  num_none(r, NUM_OK);
  if (len > 2 && s[0] == '0') {
    if (s[1] == 'x' || s[1] == 'X') base = 16;
    else if (s[1] == 'o' || s[1] == 'O') base = 8;
    else if (s[1] == 'b' || s[1] == 'B') base = 2;
    if (base != 10) s += 2, len -= 2;
  }
  int ok = 1;
  if (!big_digits(&r->num, s, len, base, &ok)) { num_none(r, NUM_OVERFLOW); return; }
  if (!ok) { num_none(r, NUM_NONE); return; }
  num_fin(r);
}

/* r = 10^k; 0 when it does not fit */
static int big_pow10(Big *r, long k) {
  big_set(r, 1);
  for (; k >= 9; k -= 9)
    if (!big_mul_small(r, r, 1000000000u, 0)) return 0;
  static const uint32_t p[] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000};
  return big_mul_small(r, r, p[k], 0);
}

void num_parse_float(Num *r, const char *s, int len) {
  char *buf = malloc((size_t)len + 1);
  int n = 0;
  for (int i = 0; i < len; i++)
    if (s[i] != '_') buf[n++] = s[i];
  buf[n] = '\0';
  /* mantissa digits (the point removed), the count after the point, the
   * exponent: value = M * 10^(exp - frac) */
  num_none(r, NUM_OK);
  r->is_float = 1;
  int i = 0, frac = 0, exact = 1;
  long exp = 0;
  Big *m = &r->num;
  m->n = 0;
  for (; i < n && buf[i] >= '0' && buf[i] <= '9'; i++)
    if (exact && !big_mul_small(m, m, 10, (uint32_t)(buf[i] - '0'))) exact = 0;
  if (i < n && buf[i] == '.')
    for (i++; i < n && buf[i] >= '0' && buf[i] <= '9'; i++, frac++)
      if (exact && !big_mul_small(m, m, 10, (uint32_t)(buf[i] - '0'))) exact = 0;
  if (i < n && (buf[i] == 'e' || buf[i] == 'E')) {
    int eneg = 0;
    i++;
    if (i < n && (buf[i] == '+' || buf[i] == '-')) eneg = buf[i++] == '-';
    for (; i < n && buf[i] >= '0' && buf[i] <= '9'; i++)
      if (exp < 1000000) exp = exp * 10 + (buf[i] - '0');
    if (eneg) exp = -exp;
  }
  long e10 = exp - frac;
  if (exact && m->n && (e10 > 100000 || e10 < -100000)) exact = 0;
  if (exact && m->n) {
    Big p;
    if (!big_pow10(&p, e10 < 0 ? -e10 : e10)) exact = 0;
    else if (e10 >= 0) exact = big_mul(m, m, &p);
    else r->den = p;
  }
  if (exact) num_fin(r);
  if (!exact || r->st != NUM_OK) {
    /* too long to hold exactly: the nearest f64, which is what it means */
    double v = strtod(buf, NULL);
    if (isinf(v)) num_none(r, NUM_OVERFLOW);
    else num_from_double(r, v);
  }
  free(buf);
}

void num_from_double(Num *r, double v) {
  num_none(r, NUM_OK);
  r->is_float = 1;
  if (v < 0) r->neg = 1, v = -v;
  if (v == 0) { r->neg = 0; return; }
  int e;
  double f = frexp(v, &e); /* v = f * 2^e, 0.5 <= f < 1 */
  uint64_t mant = (uint64_t)ldexp(f, 53);
  e -= 53;
  big_set(&r->num, mant);
  if (e >= 0) big_shl(&r->num, &r->num, e);
  else big_shl(&r->den, &r->den, -e);
  num_fin(r);
}

void num_neg(Num *r, const Num *a) {
  if (r != a) *r = *a;
  if (r->st == NUM_OK && r->num.n) r->neg = !r->neg;
}

/* r = (xneg ? -x : x) + (yneg ? -y : y) as a sign and a magnitude */
static int signed_add(Big *r, int *rneg, const Big *x, int xneg, const Big *y, int yneg) {
  if (xneg == yneg) {
    *rneg = xneg;
    return big_add(r, x, y);
  }
  if (big_cmp(x, y) >= 0) {
    *rneg = xneg;
    big_sub(r, x, y);
  } else {
    *rneg = yneg;
    big_sub(r, y, x);
  }
  return 1;
}

static void add_signed(Num *r, const Num *a, const Num *b, int bneg) {
  if (bad(r, a, b)) return;
  Num t;
  num_none(&t, NUM_OK);
  t.is_float = a->is_float || b->is_float;
  if (big_is_one(&a->den) && big_is_one(&b->den)) {
    if (!signed_add(&t.num, &t.neg, &a->num, a->neg, &b->num, bneg)) t.st = NUM_OVERFLOW;
  } else {
    Big x, y;
    if (!big_mul(&x, &a->num, &b->den) || !big_mul(&y, &b->num, &a->den) ||
        !big_mul(&t.den, &a->den, &b->den) ||
        !signed_add(&t.num, &t.neg, &x, a->neg, &y, bneg))
      t.st = NUM_OVERFLOW;
  }
  num_fin(&t);
  *r = t;
}
void num_add(Num *r, const Num *a, const Num *b) { add_signed(r, a, b, b->neg); }
void num_sub(Num *r, const Num *a, const Num *b) {
  add_signed(r, a, b, b->num.n ? !b->neg : 0);
}

void num_mul(Num *r, const Num *a, const Num *b) {
  if (bad(r, a, b)) return;
  Num t;
  num_none(&t, NUM_OK);
  t.is_float = a->is_float || b->is_float;
  t.neg = a->neg != b->neg;
  if (!big_mul(&t.num, &a->num, &b->num) || !big_mul(&t.den, &a->den, &b->den))
    t.st = NUM_OVERFLOW;
  num_fin(&t);
  *r = t;
}

void num_quo(Num *r, const Num *a, const Num *b) {
  if (bad(r, a, b)) return;
  if (!b->num.n) { num_none(r, NUM_DIVZERO); return; }
  Num t;
  num_none(&t, NUM_OK);
  t.is_float = a->is_float || b->is_float;
  t.neg = a->neg != b->neg;
  if (!t.is_float) { /* two integers: truncate toward zero */
    Big rem;
    big_divmod(&t.num, &rem, &a->num, &b->num);
  } else if (!big_mul(&t.num, &a->num, &b->den) || !big_mul(&t.den, &a->den, &b->num)) {
    t.st = NUM_OVERFLOW;
  }
  num_fin(&t);
  *r = t;
}

void num_rem(Num *r, const Num *a, const Num *b) {
  if (bad(r, a, b)) return;
  if (a->is_float || b->is_float) { num_none(r, NUM_NOTINT); return; }
  if (!b->num.n) { num_none(r, NUM_DIVZERO); return; }
  Num t;
  Big q;
  num_none(&t, NUM_OK);
  t.neg = a->neg;
  big_divmod(&q, &t.num, &a->num, &b->num);
  num_fin(&t);
  *r = t;
}

void num_not(Num *r, const Num *a) {
  if (bad(r, a, NULL)) return;
  if (a->is_float) { num_none(r, NUM_NOTINT); return; }
  Num one, t;
  num_u64(&one, 1);
  num_neg(&t, a);
  num_sub(r, &t, &one);
}

/* the two's complement of an integer in `limbs` limbs */
static void to_twos(Big *r, const Num *a, int limbs) {
  memset(r->d, 0, sizeof(uint32_t) * (size_t)limbs);
  memcpy(r->d, a->num.d, sizeof(uint32_t) * (size_t)a->num.n);
  r->n = limbs;
  if (!a->neg) return;
  uint64_t carry = 1;
  for (int i = 0; i < limbs; i++) {
    uint64_t s = (uint64_t)(uint32_t)~r->d[i] + carry;
    r->d[i] = (uint32_t)s;
    carry = s >> 32;
  }
}
void num_bits(Num *r, int op, const Num *a, const Num *b) {
  if (bad(r, a, b)) return;
  if (a->is_float || b->is_float) { num_none(r, NUM_NOTINT); return; }
  /* one limb more than either needs, so the top bit is the sign */
  int limbs = (a->num.n > b->num.n ? a->num.n : b->num.n) + 1;
  Big x, y;
  to_twos(&x, a, limbs);
  to_twos(&y, b, limbs);
  Num t;
  num_none(&t, NUM_OK);
  for (int i = 0; i < limbs; i++)
    t.num.d[i] = op == '&' ? x.d[i] & y.d[i] : op == '|' ? x.d[i] | y.d[i] : x.d[i] ^ y.d[i];
  t.num.n = limbs;
  if (t.num.d[limbs - 1] >> 31) { /* negative: back to a magnitude */
    t.neg = 1;
    uint64_t carry = 1;
    for (int i = 0; i < limbs; i++) {
      uint64_t s = (uint64_t)(uint32_t)~t.num.d[i] + carry;
      t.num.d[i] = (uint32_t)s;
      carry = s >> 32;
    }
  }
  big_norm(&t.num);
  num_fin(&t);
  *r = t;
}

/* a shift count: a whole, non-negative value; -1 when it is not one */
static int shift_count(Num *r, const Num *count, int *k) {
  if (!big_is_one(&count->den)) { num_none(r, NUM_NOTINT); return 0; }
  if (count->neg) { num_none(r, NUM_NEGSHIFT); return 0; }
  *k = big_bitlen(&count->num) > 20 ? (1 << 20) : (int)big_low64(&count->num);
  return 1;
}
void num_shl(Num *r, const Num *a, const Num *count) {
  if (bad(r, a, count)) return;
  int k;
  if (!big_is_one(&a->den)) { num_none(r, NUM_NOTINT); return; }
  if (!shift_count(r, count, &k)) return;
  Num t = *a;
  t.is_float = 0;
  if (t.num.n && (k > NUM_INT_BITS || !big_shl(&t.num, &t.num, k))) t.st = NUM_OVERFLOW;
  num_fin(&t);
  *r = t;
}
void num_shr(Num *r, const Num *a, const Num *count) {
  if (bad(r, a, count)) return;
  int k;
  if (!big_is_one(&a->den)) { num_none(r, NUM_NOTINT); return; }
  if (!shift_count(r, count, &k)) return;
  Num t = *a;
  t.is_float = 0;
  if (!t.neg) {
    big_shr(&t.num, &t.num, k);
  } else { /* floor: -((|a| - 1) >> k) - 1 */
    Big one;
    big_set(&one, 1);
    big_sub(&t.num, &t.num, &one);
    big_shr(&t.num, &t.num, k);
    big_add(&t.num, &t.num, &one);
  }
  num_fin(&t);
  *r = t;
}

int num_cmp(const Num *a, const Num *b) {
  int as = a->num.n ? (a->neg ? -1 : 1) : 0, bs = b->num.n ? (b->neg ? -1 : 1) : 0;
  if (as != bs) return as < bs ? -1 : 1;
  if (!as) return 0;
  Big x, y;
  big_mul(&x, &a->num, &b->den); /* both fit: the limbs leave room for a product */
  big_mul(&y, &b->num, &a->den);
  int c = big_cmp(&x, &y);
  return as < 0 ? -c : c;
}

int num_fits_int(const Num *a, int is_signed, int bits) {
  if (!num_is_int(a)) return 0;
  int bl = big_bitlen(&a->num);
  if (!a->neg) return bl <= (is_signed ? bits - 1 : bits);
  if (!is_signed) return 0;
  /* -2^(bits-1) is the one negative value as wide as the type */
  return bl < bits || (bl == bits && big_ctz(&a->num) == bits - 1);
}

uint64_t num_low64(const Num *a) {
  uint64_t v = big_low64(&a->num);
  return a->neg ? ~v + 1 : v;
}

double num_round(const Num *a, int prec, int emin, int emax, int *overflow) {
  *overflow = 0;
  if (!a->num.n) return 0.0;
  const Big *n = &a->num, *d = &a->den;
  /* e: 2^e <= n/d < 2^(e+1) */
  int e = big_bitlen(n) - big_bitlen(d);
  Big t;
  if (e >= 0) big_shl(&t, d, e);
  else big_shl(&t, n, -e);
  if (e >= 0 ? big_cmp(n, &t) < 0 : big_cmp(&t, d) < 0) e--;
  if (e > emax) { *overflow = 1; return 0.0; }
  /* the unit in the last place, past which bits are rounded off */
  int u = e - (prec - 1);
  if (u < emin - (prec - 1)) u = emin - (prec - 1);
  Big q, rem, num = *n, den = *d;
  if (u >= 0) big_shl(&den, &den, u);
  else big_shl(&num, &num, -u);
  big_divmod(&q, &rem, &num, &den);
  /* to nearest, ties to even */
  big_shl(&rem, &rem, 1);
  int c = big_cmp(&rem, &den);
  if (c > 0 || (c == 0 && (q.n && (q.d[0] & 1u)))) {
    Big one;
    big_set(&one, 1);
    big_add(&q, &q, &one);
  }
  double v = ldexp((double)big_low64(&q), u);
  if (u + big_bitlen(&q) - 1 > emax) { *overflow = 1; return 0.0; }
  return a->neg ? -v : v;
}

char *num_int_text(const Num *a) {
  /* 10 decimal digits per 32 bits is generous */
  size_t cap = (size_t)a->num.n * 10 + 2;
  char *out = malloc(cap), *p = out + cap - 1;
  *p = '\0';
  Big t = a->num, q, r, chunk;
  big_set(&chunk, 1000000000u);
  if (!t.n) *--p = '0';
  while (t.n) {
    big_divmod(&q, &r, &t, &chunk);
    uint32_t v = (uint32_t)big_low64(&r);
    t = q;
    for (int k = 0; k < 9 && (t.n || v); k++) {
      *--p = (char)('0' + v % 10);
      v /= 10;
    }
  }
  memmove(out, p, strlen(p) + 1);
  return out;
}

void num_float_text(double v, char *out, int cap) {
  for (int p = 1; p <= 17; p++) {
    snprintf(out, (size_t)cap, "%.*g", p, v);
    if (strtod(out, NULL) == v) break;
  }
  if (!strpbrk(out, ".eE")) {
    size_t l = strlen(out);
    if ((int)l + 3 <= cap) memcpy(out + l, ".0", 3);
  }
}

int num_lit_u64(const char *s, int len, uint64_t *out) {
  Num v;
  num_parse_int(&v, s, len);
  if (v.st != NUM_OK || big_bitlen(&v.num) > 64) return 0;
  *out = big_low64(&v.num);
  return 1;
}

double num_lit_f64(const char *s, int len) {
  char *buf = malloc((size_t)len + 1);
  int n = 0;
  for (int i = 0; i < len; i++)
    if (s[i] != '_') buf[n++] = s[i];
  buf[n] = '\0';
  double v = strtod(buf, NULL);
  free(buf);
  return v;
}

double num_lit_f32(const char *s, int len) {
  Num v;
  int over = 0;
  num_parse_float(&v, s, len);
  if (v.st != NUM_OK) return (double)(float)num_lit_f64(s, len);
  double d = num_round(&v, 24, -126, 127, &over);
  return over ? (v.neg ? -HUGE_VAL : HUGE_VAL) : d;
}
