#include "lexer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
/* Escapes and UTF-8 (shared by both backends via lexer.h)             */
/* ------------------------------------------------------------------ */

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static int is_scalar(uint32_t cp) {
  return cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF);
}

/* bytes available from s: up to `end`, or up to the NUL when end is NULL */
static int in_bounds(const char *s, const char *end, int i) {
  if (end) return s + i < end;
  for (int k = 0; k <= i; k++)
    if (s[k] == '\0') return 0;
  return 1;
}

int lex_escape(const char *s, const char *end, uint32_t *cp) {
  if (!in_bounds(s, end, 1) || s[0] != '\\') return 0;
  switch (s[1]) {
    case 'n': *cp = '\n'; return 2;
    case 't': *cp = '\t'; return 2;
    case 'r': *cp = '\r'; return 2;
    case '0': *cp = 0; return 2;
    case '\\': *cp = '\\'; return 2;
    case '"': *cp = '"'; return 2;
    case '\'': *cp = '\''; return 2;
    case 'u': {
      if (!in_bounds(s, end, 2) || s[2] != '{') return 0;
      uint32_t v = 0;
      int i = 3, digits = 0;
      while (in_bounds(s, end, i) && hex_val(s[i]) >= 0) {
        if (++digits > 6) return 0;
        v = v * 16 + (uint32_t)hex_val(s[i]);
        i++;
      }
      if (digits == 0 || !in_bounds(s, end, i) || s[i] != '}') return 0;
      if (!is_scalar(v)) return 0;
      *cp = v;
      return i + 1;
    }
    default: return 0;
  }
}

int lex_utf8_decode(const char *s, const char *end, uint32_t *cp) {
  if (!in_bounds(s, end, 0)) return 0;
  unsigned char b0 = (unsigned char)s[0];
  int n;
  uint32_t v, min;
  if (b0 < 0x80) { *cp = b0; return 1; }
  if ((b0 & 0xE0) == 0xC0) { n = 2; v = b0 & 0x1F; min = 0x80; }
  else if ((b0 & 0xF0) == 0xE0) { n = 3; v = b0 & 0x0F; min = 0x800; }
  else if ((b0 & 0xF8) == 0xF0) { n = 4; v = b0 & 0x07; min = 0x10000; }
  else return 0;
  for (int i = 1; i < n; i++) {
    if (!in_bounds(s, end, i)) return 0;
    unsigned char b = (unsigned char)s[i];
    if ((b & 0xC0) != 0x80) return 0;
    v = (v << 6) | (b & 0x3F);
  }
  if (v < min || !is_scalar(v)) return 0; /* overlong, surrogate, > U+10FFFF */
  *cp = v;
  return n;
}

int lex_utf8_encode(uint32_t cp, char *out) {
  if (cp < 0x80) { out[0] = (char)cp; return 1; }
  if (cp < 0x800) {
    out[0] = (char)(0xC0 | (cp >> 6));
    out[1] = (char)(0x80 | (cp & 0x3F));
    return 2;
  }
  if (cp < 0x10000) {
    out[0] = (char)(0xE0 | (cp >> 12));
    out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[2] = (char)(0x80 | (cp & 0x3F));
    return 3;
  }
  out[0] = (char)(0xF0 | (cp >> 18));
  out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
  out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
  out[3] = (char)(0x80 | (cp & 0x3F));
  return 4;
}

uint32_t lex_char_value(Token t) {
  uint32_t cp = 0;
  if (t.len < 3) return 0;
  const char *end = t.start + t.len - 1; /* the closing apostrophe */
  if (t.start[1] == '\\') lex_escape(t.start + 1, end, &cp);
  else lex_utf8_decode(t.start + 1, end, &cp);
  return cp;
}

char *lex_string_bytes(Token t, int *out_len) {
  char *buf = malloc((size_t)t.len + 1);
  int n = 0;
  if (t.len >= 6 && t.start[0] == '"' && t.start[1] == '"' && t.start[2] == '"') {
    /* multi-line """...""": raw, minus the newline right after the opener */
    const char *s = t.start + 3;
    int len = t.len - 6;
    if (len > 0 && *s == '\n') { s++; len--; }
    memcpy(buf, s, (size_t)len);
    n = len;
  } else if (t.len >= 2) {
    const char *end = t.start + t.len - 1; /* the closing quote */
    for (const char *p = t.start + 1; p < end;) {
      uint32_t cp;
      int k = *p == '\\' ? lex_escape(p, end, &cp) : 0;
      if (k > 0) {
        n += lex_utf8_encode(cp, buf + n); /* an escape is never shorter than its UTF-8 */
        p += k;
      } else {
        buf[n++] = *p++;
      }
    }
  }
  buf[n] = '\0';
  if (out_len) *out_len = n;
  return buf;
}

