#include "elf_load.h"

#include "board.h"
#include "pmm.h"

#include <elf.h>
#include <stdint.h>
#include <string.h>

/* libc <elf.h> omits these ABI constants; values from the ELF spec. */
#define ET_EXEC 2
#define ET_DYN 3
#define EM_AARCH64 183
#define PF_X 1u
#define PF_W 2u
#define PF_R 4u

ElfLoader::ElfLoader(const void* image, size_t len)
    : image_(static_cast<const uint8_t*>(image)), len_(len) {}

bool ElfLoader::valid() const {
  if (image_ == nullptr || len_ < sizeof(Elf64_Ehdr)) {
    return false;
  }

  const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(image_);
  if (eh->e_ident[EI_MAG0] != ELFMAG0 || eh->e_ident[EI_MAG1] != ELFMAG1 ||
      eh->e_ident[EI_MAG2] != ELFMAG2 || eh->e_ident[EI_MAG3] != ELFMAG3) {
    return false;
  }
  if (eh->e_ident[EI_CLASS] != ELFCLASS64 ||
      eh->e_ident[EI_DATA] != ELFDATA2LSB) {
    return false;
  }
  if (eh->e_machine != EM_AARCH64) {
    return false;
  }
  if (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) {
    return false;
  }
  if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0) {
    return false;
  }
  if (eh->e_phoff > len_) {
    return false;
  }
  size_t ph_bytes = static_cast<size_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
  if (eh->e_phoff + ph_bytes < eh->e_phoff || eh->e_phoff + ph_bytes > len_) {
    return false;
  }
  if (eh->e_entry < USER_VA_MIN) {
    return false;
  }
  return true;
}

uintptr_t ElfLoader::entry() const {
  if (!valid()) {
    return 0;
  }
  return static_cast<uintptr_t>(
      reinterpret_cast<const Elf64_Ehdr*>(image_)->e_entry);
}

unsigned ElfLoader::flags_for_phdr(uint32_t p_flags) {
  if ((p_flags & PF_W) != 0) {
    return VMM_PAGE_RW_EL0;
  }
  if ((p_flags & PF_X) != 0) {
    return VMM_PAGE_RX_EL0;
  }
  return VMM_PAGE_R_EL0;
}

uintptr_t ElfLoader::align_down(uintptr_t value, uintptr_t align) {
  return value & ~(align - 1u);
}

uintptr_t ElfLoader::align_up(uintptr_t value, uintptr_t align) {
  return (value + align - 1u) & ~(align - 1u);
}

int ElfLoader::map_segment(AddrSpace& as, const void* phdr) const {
  const Elf64_Phdr* ph = static_cast<const Elf64_Phdr*>(phdr);

  if (ph->p_memsz == 0) {
    return 0;
  }
  if (ph->p_vaddr < USER_VA_MIN) {
    return -1;
  }
  if (ph->p_filesz > ph->p_memsz) {
    return -1;
  }
  if (ph->p_offset > len_ || ph->p_offset + ph->p_filesz < ph->p_offset ||
      ph->p_offset + ph->p_filesz > len_) {
    return -1;
  }
  if (ph->p_vaddr + ph->p_memsz < ph->p_vaddr) {
    return -1;
  }

  unsigned flags = flags_for_phdr(ph->p_flags);
  uintptr_t seg_start = static_cast<uintptr_t>(ph->p_vaddr);
  uintptr_t seg_end = seg_start + static_cast<uintptr_t>(ph->p_memsz);
  uintptr_t page_start = align_down(seg_start, PAGE_SIZE);
  uintptr_t page_end = align_up(seg_end, PAGE_SIZE);

  for (uintptr_t va = page_start; va < page_end; va += PAGE_SIZE) {
    void* page = pmm.alloc();
    if (page == nullptr) {
      return -1;
    }

    /* Copy file bytes that land in this page; leave the rest zeroed. */
    uintptr_t copy_lo = va;
    if (copy_lo < seg_start) {
      copy_lo = seg_start;
    }
    uintptr_t file_hi = seg_start + static_cast<uintptr_t>(ph->p_filesz);
    uintptr_t copy_hi = va + PAGE_SIZE;
    if (copy_hi > file_hi) {
      copy_hi = file_hi;
    }
    if (copy_hi > copy_lo) {
      size_t page_off = static_cast<size_t>(copy_lo - va);
      size_t file_off = static_cast<size_t>(
          ph->p_offset + static_cast<Elf64_Off>(copy_lo - seg_start));
      size_t n = static_cast<size_t>(copy_hi - copy_lo);
      memcpy(static_cast<uint8_t*>(page) + page_off, image_ + file_off, n);
    }

    if (as.map_page(va, virt_to_phys(reinterpret_cast<uintptr_t>(page)),
                    flags) != 0) {
      pmm.free(page);
      return -1;
    }
  }

  return 0;
}

int ElfLoader::load_into(AddrSpace& as) const {
  if (!valid()) {
    return -1;
  }

  const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(image_);
  const Elf64_Phdr* ph = reinterpret_cast<const Elf64_Phdr*>(
      image_ + static_cast<size_t>(eh->e_phoff));

  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD) {
      continue;
    }
    if (map_segment(as, &ph[i]) != 0) {
      return -1;
    }
  }

  __asm__ __volatile__("dsb sy\n\tic iallu\n\tdsb sy\n\tisb" : : : "memory");
  return 0;
}
