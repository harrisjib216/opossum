/* opossum compiler — semantic analysis (slices 1 & 2)
 *
 * Slice 1 — name/scope resolution and structural + effect rules:
 *   - duplicate definitions (top-level, params, locals in a scope)
 *   - assignment to immutable bindings (let / const / params), including any
 *     field or element reached from one, and calling a `self: *T` method on one
 *   - break / continue outside a loop
 *   - throw / try outside a `throws` function
 *   - return-value presence vs. the declared return type
 *   - every path of a function with a result returns one; `-> never` never does
 *
 * Slice 2 — the flagship "no-magic" type rules:
 *   - conditions must be `bool` (no truthiness)
 *   - operands of `&&` / `||` / `!` must be `bool`
 *   - no implicit numeric coercion (mixing distinct numeric types is an error;
 *     untyped literals adapt; `T(x)` converts explicitly)
 *   - typed `let`/`var` initializers and assignments must be type-compatible
 *   - an integer constant must fit the sized integer type it adapts to, and a
 *     float literal is never accepted where an integer type is required
 * Inference is conservative: anything it can't resolve is `unknown` and never errors.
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
  SEMA_E_NONBOOL_COND = 9,/* condition is not bool (no truthiness) */
  SEMA_E_NONBOOL_OP = 10, /* operand of &&/||/! is not bool */
  SEMA_E_NUM_MIX = 11,    /* mixing distinct numeric types without conversion */
  SEMA_E_ASSIGN_TYPE = 12,/* initializer/assignment type mismatch */
  SEMA_E_ARITY = 13,      /* wrong number of arguments in a call */
  SEMA_E_STRUCT_EQ = 14,  /* `==` on struct values that have no structural equality */
  SEMA_E_NONEXHAUSTIVE = 15, /* enum switch missing variants / switch expression without else */
  SEMA_E_MUT_RECV = 16,   /* mutating method (`self: *T`) called on an immutable receiver */
  SEMA_E_MUT_BORROW = 17, /* `&x` of an immutable binding where a mutable `*T` is required */
  /* struct literals and field defaults (F26) */
  SEMA_E_NO_FIELD = 40,      /* literal names a field the struct lacks / too many values,
                              * or `p.x` names no field or method of `p`'s struct */
  SEMA_E_DUP_FIELD = 41,     /* literal initializes the same field twice */
  SEMA_E_FIELD_ORDER = 42,   /* positional value after a named field */
  SEMA_E_FIELD_DEFAULT = 43, /* field default is not a constant expression */
  /* integer literal ranges (F26) */
  SEMA_E_INT_RANGE = 44,     /* a constant does not fit the type it is used at, or any (§6) */
  SEMA_E_FLOAT_AT_INT = 45,  /* a float literal (or, in wrapTruncate, any float) where an integer is required */
  /* default and named arguments (§7) */
  SEMA_E_NO_PARAM = 50,      /* a call names a parameter the function does not have */
  SEMA_E_DUP_ARG = 51,       /* a call binds the same parameter twice */
  SEMA_E_ARG_ORDER = 52,     /* a positional argument after a named one */
  SEMA_E_PARAM_DEFAULT = 53, /* a parameter default is not a constant expression */
  /* every path returns (F34) */
  SEMA_E_NO_BODY = 54,       /* a function with no body that is not `@extern` */
  SEMA_E_NEVER_RETURNS = 55, /* a `-> never` function that returns or reaches its end */
  SEMA_E_BUILTIN_NAME = 56,  /* a top-level declaration named like a built-in type */
  SEMA_E_ERRSET_CASE = 57,   /* `E.bad` for a case of `error E { … }`: it is `error.bad` (§10) */
  SEMA_E_CONST_DIVZERO = 66, /* a constant expression divides by zero (§6) */
  /* loop labels and `loop` as a value (§8) */
  SEMA_E_NO_LABEL = 60,      /* break/continue names no enclosing loop */
  SEMA_E_DUP_LABEL = 61,     /* a loop label shadows an enclosing loop's label */
  SEMA_E_BREAK_VALUE = 62,   /* `break v` where the loop yields no value */
  SEMA_E_BREAK_TYPE = 63,    /* two `break` values of one loop disagree */
  SEMA_E_LOOP_NO_VALUE = 64, /* a loop used as a value never breaks with one */
  /* module visibility (§14) */
  SEMA_E_PRIVATE = 46,        /* a non-`pub` top-level declaration used/imported
                               * from another module */
  SEMA_E_PRIVATE_MEMBER = 47, /* a non-`pub` field or method of another module's
                               * struct (also in a struct literal, §17) */
  SEMA_E_WRAPTRUNC = 48,      /* `wrapTruncate(T, x)` used with a non-integer T or bad arity */
  /* capabilities (§12) */
  SEMA_E_CTX_MEMBER = 67,     /* `ctx.x` names no member of the built-in `Context` */
  SEMA_E_ORELSE = 68,         /* `a orelse d` where `a` is no optional (§10) */
  SEMA_E_ATTR = 69,           /* `@x` names no attribute (§15) */
  SEMA_E_UNKNOWN_FN = 70,     /* a name nothing declares, called (`f(…)`) or read */
  SEMA_E_ARRAY_LEN = 71,      /* `[n]T` where `n` is a runtime binding, no constant (§5) */
  /* contracts (§17) */
  SEMA_E_RESULT = 72,         /* `result` with no return value to name: in a `requires`,
                               * or the `ensures` of a function that returns nothing */
  SEMA_E_CONTRACT_NO_BODY = 73, /* a `requires`/`ensures` on a function with no body here
                                 * (`@extern`, a protocol requirement): nothing checks it */
  SEMA_E_DEFER_LOOP = 74,     /* a `defer`/`errdefer` inside a loop's body (§10) */
  SEMA_E_GENERIC_UNBOUND = 75, /* a generic call no argument of which decides a type
                                * variable (`zero()` for `func zero<T>() -> T`) */
  SEMA_E_NO_CASE = 80,        /* `Color.purple`: the enum has no such case */
  SEMA_E_FRAME_VIEW = 76,     /* a returned slice views the function's own frame
                               * (an array literal, a local array, …) (§11d) */
};

#endif /* OPO_SEMA_H */