const char *lex_error_message(Token t, int *col, int *code) {
  static char msg[200];
  *col = t.col;
  *code = LEX_E_CHAR;
  const char *s = t.start;
  unsigned char c0 = t.len ? (unsigned char)s[0] : 0;
  if (c0 == '"' || c0 == '\'') {
    const char *what = c0 == '"' ? "string" : "char";
    if (c0 == '"' && t.len >= 3 && s[1] == '"' && s[2] == '"') {
      *code = LEX_E_UNTERMINATED;
      snprintf(msg, sizeof(msg), "unterminated multi-line string literal");
      return msg;
    }
    int closed = t.len >= 2 && (unsigned char)s[t.len - 1] == c0;
    const char *end = s + t.len - (closed ? 1 : 0);
    for (const char *p = s + 1; p < end; p++) {
      if (*p != '\\') continue;
      uint32_t cp;
      int k = lex_escape(p, end, &cp);
      if (k > 0 && !(c0 == '"' && cp == 0)) { p += k - 1; continue; }
      *col = t.col + (int)(p - s);
      *code = LEX_E_ESCAPE;
      if (k > 0) { /* a valid escape for U+0000, inside a string */
        snprintf(msg, sizeof(msg),
                 "a NUL escape cannot appear in a string literal (a string ends "
                 "at its first NUL byte); use it in a char literal");
        return msg;
      }
      if (p + 1 < end && p[1] == 'u') {
        int i = 2, digits = 0;
        uint32_t v = 0;
        if (p + i < end && p[i] == '{') {
          for (i = 3; p + i < end && hex_val(p[i]) >= 0; i++, digits++)
            if (digits < 8) v = v * 16 + (uint32_t)hex_val(p[i]);
          if (digits >= 1 && digits <= 6 && p + i < end && p[i] == '}')
            snprintf(msg, sizeof(msg),
                     "`\\u{%.*s}` is not a Unicode scalar value (surrogates and values above 10FFFF are invalid)",
                     digits, p + 3);
          else
            snprintf(msg, sizeof(msg),
                     "invalid unicode escape: write `\\u{X}` with 1 to 6 hex digits");
        } else {
          snprintf(msg, sizeof(msg),
                   "invalid unicode escape: write `\\u{X}` with 1 to 6 hex digits");
        }
        return msg;
      }
      if (p + 1 < end)
        snprintf(msg, sizeof(msg),
                 "invalid escape sequence `\\%c` in %s literal (valid: \\n \\t \\r \\0 \\\\ \\\" \\' \\u{X})",
                 p[1], what);
      else
        snprintf(msg, sizeof(msg), "invalid escape sequence `\\` in %s literal", what);
      return msg;
    }
    if (!closed || t.len < 2) {
      *code = LEX_E_UNTERMINATED;
      snprintf(msg, sizeof(msg), "unterminated %s literal", what);
      return msg;
    }
    if (c0 == '\'') {
      uint32_t cp;
      if (t.len == 2) {
        snprintf(msg, sizeof(msg), "empty char literal");
      } else if (s[1] != '\\' && lex_utf8_decode(s + 1, end, &cp) == 0) {
        snprintf(msg, sizeof(msg), "char literal is not valid UTF-8");
      } else {
        snprintf(msg, sizeof(msg),
                 "char literal must hold exactly one Unicode scalar (use a string for more)");
      }
      return msg;
    }
    *code = LEX_E_UNTERMINATED;
    snprintf(msg, sizeof(msg), "malformed %s literal", what);
    return msg;
  }
  *code = LEX_E_UNEXPECTED;
  if (c0 >= 0x80)
    snprintf(msg, sizeof(msg), "unexpected character `%.*s` outside a literal", t.len, s);
  else
    snprintf(msg, sizeof(msg), "unexpected character `%c`", c0 ? (char)c0 : '?');
  return msg;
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
  /* triple-quoted multi-line string? (raw: no escape processing) */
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

  int bad = 0;
  while (!at_end(L) && peek(L) != '"' && peek(L) != '\n') {
    if (peek(L) == '\\') {
      uint32_t cp;
      int n = lex_escape(L->cur, NULL, &cp);
      if (n > 0) {
        if (cp == 0) bad = 1; /* a NUL byte would truncate the string */
        L->cur += n;          /* an escape never spans a newline */
        continue;
      }
      bad = 1; /* keep scanning to the closing quote so recovery stays sane */
      advance(L);
      if (at_end(L) || peek(L) == '\n') break;
    }
    advance(L);
  }
  if (peek(L) != '"') return make(L, TOK_ERROR, start, line, col);
  advance(L); /* closing quote */
  return make(L, bad ? TOK_ERROR : TOK_STRING, start, line, col);
}

/* Opening apostrophe already consumed. A char literal holds exactly one
 * Unicode scalar: one escape, or one UTF-8 encoded character. */
static Token scan_char(Lexer *L, const char *start, int line, int col) {
  int bad = 0;
  uint32_t cp;
  if (peek(L) == '\'' || peek(L) == '\n' || at_end(L)) {
    bad = 1; /* empty */
  } else {
    int n = peek(L) == '\\' ? lex_escape(L->cur, NULL, &cp)
                             : lex_utf8_decode(L->cur, NULL, &cp);
    if (n > 0) L->cur += n;
    else bad = 1;
    if (peek(L) != '\'') bad = 1; /* more than one scalar */
  }
  while (!at_end(L) && peek(L) != '\'' && peek(L) != '\n') {
    if (peek(L) == '\\') advance(L);
    if (at_end(L) || peek(L) == '\n') break;
    advance(L);
  }
  if (peek(L) != '\'') return make(L, TOK_ERROR, start, line, col);
  advance(L);
  return make(L, bad ? TOK_ERROR : TOK_CHAR, start, line, col);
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

    default:
      if ((unsigned char)c >= 0x80) /* one error token per UTF-8 sequence */
        while (((unsigned char)peek(L) & 0xC0) == 0x80) advance(L);
      kind = TOK_ERROR;
      break;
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
