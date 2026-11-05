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
#include <unistd.h>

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

/* ---- scratch file naming -------------------------------------------------
 * Every intermediate the driver writes (generated C, generated assembly, our
 * own object file, the throwaway binary `run`/`native`/`obj`/`test` execute)
 * used to live at a fixed path, so two compiles running at the same time
 * silently overwrote each other's files and produced convincing fake
 * failures. Each process now gets its own set: $TMPDIR/opo_gen_<pid>.<ext>
 * (TMPDIR defaults to /tmp).
 *
 * Setting OPO_TMP_PREFIX pins the scratch names to "<prefix><ext>" and keeps
 * them after the compile, which is how the test suite inspects what a backend
 * emitted. Give it a unique value per caller (e.g. /tmp/opo_gen_$$) and
 * concurrency is preserved. Unset, the scratch files are removed on success
 * and left behind on failure so the error message can point at them. */
static const char *tmp_prefix(void) {
  static char buf[512];
  if (buf[0]) return buf;
  const char *p = getenv("OPO_TMP_PREFIX");
  if (p && *p) { snprintf(buf, sizeof(buf), "%s", p); return buf; }
  const char *dir = getenv("TMPDIR");
  if (!dir || !*dir) dir = "/tmp";
  char d[400];
  snprintf(d, sizeof(d), "%s", dir);
  size_t dl = strlen(d);
  while (dl > 1 && d[dl - 1] == '/') d[--dl] = '\0';
  snprintf(buf, sizeof(buf), "%s/opo_gen_%ld", d, (long)getpid());
  return buf;
}

/* 1 when the caller pinned the scratch names and wants to read them back. */
static int tmp_keep(void) {
  const char *p = getenv("OPO_TMP_PREFIX");
  return p && *p;
}

/* "<prefix><ext>" into buf, e.g. ext ".c" or "_run". */
static void tmp_path(char *buf, size_t n, const char *ext) {
  snprintf(buf, n, "%s%s", tmp_prefix(), ext);
}

/* Remove a scratch file unless the caller asked to keep it. */
static void tmp_cleanup(const char *path) {
  if (!tmp_keep()) unlink(path);
}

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
  /* tokens from this buffer resolve back to this file in diagnostics */
  diag_register_source(path, buf);
  return buf;
}

/* Like read_file but silent on a missing file — used to probe import search
   roots without spewing "cannot open" for every candidate that misses. */
static char *read_file_quiet(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (size < 0) { fclose(f); return NULL; }
  char *buf = malloc((size_t)size + 1);
  size_t got = fread(buf, 1, (size_t)size, f);
  fclose(f);
  buf[got] = '\0';
  return buf;
}

/* dirname(path) into buf ("." if no slash). */
static void dir_of(const char *path, char *buf, size_t n) {
  const char *slash = strrchr(path, '/');
  if (!slash) { snprintf(buf, n, "."); return; }
  size_t len = (size_t)(slash - path);
  if (len >= n) len = n - 1;
  memcpy(buf, path, len);
  buf[len] = '\0';
}

/* Find the ND_PATH child of an ND_IMPORT. */
static Node *import_path_node(Node *imp) {
  for (int i = 0; i < imp->nkids; i++)
    if (imp->kids[i]->kind == ND_PATH) return imp->kids[i];
  return NULL;
}

/* Build "a/b/c.opo" from an ND_PATH's IDENT kids (malloc'd). */
static char *import_relpath(Node *path) {
  size_t cap = 8;
  for (int i = 0; i < path->nkids; i++) cap += (size_t)path->kids[i]->tok.len + 1;
  char *out = malloc(cap);
  size_t p = 0;
  for (int i = 0; i < path->nkids; i++) {
    if (i) out[p++] = '/';
    memcpy(out + p, path->kids[i]->tok.start, (size_t)path->kids[i]->tok.len);
    p += (size_t)path->kids[i]->tok.len;
  }
  memcpy(out + p, ".opo", 5); /* includes NUL */
  return out;
}

