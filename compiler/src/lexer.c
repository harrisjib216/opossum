#include "lexer.h"

#include <stdlib.h>

/* ------------------------------------------------------------------ */
/* Character classes (ASCII only; we never hand >127 bytes to these,   */
/* so we avoid <ctype.h> and its signed-char UB entirely).             */
/* ------------------------------------------------------------------ */

static int is_alpha(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
static int is_digit(char c) { return c >= '0' && c <= '9'; }
static int is_alnum(char c) { return is_alpha(c) || is_digit(c); }
static int is_hex(char c) {
  return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* ------------------------------------------------------------------ */
/* Lexer state                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
  const char *cur;        /* next byte to read */
  const char *line_start; /* start of the current line (for columns) */
  int line;               /* 1-based */
} Lexer;

static char peek(Lexer *L) { return *L->cur; }
static char peek2(Lexer *L) { return L->cur[0] == '\0' ? '\0' : L->cur[1]; }
static int at_end(Lexer *L) { return *L->cur == '\0'; }

static char advance(Lexer *L) {
  char c = *L->cur++;
  if (c == '\n') {
    L->line++;
    L->line_start = L->cur;
  }
  return c;
}

/* Consume `expected` if it's next. Never called with '\n'. */
static int match(Lexer *L, char expected) {
  if (*L->cur == expected) {
    L->cur++;
    return 1;
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* Token list                                                          */
/* ------------------------------------------------------------------ */

static void push(TokenList *list, Token t) {
  if (list->count == list->cap) {
    list->cap = list->cap ? list->cap * 2 : 64;
    list->data = realloc(list->data, (size_t)list->cap * sizeof(Token));
  }
  list->data[list->count++] = t;
  if (t.kind == TOK_ERROR) list->error_count++;
}

/* Build a token spanning [start, L->cur). */
static Token make(Lexer *L, TokenKind kind, const char *start, int line,
                  int col) {
  Token t;
  t.kind = kind;
  t.start = start;
  t.len = (int)(L->cur - start);
  t.line = line;
  t.col = col;
  return t;
}

/* ------------------------------------------------------------------ */
/* Trivia: whitespace and comments                                     */
/* ------------------------------------------------------------------ */

static void skip_trivia(Lexer *L) {
  for (;;) {
    char c = peek(L);
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      advance(L);
    } else if (c == '/' && peek2(L) == '/') {
      /* line comment (covers /// doc comments too, for now) */
      while (!at_end(L) && peek(L) != '\n') advance(L);
    } else if (c == '/' && peek2(L) == '*') {
      /* block comment (non-nesting) */
      advance(L);
      advance(L);
      while (!at_end(L) && !(peek(L) == '*' && peek2(L) == '/')) advance(L);
      if (!at_end(L)) {
        advance(L);
        advance(L);
      }
    } else {
      break;
    }
  }
}

/* ------------------------------------------------------------------ */
/* Literal scanners                                                    */
/* ------------------------------------------------------------------ */

static Token scan_number(Lexer *L, const char *start, int line, int col) {
  TokenKind kind = TOK_INT;
  if (peek(L) == '0' && (peek2(L) == 'x' || peek2(L) == 'X')) {
    advance(L);
    advance(L);
    while (is_hex(peek(L)) || peek(L) == '_') advance(L);
    return make(L, kind, start, line, col);
  }
  if (peek(L) == '0' && (peek2(L) == 'o' || peek2(L) == 'O')) {
    advance(L);
    advance(L);
    while ((peek(L) >= '0' && peek(L) <= '7') || peek(L) == '_') advance(L);
    return make(L, kind, start, line, col);
  }
  if (peek(L) == '0' && (peek2(L) == 'b' || peek2(L) == 'B')) {
    advance(L);
    advance(L);
    while (peek(L) == '0' || peek(L) == '1' || peek(L) == '_') advance(L);
    return make(L, kind, start, line, col);
  }

  while (is_digit(peek(L)) || peek(L) == '_') advance(L);

  /* fractional part — only if a digit follows the dot, so `0..<10` is safe */
  if (peek(L) == '.' && is_digit(peek2(L))) {
    kind = TOK_FLOAT;
    advance(L); /* '.' */
    while (is_digit(peek(L)) || peek(L) == '_') advance(L);
  }
  /* exponent */
  if (peek(L) == 'e' || peek(L) == 'E') {
    kind = TOK_FLOAT;
    advance(L);
    if (peek(L) == '+' || peek(L) == '-') advance(L);
    while (is_digit(peek(L)) || peek(L) == '_') advance(L);
  }
  return make(L, kind, start, line, col);
}

/* Opening quote already consumed by the caller. */
static Token scan_string(Lexer *L, const char *start, int line, int col) {
  /* triple-quoted multi-line string? */
  if (peek(L) == '"' && peek2(L) == '"') {
    advance(L);
    advance(L);
    while (!at_end(L) &&
           !(peek(L) == '"' && peek2(L) == '"' && L->cur[2] == '"')) {
      advance(L);
    }
    if (at_end(L)) return make(L, TOK_ERROR, start, line, col);
    advance(L);
    advance(L);
    advance(L);
    return make(L, TOK_STRING, start, line, col);
  }

  while (!at_end(L) && peek(L) != '"' && peek(L) != '\n') {
    if (peek(L) == '\\') advance(L); /* skip the escaped char next */
    advance(L);
  }
  if (peek(L) != '"') return make(L, TOK_ERROR, start, line, col);
  advance(L); /* closing quote */
  return make(L, TOK_STRING, start, line, col);
}

/* Opening apostrophe already consumed. */
static Token scan_char(Lexer *L, const char *start, int line, int col) {
  while (!at_end(L) && peek(L) != '\'' && peek(L) != '\n') {
    if (peek(L) == '\\') advance(L);
    advance(L);
  }
  if (peek(L) != '\'') return make(L, TOK_ERROR, start, line, col);
  advance(L);
  return make(L, TOK_CHAR, start, line, col);
}

/* ------------------------------------------------------------------ */
/* The main dispatch                                                   */
/* ------------------------------------------------------------------ */

static Token scan_token(Lexer *L) {
  skip_trivia(L);

  const char *start = L->cur;
  int line = L->line;
  int col = (int)(L->cur - L->line_start) + 1;

  if (at_end(L)) return make(L, TOK_EOF_, start, line, col);

  char c = peek(L);

  if (is_alpha(c)) {
    while (is_alnum(peek(L))) advance(L);
    int len = (int)(L->cur - start);
    return make(L, keyword_lookup(start, len), start, line, col);
  }
  if (is_digit(c)) return scan_number(L, start, line, col);

  advance(L); /* consume c; remaining branches inspect what follows */

  TokenKind kind;
  switch (c) {
    case '"': return scan_string(L, start, line, col);
    case '\'': return scan_char(L, start, line, col);
    case '\\':
      /* Zig-style raw string line: `\\ ...` to end of line */
      if (match(L, '\\')) {
        while (!at_end(L) && peek(L) != '\n') advance(L);
        return make(L, TOK_RAWSTR, start, line, col);
      }
      kind = TOK_ERROR;
      break;

    case '(': kind = TOK_LPAREN; break;
    case ')': kind = TOK_RPAREN; break;
    case '{': kind = TOK_LBRACE; break;
    case '}': kind = TOK_RBRACE; break;
    case '[': kind = TOK_LBRACKET; break;
    case ']': kind = TOK_RBRACKET; break;
    case ',': kind = TOK_COMMA; break;
    case ';': kind = TOK_SEMI; break;
    case ':': kind = TOK_COLON; break;
    case '@': kind = TOK_AT; break;
    case '~': kind = TOK_TILDE; break;

    case '.':
      if (match(L, '.')) {
        if (match(L, '<')) kind = TOK_RANGE_HALF;
        else if (match(L, '=')) kind = TOK_RANGE_CLOSED;
        else kind = TOK_DOTDOT;
      } else {
        kind = TOK_DOT;
      }
      break;

    case '+':
      kind = match(L, '=') ? TOK_PLUSEQ : match(L, '%') ? TOK_PLUSPCT : TOK_PLUS;
      break;
    case '-':
      kind = match(L, '=')   ? TOK_MINUSEQ
             : match(L, '%') ? TOK_MINUSPCT
             : match(L, '>') ? TOK_ARROW
                             : TOK_MINUS;
      break;
    case '*':
      kind = match(L, '=') ? TOK_STAREQ : match(L, '%') ? TOK_STARPCT : TOK_STAR;
      break;
    case '/': kind = match(L, '=') ? TOK_SLASHEQ : TOK_SLASH; break;
    case '%': kind = match(L, '=') ? TOK_PERCENTEQ : TOK_PERCENT; break;

    case '=':
      kind = match(L, '=') ? TOK_EQEQ : match(L, '>') ? TOK_FATARROW : TOK_EQ;
      break;
    case '!': kind = match(L, '=') ? TOK_BANGEQ : TOK_BANG; break;

    case '<':
      if (match(L, '=')) kind = TOK_LE;
      else if (match(L, '-')) kind = TOK_CHANARROW;
      else if (match(L, '<')) kind = match(L, '=') ? TOK_SHLEQ : TOK_SHL;
      else kind = TOK_LT;
      break;
    case '>':
      if (match(L, '=')) kind = TOK_GE;
      else if (match(L, '>')) kind = match(L, '=') ? TOK_SHREQ : TOK_SHR;
      else kind = TOK_GT;
      break;

    case '&':
      kind = match(L, '&') ? TOK_AMPAMP : match(L, '=') ? TOK_AMPEQ : TOK_AMP;
      break;
    case '|':
      kind = match(L, '|') ? TOK_PIPEPIPE : match(L, '=') ? TOK_PIPEEQ : TOK_PIPE;
      break;
    case '^': kind = match(L, '=') ? TOK_CARETEQ : TOK_CARET; break;

    case '?': kind = match(L, '.') ? TOK_QUESTIONDOT : TOK_QUESTION; break;

    default: kind = TOK_ERROR; break;
  }

  return make(L, kind, start, line, col);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

TokenList lex(const char *src) {
  Lexer L = {.cur = src, .line_start = src, .line = 1};
  TokenList list = {0};
  for (;;) {
    Token t = scan_token(&L);
    push(&list, t);
    if (t.kind == TOK_EOF_) break;
  }
  return list;
}

void token_list_free(TokenList *list) {
  free(list->data);
  list->data = NULL;
  list->count = list->cap = list->error_count = 0;
}
