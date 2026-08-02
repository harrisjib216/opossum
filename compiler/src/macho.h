/* opossum compiler — Mach-O object emitter (phase C)
 *
 * Assembles the backend's emitted aarch64 assembly text directly into a Mach-O
 * relocatable object (arm64), with NO external assembler. Our asm is a closed,
 * known set of instruction forms, so a targeted encoder covers it. The object
 * is then handed to the linker only (clang-as-linker), which is one step closer
 * to the dependency-free, self-hosted goal — machine code + object files are now
 * emitted by us.
 *
 * Returns a malloc'd object-file image (caller frees) and its length via *len,
 * or NULL on an unsupported instruction / directive (message on stderr).
 */
#ifndef OPO_MACHO_H
#define OPO_MACHO_H

#include <stddef.h>

char *opo_assemble_macho(const char *asm_text, size_t *len);

/* Assemble a freestanding program into a fully-linked static aarch64 ELF
 * executable (phase C linker): sections are laid out at `load_vaddr`, all
 * relocations are resolved internally, entry = _start. No external symbols
 * allowed. Returns NULL on failure. */
char *opo_assemble_elf(const char *asm_text, unsigned long long load_vaddr, size_t *len);

#endif /* OPO_MACHO_H */
