/* opossum compiler — the compile-time interpreter (§13 `comp`)
 *
 * Runs a `comp { … }` block, or folds a `comp` expression, against the
 * program: integer and bool values; `let`/`var`, assignment, `if`, `while` and
 * `return`; top-level `const`s, and calls to functions made of the same. The
 * arithmetic is an i64's, as at run time. A step budget bounds a runaway
 * computation; whatever it cannot run — an overflow, a zero divisor, a shift
 * count past 63, a construct it does not know — has no value (`ok` = 0), never
 * a wrapped one. Sema checks a value against the type it gets (§6); both
 * sema and the C backend use it.
 */
#ifndef OPO_COMPTIME_H
#define OPO_COMPTIME_H

#include "ast.h"

typedef struct {
  int ok;      /* it has a value */
  long long v; /* the value: an integer, or 0/1 */
  int is_bool; /* the value is a bool (`true`, a comparison, `!`, `&&`) */
} CTVal;

CTVal comptime_eval(Node *root, Node *n);

#endif /* OPO_COMPTIME_H */
