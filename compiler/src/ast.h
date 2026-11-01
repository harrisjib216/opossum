/* opossum compiler — abstract syntax tree
 *
 * A uniform node: a kind, a representative token, a flag bitset, and a list of
 * child nodes. This "everything is a node with kids" shape keeps the parser and
 * the pretty-printer small; semantic analysis interprets children by position.
 */
#ifndef OPO_AST_H
#define OPO_AST_H

#include "token.h"

#define OPO_NODES(X)                                                           \
  /* top level / declarations */                                              \
  X(SOURCE) X(PROFILE) X(IMPORT) X(IMPORT_NAME) X(PATH) X(ALIAS)              \
  X(FUNC) X(PARAMS) X(PARAM) X(GENERICS) X(GENERIC_PARAM)                     \
  X(RET) X(REQUIRES) X(ENSURES)                                              \
  X(STRUCT) X(FIELD) X(CONFORMS) X(ENUM) X(VARIANT) X(UNION)                  \
  X(PROTOCOL) X(EXTEND) X(ERRORSET) X(ERRVARIANT)                            \
  X(VARDECL) X(TEST) X(FUZZ) X(ATTR)                                         \
  /* types */                                                                 \
  X(TYPE_NAME) X(TYPE_OPTIONAL) X(TYPE_PTR) X(TYPE_MANYPTR)                   \
  X(TYPE_SLICE) X(TYPE_ARRAY) X(TYPE_FUNC) X(TYPE_MEMBER) X(TYPE_ARGS)        \
  /* statements */                                                            \
  X(BLOCK) X(RETURN) X(IF) X(IFLET) X(WHILE) X(FOR) X(FORPAT) X(LOOP)         \
  X(SWITCH) X(ARM) X(BREAK) X(CONTINUE) X(DEFER) X(ERRDEFER) X(THROW) X(GO)   \
  X(ASSIGN) X(EXPRSTMT) X(ASM) X(SELECT) X(SELECTARM) X(RAW)                  \
  /* expressions */                                                           \
  X(INT) X(FLOAT) X(STRING) X(RAWSTRING) X(CHAR) X(BOOL) X(NULLLIT)           \
  X(UNREACHABLE) X(SELF) X(IDENT) X(GENERIC)                                  \
  X(BINARY) X(UNARY) X(TRY) X(RANGE) X(ORELSE) X(CATCH)                       \
  X(CALL) X(ARG) X(INDEX) X(MEMBER) X(OPTMEMBER)                              \
  X(LAMBDA) X(STRUCTLIT) X(FIELDINIT) X(ARRAYLIT) X(TUPLE)

typedef enum {
#define X(name) ND_##name,
  OPO_NODES(X)
#undef X
  ND__COUNT
} NodeKind;

/* flag bits */
enum {
  F_PUB = 1 << 0,
  F_PACKED = 1 << 1,
  F_THROWS = 1 << 2,
  F_VAR = 1 << 3,
  F_CONST = 1 << 4,
  F_LET = 1 << 5,
  F_COMP = 1 << 6,
  F_WEAK = 1 << 7,
  F_VOLATILE = 1 << 8,
  F_PTRCONST = 1 << 9,
  F_SLICECONST = 1 << 10,
  F_FORALL = 1 << 11,
  F_ELSE = 1 << 12,
  F_NAMED = 1 << 13,
  F_LOOPVAL = 1 << 14, /* a `loop` parsed in value position (§8) */
  /* Set by sema, never by the parser, so `opo ast` and `opo fmt` — which never
   * run sema — never see them (§7). F_ARGSFILLED: this call's arguments have
   * been bound to parameters and put in positional order. F_DEFAULTED: this
   * ND_ARG is a copy of the parameter's default, spliced in for an omitted
   * argument; it was checked at the declaration, not at the call. */
  F_ARGSFILLED = 1 << 15,
  F_DEFAULTED = 1 << 16,
};

