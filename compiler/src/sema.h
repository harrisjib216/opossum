/* opossum compiler — semantic analysis (slice 1)
 *
 * Name/scope resolution and the structural + effect rules that don't yet need a
 * full type system:
 *   - duplicate definitions (top-level, params, locals in a scope)
 *   - assignment to immutable bindings (let / const / params)
 *   - break / continue outside a loop
 *   - throw / try outside a `throws` function
 *   - return-value presence vs. the declared return type
 *
 * Type-based rules (strict bool, no implicit coercion) arrive in slice 2.
 */
#ifndef OPO_SEMA_H
#define OPO_SEMA_H

#include "ast.h"
#include "diag.h"

/* `out` must already be diag_init'd. Fills it with diagnostics; returns the
 * number of errors. Does not print. */
int sema_analyze(const char *path, Node *root, Diagnostics *out);

/* diagnostic codes */
enum {
  SEMA_E_DUP = 1,        /* redefinition in the same scope */
  SEMA_E_IMMUTABLE = 2,  /* assignment to an immutable binding */
  SEMA_E_LOOPCTL = 3,    /* break/continue outside a loop */
  SEMA_E_THROW = 4,      /* throw outside a throws function */
  SEMA_E_TRY = 5,        /* try outside a throws function */
  SEMA_E_RET_VALUE = 6,  /* returning a value from a void function */
  SEMA_E_RET_MISSING = 7,/* missing return value in a typed function */
  SEMA_E_DUP_PARAM = 8,  /* duplicate parameter name */
};

#endif /* OPO_SEMA_H */
