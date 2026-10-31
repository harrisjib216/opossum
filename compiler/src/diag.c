#include "diag.h"

#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* the source buffers seen so far, so a token resolves to its own file */
#define DIAG_MAX_SOURCES 256
static struct {
  const char *start, *end, *path;
} g_sources[DIAG_MAX_SOURCES];
static int g_nsources;

void diag_register_source(const char *path, const char *src) {
  if (!path || !src || g_nsources >= DIAG_MAX_SOURCES) return;
  for (int i = 0; i < g_nsources; i++)
    if (g_sources[i].start == src) return;
  g_sources[g_nsources].start = src;
  g_sources[g_nsources].end = src + strlen(src);
  g_sources[g_nsources].path = path;
  g_nsources++;
}

/* the file a token's text lives in, or NULL for a synthesized token */
const char *diag_file_of(const char *p) {
  if (!p) return NULL;
  for (int i = 0; i < g_nsources; i++)
    if (p >= g_sources[i].start && p <= g_sources[i].end) return g_sources[i].path;
  return NULL;
}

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
  dg->file = diag_file_of(at.start);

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
    fprintf(stderr, "%s:%d:%d: %s[%c%04d]: %s\n",
            dg->file ? dg->file : d->path, dg->line, dg->col,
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
