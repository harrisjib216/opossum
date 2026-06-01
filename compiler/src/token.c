#include "token.h"
#include <string.h>

static const char *const kNames[] = {
#define X(name) #name,
    OPO_TOKENS(X)
#undef X
};

const char *token_kind_name(TokenKind kind) {
  if (kind < 0 || kind >= TOK__COUNT) return "??";
  return kNames[kind];
}

typedef struct {
  const char *word;
  TokenKind kind;
} Keyword;

/* Keep this in sync with the KW_* entries in token.h. */
static const Keyword kKeywords[] = {
    {"let", TOK_KW_LET},           {"var", TOK_KW_VAR},
    {"const", TOK_KW_CONST},       {"func", TOK_KW_FUNC},
    {"return", TOK_KW_RETURN},     {"if", TOK_KW_IF},
    {"else", TOK_KW_ELSE},         {"switch", TOK_KW_SWITCH},
    {"case", TOK_KW_CASE},         {"for", TOK_KW_FOR},
    {"in", TOK_KW_IN},             {"while", TOK_KW_WHILE},
    {"loop", TOK_KW_LOOP},         {"break", TOK_KW_BREAK},
    {"continue", TOK_KW_CONTINUE}, {"struct", TOK_KW_STRUCT},
    {"enum", TOK_KW_ENUM},         {"union", TOK_KW_UNION},
    {"protocol", TOK_KW_PROTOCOL}, {"extend", TOK_KW_EXTEND},
    {"type", TOK_KW_TYPE},         {"packed", TOK_KW_PACKED},
    {"error", TOK_KW_ERROR},       {"import", TOK_KW_IMPORT},
    {"pub", TOK_KW_PUB},
    {"profile", TOK_KW_PROFILE},
    /* note: `from` is intentionally NOT reserved — it's contextual (only
     * meaningful inside `import`), so it stays usable as a normal identifier. */
    {"try", TOK_KW_TRY},
    {"catch", TOK_KW_CATCH},       {"throw", TOK_KW_THROW},
    {"throws", TOK_KW_THROWS},     {"defer", TOK_KW_DEFER},
    {"errdefer", TOK_KW_ERRDEFER}, {"comp", TOK_KW_COMP},
    {"asm", TOK_KW_ASM},           {"volatile", TOK_KW_VOLATILE},
    {"weak", TOK_KW_WEAK},         {"go", TOK_KW_GO},
    {"select", TOK_KW_SELECT},     {"requires", TOK_KW_REQUIRES},
    {"ensures", TOK_KW_ENSURES},   {"assert", TOK_KW_ASSERT},
    {"test", TOK_KW_TEST},         {"fuzz", TOK_KW_FUZZ},
    {"orelse", TOK_KW_ORELSE},     {"unreachable", TOK_KW_UNREACHABLE},
    {"true", TOK_KW_TRUE},         {"false", TOK_KW_FALSE},
    {"null", TOK_KW_NULL},         {"self", TOK_KW_SELF},
};

TokenKind keyword_lookup(const char *s, int len) {
  for (size_t i = 0; i < sizeof(kKeywords) / sizeof(kKeywords[0]); i++) {
    const Keyword *k = &kKeywords[i];
    if ((int)strlen(k->word) == len && memcmp(k->word, s, (size_t)len) == 0) {
      return k->kind;
    }
  }
  return TOK_IDENT;
}