typedef struct Node Node;
struct Node {
  NodeKind kind;
  Token tok; /* name/operator/literal — also the source location */
  /* Loop label (§8). On WHILE/FOR/LOOP it is the name the loop was declared
   * with (`outer: for ...`); on BREAK/CONTINUE the name it targets
   * (`break :outer`). On the payload type of an enum case it is the payload's
   * label (`w` in `rect(w: f64)`). Length 0 when there is none. Kept out of
   * `tok` so the node still points at its own keyword for diagnostics. */
  Token label;
  int flags;
  /* the file this node was parsed from, i.e. the module it belongs to. Set by
   * node_new from node_set_file(); the import resolver splices several modules
   * into one tree, and `pub` visibility (§14) compares these. */
  const char *file;
  Node **kids;
  int nkids;
  int kid_cap;
};

const char *node_kind_name(NodeKind kind);

/* The path every subsequent node_new() records. The parser sets it per file;
 * the string must outlive the tree (main.c strdup's module paths). */
void node_set_file(const char *path);

Node *node_new(NodeKind kind, Token tok);
void node_add(Node *parent, Node *kid); /* ignores NULL kids */
void node_free(Node *node);             /* recursive */

/* Pretty-print an indented tree to stdout. */
void ast_print(const Node *node);

/* ---- loop labels and `loop` as a value (§8) ---------------------------- */

/* the body block of a WHILE / FOR / LOOP node (NULL for anything else) */
Node *ast_loop_body(Node *loop);

/* Does some `break :L` / `continue :L` inside this loop's body name the label
 * the loop was declared with? `want` is ND_BREAK or ND_CONTINUE. Always 0 for
 * an unlabeled loop: an unlabeled jump can only mean the innermost loop. */
int ast_loop_has_labeled_jump(Node *loop, NodeKind want);

/* The value expression of the first `break v` that leaves *this* loop — an
 * unlabeled `break v` directly in its body, or a `break :L v` at any depth.
 * NULL when no `break` out of this loop carries a value. */
Node *ast_loop_break_value(Node *loop);

/* Every such value expression, in source order, into `out` (at most `max`);
 * returns how many were written. Sema has already required them to share a
 * type, so a backend may take whichever one it can resolve. */
int ast_loop_break_values(Node *loop, Node **out, int max);

/* ---- the names in scope at a node ---------------------------------------- */

/* The declarations under `root` that are in scope at `target`, a node under
 * it, outermost first, into `out` (at most `max`); returns how many, or -1
 * when `target` is not under `root` (a lambda body is not searched). Each is
 * an ND_VARDECL that comes before `target` in an enclosing block, or a
 * construct whose scoped part holds `target` and binds a name there: an
 * ND_IFLET (its `then`), an ND_CATCH with a capture (its handler), an ND_FOR
 * (its body) or an ND_ARM (its body; the ND_SWITCH comes just before it, for
 * the subject's type). A `break v` is typed before its loop's body is emitted,
 * so a backend binds these first: v names the innermost declaration. */
int ast_scope_path(Node *root, Node *target, Node **out, int max);

/* ---- whether a `catch` expression's value is read ----------------------- */

/* Is the value of `c` (an ND_CATCH somewhere under `root`) read? Not when it
 * is an expression statement, nor when it initializes a `let`/`var` that no
 * later statement of the same block mentions; anywhere else it is. A backend
 * may run a handler block that ends without a value only where it is not. */
int ast_catch_value_read(Node *root, Node *c);

/* ---- switch arms --------------------------------------------------------- */

/* For a tagged-switch arm of several patterns (`square(s), tri(s) => …`),
 * which binds no payload names, the payload binding its body mentions anyway
 * (a backend refuses it: the name would read an outer local, or nothing), or
 * NULL. NULL for an arm of one pattern. */
Node *ast_multi_arm_binding_used(Node *arm);

/* ---- a float literal that meets an f32 (§6) ------------------------------ */

/* Rewrite `lit`, a float literal or `-` over one, in place as the conversion
 * `f32(text)`, where `text` (malloc'd; the tree owns it from here on) is the
 * literal's value rounded to an f32, written exactly. Sema writes such a
 * constant back itself; a backend uses this where sema could not (in a
 * generic body, which it checks per binding on a copy). */
void ast_f32_literal(Node *lit, char *text);

#endif /* OPO_AST_H */
