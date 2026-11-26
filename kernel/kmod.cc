#include "kmod.h"

#include "board.h"
#include "cpu.h"
#include "export.h"
#include "module.h"
#include "pmm.h"
#include "process.h"
#include "vfs.h"

#include <elf.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef ET_DYN
#define ET_DYN 3
#endif
#ifndef EM_AARCH64
#define EM_AARCH64 183
#endif
/* GLOB_DAT/JUMP_SLOT/RELATIVE from <elf.h>; NONE/ABS64 may be absent. */
#ifndef R_AARCH64_NONE
#define R_AARCH64_NONE 0
#endif
#ifndef R_AARCH64_ABS64
#define R_AARCH64_ABS64 257
#endif

namespace {

constexpr size_t k_name_max = 64;

struct LoadedImage {
  uint8_t* base = nullptr; /* page-aligned kernel VA */
  uint8_t* malloc_base = nullptr; /* pointer passed to free() */
  size_t size = 0;
  uintptr_t bias = 0;
  uint8_t* file_copy = nullptr; /* original bytes for dyn parsing */
  size_t file_len = 0;
  char name[k_name_max]{};
};

uintptr_t align_down(uintptr_t v, uintptr_t a) { return v & ~(a - 1u); }
uintptr_t align_up(uintptr_t v, uintptr_t a) {
  return (v + a - 1u) & ~(a - 1u);
}

bool elf_ok(std::span<const uint8_t> image) {
  if (image.size() < sizeof(Elf64_Ehdr)) {
    return false;
  }
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  if (eh->e_ident[EI_MAG0] != ELFMAG0 || eh->e_ident[EI_MAG1] != ELFMAG1 ||
      eh->e_ident[EI_MAG2] != ELFMAG2 || eh->e_ident[EI_MAG3] != ELFMAG3) {
    return false;
  }
  if (eh->e_ident[EI_CLASS] != ELFCLASS64 ||
      eh->e_ident[EI_DATA] != ELFDATA2LSB || eh->e_machine != EM_AARCH64) {
    return false;
  }
  if (eh->e_type != ET_DYN) {
    return false;
  }
  if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0) {
    return false;
  }
  size_t ph_bytes = static_cast<size_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
  if (eh->e_phoff > image.size() || eh->e_phoff + ph_bytes > image.size()) {
    return false;
  }
  return true;
}

bool load_extents(std::span<const uint8_t> image, uintptr_t* min_out,
                  uintptr_t* max_out) {
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  const auto* ph = reinterpret_cast<const Elf64_Phdr*>(image.data() + eh->e_phoff);
  bool any = false;
  uintptr_t mn = 0;
  uintptr_t mx = 0;
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD || ph[i].p_memsz == 0) {
      continue;
    }
    uintptr_t lo = static_cast<uintptr_t>(ph[i].p_vaddr);
    uintptr_t hi = lo + static_cast<uintptr_t>(ph[i].p_memsz);
    if (!any || lo < mn) {
      mn = lo;
    }
    if (!any || hi > mx) {
      mx = hi;
    }
    any = true;
  }
  if (!any) {
    return false;
  }
  *min_out = mn;
  *max_out = mx;
  return true;
}

const Elf64_Dyn* find_dynamic(std::span<const uint8_t> image) {
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  const auto* ph = reinterpret_cast<const Elf64_Phdr*>(image.data() + eh->e_phoff);
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_DYNAMIC) {
      continue;
    }
    if (ph[i].p_offset + ph[i].p_filesz > image.size()) {
      return nullptr;
    }
    return reinterpret_cast<const Elf64_Dyn*>(image.data() + ph[i].p_offset);
  }
  return nullptr;
}

Elf64_Xword dyn_val(const Elf64_Dyn* dyn, Elf64_Sxword tag) {
  for (const Elf64_Dyn* d = dyn; d->d_tag != DT_NULL; d++) {
    if (d->d_tag == tag) {
      return d->d_un.d_val;
    }
  }
  return 0;
}

bool va_to_off(std::span<const uint8_t> image, uintptr_t va, size_t* off_out) {
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  const auto* ph = reinterpret_cast<const Elf64_Phdr*>(image.data() + eh->e_phoff);
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD) {
      continue;
    }
    uintptr_t lo = static_cast<uintptr_t>(ph[i].p_vaddr);
    uintptr_t hi = lo + static_cast<uintptr_t>(ph[i].p_filesz);
    if (va >= lo && va < hi) {
      *off_out = static_cast<size_t>(ph[i].p_offset + (va - lo));
      return true;
    }
  }
  return false;
}

