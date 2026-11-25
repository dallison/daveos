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

static int elf_header_ok(const Elf64_Ehdr *eh, size_t len) {
  if (len < sizeof(Elf64_Ehdr)) {
    return 0;
  }
  if (eh->e_ident[EI_MAG0] != ELFMAG0 || eh->e_ident[EI_MAG1] != ELFMAG1 ||
      eh->e_ident[EI_MAG2] != ELFMAG2 || eh->e_ident[EI_MAG3] != ELFMAG3) {
    return 0;
  }
  if (eh->e_ident[EI_CLASS] != ELFCLASS64 ||
      eh->e_ident[EI_DATA] != ELFDATA2LSB) {
    return 0;
  }
  if (eh->e_machine != EM_AARCH64) {
    return 0;
  }
  if (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) {
    return 0;
  }
  if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0) {
    return 0;
  }
  if (eh->e_phoff > len) {
    return 0;
  }
  size_t ph_bytes = (size_t)eh->e_phnum * sizeof(Elf64_Phdr);
  if (eh->e_phoff + ph_bytes < eh->e_phoff || eh->e_phoff + ph_bytes > len) {
    return 0;
  }
  return 1;
}

static unsigned map_flags_for_phdr(uint32_t pf) {
  if ((pf & PF_W) != 0) {
    return VMM_PAGE_RW_EL0;
  }
  if ((pf & PF_X) != 0) {
    return VMM_PAGE_RX_EL0;
  }
  return VMM_PAGE_R_EL0;
}

static uintptr_t align_down(uintptr_t value, uintptr_t align) {
  return value & ~(align - 1u);
}

static uintptr_t align_up(uintptr_t value, uintptr_t align) {
  return (value + align - 1u) & ~(align - 1u);
}

static int map_segment(AddrSpace *as, const uint8_t *image, size_t len,
                       const Elf64_Phdr *ph) {
  if (ph->p_memsz == 0) {
    return 0;
  }
  if (ph->p_vaddr < USER_VA_MIN) {
    return -1;
  }
  if (ph->p_filesz > ph->p_memsz) {
    return -1;
  }
  if (ph->p_offset > len || ph->p_offset + ph->p_filesz < ph->p_offset ||
      ph->p_offset + ph->p_filesz > len) {
    return -1;
  }
  if (ph->p_vaddr + ph->p_memsz < ph->p_vaddr) {
    return -1;
  }

  unsigned flags = map_flags_for_phdr(ph->p_flags);
  uintptr_t seg_start = (uintptr_t)ph->p_vaddr;
  uintptr_t seg_end = seg_start + (uintptr_t)ph->p_memsz;
  uintptr_t page_start = align_down(seg_start, PAGE_SIZE);
  uintptr_t page_end = align_up(seg_end, PAGE_SIZE);

  for (uintptr_t va = page_start; va < page_end; va += PAGE_SIZE) {
    void *page = pmm_alloc();
    if (page == NULL) {
      return -1;
    }

    /* Copy file bytes that land in this page; leave the rest zeroed. */
    uintptr_t copy_lo = va;
    if (copy_lo < seg_start) {
      copy_lo = seg_start;
    }
    uintptr_t file_hi = seg_start + (uintptr_t)ph->p_filesz;
    uintptr_t copy_hi = va + PAGE_SIZE;
    if (copy_hi > file_hi) {
      copy_hi = file_hi;
    }
    if (copy_hi > copy_lo) {
      size_t page_off = (size_t)(copy_lo - va);
      size_t file_off =
          (size_t)(ph->p_offset + (Elf64_Off)(copy_lo - seg_start));
      size_t n = (size_t)(copy_hi - copy_lo);
      memcpy((uint8_t *)page + page_off, image + file_off, n);
    }

    if (vmm_map_page(as, va, virt_to_phys((uintptr_t)page), flags) != 0) {
      pmm_free(page);
      return -1;
    }
  }

  return 0;
}

int elf_load_image(AddrSpace *as, const void *image, size_t len,
                   uintptr_t *entry_out) {
  if (as == NULL || image == NULL || entry_out == NULL) {
    return -1;
  }

  const Elf64_Ehdr *eh = (const Elf64_Ehdr *)image;
  if (!elf_header_ok(eh, len)) {
    return -1;
  }

  const uint8_t *bytes = (const uint8_t *)image;
  const Elf64_Phdr *ph =
      (const Elf64_Phdr *)(bytes + (size_t)eh->e_phoff);

  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD) {
      continue;
    }
    if (map_segment(as, bytes, len, &ph[i]) != 0) {
      return -1;
    }
  }

  if (eh->e_entry < USER_VA_MIN) {
    return -1;
  }
  *entry_out = (uintptr_t)eh->e_entry;
  __asm__ __volatile__("dsb sy\n\tic iallu\n\tdsb sy\n\tisb" ::: "memory");
  return 0;
}
