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
  char msg[256];
} Diagnostic;

typedef struct {
  Diagnostic *data;
  int count;
  int cap;
  int error_count;
  const char *path;
} Diagnostics;

void diag_init(Diagnostics *d, const char *path);
void diag_add(Diagnostics *d, DiagSeverity sev, int code, Token at,
              const char *fmt, ...);
void diag_print(const Diagnostics *d); /* human-readable, to stderr */
int diag_has_code(const Diagnostics *d, int code);
void diag_free(Diagnostics *d);

#endif /* OPO_DIAG_H */