KResult<LoadedImage> map_et_dyn(std::span<const uint8_t> image) {
  LoadedImage out{};
  uintptr_t min_va = 0;
  uintptr_t max_va = 0;
  if (!load_extents(image, &min_va, &max_va)) {
    return kerr_t<LoadedImage>(KError::Inval);
  }
  uintptr_t span = align_up(max_va, PAGE_SIZE) - align_down(min_va, PAGE_SIZE);
  if (span == 0 || span > (4u * 1024u * 1024u)) {
    return kerr_t<LoadedImage>(KError::Inval);
  }

  /*
   * Contiguous executable VA in the kernel heap. Must be PAGE-aligned so
   * ADRP/GOT page offsets from the ET_DYN link match at runtime.
   */
  auto* raw = static_cast<uint8_t*>(malloc(span + PAGE_SIZE));
  if (raw == nullptr) {
    return kerr_t<LoadedImage>(KError::Nomem);
  }
  uintptr_t raw_addr = reinterpret_cast<uintptr_t>(raw);
  auto* base = reinterpret_cast<uint8_t*>(align_up(raw_addr, PAGE_SIZE));
  memset(base, 0, span);
  uintptr_t bias =
      reinterpret_cast<uintptr_t>(base) - align_down(min_va, PAGE_SIZE);

  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  const auto* ph =
      reinterpret_cast<const Elf64_Phdr*>(image.data() + eh->e_phoff);
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD || ph[i].p_filesz == 0) {
      continue;
    }
    uintptr_t dest = bias + static_cast<uintptr_t>(ph[i].p_vaddr);
    if (ph[i].p_offset + ph[i].p_filesz > image.size()) {
      free(raw);
      return kerr_t<LoadedImage>(KError::Inval);
    }
    memcpy(reinterpret_cast<void*>(dest), image.data() + ph[i].p_offset,
           static_cast<size_t>(ph[i].p_filesz));
  }

  auto* copy = new (std::nothrow) uint8_t[image.size()];
  if (copy == nullptr) {
    free(raw);
    return kerr_t<LoadedImage>(KError::Nomem);
  }
  memcpy(copy, image.data(), image.size());

  out.base = base;
  out.malloc_base = raw;
  out.size = span;
  out.bias = bias;
  out.file_copy = copy;
  out.file_len = image.size();
  return out;
}

uintptr_t resolve_sym(const char* name, LoadedImage* img,
                      const Elf64_Sym* local_syms, size_t nsyms,
                      const char* strtab) {
  if (name == nullptr) {
    return 0;
  }
  /* Prefer defined local symbols. */
  if (local_syms != nullptr && strtab != nullptr) {
    for (size_t i = 0; i < nsyms; i++) {
      if (local_syms[i].st_shndx == SHN_UNDEF) {
        continue;
      }
      if (strcmp(strtab + local_syms[i].st_name, name) == 0) {
        return img->bias + static_cast<uintptr_t>(local_syms[i].st_value);
      }
    }
  }
  void* k = kernel_export_lookup(name);
  return reinterpret_cast<uintptr_t>(k);
}

