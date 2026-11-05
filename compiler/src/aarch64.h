/* opossum compiler — native aarch64 backend (phase B)
 *
 * Emits real aarch64 assembly (Apple/macOS arm64 flavour) for a minimal subset
 * of the language — integer and string expressions, arithmetic, control flow,
 * functions/recursion, and print/println. The assembly is handed to the system
 * assembler + linker (`clang foo.s`). This is the first step off the emit-C
 * backend and toward a self-hosted, dependency-free code generator.
 *
 * Constructs outside the supported subset are reported as diagnostics.
 */
#ifndef OPO_AARCH64_H
#define OPO_AARCH64_H

#include "ast.h"
#include "diag.h"

/* Returns malloc'd assembly source, or NULL on failure (see `out`). */
char *codegen_asm(Node *root, Diagnostics *out);

/* enable freestanding/bare-metal codegen: a _start entry + UART output, no libc */
void codegen_set_freestanding(int on);

/* test mode (`opo test --native`): emit a runner `main` over the file's `test`
 * and `fuzz` blocks instead of the program's own `main` */
void codegen_asm_set_test_mode(int on);

/* the bare-metal memory map (QEMU `virt` RAM): `opo elf` loads the image at
 * OPO_BARE_LOAD, and _start puts sp at OPO_BARE_STACK_TOP, so the stack is
 * what lies between the top of the image and OPO_BARE_STACK_TOP */
#define OPO_BARE_LOAD 0x40080000ULL
#define OPO_BARE_STACK_TOP 0x40200000ULL

#endif /* OPO_AARCH64_H */