/* Does this top-level node declare the name `t`? */
static int declares(Node *d, Token t) {
  switch (d->kind) {
    /* not ND_EXTEND: an `extend` block adds members to a name declared
       elsewhere, it does not declare the name (and so cannot hide it) */
    case ND_FUNC: case ND_STRUCT: case ND_ENUM: case ND_UNION:
    case ND_PROTOCOL: case ND_ERRORSET: case ND_VARDECL:
      break;
    default: return 0;
  }
  return d->tok.len == t.len && memcmp(d->tok.start, t.start, (size_t)t.len) == 0;
}

/* `import { secret } from a.b` where a.b declares `secret` without `pub`:
   §14 makes that the import's error, reported where the import is written. */
static void check_imported_names(Node *imp, Node *modroot, const char *modfile,
                                 Diagnostics *d) {
  for (int i = 0; i < imp->nkids; i++) {
    Node *name = imp->kids[i];
    if (name->kind != ND_IMPORT_NAME) continue;
    for (int j = 0; j < modroot->nkids; j++) {
      Node *decl = modroot->kids[j];
      if (!declares(decl, name->tok) || (decl->flags & F_PUB)) continue;
      diag_add(d, DIAG_ERROR, SEMA_E_PRIVATE, name->tok,
               "`%.*s` is private to module `%s`; mark the declaration `pub` to "
               "import it",
               name->tok.len, name->tok.start, modfile);
      break;
    }
  }
}

/* A qualifier a module may write in front of a whole-module import's names:
   the dotted path itself (`std.math.absI`) or its alias (`m.absI`). */
typedef struct {
  char text[192];
  const char *file; /* the importing module — only its code may use it */
} ModQual;

/* "a.b.C" for a chain of plain identifiers in expression or type position;
   0 when the node is anything else. */
static int dotted_spelling(Node *n, char *buf, size_t cap) {
  if (!n) return 0;
  if (n->kind == ND_IDENT || n->kind == ND_TYPE_NAME) {
    if (n->nkids) return 0; /* `List<i32>` is not a module qualifier */
    if ((size_t)n->tok.len + 1 > cap) return 0;
    memcpy(buf, n->tok.start, (size_t)n->tok.len);
    buf[n->tok.len] = '\0';
    return 1;
  }
  if ((n->kind == ND_MEMBER || n->kind == ND_TYPE_MEMBER) && n->nkids == 1) {
    if (!dotted_spelling(n->kids[0], buf, cap)) return 0;
    size_t l = strlen(buf);
    if (l + 1 + (size_t)n->tok.len + 1 > cap) return 0;
    buf[l] = '.';
    memcpy(buf + l + 1, n->tok.start, (size_t)n->tok.len);
    buf[l + 1 + (size_t)n->tok.len] = '\0';
    return 1;
  }
  return 0;
}

static int same_file(const char *a, const char *b) {
  if (a == b) return 1;
  if (!a || !b) return 0;
  return strcmp(a, b) == 0;
}

/* Turn `std.math.absI` / `m.absI` into plain `absI` for every module that
   imported std.math as a whole (or under that alias). The declarations were
   spliced into the one tree, so dropping the qualifier is all it takes. */
static void strip_quals(Node *n, ModQual *q, int nq) {
  if (!n) return;
  for (int i = 0; i < n->nkids; i++) strip_quals(n->kids[i], q, nq);
  if (n->kind != ND_MEMBER && n->kind != ND_TYPE_MEMBER) return;
  if (n->nkids < 1) return;
  char buf[192];
  if (!dotted_spelling(n->kids[0], buf, sizeof buf)) return;
  for (int k = 0; k < nq; k++) {
    if (!same_file(n->file, q[k].file)) continue;
    if (strcmp(buf, q[k].text) != 0) continue;
    node_free(n->kids[0]);
    for (int i = 1; i < n->nkids; i++) n->kids[i - 1] = n->kids[i]; /* keep <T> */
    n->nkids--;
    n->kind = (n->kind == ND_TYPE_MEMBER) ? ND_TYPE_NAME : ND_IDENT;
    return;
  }
}

