#ifndef DAVEOS_ELF_LOAD_H_
#define DAVEOS_ELF_LOAD_H_

#include "vmm.h"

#include <stddef.h>
#include <stdint.h>

/*
 * In-memory AArch64 ELF64 loader (PT_LOAD only). Holds a view of the
 * image and maps segments into a user address space.
 */
class ElfLoader {
 public:
  ElfLoader(const void* image, size_t len);

  /* True if the image looks like a little-endian AArch64 ET_EXEC/ET_DYN. */
  bool valid() const;

  /* e_entry, or 0 if !valid(). */
  uintptr_t entry() const;

  /*
   * Map all PT_LOAD segments into |as|. Returns 0 on success.
   * Does not clear existing mappings in |as|.
   */
  int load_into(AddrSpace& as) const;

 private:
  int map_segment(AddrSpace& as, const void* phdr) const;
  static unsigned flags_for_phdr(uint32_t p_flags);
  static uintptr_t align_down(uintptr_t value, uintptr_t align);
  static uintptr_t align_up(uintptr_t value, uintptr_t align);

  const uint8_t* image_;
  size_t len_;
};

#endif /* DAVEOS_ELF_LOAD_H_ */
