/* opossum compiler driver — `opo`
 *
 * Milestone 1 commands:
 *   opo tokens <file>   dump the token stream
 *   opo version
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "aarch64.h"
#include "ast.h"
#include "codegen.h"
#include "diag.h"
#include "macho.h"
#include "fmt.h"
#include "lexer.h"
#include "parser.h"
#include "sema.h"

#define OPO_VERSION "0.0.5-fmt"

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

static int cmd_fmt(const char *path, int write_back) {
  char *src = read_file(path);
  if (!src) return 1;

  ParseResult r = parse(path, src);
  if (r.error_count > 0) {
    fprintf(stderr, "%s: %d parse error(s); not formatting\n", path, r.error_count);
    node_free(r.root);
    free(src);
    return 1;
  }
  char *out = fmt_source(src, r.root);
  node_free(r.root);
  free(src);

  if (write_back) {
    FILE *fp = fopen(path, "wb");
    if (!fp) { perror("opo"); free(out); return 1; }
    fwrite(out, 1, strlen(out), fp);
    fclose(fp);
    printf("formatted %s\n", path);
  } else {
    fputs(out, stdout);
  }
  free(out);
  return 0;
}

/* parse + analyze + codegen to C, then clang to `out_bin`. Returns 0 on success. */
static int compile_file(const char *path, const char *out_bin) {
  char *src = read_file(path);
  if (!src) return -1;

  ParseResult r = parse(path, src);
  if (r.error_count > 0) {
    fprintf(stderr, "%s: %d parse error(s)\n", path, r.error_count);
    node_free(r.root);
    free(src);
    return -1;
  }

  Diagnostics d;
  diag_init(&d, path);
  sema_analyze(path, r.root, &d);
  char *c = (d.error_count == 0) ? codegen_c(r.root, &d) : NULL;
  if (!c) {
    diag_print(&d);
    fprintf(stderr, "%s: %d error(s)\n", path, d.error_count);
    diag_free(&d);
    node_free(r.root);
    free(src);
    return -1;
  }
  diag_free(&d);
  node_free(r.root);
  free(src);

  const char *cfile = "/tmp/opo_gen.c";
  FILE *f = fopen(cfile, "wb");
  if (!f) { perror("opo"); free(c); return -1; }
  fwrite(c, 1, strlen(c), f);
  fclose(f);
  free(c);

  char cmd[1024];
  snprintf(cmd, sizeof(cmd),
           "clang -std=c11 -O2 -Wno-parentheses-equality -o '%s' '%s'", out_bin,
           cfile);
  if (system(cmd) != 0) {
    fprintf(stderr, "opo: C backend compilation failed (see %s)\n", cfile);
    return -1;
  }
  return 0;
}

static void default_out_name(const char *path, char *buf, size_t n) {
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  snprintf(buf, n, "%s", base);
  char *dot = strstr(buf, ".opo");
  if (dot && dot[4] == '\0') *dot = '\0';
}

static int cmd_build(const char *path, const char *out) {
  char def[512];
  if (!out) { default_out_name(path, def, sizeof(def)); out = def; }
  if (compile_file(path, out) != 0) return 1;
  printf("built %s\n", out);
  return 0;
}