KStatus relocate(LoadedImage* img) {
  std::span<const uint8_t> image{img->file_copy, img->file_len};
  const Elf64_Dyn* dyn = find_dynamic(image);
  if (dyn == nullptr) {
    return kok(); /* no relocs */
  }
  Elf64_Xword symtab_va = dyn_val(dyn, DT_SYMTAB);
  Elf64_Xword strtab_va = dyn_val(dyn, DT_STRTAB);
  Elf64_Xword syment = dyn_val(dyn, DT_SYMENT);
  if (syment == 0) {
    syment = sizeof(Elf64_Sym);
  }
  size_t sym_off = 0;
  size_t str_off = 0;
  const Elf64_Sym* syms = nullptr;
  const char* strtab = nullptr;
  size_t nsyms = 0;
  if (symtab_va != 0 && strtab_va != 0 &&
      va_to_off(image, static_cast<uintptr_t>(symtab_va), &sym_off) &&
      va_to_off(image, static_cast<uintptr_t>(strtab_va), &str_off)) {
    syms = reinterpret_cast<const Elf64_Sym*>(image.data() + sym_off);
    strtab = reinterpret_cast<const char*>(image.data() + str_off);
    if (strtab_va > symtab_va) {
      nsyms = static_cast<size_t>(strtab_va - symtab_va) /
              static_cast<size_t>(syment);
    }
  }

  Elf64_Xword rela_ent = dyn_val(dyn, DT_RELAENT);
  if (rela_ent == 0) {
    rela_ent = sizeof(Elf64_Rela);
  }

  auto apply_rela_table = [&](Elf64_Xword rela_va,
                              Elf64_Xword rela_sz) -> KStatus {
    if (rela_va == 0 || rela_sz == 0) {
      return kok();
    }
    size_t rela_off = 0;
    if (!va_to_off(image, static_cast<uintptr_t>(rela_va), &rela_off)) {
      return kerr(KError::Inval);
    }
    size_t nrela = static_cast<size_t>(rela_sz / rela_ent);
    const auto* rela =
        reinterpret_cast<const Elf64_Rela*>(image.data() + rela_off);
    for (size_t i = 0; i < nrela; i++) {
      uint32_t type = ELF64_R_TYPE(rela[i].r_info);
      uint32_t symi = ELF64_R_SYM(rela[i].r_info);
      uintptr_t where = img->bias + static_cast<uintptr_t>(rela[i].r_offset);
      if (type == R_AARCH64_NONE) {
        continue;
      }
      if (type == R_AARCH64_RELATIVE) {
        uint64_t val = img->bias + static_cast<uint64_t>(rela[i].r_addend);
        memcpy(reinterpret_cast<void*>(where), &val, sizeof(val));
        continue;
      }
      if (type == R_AARCH64_GLOB_DAT || type == R_AARCH64_ABS64 ||
          type == R_AARCH64_JUMP_SLOT) {
        const char* sname = "";
        if (syms != nullptr && strtab != nullptr && symi < nsyms) {
          sname = strtab + syms[symi].st_name;
        }
        uintptr_t addr = resolve_sym(sname, img, syms, nsyms, strtab);
        if (addr == 0) {
          printf("kmod: unresolved '%s' (type %u)\n", sname, (unsigned)type);
          return kerr(KError::Inval);
        }
        uint64_t val = static_cast<uint64_t>(addr) +
                       static_cast<uint64_t>(rela[i].r_addend);
        memcpy(reinterpret_cast<void*>(where), &val, sizeof(val));
        continue;
      }
      printf("kmod: unsupported reloc %u sym=%u\n", (unsigned)type,
             (unsigned)symi);
      return kerr(KError::Inval);
    }
    return kok();
  };

  if (auto st = apply_rela_table(dyn_val(dyn, DT_RELA), dyn_val(dyn, DT_RELASZ));
      !st) {
    return st;
  }
  /* DaveCC puts PLT JUMP_SLOT relocs in DT_JMPREL (RELASZ may be 0). */
  if (auto st =
          apply_rela_table(dyn_val(dyn, DT_JMPREL), dyn_val(dyn, DT_PLTRELSZ));
      !st) {
    return st;
  }
  cpu_icache_sync();
  return kok();
}

uintptr_t find_mod_sym(LoadedImage* img, const char* name) {
  std::span<const uint8_t> image{img->file_copy, img->file_len};
  const Elf64_Dyn* dyn = find_dynamic(image);
  if (dyn == nullptr) {
    return 0;
  }
  Elf64_Xword symtab_va = dyn_val(dyn, DT_SYMTAB);
  Elf64_Xword strtab_va = dyn_val(dyn, DT_STRTAB);
  Elf64_Xword syment = dyn_val(dyn, DT_SYMENT);
  if (syment == 0) {
    syment = sizeof(Elf64_Sym);
  }
  size_t sym_off = 0;
  size_t str_off = 0;
  if (!va_to_off(image, static_cast<uintptr_t>(symtab_va), &sym_off) ||
      !va_to_off(image, static_cast<uintptr_t>(strtab_va), &str_off)) {
    return 0;
  }
  const auto* syms = reinterpret_cast<const Elf64_Sym*>(image.data() + sym_off);
  const char* strtab = reinterpret_cast<const char*>(image.data() + str_off);
  size_t nsyms = 0;
  if (strtab_va > symtab_va) {
    nsyms = static_cast<size_t>(strtab_va - symtab_va) /
            static_cast<size_t>(syment);
  }
  return resolve_sym(name, img, syms, nsyms, strtab);
}

