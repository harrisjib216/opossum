/* opossum compiler — parser
 *
 * Recursive descent + precedence climbing for expressions. Produces an AST
 * (see ast.h). Reports errors to stderr with file:line:col; returns a SOURCE
 * node even on error (with error_count > 0) so callers can still inspect it.
 */
#ifndef OPO_PARSER_H
#define OPO_PARSER_H

#include "ast.h"
#include "lexer.h"

typedef struct {
  Node *root;      /* ND_SOURCE */
  int error_count;
} ParseResult;

/* `path` is used only for error messages. `src` must outlive the result
 * (tokens point into it). Caller frees result.root with node_free. */
ParseResult parse(const char *path, const char *src);

#endif /* OPO_PARSER_H */
