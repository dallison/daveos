#ifndef DAVEOS_ELF_LOAD_H_
#define DAVEOS_ELF_LOAD_H_

#include "vmm.h"

#include <stddef.h>
#include <stdint.h>

/*
 * Load an in-memory AArch64 ELF64 ET_EXEC into |as|.
 * Uses DaveCC libc <elf.h> types; walks PT_LOAD segments only (no
 * host ELFReader — that depends on FILE/Vector).
 *
 * On success sets *entry_out to e_entry and returns 0.
 */
int elf_load_image(AddrSpace *as, const void *image, size_t len,
                   uintptr_t *entry_out);

#endif /* DAVEOS_ELF_LOAD_H_ */
