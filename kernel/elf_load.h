#ifndef DAVEOS_ELF_LOAD_H_
#define DAVEOS_ELF_LOAD_H_

#include "kresult.h"
#include "vmm.h"

#include <cstddef>
#include <cstdint>
#include <span>

/*
 * In-memory AArch64 ELF64 loader (PT_LOAD only). Holds a view of the
 * image and maps segments into a user address space.
 */
class ElfLoader {
 public:
  explicit ElfLoader(std::span<const uint8_t> image) pre(!image.empty());
  ElfLoader(const void* image, size_t len)
      pre(image != nullptr)
      pre(len > 0)
      : ElfLoader(std::span<const uint8_t>(
            static_cast<const uint8_t*>(image), len)) {}

  [[nodiscard]] bool valid() const;

  /* e_entry, or 0 if !valid(). */
  [[nodiscard]] uintptr_t entry() const;

  /* Map all PT_LOAD segments into |as|. Does not clear existing mappings. */
  [[nodiscard]] KStatus load_into(AddrSpace& as) const
      pre(as.l1 != nullptr);

 private:
  [[nodiscard]] KStatus map_segment(AddrSpace& as, const void* phdr) const;
  static unsigned flags_for_phdr(uint32_t p_flags);
  static uintptr_t align_down(uintptr_t value, uintptr_t align);
  static uintptr_t align_up(uintptr_t value, uintptr_t align);

  std::span<const uint8_t> image_;
};

static_assert(KernelObject<ElfLoader>);

#endif /* DAVEOS_ELF_LOAD_H_ */
