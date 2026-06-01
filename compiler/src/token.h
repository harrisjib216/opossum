/* opossum compiler — token definitions
 *
 * Every token kind is listed once in OPO_TOKENS(); the enum and the name table
 * are both generated from it (X-macro) so they can never drift apart.
 */
#ifndef OPO_TOKEN_H
#define OPO_TOKEN_H

#define OPO_TOKENS(X)                                                          \
  /* end / error / literals */                                                 \
  X(EOF_) X(ERROR)                                                             \
  X(IDENT) X(INT) X(FLOAT) X(STRING) X(CHAR) X(RAWSTR)                         \
  /* keywords */                                                               \
  X(KW_LET) X(KW_VAR) X(KW_CONST) X(KW_FUNC) X(KW_RETURN)                      \
  X(KW_IF) X(KW_ELSE) X(KW_SWITCH) X(KW_CASE)                                  \
  X(KW_FOR) X(KW_IN) X(KW_WHILE) X(KW_LOOP) X(KW_BREAK) X(KW_CONTINUE)         \
  X(KW_STRUCT) X(KW_ENUM) X(KW_UNION) X(KW_PROTOCOL) X(KW_EXTEND) X(KW_TYPE)   \
  X(KW_PACKED) X(KW_ERROR)                                                     \
  X(KW_IMPORT) X(KW_FROM) X(KW_PUB) X(KW_PROFILE)                              \
  X(KW_TRY) X(KW_CATCH) X(KW_THROW) X(KW_THROWS) X(KW_DEFER) X(KW_ERRDEFER)    \
  X(KW_COMP) X(KW_ASM) X(KW_VOLATILE) X(KW_WEAK)                               \
  X(KW_GO) X(KW_SELECT)                                                        \
  X(KW_REQUIRES) X(KW_ENSURES) X(KW_ASSERT) X(KW_TEST) X(KW_FUZZ)             \
  X(KW_ORELSE) X(KW_UNREACHABLE)                                               \
  X(KW_TRUE) X(KW_FALSE) X(KW_NULL) X(KW_SELF)                                 \
  /* grouping & separators */                                                  \
  X(LPAREN) X(RPAREN) X(LBRACE) X(RBRACE) X(LBRACKET) X(RBRACKET)              \
  X(COMMA) X(DOT) X(DOTDOT) X(RANGE_HALF) X(RANGE_CLOSED)                      \
  X(COLON) X(SEMI) X(AT)                                                       \
  /* arrows */                                                                 \
  X(ARROW) X(FATARROW) X(CHANARROW)                                           \
  /* optional */                                                               \
  X(QUESTION) X(QUESTIONDOT)                                                   \
  /* arithmetic (+ wrapping variants) */                                       \
  X(PLUS) X(MINUS) X(STAR) X(SLASH) X(PERCENT)                                 \
  X(PLUSPCT) X(MINUSPCT) X(STARPCT)                                            \
  /* assignment */                                                             \
  X(EQ) X(PLUSEQ) X(MINUSEQ) X(STAREQ) X(SLASHEQ) X(PERCENTEQ)                 \
  X(AMPEQ) X(PIPEEQ) X(CARETEQ) X(SHLEQ) X(SHREQ)                              \
  /* comparison */                                                             \
  X(EQEQ) X(BANGEQ) X(LT) X(LE) X(GT) X(GE)                                    \
  /* logical */                                                                \
  X(AMPAMP) X(PIPEPIPE) X(BANG)                                                \
  /* bitwise */                                                                \
  X(AMP) X(PIPE) X(CARET) X(TILDE) X(SHL) X(SHR)

typedef enum {
#define X(name) TOK_##name,
  OPO_TOKENS(X)
#undef X
  TOK__COUNT
} TokenKind;

typedef struct {
  TokenKind kind;
  const char *start; /* points into the source buffer (not NUL-terminated) */
  int len;
  int line; /* 1-based */
  int col;  /* 1-based */
} Token;

/* "KW_LET", "PLUS", ... — handy for dumps and error messages. */
const char *token_kind_name(TokenKind kind);

/* Returns the keyword kind for [s, s+len), or TOK_IDENT if it isn't a keyword. */
TokenKind keyword_lookup(const char *s, int len);

#endif /* OPO_TOKEN_H */
