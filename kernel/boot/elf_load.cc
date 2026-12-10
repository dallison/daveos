#include "elf_load.h"

#include "abi.h"
#include "board.h"
#include "cpu.h"
#include "elf_abi.h"
#include "pmm.h"

#include <elf.h>

#include <stdint.h>
#include <string.h>

using ElfAbi::kEtDyn;
using ElfAbi::kEtExec;
using ElfAbi::kPfR;
using ElfAbi::kPfW;
using ElfAbi::kPfX;
using ElfAbi::kPtTls;

#ifndef ET_EXEC
#define ET_EXEC kEtExec
#endif
#ifndef ET_DYN
#define ET_DYN kEtDyn
#endif
#ifndef PT_TLS
#define PT_TLS kPtTls
#endif
#ifndef PF_X
#define PF_X kPfX
#endif
#ifndef PF_W
#define PF_W kPfW
#endif
#ifndef PF_R
#define PF_R kPfR
#endif

ElfLoader::ElfLoader(std::span<const uint8_t> image) : image_(image) {}

bool ElfLoader::valid() const {
  if (image_.data() == nullptr || image_.size() < sizeof(Elf64_Ehdr)) {
    return false;
  }

  const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(image_.data());
  if (eh->e_ident[EI_MAG0] != ELFMAG0 || eh->e_ident[EI_MAG1] != ELFMAG1 ||
      eh->e_ident[EI_MAG2] != ELFMAG2 || eh->e_ident[EI_MAG3] != ELFMAG3) {
    return false;
  }
  if (eh->e_ident[EI_CLASS] != ELFCLASS64 ||
      eh->e_ident[EI_DATA] != ELFDATA2LSB) {
    return false;
  }
  if (eh->e_machine != ELF_MACHINE_NATIVE) {
    return false;
  }
  if (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) {
    return false;
  }
  if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0) {
    return false;
  }
  if (eh->e_phoff > image_.size()) {
    return false;
  }
  size_t ph_bytes = static_cast<size_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
  if (eh->e_phoff + ph_bytes < eh->e_phoff ||
      eh->e_phoff + ph_bytes > image_.size()) {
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
      reinterpret_cast<const Elf64_Ehdr*>(image_.data())->e_entry);
}

unsigned ElfLoader::flags_for_phdr(uint32_t p_flags) {
  if ((p_flags & PF_W) != 0 && (p_flags & PF_X) != 0) {
    return VMM_PAGE_RWX_EL0;
  }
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

KStatus ElfLoader::map_segment(AddrSpace& as, const void* phdr) const {
  const Elf64_Phdr* ph = static_cast<const Elf64_Phdr*>(phdr);

  if (ph->p_memsz == 0) {
    return kok();
  }
  if (ph->p_vaddr < USER_VA_MIN) {
    return kerr(KError::Inval);
  }
  if (ph->p_filesz > ph->p_memsz) {
    return kerr(KError::Inval);
  }
  if (ph->p_offset > image_.size() ||
      ph->p_offset + ph->p_filesz < ph->p_offset ||
      ph->p_offset + ph->p_filesz > image_.size()) {
    return kerr(KError::Inval);
  }
  if (ph->p_vaddr + ph->p_memsz < ph->p_vaddr ||
      ph->p_vaddr + ph->p_memsz > USER_ELF_END) {
    return kerr(KError::Inval);
  }

  unsigned flags = flags_for_phdr(ph->p_flags);
  uintptr_t seg_start = static_cast<uintptr_t>(ph->p_vaddr);
  uintptr_t seg_end = seg_start + static_cast<uintptr_t>(ph->p_memsz);
  uintptr_t page_start = align_down(seg_start, PAGE_SIZE);
  uintptr_t page_end = align_up(seg_end, PAGE_SIZE);

  for (uintptr_t va = page_start; va < page_end; va += PAGE_SIZE) {
    auto page = pmm.alloc(PageUse::User);
    if (!page) {
      return kerr(KError::Nomem);
    }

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
      memcpy(static_cast<uint8_t*>(*page) + page_off, image_.data() + file_off,
             n);
    }

    if (auto st = as.map_page(va, virt_to_phys(reinterpret_cast<uintptr_t>(*page)),
                              flags);
        !st) {
      pmm.free(*page);
      return st;
    }
  }

  return as.note_vma(page_start, page_end, flags, false);
}

