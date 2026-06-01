#include "ast.h"

#include <stdio.h>
#include <stdlib.h>

static const char *const kNames[] = {
#define X(name) #name,
    OPO_NODES(X)
#undef X
};

const char *node_kind_name(NodeKind kind) {
  if (kind < 0 || kind >= ND__COUNT) return "??";
  return kNames[kind];
}

Node *node_new(NodeKind kind, Token tok) {
  Node *n = calloc(1, sizeof(Node));
  n->kind = kind;
  n->tok = tok;
  return n;
}

void node_add(Node *parent, Node *kid) {
  if (!kid) return;
  if (parent->nkids == parent->kid_cap) {
    parent->kid_cap = parent->kid_cap ? parent->kid_cap * 2 : 4;
    parent->kids = realloc(parent->kids, (size_t)parent->kid_cap * sizeof(Node *));
  }
  parent->kids[parent->nkids++] = kid;
}

void node_free(Node *node) {
  if (!node) return;
  for (int i = 0; i < node->nkids; i++) node_free(node->kids[i]);
  free(node->kids);
  free(node);
}

/* ------------------------------------------------------------------ */
/* Pretty printer                                                      */
/* ------------------------------------------------------------------ */

static void print_flags(int flags) {
  struct {
    int bit;
    const char *name;
  } table[] = {
      {F_PUB, "pub"},         {F_PACKED, "packed"}, {F_THROWS, "throws"},
      {F_VAR, "var"},         {F_CONST, "const"},   {F_LET, "let"},
      {F_COMP, "comp"},       {F_WEAK, "weak"},     {F_VOLATILE, "volatile"},
      {F_PTRCONST, "const"},  {F_SLICECONST, "const"}, {F_FORALL, "forall"},
      {F_ELSE, "else"},       {F_NAMED, "named"},
  };
  int first = 1;
  for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
    if (flags & table[i].bit) {
      fputs(first ? " [" : ",", stdout);
      fputs(table[i].name, stdout);
      first = 0;
    }
  }
  if (!first) fputs("]", stdout);
}

/* Tokens whose text is worth showing inline. */
static int show_text(NodeKind k) {
  switch (k) {
    case ND_IDENT: case ND_GENERIC: case ND_INT: case ND_FLOAT:
    case ND_STRING: case ND_RAWSTRING: case ND_CHAR: case ND_BOOL:
    case ND_MEMBER: case ND_OPTMEMBER: case ND_BINARY: case ND_UNARY:
    case ND_RANGE: case ND_ASSIGN: case ND_FUNC: case ND_PARAM:
    case ND_GENERIC_PARAM: case ND_FIELD: case ND_VARDECL: case ND_STRUCT:
    case ND_ENUM: case ND_VARIANT: case ND_UNION: case ND_PROTOCOL:
    case ND_EXTEND: case ND_ERRORSET: case ND_ERRVARIANT: case ND_TYPE_NAME:
    case ND_PROFILE: case ND_ATTR: case ND_TEST: case ND_FUZZ:
    case ND_IMPORT_NAME: case ND_ALIAS: case ND_IFLET: case ND_BREAK:
    case ND_ARG: case ND_FIELDINIT: case ND_RAW: case ND_CONFORMS:
      return 1;
    default:
      return 0;
  }
}

static void print_node(const Node *n, int depth) {
  for (int i = 0; i < depth; i++) fputs("  ", stdout);
  fputs(node_kind_name(n->kind), stdout);
  if (show_text(n->kind) && n->tok.len > 0) {
    printf(" `%.*s`", n->tok.len, n->tok.start);
  }
  print_flags(n->flags);
  putchar('\n');
  for (int i = 0; i < n->nkids; i++) print_node(n->kids[i], depth + 1);
}

void ast_print(const Node *node) { print_node(node, 0); }
