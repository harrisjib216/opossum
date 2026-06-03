/* opossum compiler — the canonical formatter (`opo fmt`)
 *
 * Re-emits a parsed program in one canonical style: 2-space indent, braces on
 * the same line, one statement per line, minimal precedence-driven parens.
 * Comments and blank-line grouping are recovered from the source by line number
 * (the lexer drops them as trivia), so formatting preserves intent, not just code.
 *
 * The contract: `ast(fmt(src)) == ast(src)` and `fmt(fmt(src)) == fmt(src)`.
 */
#ifndef OPO_FMT_H
#define OPO_FMT_H

#include "ast.h"

/* Format `root` (parsed from `src`) into a newly-allocated string. The caller
 * frees it. `src` is needed to recover comments and blank lines. */
char *fmt_source(const char *src, Node *root);

#endif /* OPO_FMT_H */
