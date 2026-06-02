#include "diag.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

void diag_init(Diagnostics *d, const char *path) {
  d->data = NULL;
  d->count = d->cap = d->error_count = 0;
  d->path = path;
}

void diag_add(Diagnostics *d, DiagSeverity sev, int code, Token at,
              const char *fmt, ...) {
  if (d->count == d->cap) {
    d->cap = d->cap ? d->cap * 2 : 16;
    d->data = realloc(d->data, (size_t)d->cap * sizeof(Diagnostic));
  }
  Diagnostic *dg = &d->data[d->count++];
  dg->sev = sev;
  dg->code = code;
  dg->line = at.line;
  dg->col = at.col;

  va_list ap;
  va_start(ap, fmt);
  vsnprintf(dg->msg, sizeof(dg->msg), fmt, ap);
  va_end(ap);

  if (sev == DIAG_ERROR) d->error_count++;
}

static const char *sev_word(DiagSeverity s) {
  switch (s) {
    case DIAG_ERROR: return "error";
    case DIAG_WARNING: return "warning";
    default: return "note";
  }
}

static char sev_letter(DiagSeverity s) {
  switch (s) {
    case DIAG_ERROR: return 'E';
    case DIAG_WARNING: return 'W';
    default: return 'N';
  }
}

void diag_print(const Diagnostics *d) {
  for (int i = 0; i < d->count; i++) {
    const Diagnostic *dg = &d->data[i];
    fprintf(stderr, "%s:%d:%d: %s[%c%04d]: %s\n", d->path, dg->line, dg->col,
            sev_word(dg->sev), sev_letter(dg->sev), dg->code, dg->msg);
  }
}

int diag_has_code(const Diagnostics *d, int code) {
  for (int i = 0; i < d->count; i++)
    if (d->data[i].code == code) return 1;
  return 0;
}

void diag_free(Diagnostics *d) {
  free(d->data);
  d->data = NULL;
  d->count = d->cap = d->error_count = 0;
}
