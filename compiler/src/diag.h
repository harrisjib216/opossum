/* opossum compiler — diagnostics
 *
 * A small structured-diagnostics engine: each diagnostic has a severity, a
 * stable code, a source location, and a message. This is the foundation for the
 * machine-readable diagnostics + fix-its described in docs/SYNTAX.md §18.
 */
#ifndef OPO_DIAG_H
#define OPO_DIAG_H

#include "token.h"

typedef enum { DIAG_ERROR, DIAG_WARNING, DIAG_NOTE } DiagSeverity;

typedef struct {
  DiagSeverity sev;
  int code; /* stable diagnostic code, printed as E#### / W#### */
  int line;
  int col;
  const char *file; /* NULL → the compilation's main path */
  char msg[256];
} Diagnostic;

typedef struct {
  Diagnostic *data;
  int count;
  int cap;
  int error_count;
  const char *path;
} Diagnostics;

/* Remember that [src, src+strlen(src)] is the text of `path`. An import splices
 * several modules into one tree (§14), so a diagnostic inside an imported
 * module has to name that module's file and not the program the user asked to
 * compile; every token points into the buffer it was lexed from, which is
 * exactly the information needed. The parser registers each file it reads. */
void diag_register_source(const char *path, const char *src);
/* the file whose registered source holds `p` (a token's text), or NULL for a
 * synthesized token: what a runtime trap names, as a diagnostic does */
const char *diag_file_of(const char *p);

void diag_init(Diagnostics *d, const char *path);
void diag_add(Diagnostics *d, DiagSeverity sev, int code, Token at,
              const char *fmt, ...);
void diag_print(const Diagnostics *d); /* human-readable, to stderr */
int diag_has_code(const Diagnostics *d, int code);
void diag_free(Diagnostics *d);

#endif /* OPO_DIAG_H */
