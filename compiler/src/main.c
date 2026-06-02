/* opossum compiler driver — `opo`
 *
 * Milestone 1 commands:
 *   opo tokens <file>   dump the token stream
 *   opo version
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ast.h"
#include "diag.h"
#include "lexer.h"
#include "parser.h"
#include "sema.h"

#define OPO_VERSION "0.0.3-sema"

static char *read_file(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    fprintf(stderr, "opo: cannot open '%s'\n", path);
    return NULL;
  }
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (size < 0) {
    fclose(f);
    return NULL;
  }
  char *buf = malloc((size_t)size + 1);
  size_t got = fread(buf, 1, (size_t)size, f);
  fclose(f);
  buf[got] = '\0';
  return buf;
}

/* Print a lexeme on one line, escaping control characters, capped in length. */
static void print_lexeme(const char *s, int len) {
  const int cap = 40;
  int shown = len < cap ? len : cap;
  for (int i = 0; i < shown; i++) {
    char c = s[i];
    if (c == '\n') fputs("\\n", stdout);
    else if (c == '\t') fputs("\\t", stdout);
    else if (c == '\r') {/* skip */}
    else putchar(c);
  }
  if (len > cap) fputs("…", stdout);
}

static int cmd_tokens(const char *path) {
  char *src = read_file(path);
  if (!src) return 1;

  TokenList toks = lex(src);
  for (int i = 0; i < toks.count; i++) {
    Token t = toks.data[i];
    printf("%4d:%-3d  %-14s  ", t.line, t.col, token_kind_name(t.kind));
    print_lexeme(t.start, t.len);
    putchar('\n');
  }
  printf("\n%d tokens, %d error(s)\n", toks.count, toks.error_count);

  int rc = toks.error_count > 0 ? 1 : 0;
  token_list_free(&toks);
  free(src);
  return rc;
}

static int cmd_ast(const char *path) {
  char *src = read_file(path);
  if (!src) return 1;

  ParseResult r = parse(path, src);
  ast_print(r.root);
  if (r.error_count > 0)
    fprintf(stderr, "\n%d parse error(s)\n", r.error_count);

  int rc = r.error_count > 0 ? 1 : 0;
  node_free(r.root);
  free(src);
  return rc;
}

static int cmd_check(const char *path) {
  char *src = read_file(path);
  if (!src) return 1;

  ParseResult r = parse(path, src);
  int rc = 0;
  if (r.error_count > 0) {
    fprintf(stderr, "%s: %d parse error(s)\n", path, r.error_count);
    rc = 1;
  } else {
    Diagnostics d;
    diag_init(&d, path);
    sema_analyze(path, r.root, &d);
    diag_print(&d);
    if (d.error_count > 0) {
      fprintf(stderr, "%s: %d error(s)\n", path, d.error_count);
      rc = 1;
    } else {
      printf("%s: ok (no problems found)\n", path);
    }
    diag_free(&d);
  }
  node_free(r.root);
  free(src);
  return rc;
}

static void usage(void) {
  fprintf(stderr,
          "opossum compiler %s\n\n"
          "usage:\n"
          "  opo tokens <file>   dump the token stream\n"
          "  opo ast <file>      parse and print the syntax tree\n"
          "  opo check <file>    parse + analyze; report problems\n"
          "  opo version\n",
          OPO_VERSION);
}

int main(int argc, char **argv) {
  if (argc < 2) {
    usage();
    return 2;
  }
  if (strcmp(argv[1], "version") == 0) {
    printf("opossum %s\n", OPO_VERSION);
    return 0;
  }
  if (strcmp(argv[1], "tokens") == 0) {
    if (argc < 3) {
      usage();
      return 2;
    }
    return cmd_tokens(argv[2]);
  }
  if (strcmp(argv[1], "ast") == 0) {
    if (argc < 3) {
      usage();
      return 2;
    }
    return cmd_ast(argv[2]);
  }
  if (strcmp(argv[1], "check") == 0) {
    if (argc < 3) {
      usage();
      return 2;
    }
    return cmd_check(argv[2]);
  }
  usage();
  return 2;
}