static int cmd_run(const char *path) {
  const char *bin = "/tmp/opo_run";
  if (compile_file(path, bin) != 0) return 1;
  char cmd[600];
  snprintf(cmd, sizeof(cmd), "'%s'", bin);
  int status = system(cmd);
  if (status == -1) return 1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

/* parse + analyze + emit native aarch64 assembly, then clang-assemble to a
 * binary. Returns 0 on success. */
static int compile_native(const char *path, const char *out_bin) {
  char *src = read_file(path);
  if (!src) return -1;
  ParseResult r = parse(path, src);
  if (r.error_count > 0) {
    fprintf(stderr, "%s: %d parse error(s)\n", path, r.error_count);
    node_free(r.root); free(src); return -1;
  }
  Diagnostics d;
  diag_init(&d, path);
  sema_analyze(path, r.root, &d);
  char *asmtext = (d.error_count == 0) ? codegen_asm(r.root, &d) : NULL;
  if (!asmtext) {
    diag_print(&d);
    fprintf(stderr, "%s: %d error(s)\n", path, d.error_count);
    diag_free(&d); node_free(r.root); free(src); return -1;
  }
  diag_free(&d); node_free(r.root); free(src);

  const char *sfile = "/tmp/opo_gen.s";
  FILE *f = fopen(sfile, "wb");
  if (!f) { perror("opo"); free(asmtext); return -1; }
  fwrite(asmtext, 1, strlen(asmtext), f);
  fclose(f);
  free(asmtext);

  char cmd[1024];
  snprintf(cmd, sizeof(cmd), "clang -o '%s' '%s'", out_bin, sfile);
  if (system(cmd) != 0) {
    fprintf(stderr, "opo: assembler/linker failed (see %s)\n", sfile);
    return -1;
  }
  return 0;
}

/* compile with the native aarch64 backend and run */
static int cmd_native(const char *path) {
  const char *bin = "/tmp/opo_native";
  if (compile_native(path, bin) != 0) return 1;
  char cmd[600];
  snprintf(cmd, sizeof(cmd), "'%s'", bin);
  int status = system(cmd);
  if (status == -1) return 1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

/* phase C: assemble our own Mach-O object (no external assembler), then link
 * with clang-as-linker only. Returns 0 on success. */
static int compile_obj(const char *path, const char *out_bin) {
  char *src = read_file(path);
  if (!src) return -1;
  ParseResult r = parse(path, src);
  if (r.error_count > 0) {
    fprintf(stderr, "%s: %d parse error(s)\n", path, r.error_count);
    node_free(r.root); free(src); return -1;
  }
  Diagnostics d;
  diag_init(&d, path);
  sema_analyze(path, r.root, &d);
  char *asmtext = (d.error_count == 0) ? codegen_asm(r.root, &d) : NULL;
  if (!asmtext) {
    diag_print(&d);
    fprintf(stderr, "%s: %d error(s)\n", path, d.error_count);
    diag_free(&d); node_free(r.root); free(src); return -1;
  }
  diag_free(&d); node_free(r.root); free(src);

  size_t objlen = 0;
  char *obj = opo_assemble_macho(asmtext, &objlen);
  free(asmtext);
  if (!obj) { fprintf(stderr, "opo: object emission failed\n"); return -1; }

  const char *ofile = "/tmp/opo_gen.o";
  FILE *f = fopen(ofile, "wb");
  if (!f) { perror("opo"); free(obj); return -1; }
  fwrite(obj, 1, objlen, f);
  fclose(f);
  free(obj);

  char cmd[1024];
  snprintf(cmd, sizeof(cmd), "clang -o '%s' '%s'", out_bin, ofile);
  if (system(cmd) != 0) {
    fprintf(stderr, "opo: link of our object failed (see %s)\n", ofile);
    return -1;
  }
  return 0;
}

/* phase C: compile a freestanding program to a bare-metal aarch64 ELF
 * executable (our own emitter + minimal linker). Writes out_bin; does not run. */
static int compile_elf(const char *path, const char *out_bin) {
  char *src = read_file(path);
  if (!src) return -1;
  ParseResult r = parse(path, src);
  if (r.error_count > 0) {
    fprintf(stderr, "%s: %d parse error(s)\n", path, r.error_count);
    node_free(r.root); free(src); return -1;
  }
  Diagnostics d;
  diag_init(&d, path);
  sema_analyze(path, r.root, &d);
  codegen_set_freestanding(1);
  char *asmtext = (d.error_count == 0) ? codegen_asm(r.root, &d) : NULL;
  codegen_set_freestanding(0);
  if (!asmtext) {
    diag_print(&d);
    fprintf(stderr, "%s: %d error(s)\n", path, d.error_count);
    diag_free(&d); node_free(r.root); free(src); return -1;
  }
  diag_free(&d); node_free(r.root); free(src);

  size_t elflen = 0;
  char *elf = opo_assemble_elf(asmtext, 0x40080000ULL, &elflen);
  free(asmtext);
  if (!elf) { fprintf(stderr, "opo: ELF emission failed\n"); return -1; }

  FILE *f = fopen(out_bin, "wb");
  if (!f) { perror("opo"); free(elf); return -1; }
  fwrite(elf, 1, elflen, f);
  fclose(f);
  free(elf);
  printf("wrote bare-metal ELF %s (aarch64, load 0x40080000, entry _start)\n", out_bin);
  return 0;
}

static int cmd_elf(const char *path, const char *out) {
  char def[512];
  if (!out) {
    const char *base = strrchr(path, '/'); base = base ? base + 1 : path;
    snprintf(def, sizeof(def), "%s", base);
    char *dot = strstr(def, ".opo"); if (dot) *dot = '\0';
    strncat(def, ".elf", sizeof(def) - strlen(def) - 1);
    out = def;
  }
  return compile_elf(path, out) == 0 ? 0 : 1;
}

/* compile via our own object emitter (phase C) and run */
static int cmd_obj(const char *path) {
  const char *bin = "/tmp/opo_obj";
  if (compile_obj(path, bin) != 0) return 1;
  char cmd[600];
  snprintf(cmd, sizeof(cmd), "'%s'", bin);
  int status = system(cmd);
  if (status == -1) return 1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

/* compile in test mode (a runner main over the file's `test` blocks) and run */
static int cmd_test(const char *path) {
  const char *bin = "/tmp/opo_test";
  codegen_set_test_mode(1);
  if (compile_file(path, bin) != 0) return 1;
  char cmd[600];
  snprintf(cmd, sizeof(cmd), "'%s'", bin);
  int status = system(cmd);
  if (status == -1) return 1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static void usage(void) {
  fprintf(stderr,
          "opossum compiler %s\n\n"
          "usage:\n"
          "  opo tokens <file>     dump the token stream\n"
          "  opo ast <file>        parse and print the syntax tree\n"
          "  opo check <file>      parse + analyze; report problems\n"
          "  opo build <file> [-o out]   compile to a native binary\n"
          "  opo run <file>        compile and run\n"
          "  opo test <file>       compile and run the file's tests\n"
          "  opo native <file>     compile via the native aarch64 backend and run\n"
          "  opo obj <file>        compile via our own Mach-O object emitter and run\n"
          "  opo elf <file> [-o out]     compile a freestanding program to a bare-metal aarch64 ELF\n"
          "  opo fmt <file> [-w]   canonically format (stdout, or -w in place)\n"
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
  if (strcmp(argv[1], "build") == 0) {
    const char *file = NULL, *out = NULL;
    for (int i = 2; i < argc; i++) {
      if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
      else file = argv[i];
    }
    if (!file) { usage(); return 2; }
    return cmd_build(file, out);
  }
  if (strcmp(argv[1], "run") == 0) {
    if (argc < 3) {
      usage();
      return 2;
    }
    return cmd_run(argv[2]);
  }
  if (strcmp(argv[1], "test") == 0) {
    if (argc < 3) {
      usage();
      return 2;
    }
    return cmd_test(argv[2]);
  }
  if (strcmp(argv[1], "native") == 0) {
    if (argc < 3) {
      usage();
      return 2;
    }
    return cmd_native(argv[2]);
  }
  if (strcmp(argv[1], "obj") == 0) {
    if (argc < 3) { usage(); return 2; }
    return cmd_obj(argv[2]);
  }
  if (strcmp(argv[1], "elf") == 0) {
    const char *file = NULL, *out = NULL;
    for (int i = 2; i < argc; i++) {
      if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
      else file = argv[i];
    }
    if (!file) { usage(); return 2; }
    return cmd_elf(file, out);
  }
  if (strcmp(argv[1], "fmt") == 0) {
    const char *file = NULL;
    int write_back = 0;
    for (int i = 2; i < argc; i++) {
      if (strcmp(argv[i], "-w") == 0) write_back = 1;
      else file = argv[i];
    }
    if (!file) { usage(); return 2; }
    return cmd_fmt(file, write_back);
  }
  usage();
  return 2;
}
