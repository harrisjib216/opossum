/* Unit tests for the lexer. Built and run by tests/run.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/lexer.h"
#include "../src/token.h"

static int failures = 0;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      printf("  FAIL: %s\n", msg);                                             \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static int has_kind(TokenList t, TokenKind k) {
  for (int i = 0; i < t.count; i++)
    if (t.data[i].kind == k) return 1;
  return 0;
}

static void test_function_signature(void) {
  const char *src = "func add(a: i32, b: i32) -> i32 { return a +% b }\n";
  TokenList t = lex(src);
  TokenKind exp[] = {
      TOK_KW_FUNC, TOK_IDENT,  TOK_LPAREN, TOK_IDENT,  TOK_COLON,
      TOK_IDENT,   TOK_COMMA,  TOK_IDENT,  TOK_COLON,  TOK_IDENT,
      TOK_RPAREN,  TOK_ARROW,  TOK_IDENT,  TOK_LBRACE, TOK_KW_RETURN,
      TOK_IDENT,   TOK_PLUSPCT, TOK_IDENT, TOK_RBRACE, TOK_EOF_,
  };
  int n = (int)(sizeof(exp) / sizeof(exp[0]));
  CHECK(t.count == n, "function: token count");
  for (int i = 0; i < n && i < t.count; i++)
    CHECK(t.data[i].kind == exp[i], token_kind_name(exp[i]));
  CHECK(t.error_count == 0, "function: no errors");
  token_list_free(&t);
}

static void test_tricky_operators(void) {
  /* ranges must not swallow into the number; optional/channel/shift ops */
  TokenList t = lex("for i in 0..<10 { x?.y <- ch >>= 2 }");
  CHECK(t.error_count == 0, "ops: no errors");
  CHECK(has_kind(t, TOK_RANGE_HALF), "ops: ..< present");
  CHECK(has_kind(t, TOK_QUESTIONDOT), "ops: ?. present");
  CHECK(has_kind(t, TOK_CHANARROW), "ops: <- present");
  CHECK(has_kind(t, TOK_SHREQ), "ops: >>= present");
  /* the literal before ..< must be the bare int 0, then 10 */
  CHECK(t.data[3].kind == TOK_INT && t.data[3].len == 1, "ops: 0 then ..<");
  token_list_free(&t);
}

static void test_literals(void) {
  TokenList t = lex("0xFF 0b1010 1_000 3.14 6.02e23 \"hi\\n\" 'a' i32?");
  CHECK(t.error_count == 0, "lits: no errors");
  CHECK(t.data[0].kind == TOK_INT, "lits: hex int");
  CHECK(t.data[1].kind == TOK_INT, "lits: bin int");
  CHECK(t.data[2].kind == TOK_INT, "lits: underscored int");
  CHECK(t.data[3].kind == TOK_FLOAT, "lits: float");
  CHECK(t.data[4].kind == TOK_FLOAT, "lits: exp float");
  CHECK(t.data[5].kind == TOK_STRING, "lits: string with escape");
  CHECK(t.data[6].kind == TOK_CHAR, "lits: char");
  CHECK(t.data[7].kind == TOK_IDENT && t.data[8].kind == TOK_QUESTION,
        "lits: optional type i32?");
  token_list_free(&t);
}

static void test_keywords_vs_idents(void) {
  TokenList t = lex("throws throwsx structure struct");
  CHECK(t.data[0].kind == TOK_KW_THROWS, "kw: throws");
  CHECK(t.data[1].kind == TOK_IDENT, "kw: throwsx is ident");
  CHECK(t.data[2].kind == TOK_IDENT, "kw: structure is ident");
  CHECK(t.data[3].kind == TOK_KW_STRUCT, "kw: struct");
  token_list_free(&t);
}

static void test_line_col(void) {
  TokenList t = lex("let a\n  let b");
  CHECK(t.data[0].line == 1 && t.data[0].col == 1, "pos: line1 col1");
  CHECK(t.data[2].line == 2 && t.data[2].col == 3, "pos: line2 col3");
  token_list_free(&t);
}

static void test_unicode_escapes(void) {
  /* valid: each literal is one token with the decoded value */
  TokenList t = lex("'\\u{1F600}' '\xC3\xA9' 'a' '\\n' '\\'' '\\u{0}' \"caf\\u{E9}\\t\\\\\"");
  CHECK(t.error_count == 0, "uni: no errors");
  CHECK(t.data[0].kind == TOK_CHAR && lex_char_value(t.data[0]) == 0x1F600, "uni: \\u{1F600}");
  CHECK(t.data[1].kind == TOK_CHAR && lex_char_value(t.data[1]) == 233, "uni: raw e-acute");
  CHECK(lex_char_value(t.data[2]) == 97, "uni: 'a'");
  CHECK(lex_char_value(t.data[3]) == 10, "uni: '\\n'");
  CHECK(lex_char_value(t.data[4]) == 39, "uni: '\\''");
  CHECK(lex_char_value(t.data[5]) == 0, "uni: '\\u{0}'");
  int n;
  char *b = lex_string_bytes(t.data[6], &n);
  CHECK(n == 7 && memcmp(b, "caf\xC3\xA9\t\\", 7) == 0, "uni: string bytes decoded");
  free(b);
  token_list_free(&t);
  /* invalid: every one of these is a lexer error */
  const char *bad[] = {"'\\u{D800}'", "'\\u{110000}'", "'\\u{}'", "'\\u{1234567}'",
                       "'\\q'", "'ab'", "''", "\"a\\xb\"", "\"\\u{41\"", "\"\\u41\"",
                       "'\xC3'", "\"unterminated"};
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    TokenList e = lex(bad[i]);
    CHECK(e.error_count == 1 && e.data[0].kind == TOK_ERROR, bad[i]);
    int col, code;
    const char *msg = lex_error_message(e.data[0], &col, &code);
    CHECK(msg && *msg && code >= LEX_E_ESCAPE && code <= LEX_E_UNEXPECTED, bad[i]);
    token_list_free(&e);
  }
}

int main(void) {
  test_function_signature();
  test_tricky_operators();
  test_literals();
  test_keywords_vs_idents();
  test_line_col();
  test_unicode_escapes();

  if (failures == 0) {
    printf("  all lexer unit tests passed\n");
    return 0;
  }
  printf("  %d check(s) failed\n", failures);
  return 1;
}