KStatus ElfLoader::map_segment_from_reader(AddrSpace& as, const void* phdr,
                                           size_t file_size, FileRead read,
                                           void* ctx) const {
  const Elf64_Phdr* ph = static_cast<const Elf64_Phdr*>(phdr);

  if (ph->p_memsz == 0) {
    return kok();
  }
  if (read == nullptr || ph->p_vaddr < USER_VA_MIN) {
    return kerr(KError::Inval);
  }
  if (ph->p_filesz > ph->p_memsz) {
    return kerr(KError::Inval);
  }
  if (ph->p_offset > file_size || ph->p_offset + ph->p_filesz < ph->p_offset ||
      ph->p_offset + ph->p_filesz > file_size) {
    return kerr(KError::Inval);
  }
  if (ph->p_vaddr + ph->p_memsz < ph->p_vaddr ||
      ph->p_vaddr + ph->p_memsz > USER_ELF_END) {
    return kerr(KError::Inval);
  }

  unsigned flags = flags_for_phdr(ph->p_flags);
  uintptr_t seg_start = static_cast<uintptr_t>(ph->p_vaddr);
  uintptr_t seg_end = seg_start + static_cast<uintptr_t>(ph->p_memsz);
  uintptr_t page_start = align_down(seg_start, PAGE_SIZE);
  uintptr_t page_end = align_up(seg_end, PAGE_SIZE);

  for (uintptr_t va = page_start; va < page_end; va += PAGE_SIZE) {
    auto page = pmm.alloc(PageUse::User);
    if (!page) {
      return kerr(KError::Nomem);
    }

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
      uint64_t file_off =
          ph->p_offset + static_cast<Elf64_Off>(copy_lo - seg_start);
      size_t n = static_cast<size_t>(copy_hi - copy_lo);
      if (!read(ctx, file_off, static_cast<uint8_t*>(*page) + page_off, n)) {
        pmm.free(*page);
        return kerr(KError::Inval);
      }
    }

    if (auto st = as.map_page(va, virt_to_phys(reinterpret_cast<uintptr_t>(*page)),
                              flags);
        !st) {
      pmm.free(*page);
      return st;
    }
  }

  return as.note_vma(page_start, page_end, flags, false);
}

KStatus ElfLoader::load_from_reader(AddrSpace& as, size_t file_size,
                                   FileRead read, void* ctx) const {
  if (!valid() || read == nullptr) {
    return kerr(KError::Inval);
  }

  const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(image_.data());
  const Elf64_Phdr* ph = reinterpret_cast<const Elf64_Phdr*>(
      image_.data() + static_cast<size_t>(eh->e_phoff));

  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD) {
      continue;
    }
    if (auto st = map_segment_from_reader(as, &ph[i], file_size, read, ctx);
        !st) {
      return st;
    }
  }

  cpu_icache_sync();
  return kok();
}

KStatus ElfLoader::load_into(AddrSpace& as) const {
  if (!valid()) {
    return kerr(KError::Inval);
  }

  const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(image_.data());
  const Elf64_Phdr* ph = reinterpret_cast<const Elf64_Phdr*>(
      image_.data() + static_cast<size_t>(eh->e_phoff));

  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD) {
      continue;
    }
    if (auto st = map_segment(as, &ph[i]); !st) {
      return st;
    }
  }

  cpu_icache_sync();
  return kok();
}

bool ElfLoader::interp_path(char* buf, size_t buflen) const {
  if (buf == nullptr || buflen == 0 || image_.size() < sizeof(Elf64_Ehdr)) {
    return false;
  }
  const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(image_.data());
  if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0) {
    return false;
  }
  size_t ph_bytes = static_cast<size_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
  if (eh->e_phoff > image_.size() || eh->e_phoff + ph_bytes > image_.size()) {
    return false;
  }
  const Elf64_Phdr* ph = reinterpret_cast<const Elf64_Phdr*>(
      image_.data() + static_cast<size_t>(eh->e_phoff));
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_INTERP) {
      continue;
    }
    if (ph[i].p_filesz == 0 || ph[i].p_filesz > buflen ||
        ph[i].p_offset > image_.size() ||
        ph[i].p_offset + ph[i].p_filesz > image_.size()) {
      return false;
    }
    memcpy(buf, image_.data() + static_cast<size_t>(ph[i].p_offset),
           static_cast<size_t>(ph[i].p_filesz));
    buf[buflen - 1] = '\0';
    return buf[0] != '\0';
  }
  return false;
}

bool ElfLoader::phdrs(const void** phdr_out, uint16_t* phnum_out,
                      uint16_t* phentsize_out) const {
  if (phdr_out == nullptr || phnum_out == nullptr ||
      phentsize_out == nullptr || image_.size() < sizeof(Elf64_Ehdr)) {
    return false;
  }
  const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(image_.data());
  if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0) {
    return false;
  }
  size_t ph_bytes = static_cast<size_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
  if (eh->e_phoff > image_.size() || eh->e_phoff + ph_bytes > image_.size()) {
    return false;
  }
  *phdr_out = image_.data() + static_cast<size_t>(eh->e_phoff);
  *phnum_out = eh->e_phnum;
  *phentsize_out = eh->e_phentsize;
  return true;
}

ElfLoader::TlsInfo ElfLoader::tls_info() const {
  TlsInfo info{};
  if (!valid()) {
    return info;
  }
  const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(image_.data());
  const Elf64_Phdr* ph = reinterpret_cast<const Elf64_Phdr*>(
      image_.data() + static_cast<size_t>(eh->e_phoff));
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_TLS) {
      continue;
    }
    info.memsz = static_cast<size_t>(ph[i].p_memsz);
    info.filesz = static_cast<size_t>(ph[i].p_filesz);
    info.align = ph[i].p_align != 0 ? static_cast<size_t>(ph[i].p_align) : 16u;
    info.file_off = static_cast<size_t>(ph[i].p_offset);
    if (info.align < 16u) {
      info.align = 16u;
    }
    break;
  }
  return info;
}
