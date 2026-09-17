/* opossum compiler — monomorphization
 *
 * Rewrites generic structs into concrete specializations before codegen. For
 * every distinct set of type arguments a generic is used with (e.g. Box<i32>,
 * Box<string>), a specialized copy of the declaration is emitted with the type
 * parameter substituted and the name mangled (Box_i32). All instantiation sites
 * are rewritten to reference the mangled name as a plain (non-generic) type, so
 * the rest of codegen needs no knowledge of generics.
 */
#ifndef OPO_MONO_H
#define OPO_MONO_H

#include "ast.h"

/* Transform `root` in place: expand generic structs, drop generic decls. */
void monomorphize(Node *root);

/* Complete every literal of a declared struct in place (run after
 * monomorphize): an omitted field takes its declared default, or its type's
 * zero value where zero bits are not a valid value (string, List/Map, struct).
 * A local declared without a value is given that zero value too. */
void fill_field_defaults(Node *root);

#endif /* OPO_MONO_H */