/* Resolve `import a.b`, `import a.b as m` and `import { … } from a.b` to
   a.b.opo and splice its top-level decls into `root`. Search roots walk up from
   the main file's directory, so a repo layout like a `<repo>/std/` folder is
   reachable from programs in examples/. Imports with no matching .opo are left
   alone — those name builtin modules (std.collections, std.io, …) the runtime
   already provides. Transitively imported modules are appended too and picked
   up by the same loop (deduped), so a module may import other modules; a
   `pub import` re-exports what it brings in, because a re-exported declaration
   is `pub` in the module that declares it and stays visible downstream. */
static void resolve_imports(Node *root, const char *mainpath, Diagnostics *d) {
  char base[1024];
  dir_of(mainpath, base, sizeof base);
  const char *suffixes[] = {"", "/..", "/../..", "/../../.."};
  char loaded[128][512];
  const char *loaded_file[128];
  int nloaded = 0;
  ModQual quals[128];
  int nquals = 0;

  for (int i = 0; i < root->nkids; i++) { /* root->nkids grows as we append */
    Node *imp = root->kids[i];
    if (imp->kind != ND_IMPORT) continue;
    Node *path = import_path_node(imp);
    if (!path || path->nkids == 0) continue;
    char *rel = import_relpath(path);

    int dup = -1;
    for (int k = 0; k < nloaded; k++)
      if (strcmp(loaded[k], rel) == 0) { dup = k; break; }

    char full[1200];
    char *src = NULL;
    if (dup < 0)
      for (size_t s = 0; s < sizeof suffixes / sizeof suffixes[0] && !src; s++) {
        snprintf(full, sizeof full, "%s%s/%s", base, suffixes[s], rel);
        src = read_file_quiet(full);
      }
    if (dup < 0 && !src) { free(rel); continue; } /* builtin module → leave it */

    /* `import a.b` / `import a.b as m`: the names are reached through a
       qualifier, which this module's code may now drop. */
    int named = 0;
    for (int k = 0; k < imp->nkids; k++)
      if (imp->kids[k]->kind == ND_IMPORT_NAME) named = 1;
    if (!named && nquals < 128) {
      Node *alias = NULL;
      for (int k = 0; k < imp->nkids; k++)
        if (imp->kids[k]->kind == ND_ALIAS) alias = imp->kids[k];
      ModQual *q = &quals[nquals++];
      q->file = imp->file;
      if (alias) {
        snprintf(q->text, sizeof q->text, "%.*s", alias->tok.len, alias->tok.start);
      } else {
        size_t p = 0;
        for (int k = 0; k < path->nkids && p + 1 < sizeof q->text; k++)
          p += (size_t)snprintf(q->text + p, sizeof q->text - p, "%s%.*s",
                                k ? "." : "", path->kids[k]->tok.len,
                                path->kids[k]->tok.start);
      }
    }

    const char *modfile;
    Node *modroot = NULL;
    ParseResult mr = {0};
    if (dup >= 0) {
      modfile = loaded_file[dup]; /* already spliced: only re-check the names */
    } else {
      /* Module tokens point into `src`, and the spliced Nodes outlive this
         call, so `src` is deliberately not freed (the process is short-lived).
         The path is strdup'd because every node remembers it. */
      modfile = strdup(full);
      diag_register_source(modfile, src); /* its errors name the module */
      mr = parse(modfile, src);
      node_set_file(mainpath); /* back to the main file for later node_new */
      if (mr.error_count > 0) {
        fprintf(stderr, "%s: %d parse error(s) in imported module\n", full,
                mr.error_count);
        node_free(mr.root);
        free(rel);
        continue;
      }
      modroot = mr.root;
      if (nloaded < 128) {
        strncpy(loaded[nloaded], rel, 511);
        loaded[nloaded][511] = '\0';
        loaded_file[nloaded] = modfile;
        nloaded++;
      }
    }
    free(rel);

    if (modroot) {
      if (d) check_imported_names(imp, modroot, modfile, d);
      for (int j = 0; j < modroot->nkids; j++) {
        Node *decl = modroot->kids[j];
        if (decl->kind == ND_PROFILE) continue; /* module's own `profile` line */
        /* a module contributes its declarations, not its entry point or tests */
        if (decl->kind == ND_TEST || decl->kind == ND_FUZZ) continue;
        if (decl->kind == ND_FUNC && decl->tok.len == 4 &&
            memcmp(decl->tok.start, "main", 4) == 0)
          continue;
        node_add(root, decl);
      }
      modroot->nkids = 0; /* detach so node_free doesn't free spliced kids */
      node_free(modroot);
    } else if (d) {
      /* the module is loaded; re-check this importer's `{ … }` list against it */
      for (int j = 0; j < root->nkids; j++) {
        Node *decl = root->kids[j];
        if (!same_file(decl->file, modfile)) continue;
        for (int k = 0; k < imp->nkids; k++) {
          Node *name = imp->kids[k];
          if (name->kind != ND_IMPORT_NAME) continue;
          if (!declares(decl, name->tok) || (decl->flags & F_PUB)) continue;
          diag_add(d, DIAG_ERROR, SEMA_E_PRIVATE, name->tok,
                   "`%.*s` is private to module `%s`; mark the declaration "
                   "`pub` to import it",
                   name->tok.len, name->tok.start, modfile);
        }
      }
    }

    /* The real definitions are now present, so neutralize this import: keeping
       it would make sema register the imported names a second time (a spurious
       redefinition). Downgrade to a benign top-level node codegen ignores. */
    imp->kind = ND_PROFILE;
  }

  if (nquals) strip_quals(root, quals, nquals);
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
    resolve_imports(r.root, path, &d);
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
  resolve_imports(r.root, path, &d);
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

  char cfile[512];
  tmp_path(cfile, sizeof(cfile), ".c");
  FILE *f = fopen(cfile, "wb");
  if (!f) { perror("opo"); free(c); return -1; }
  fwrite(c, 1, strlen(c), f);
  fclose(f);
  free(c);

  /* -fwrapv: untyped integer arithmetic (plain `long long` in the C) wraps
   * instead of being undefined; sized integers are lowered width-correct in
   * codegen and never overflow a C signed type. */
  char cmd[1024];
  snprintf(cmd, sizeof(cmd),
           "clang -std=c11 -O2 -fwrapv -Wno-parentheses-equality -o '%s' '%s'", out_bin,
           cfile);
  if (system(cmd) != 0) {
    fprintf(stderr, "opo: C backend compilation failed (see %s)\n", cfile);
    return -1;
  }
  tmp_cleanup(cfile);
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

static int cmd_run(const char *path, int nargs, char **args) {
  char bin[512];
  tmp_path(bin, sizeof(bin), "_run");
  if (compile_file(path, bin) != 0) return 1;
  char cmd[1200];
  int off = snprintf(cmd, sizeof(cmd), "'%s'", bin);
  /* forward extra CLI args to the program (→ ctx.args): opo run f.opo a b */
  for (int i = 0; i < nargs && off < (int)sizeof(cmd) - 4; i++)
    off += snprintf(cmd + off, sizeof(cmd) - (size_t)off, " '%s'", args[i]);
  int status = system(cmd);
  tmp_cleanup(bin);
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
  resolve_imports(r.root, path, &d);
  sema_analyze(path, r.root, &d);
  char *asmtext = (d.error_count == 0) ? codegen_asm(r.root, &d) : NULL;
  if (!asmtext) {
    diag_print(&d);
    fprintf(stderr, "%s: %d error(s)\n", path, d.error_count);
    diag_free(&d); node_free(r.root); free(src); return -1;
  }
  diag_free(&d); node_free(r.root); free(src);

  char sfile[512];
  tmp_path(sfile, sizeof(sfile), ".s");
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
  tmp_cleanup(sfile);
  return 0;
}

/* compile with the native aarch64 backend and run */
static int cmd_native(const char *path, int nargs, char **args) {
  char bin[512];
  tmp_path(bin, sizeof(bin), "_native");
  if (compile_native(path, bin) != 0) return 1;
  char cmd[1200];
  int off = snprintf(cmd, sizeof(cmd), "'%s'", bin);
  /* extra CLI args go to the program (→ ctx.args), as `opo run` passes them */
  for (int i = 0; i < nargs && off < (int)sizeof(cmd) - 4; i++)
    off += snprintf(cmd + off, sizeof(cmd) - (size_t)off, " '%s'", args[i]);
  int status = system(cmd);
  tmp_cleanup(bin);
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
  resolve_imports(r.root, path, &d);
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

  char ofile[512];
  tmp_path(ofile, sizeof(ofile), ".o");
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
  tmp_cleanup(ofile);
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
  resolve_imports(r.root, path, &d);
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
  char *elf = opo_assemble_elf(asmtext, OPO_BARE_LOAD, &elflen);
  free(asmtext);
  if (!elf) { fprintf(stderr, "opo: ELF emission failed\n"); return -1; }

  FILE *f = fopen(out_bin, "wb");
  if (!f) { perror("opo"); free(elf); return -1; }
  fwrite(elf, 1, elflen, f);
  fclose(f);
  free(elf);
  printf("wrote bare-metal ELF %s (aarch64, load %#llx, entry _start)\n", out_bin, OPO_BARE_LOAD);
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
static int cmd_obj(const char *path, int nargs, char **args) {
  char bin[512];
  tmp_path(bin, sizeof(bin), "_obj");
  if (compile_obj(path, bin) != 0) return 1;
  char cmd[1200];
  int off = snprintf(cmd, sizeof(cmd), "'%s'", bin);
  for (int i = 0; i < nargs && off < (int)sizeof(cmd) - 4; i++) /* → ctx.args */
    off += snprintf(cmd + off, sizeof(cmd) - (size_t)off, " '%s'", args[i]);
  int status = system(cmd);
  tmp_cleanup(bin);
  if (status == -1) return 1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

/* compile in test mode (a runner main over the file's `test` blocks) and run.
 * `backend` picks the compiler that builds it, as the run commands do: NULL
 * for the C backend (`opo run`'s), "native" for our aarch64 code generator
 * (`opo native`'s), "obj" for that through our own Mach-O emitter (`opo
 * obj`'s). The runner prints the same lines whichever builds it. */
static int cmd_test(const char *path, const char *backend) {
  char bin[512];
  tmp_path(bin, sizeof(bin), "_test");
  int rc;
  if (backend) {
    codegen_asm_set_test_mode(1);
    rc = strcmp(backend, "obj") == 0 ? compile_obj(path, bin) : compile_native(path, bin);
    codegen_asm_set_test_mode(0);
  } else {
    codegen_set_test_mode(1);
    rc = compile_file(path, bin);
  }
  if (rc != 0) return 1;
  char cmd[600];
  snprintf(cmd, sizeof(cmd), "'%s'", bin);
  int status = system(cmd);
  tmp_cleanup(bin);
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
          "  opo test [--native | --obj] <file>\n"
          "                        compile and run the file's tests (C backend, or\n"
          "                        `opo native`'s / `opo obj`'s code generator)\n"
          "  opo native <file>     compile via the native aarch64 backend and run\n"
          "  opo obj <file>        compile via our own Mach-O object emitter and run\n"
          "  opo elf <file> [-o out]     compile a freestanding program to a bare-metal aarch64 ELF\n"
          "  opo fmt <file> [-w]   canonically format (stdout, or -w in place)\n"
          "  opo version\n\n"
          "environment:\n"
          "  OPO_TMP_PREFIX=<p>    write intermediates to <p>.c/.s/.o and keep them\n"
          "                        (default: $TMPDIR/opo_gen_<pid>.*, removed on success)\n",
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
    return cmd_run(argv[2], argc - 3, &argv[3]);
  }
  if (strcmp(argv[1], "test") == 0) {
    const char *file = NULL, *backend = NULL;
    for (int i = 2; i < argc; i++) {
      if (strcmp(argv[i], "--native") == 0) backend = "native";
      else if (strcmp(argv[i], "--obj") == 0) backend = "obj";
      else if (!file) file = argv[i];
      else { usage(); return 2; }
    }
    if (!file) { usage(); return 2; }
    return cmd_test(file, backend);
  }
  if (strcmp(argv[1], "native") == 0) {
    if (argc < 3) {
      usage();
      return 2;
    }
    return cmd_native(argv[2], argc - 3, &argv[3]);
  }
  if (strcmp(argv[1], "obj") == 0) {
    if (argc < 3) { usage(); return 2; }
    return cmd_obj(argv[2], argc - 3, &argv[3]);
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