void release_image(LoadedImage* img) {
  if (img == nullptr) {
    return;
  }
  free(img->malloc_base != nullptr ? img->malloc_base : img->base);
  delete[] img->file_copy;
  img->base = nullptr;
  img->malloc_base = nullptr;
  img->file_copy = nullptr;
}

}  // namespace

namespace Kmod {

KResult<Module*> load_image(std::span<const uint8_t> image) {
  if (!elf_ok(image)) {
    return kerr_t<Module*>(KError::Inval);
  }
  auto mapped = map_et_dyn(image);
  if (!mapped) {
    return kerr_t<Module*>(mapped.error());
  }
  LoadedImage img = *mapped;
  if (auto st = relocate(&img); !st) {
    release_image(&img);
    return kerr_t<Module*>(st.error());
  }

  auto* init = reinterpret_cast<ModuleInitFn>(find_mod_sym(&img, "daveos_mod_init"));
  auto* exit = reinterpret_cast<ModuleExitFn>(find_mod_sym(&img, "daveos_mod_exit"));
  uintptr_t name_addr = find_mod_sym(&img, "daveos_mod_name");
  if (init == nullptr || name_addr == 0) {
    printf("kmod: missing daveos_mod_init/name\n");
    release_image(&img);
    return kerr_t<Module*>(KError::Inval);
  }
  const char* modname = reinterpret_cast<const char*>(name_addr);
  size_t nlen = strnlen(modname, k_name_max - 1);
  memcpy(img.name, modname, nlen);
  img.name[nlen] = '\0';

  if (ModuleTable::find(img.name) != nullptr) {
    release_image(&img);
    return kerr_t<Module*>(KError::Exist);
  }

  int rc = init();
  if (rc != 0) {
    printf("kmod: %s init returned %d\n", img.name, rc);
    release_image(&img);
    return kerr_t<Module*>(KError::Inval);
  }

  /* Persist name in a heap string owned via Module::name pointing into image. */
  const char* live_name = reinterpret_cast<const char*>(name_addr);
  /* Module::base must be the malloc pointer for free() on unload. */
  auto reg = ModuleTable::register_loaded(live_name, init, exit, img.malloc_base,
                                          img.size);
  if (!reg) {
    if (exit != nullptr) {
      exit();
    }
    release_image(&img);
    return kerr_t<Module*>(reg.error());
  }
  delete[] img.file_copy;
  img.file_copy = nullptr;
  printf("kmod: loaded %s at %p\n", live_name, img.base);
  return *reg;
}

KResult<Module*> load_path(const char* path) {
  if (path == nullptr || path[0] == '\0') {
    return kerr_t<Module*>(KError::Inval);
  }
  Process* p = Process::current;
  Vnode* cwd = p != nullptr ? p->fds.cwd() : vfs.root().get();
  auto vn = vfs.lookup(path, cwd, true);
  if (!vn) {
    return kerr_t<Module*>(KError::NotFound);
  }
  if (vn->kind() != VnodeKind::Reg || vn->fs() == nullptr || vn->fs_id() == 0) {
    return kerr_t<Module*>(KError::Inval);
  }
  DaveWireStatus st{};
  if (auto s = vn->fs()->inode_status(vn->fs_id(), &st); !s) {
    return kerr_t<Module*>(s.error());
  }
  size_t sz = static_cast<size_t>(st.size);
  if (sz == 0 || sz > VFS_DISK_FILE_MAX) {
    return kerr_t<Module*>(KError::Inval);
  }
  auto* buf = new (std::nothrow) uint8_t[sz];
  if (buf == nullptr) {
    return kerr_t<Module*>(KError::Nomem);
  }
  auto n = vn->fs()->read_kernel(vn->fs_id(), 0, buf, sz);
  if (!n || *n != sz) {
    delete[] buf;
    return kerr_t<Module*>(KError::Inval);
  }
  auto mod = load_image({buf, sz});
  delete[] buf;
  return mod;
}

KStatus unload(const char* name) {
  Module* m = ModuleTable::find(name);
  if (m == nullptr) {
    return kerr(KError::NotFound);
  }
  if (m->builtin) {
    return kerr(KError::Inval);
  }
  if (m->refs > 1) {
    return kerr(KError::Again);
  }
  if (m->exit != nullptr) {
    m->exit();
  }
  void* base = m->base;
  if (auto st = ModuleTable::unregister(name); !st) {
    return st;
  }
  free(base);
  printf("kmod: unloaded %s\n", name);
  return kok();
}

}  // namespace Kmod
