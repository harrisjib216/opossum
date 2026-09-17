/* opossum compiler — lexer
 *
 * Turns a NUL-terminated source buffer into a flat array of tokens. Tokens hold
 * pointers into the source, so the source must outlive the TokenList.
 */
#ifndef OPO_LEXER_H
#define OPO_LEXER_H

#include <stdint.h>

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

/* Literal decoding, shared by every backend so they agree on values.
 * Escapes (strings and chars): \n \t \r \0 \\ \" \' and \u{X} with 1-6 hex
 * digits naming a Unicode scalar. Anything else is a lexer error. */

/* Decode the escape starting at s (s[0] == '\\'), reading no further than
 * `end` (or the NUL when end is NULL). Returns the bytes consumed and stores the
 * code point in *cp, or 0 if the escape is invalid. */
int lex_escape(const char *s, const char *end, uint32_t *cp);
/* Decode one well-formed UTF-8 scalar. Returns bytes consumed, or 0. */
int lex_utf8_decode(const char *s, const char *end, uint32_t *cp);
/* Encode a scalar as UTF-8 into out (room for 4). Returns the byte count. */
int lex_utf8_encode(uint32_t cp, char *out);
/* The code point of a TOK_CHAR token ('a' 97, '\u{1F600}' 128512, 'é' 233). */
uint32_t lex_char_value(Token t);
/* The bytes of a TOK_STRING token with escapes decoded (UTF-8); a """ block is
 * returned raw. malloc'd and NUL-terminated; *len gets the byte count. */
char *lex_string_bytes(Token t, int *len);
/* A human-readable reason a TOK_ERROR token is invalid; *col gets the column of
 * the offending part (e.g. the bad escape) and *code one of the LEX_E_* codes.
 * Returns a static buffer. */
const char *lex_error_message(Token t, int *col, int *code);

/* lexer diagnostic codes (printed as E0101 ...) */
enum {
  LEX_E_ESCAPE = 101,       /* invalid escape sequence in a string/char literal */
  LEX_E_CHAR = 102,         /* char literal is empty, not UTF-8, or holds >1 scalar */
  LEX_E_UNTERMINATED = 103, /* string/char literal is never closed */
  LEX_E_UNEXPECTED = 104,   /* a character that cannot start any token */
};

#endif /* OPO_LEXER_H */
