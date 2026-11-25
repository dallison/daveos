#ifndef DAVEOS_ELF_LOAD_H_
#define DAVEOS_ELF_LOAD_H_

#include "vmm.h"

#include <stddef.h>
#include <stdint.h>

/*
 * Load an in-memory AArch64 ELF64 ET_EXEC into an address space.
 * Uses DaveCC libc <elf.h> types; walks PT_LOAD segments only (no
 * host ELFReader — that depends on FILE/Vector).
 */
class ElfLoader {
 public:
  /* On success sets *entry to e_entry and returns 0. */
  static int load(AddrSpace& as, const void* image, size_t len,
                  uintptr_t* entry);
};

#endif /* DAVEOS_ELF_LOAD_H_ */
