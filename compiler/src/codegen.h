/* opossum compiler — code generation (slice 1: emit C)
 *
 * Lowers a checked AST to C source, which clang then compiles to a native
 * binary. This is backend "phase A" (see compiler/README.md): the fastest path
 * to running programs; later phases emit assembly / machine code directly.
 *
 * Slice 1 supports a deliberately small subset (enough to run hello + simple
 * arithmetic/printing programs). Unsupported constructs are reported as
 * diagnostics rather than emitting broken C.
 */
#ifndef OPO_CODEGEN_H
#define OPO_CODEGEN_H

#include "ast.h"
#include "diag.h"

/* Returns malloc'd C source, or NULL if codegen failed (see `out` for why).
 * Caller frees the returned string. */
char *codegen_c(Node *root, Diagnostics *out);

/* when enabled, codegen emits a test-runner main instead of the user's main */
void codegen_set_test_mode(int on);

/* Report every use of a numeric type no backend can lower yet (i128, u128, f16
 * — §5 lists them; neither backend can represent one). Returns 1 if any was
 * found, in which case the caller must not emit code. Both backends call it. */
int codegen_reject_wide_numerics(Node *root, Diagnostics *out);

/* `@extern func f(…)` written without a body: a function defined outside the
 * program, which a call reaches by its own symbol (F34). Both backends ask. */
int codegen_is_extern_decl(Node *fn);

/* Report each attribute (and `packed struct`) the backend would ignore (F4):
 * every one but `@extern`, `@inline`, `@noreturn` on a `never` function, and
 * — when `exports` is set — `@export("sym")` on a function. `who` names the
 * backend in the message. Returns how many; the caller emits nothing then. */
int codegen_reject_attrs(Node *root, Diagnostics *out, const char *who, int exports);

/* `comp if` (§13) at the top level: each is replaced by the declarations of
 * the branch its compile-time condition selects. Both backends run it. */
void codegen_lower_comptime(Node *root);

enum { CODEGEN_E_UNSUPPORTED = 9001 };

#endif /* OPO_CODEGEN_H */
