/* opossum compiler — lexer
 *
 * Turns a NUL-terminated source buffer into a flat array of tokens. Tokens hold
 * pointers into the source, so the source must outlive the TokenList.
 */
#ifndef OPO_LEXER_H
#define OPO_LEXER_H

#include "token.h"

typedef struct {
  Token *data;
  int count;
  int cap;
  int error_count; /* number of TOK_ERROR tokens produced */
} TokenList;

/* The final token is always TOK_EOF_. Never returns NULL data on success. */
TokenList lex(const char *src);

void token_list_free(TokenList *list);

#endif /* OPO_LEXER_H */
