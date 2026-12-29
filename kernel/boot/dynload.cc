#include "dynload.h"

#include "abi.h"
#include "board.h"
#include "cpu.h"
#include "elf_abi.h"
#include "elf_load.h"
#include "landlock.h"
#include "pmm.h"
#include "safety.h"
#include "process.h"
#include "uaccess.h"
#include "vfs.h"

#include <elf.h>
#include <memory>
#include <new>
#include <stdio.h>
#include <string.h>

using ElfAbi::kEtDyn;
using ElfAbi::kEtExec;
using ElfAbi::kDtFini;
using ElfAbi::kDtFiniArray;
using ElfAbi::kDtFiniArraysz;
using ElfAbi::kDtStrsz;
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
#ifndef DT_STRSZ
#define DT_STRSZ kDtStrsz
#endif
#ifndef DT_FINI
#define DT_FINI kDtFini
#endif
#ifndef DT_FINI_ARRAY
#define DT_FINI_ARRAY kDtFiniArray
#endif
#ifndef DT_FINI_ARRAYSZ
#define DT_FINI_ARRAYSZ kDtFiniArraysz
#endif

namespace {

constexpr unsigned k_pf_x = kPfX;
constexpr unsigned k_pf_w = kPfW;
constexpr unsigned k_pf_r = kPfR;

uintptr_t align_down(uintptr_t v, uintptr_t a) { return v & ~(a - 1u); }
uintptr_t align_up(uintptr_t v, uintptr_t a) {
  return (v + a - 1u) & ~(a - 1u);
}

[[nodiscard]] KRefPtr<DynImageBytes> make_image_bytes() {
  auto* hold = new (std::nothrow) DynImageBytes{};
  if (hold == nullptr) {
    return {};
  }
  return KRefPtr<DynImageBytes>::adopt(hold);
}

void sync_image_views(DynObject* obj) {
  if (obj == nullptr) {
    return;
  }
  if (obj->bytes) {
    obj->image = obj->bytes->image.get();
    obj->image_len = obj->bytes->image_len;
    obj->sym_blob = obj->bytes->sym_blob.get();
  } else {
    obj->image = nullptr;
    obj->image_len = 0;
    obj->sym_blob = nullptr;
  }
}

unsigned flags_for_phdr(uint32_t p_flags) {
  if ((p_flags & k_pf_w) != 0 && (p_flags & k_pf_x) != 0) {
    if (kSafetyBuild) {
      return VMM_PAGE_RW_EL0;
    }
    return VMM_PAGE_RWX_EL0;
  }
  if ((p_flags & k_pf_w) != 0) {
    return VMM_PAGE_RW_EL0;
  }
  if ((p_flags & k_pf_x) != 0) {
    return VMM_PAGE_RX_EL0;
  }
  return VMM_PAGE_R_EL0;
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
      eh->e_ident[EI_DATA] != ELFDATA2LSB ||
      eh->e_machine != ELF_MACHINE_NATIVE) {
    return false;
  }
  if (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) {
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

const Elf64_Phdr* phdrs(std::span<const uint8_t> image) {
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  return reinterpret_cast<const Elf64_Phdr*>(image.data() + eh->e_phoff);
}

bool load_extents(std::span<const uint8_t> image, uintptr_t* min_out,
                  uintptr_t* max_out) {
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  const Elf64_Phdr* ph = phdrs(image);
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

/* Translate a link-time VA into an offset within the ELF file image. */
bool va_to_off(std::span<const uint8_t> image, uintptr_t va, size_t* off_out) {
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  const Elf64_Phdr* ph = phdrs(image);
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD) {
      continue;
    }
    uintptr_t lo = static_cast<uintptr_t>(ph[i].p_vaddr);
    uintptr_t hi = lo + static_cast<uintptr_t>(ph[i].p_filesz);
    if (va >= lo && va < hi) {
      *off_out = static_cast<size_t>(ph[i].p_offset + (va - lo));
      return *off_out < image.size();
    }
  }
  return false;
}

const Elf64_Phdr* find_dynamic_phdr(std::span<const uint8_t> image) {
  if (image.size() < sizeof(Elf64_Ehdr)) {
    return nullptr;
  }
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  const Elf64_Phdr* ph = phdrs(image);
  if (ph == nullptr) {
    return nullptr;
  }
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type == PT_DYNAMIC && ph[i].p_filesz >= sizeof(Elf64_Dyn)) {
      return &ph[i];
    }
  }
  return nullptr;
}

const Elf64_Dyn* find_dynamic(std::span<const uint8_t> image) {
  const Elf64_Phdr* dyn_ph = find_dynamic_phdr(image);
  if (dyn_ph == nullptr) {
    return nullptr;
  }
  if (dyn_ph->p_offset + dyn_ph->p_filesz > image.size()) {
    return nullptr;
  }
  return reinterpret_cast<const Elf64_Dyn*>(image.data() + dyn_ph->p_offset);
}

Elf64_Xword dyn_val(const Elf64_Dyn* dyn, int64_t tag) {
  for (size_t i = 0; dyn[i].d_tag != DT_NULL; i++) {
    if (dyn[i].d_tag == tag) {
      return dyn[i].d_un.d_val;
    }
  }
  return 0;
}

uint32_t gnu_hash(const char* name) {
  uint32_t h = 5381;
  while (*name != '\0') {
    h = (h << 5) + h + static_cast<uint8_t>(*name++);
  }
  return h;
}

struct GnuHashHdr {
  uint32_t nbuckets;
  uint32_t symoffset;
  uint32_t bloom_size;
  uint32_t bloom_shift;
};

/* Read one GNU hash chain, not the entire main's dynsym/dynstr. Keep only
 * addresses in the link map: copyin faults pages in for the calling process
 * and reads through its page tables, including after fork. */
uintptr_t find_mapped_symbol(Process* p, const DynObject* obj, const char* name) {
  const auto table = obj->mapped;
  const size_t nsyms = obj->cached_nsyms;
  const uintptr_t end = obj->map_end;
  auto read = [&](uintptr_t addr, void* dst, size_t bytes) {
    return addr < end && bytes <= end - addr &&
           UAccess::copyin_process(p, dst, addr, bytes).has_value();
  };
  GnuHashHdr hdr{};
  if (!read(table.hash, &hdr, sizeof(hdr)) || hdr.nbuckets == 0 ||
      hdr.bloom_size == 0 || hdr.bloom_shift >= 32 || hdr.symoffset >= nsyms) {
    return 0;
  }
  const uint32_t h = gnu_hash(name);
  const uintptr_t bloom = table.hash + sizeof(hdr);
  const uintptr_t buckets = bloom + sizeof(uint64_t) * hdr.bloom_size;
  const uintptr_t chains = buckets + sizeof(uint32_t) * hdr.nbuckets;
  const uint64_t bits = (uint64_t{1} << (h % 64)) |
                        (uint64_t{1} << ((h >> hdr.bloom_shift) % 64));
  uint64_t word;
  uint32_t idx;
  if (!read(bloom + sizeof(word) * ((h / 64) % hdr.bloom_size), &word,
            sizeof(word)) ||
      (word & bits) != bits ||
      !read(buckets + sizeof(idx) * (h % hdr.nbuckets), &idx, sizeof(idx)) ||
      idx == 0 || idx < hdr.symoffset) {
    return 0;
  }
  const size_t len = strlen(name) + 1;
  for (size_t i = idx; i < nsyms; ++i) {
    uint32_t chain;
    if (!read(chains + sizeof(chain) * (i - hdr.symoffset), &chain,
              sizeof(chain))) {
      return 0;
    }
    if ((chain | 1u) == (h | 1u)) {
      Elf64_Sym sym{};
      if (!read(table.syms + i * sizeof(sym), &sym, sizeof(sym))) {
        return 0;
      }
      if (sym.st_shndx != SHN_UNDEF && sym.st_name < table.strsz &&
          len <= table.strsz - sym.st_name) {
        char buf[64];
        size_t pos = 0;
        while (pos < len) {
          size_t n = len - pos < sizeof(buf) ? len - pos : sizeof(buf);
          if (!read(table.strings + sym.st_name + pos, buf, n) ||
              memcmp(buf, name + pos, n) != 0) {
            break;
          }
          pos += n;
        }
        if (pos == len) {
          return sym.st_value;  /* Fixed-address ET_EXEC. */
        }
      }
    }
    if (chain & 1u) {
      break;
    }
  }
  return 0;
}

const Elf64_Sym* find_sym_slow(const Elf64_Sym* syms, size_t nsyms,
                               const char* strtab, const char* name) {
  for (size_t i = 0; i < nsyms; i++) {
    if (syms[i].st_shndx == SHN_UNDEF) {
      continue;
    }
    if (strcmp(strtab + syms[i].st_name, name) == 0) {
      return &syms[i];
    }
  }
  return nullptr;
}

const Elf64_Sym* find_sym_gnu(const uint8_t* hash_base, const Elf64_Sym* syms,
                              const char* strtab, const char* name) {
  const auto* hdr = reinterpret_cast<const GnuHashHdr*>(hash_base);
  uint32_t h = gnu_hash(name);
  const uint64_t* bloom =
      reinterpret_cast<const uint64_t*>(hash_base + sizeof(GnuHashHdr));
  uint64_t bits = (uint64_t{1} << (h % 64)) |
                  (uint64_t{1} << ((h >> hdr->bloom_shift) % 64));
  size_t bloom_idx = (h / 64) % hdr->bloom_size;
  if ((bloom[bloom_idx] & bits) != bits) {
    return nullptr;
  }
  const uint32_t* buckets =
      reinterpret_cast<const uint32_t*>(bloom + hdr->bloom_size);
  uint32_t idx = buckets[h % hdr->nbuckets];
  if (idx < hdr->symoffset) {
    return nullptr;
  }
  const uint32_t* chains = buckets + hdr->nbuckets;
  for (;;) {
    const Elf64_Sym* sym = &syms[idx];
    uint32_t chain = chains[idx - hdr->symoffset];
    if ((chain | 1u) == (h | 1u) &&
        strcmp(name, strtab + sym->st_name) == 0) {
      return sym->st_shndx == SHN_UNDEF ? nullptr : sym;
    }
    if ((chain & 1u) != 0) {
      break;
    }
    idx++;
  }
  return nullptr;
}

KStatus map_segments(AddrSpace& as, std::span<const uint8_t> image,
                     uintptr_t bias) {
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  const Elf64_Phdr* ph = phdrs(image);
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD || ph[i].p_memsz == 0) {
      continue;
    }
    uintptr_t seg_start = bias + static_cast<uintptr_t>(ph[i].p_vaddr);
    uintptr_t seg_end = seg_start + static_cast<uintptr_t>(ph[i].p_memsz);
    uintptr_t page_start = align_down(seg_start, PAGE_SIZE);
    uintptr_t page_end = align_up(seg_end, PAGE_SIZE);
    unsigned flags = flags_for_phdr(ph[i].p_flags);
    /* Relocs need to write GOT; map W segments RW (already). Text stays RX. */
    for (uintptr_t va = page_start; va < page_end; va += PAGE_SIZE) {
      auto page = pmm.alloc(PageUse::User);
      if (!page) {
        return kerr(KError::Nomem);
      }
      uintptr_t copy_lo = va < seg_start ? seg_start : va;
      uintptr_t file_hi =
          bias + static_cast<uintptr_t>(ph[i].p_vaddr) +
          static_cast<uintptr_t>(ph[i].p_filesz);
      uintptr_t copy_hi = va + PAGE_SIZE;
      if (copy_hi > file_hi) {
        copy_hi = file_hi;
      }
      if (copy_hi > copy_lo) {
        size_t page_off = static_cast<size_t>(copy_lo - va);
        size_t file_off = static_cast<size_t>(
            ph[i].p_offset + (copy_lo - (bias + ph[i].p_vaddr)));
        size_t n = static_cast<size_t>(copy_hi - copy_lo);
        if (file_off + n <= image.size()) {
          FramePin pin(*page);
          if (pin.get() == nullptr) {
            pmm.free(*page);
            return kerr(KError::Fault);
          }
          memcpy(static_cast<uint8_t*>(pin.get()) + page_off,
                 image.data() + file_off, n);
        }
      }
      if (auto st = as.map_page(
              va, virt_to_phys(reinterpret_cast<uintptr_t>(*page)), flags);
          !st) {
        pmm.free(*page);
        return st;
      }
    }
    if (auto st = as.note_vma(page_start, page_end, flags, false); !st) {
      return st;
    }
  }
  cpu_icache_sync();
  return kok();
}

KStatus write_u64(Process* p, uintptr_t uaddr, uint64_t val) {
  /* PA→KVA copyout; no Process::current / TTBR0 switch (preempt-safe). */
  return UAccess::copyout_process(p, uaddr, &val, sizeof(val));
}

uintptr_t sym_runtime(DynObject* obj, const Elf64_Sym* sym) {
  return obj->load_bias + static_cast<uintptr_t>(sym->st_value);
}

}  // namespace

namespace DynLoad {

bool image_has_dynamic(std::span<const uint8_t> image) {
  return elf_ok(image) && find_dynamic(image) != nullptr;
}

bool image_lists_dynamic(std::span<const uint8_t> image) {
  return elf_ok(image) && find_dynamic_phdr(image) != nullptr;
}

uintptr_t entry(const DynObject* obj) {
  if (obj == nullptr || obj->image == nullptr ||
      obj->image_len < sizeof(Elf64_Ehdr)) {
    return 0;
  }
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(obj->image);
  return obj->load_bias + static_cast<uintptr_t>(eh->e_entry);
}

void destroy(DynObject* obj) {
  delete obj; /* ~DynObject drops bytes via KRefPtr */
}

uintptr_t object_cookie(const DynObject* obj) {
  if (obj == nullptr) {
    return 0;
  }
  return obj->load_bias != 0 ? obj->load_bias : obj->map_start;
}

namespace {

void index_insert(Process* p, DynObject* obj) {
  p->dyn_by_cookie[object_cookie(obj)] = obj;
  p->dyn_by_name[obj->name] = obj;
}

void index_remove(Process* p, DynObject* obj) {
  auto cit = p->dyn_by_cookie.find(object_cookie(obj));
  if (cit != p->dyn_by_cookie.end() && cit->second == obj) {
    p->dyn_by_cookie.erase(cit);
  }
  auto nit = p->dyn_by_name.find(obj->name);
  if (nit != p->dyn_by_name.end() && nit->second == obj) {
    p->dyn_by_name.erase(nit);
  }
}

void cache_dyn_info(DynObject* obj) {
  if (obj == nullptr || obj->dyn_cached || obj->image == nullptr) {
    return;
  }
  obj->dyn_cached = true;
  std::span<const uint8_t> image{obj->image, obj->image_len};
  const Elf64_Dyn* dyn = find_dynamic(image);
  if (dyn == nullptr) {
    return;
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
    return;
  }
  obj->cached_syms = image.data() + sym_off;
  obj->cached_strtab =
      reinterpret_cast<const char*>(image.data() + str_off);
  if (strtab_va > symtab_va) {
    obj->cached_nsyms = static_cast<size_t>(strtab_va - symtab_va) /
                        static_cast<size_t>(syment);
  }
  Elf64_Xword gnu_va = dyn_val(dyn, DT_GNU_HASH);
  if (gnu_va != 0) {
    size_t hash_off = 0;
    if (va_to_off(image, static_cast<uintptr_t>(gnu_va), &hash_off)) {
      obj->cached_gnu_hash = image.data() + hash_off;
    }
  }
}

/* Retain only .dynsym + .dynstr (+ optional .gnu.hash) for large PT_INTERP
 * mains so dlsym(RTLD_DEFAULT, ...) can resolve symbols exported by the main
 * executable without pinning tens of MiB of code/debug bytes in kernel heap. */
void retain_dynsym_only(DynObject* obj, std::span<const uint8_t> image) {
  const Elf64_Dyn* dyn = find_dynamic(image);
  if (dyn == nullptr) {
    return;
  }
  Elf64_Xword symtab_va = dyn_val(dyn, DT_SYMTAB);
  Elf64_Xword strtab_va = dyn_val(dyn, DT_STRTAB);
  Elf64_Xword strsz = dyn_val(dyn, DT_STRSZ);
  Elf64_Xword syment = dyn_val(dyn, DT_SYMENT);
  if (syment == 0) {
    syment = sizeof(Elf64_Sym);
  }
  if (symtab_va == 0 || strtab_va <= symtab_va || strsz == 0 ||
      syment != sizeof(Elf64_Sym)) {
    return;
  }
  size_t sym_off = 0;
  size_t str_off = 0;
  if (!va_to_off(image, static_cast<uintptr_t>(symtab_va), &sym_off) ||
      !va_to_off(image, static_cast<uintptr_t>(strtab_va), &str_off)) {
    return;
  }
  size_t nsyms = static_cast<size_t>(strtab_va - symtab_va) /
                 static_cast<size_t>(syment);
  size_t sym_bytes = nsyms * sizeof(Elf64_Sym);
  size_t str_bytes = static_cast<size_t>(strsz);
  if (nsyms == 0 || sym_off + sym_bytes > image.size() ||
      str_off + str_bytes > image.size()) {
    return;
  }

  size_t hash_off = 0;
  size_t hash_bytes = 0;
  Elf64_Xword gnu_va = dyn_val(dyn, DT_GNU_HASH);
  if (gnu_va != 0 &&
      va_to_off(image, static_cast<uintptr_t>(gnu_va), &hash_off) &&
      hash_off + sizeof(GnuHashHdr) <= image.size()) {
    const auto* hdr =
        reinterpret_cast<const GnuHashHdr*>(image.data() + hash_off);
    if (hdr->symoffset <= nsyms) {
      size_t chains = nsyms - hdr->symoffset;
      size_t need = sizeof(GnuHashHdr) +
                    static_cast<size_t>(hdr->bloom_size) * sizeof(uint64_t) +
                    static_cast<size_t>(hdr->nbuckets) * sizeof(uint32_t) +
                    chains * sizeof(uint32_t);
      if (hash_off + need <= image.size()) {
        hash_bytes = need;
      }
    }
  }

  size_t sym_aligned = align_up(sym_bytes, 8);
  size_t hash_aligned = align_up(hash_bytes, 8);
  size_t total = sym_aligned + hash_aligned + str_bytes;
  /* No fixed MiB ceiling: real programs (AdAstra ~8 MiB dynsym) must fit.
   * Allocation failure is the only size limit (kernel heap). */
  if (total == 0) {
    return;
  }
  auto* blob = new (std::nothrow) uint8_t[total];
  if (blob == nullptr) {
    return;
  }
  memcpy(blob, image.data() + sym_off, sym_bytes);
  if (hash_bytes > 0) {
    memcpy(blob + sym_aligned, image.data() + hash_off, hash_bytes);
  }
  memcpy(blob + sym_aligned + hash_aligned, image.data() + str_off, str_bytes);

  if (!obj->bytes) {
    obj->bytes = make_image_bytes();
    if (!obj->bytes) {
      delete[] blob;
      return;
    }
  }
  obj->bytes->sym_blob.reset(blob);
  obj->sym_blob = obj->bytes->sym_blob.get();
  obj->cached_syms = obj->sym_blob;
  obj->cached_gnu_hash =
      hash_bytes > 0 ? (obj->sym_blob + sym_aligned) : nullptr;
  obj->cached_strtab = reinterpret_cast<const char*>(obj->sym_blob +
                                                     sym_aligned + hash_aligned);
  obj->cached_nsyms = nsyms;
  obj->dyn_cached = true;
}

void install_sym_blob(DynObject* obj, uint8_t* blob, size_t sym_aligned,
                      size_t hash_aligned, size_t hash_bytes, size_t nsyms) {
  if (!obj->bytes) {
    obj->bytes = make_image_bytes();
    if (!obj->bytes) {
      delete[] blob;
      return;
    }
  }
  obj->bytes->sym_blob.reset(blob);
  obj->sym_blob = obj->bytes->sym_blob.get();
  obj->cached_syms = obj->sym_blob;
  obj->cached_gnu_hash =
      hash_bytes > 0 ? (obj->sym_blob + sym_aligned) : nullptr;
  obj->cached_strtab = reinterpret_cast<const char*>(obj->sym_blob +
                                                     sym_aligned + hash_aligned);
  obj->cached_nsyms = nsyms;
  obj->dyn_cached = true;
}

/*
 * Mapped image (compact streamed ET_EXEC or userland-loaded ET_DYN):
 * |image| is ehdr+phdrs (or a full file). PT_LOAD already sits at
 * load_bias + link VA in |p|->as. For a GNU-hashed ET_EXEC, just retain
 * the addresses. DSOs and legacy mains still use a copied symbol blob.
 */
void retain_dynsym_from_as(Process* p, DynObject* obj,
                           std::span<const uint8_t> image,
                           uintptr_t load_bias) {
  if (p == nullptr || obj == nullptr) {
    return;
  }
  const Elf64_Phdr* dyn_ph = find_dynamic_phdr(image);
  if (dyn_ph == nullptr) {
    return;
  }
  size_t dyn_bytes = static_cast<size_t>(dyn_ph->p_filesz);
  constexpr size_t k_dyn_max = 64u << 10;
  if (dyn_bytes < sizeof(Elf64_Dyn) || dyn_bytes > k_dyn_max) {
    return;
  }
  std::unique_ptr<uint8_t[]> dyn_buf(new (std::nothrow) uint8_t[dyn_bytes]);
  if (!dyn_buf) {
    return;
  }
  uintptr_t dyn_va = load_bias + static_cast<uintptr_t>(dyn_ph->p_vaddr);
  if (auto st = UAccess::copyin_process(p, dyn_buf.get(), dyn_va, dyn_bytes);
      !st) {
    return;
  }
  const auto* dyn = reinterpret_cast<const Elf64_Dyn*>(dyn_buf.get());
  size_t ntags = dyn_bytes / sizeof(Elf64_Dyn);
  bool terminated = false;
  for (size_t i = 0; i < ntags; i++) {
    if (dyn[i].d_tag == DT_NULL) {
      terminated = true;
      break;
    }
  }
  if (!terminated) {
    return;
  }

  Elf64_Xword symtab_va = dyn_val(dyn, DT_SYMTAB);
  Elf64_Xword strtab_va = dyn_val(dyn, DT_STRTAB);
  Elf64_Xword strsz = dyn_val(dyn, DT_STRSZ);
  Elf64_Xword syment = dyn_val(dyn, DT_SYMENT);
  if (syment == 0) {
    syment = sizeof(Elf64_Sym);
  }
  if (symtab_va == 0 || strtab_va <= symtab_va || strsz == 0 ||
      syment != sizeof(Elf64_Sym)) {
    return;
  }
  size_t nsyms = static_cast<size_t>(strtab_va - symtab_va) /
                 static_cast<size_t>(syment);
  size_t sym_bytes = nsyms * sizeof(Elf64_Sym);
  size_t str_bytes = static_cast<size_t>(strsz);
  if (nsyms == 0) {
    return;
  }

  size_t hash_bytes = 0;
  Elf64_Xword gnu_va = dyn_val(dyn, DT_GNU_HASH);
  if (gnu_va != 0 && load_bias == 0 &&
      reinterpret_cast<const Elf64_Ehdr*>(image.data())->e_type == ET_EXEC) {
    if (symtab_va < obj->map_start || strtab_va >= obj->map_end ||
        str_bytes > obj->map_end - strtab_va ||
        gnu_va < obj->map_start || gnu_va >= obj->map_end) {
      return;
    }
    obj->mapped = {symtab_va, strtab_va, str_bytes, gnu_va};
    obj->cached_nsyms = nsyms;
    obj->dyn_cached = true;
    return;
  }
  GnuHashHdr hdr{};
  if (gnu_va != 0) {
    if (auto st = UAccess::copyin_process(
            p, &hdr, load_bias + static_cast<uintptr_t>(gnu_va), sizeof(hdr));
        !st) {
      return;
    }
    if (hdr.symoffset <= nsyms) {
      size_t chains = nsyms - hdr.symoffset;
      hash_bytes = sizeof(GnuHashHdr) +
                   static_cast<size_t>(hdr.bloom_size) * sizeof(uint64_t) +
                   static_cast<size_t>(hdr.nbuckets) * sizeof(uint32_t) +
                   chains * sizeof(uint32_t);
    }
  }

  size_t sym_aligned = align_up(sym_bytes, 8);
  size_t hash_aligned = align_up(hash_bytes, 8);
  size_t total = sym_aligned + hash_aligned + str_bytes;
  if (total == 0) {
    return;
  }
  auto* blob = new (std::nothrow) uint8_t[total];
  if (blob == nullptr) {
    return;
  }
  if (auto st = UAccess::copyin_process(
          p, blob, load_bias + static_cast<uintptr_t>(symtab_va), sym_bytes);
      !st) {
    delete[] blob;
    return;
  }
  if (hash_bytes > 0) {
    if (auto st = UAccess::copyin_process(
            p, blob + sym_aligned, load_bias + static_cast<uintptr_t>(gnu_va),
            hash_bytes);
        !st) {
      delete[] blob;
      return;
    }
  }
  if (auto st = UAccess::copyin_process(
          p, blob + sym_aligned + hash_aligned,
          load_bias + static_cast<uintptr_t>(strtab_va), str_bytes);
      !st) {
    delete[] blob;
    return;
  }
  install_sym_blob(obj, blob, sym_aligned, hash_aligned, hash_bytes, nsyms);
}

}  // namespace

DynObject* find_by_cookie(Process* p, uintptr_t cookie) {
  if (p == nullptr || cookie == 0) {
    return nullptr;
  }
  auto it = p->dyn_by_cookie.find(cookie);
  return it != p->dyn_by_cookie.end() ? it->second : nullptr;
}

DynObject* find_by_name(Process* p, const char* name) {
  if (p == nullptr || name == nullptr || name[0] == '\0') {
    return nullptr;
  }
  const char* base = name;
  for (const char* s = name; *s != '\0'; s++) {
    if (*s == '/') {
      base = s + 1;
    }
  }
  auto it = p->dyn_by_name.find(base);
  if (it != p->dyn_by_name.end()) {
    return it->second;
  }
  if (base != name) {
    it = p->dyn_by_name.find(name);
    if (it != p->dyn_by_name.end()) {
      return it->second;
    }
  }
  return nullptr;
}

void forget_name(Process* p, DynObject* obj) {
  if (p == nullptr || obj == nullptr || obj->name[0] == '\0') {
    return;
  }
  auto it = p->dyn_by_name.find(obj->name);
  if (it != p->dyn_by_name.end() && it->second == obj) {
    p->dyn_by_name.erase(it);
  }
}

void remember_name(Process* p, DynObject* obj) {
  if (p == nullptr || obj == nullptr || obj->name[0] == '\0') {
    return;
  }
  if (p->dyn_by_name.find(obj->name) == p->dyn_by_name.end()) {
    p->dyn_by_name[obj->name] = obj;
  }
}

void object_fini(const DynObject* obj, DynFini* out) {
  if (out == nullptr) {
    return;
  }
  out->fini = 0;
  out->array = 0;
  out->count = 0;
  if (obj == nullptr || obj->image == nullptr || obj->image_len == 0) {
    return;
  }
  std::span<const uint8_t> image{obj->image, obj->image_len};
  const Elf64_Dyn* dyn = find_dynamic(image);
  if (dyn == nullptr) {
    return;
  }
  Elf64_Xword fini = dyn_val(dyn, DT_FINI);
  Elf64_Xword arr = dyn_val(dyn, DT_FINI_ARRAY);
  Elf64_Xword sz = dyn_val(dyn, DT_FINI_ARRAYSZ);
  if (fini != 0) {
    out->fini = obj->load_bias + static_cast<uintptr_t>(fini);
  }
  if (arr != 0 && sz >= sizeof(uintptr_t)) {
    out->array = obj->load_bias + static_cast<uintptr_t>(arr);
    uint64_t count = static_cast<uint64_t>(sz / sizeof(uintptr_t));
    if (count > 64) {
      count = 64;
    }
    out->count = count;
  }
}

void link(Process* p, DynObject* obj) {
  if (p == nullptr || obj == nullptr) {
    return;
  }
  obj->next = p->dyn_objects;
  p->dyn_objects = obj;
  index_insert(p, obj);
  cache_dyn_info(obj);
}

void unlink(Process* p, DynObject* obj) {
  if (p == nullptr || obj == nullptr) {
    return;
  }
  index_remove(p, obj);
  DynObject** link = &p->dyn_objects;
  while (*link != nullptr) {
    if (*link == obj) {
      *link = obj->next;
      obj->next = nullptr;
      return;
    }
    link = &(*link)->next;
  }
}

void clear_link_map(Process* p) {
  if (p == nullptr) {
    return;
  }
  DynObject* o = p->dyn_objects;
  p->dyn_objects = nullptr;
  p->dyn_by_cookie.clear();
  p->dyn_by_name.clear();
  while (o != nullptr) {
    DynObject* next = o->next;
    o->next = nullptr;
    destroy(o);
    o = next;
  }
}

KStatus clone_link_map(Process* parent, Process* child) {
  if (parent == nullptr || child == nullptr) {
    return kerr(KError::Inval);
  }
  if (child->dyn_objects != nullptr || !child->dyn_by_cookie.empty() ||
      !child->dyn_by_name.empty()) {
    return kerr(KError::Exist);
  }
  child->dso_next = parent->dso_next;

  size_t n = 0;
  for (DynObject* o = parent->dyn_objects; o != nullptr; o = o->next) {
    n++;
  }
  if (n == 0) {
    return kok();
  }

  auto** order = new (std::nothrow) DynObject*[n];
  if (order == nullptr) {
    return kerr(KError::Nomem);
  }
  size_t i = 0;
  for (DynObject* o = parent->dyn_objects; o != nullptr; o = o->next) {
    order[i++] = o;
  }

  /* Parent list is newest-first; link oldest→newest so prepend matches. */
  for (size_t j = n; j > 0; j--) {
    DynObject* src = order[j - 1];
    auto* dst = new (std::nothrow) DynObject{};
    if (dst == nullptr) {
      delete[] order;
      clear_link_map(child);
      child->dso_next = 0;
      return kerr(KError::Nomem);
    }
    memcpy(dst->name, src->name, sizeof(dst->name));
    memcpy(dst->origin_dir, src->origin_dir, sizeof(dst->origin_dir));
    dst->bytes = src->bytes;
    sync_image_views(dst);
    if (src->sym_blob != nullptr || src->mapped.hash != 0) {
      dst->mapped = src->mapped;
      dst->cached_syms = src->cached_syms;
      dst->cached_strtab = src->cached_strtab;
      dst->cached_gnu_hash = src->cached_gnu_hash;
      dst->cached_nsyms = src->cached_nsyms;
      dst->dyn_cached = src->dyn_cached;
    }
    dst->load_bias = src->load_bias;
    dst->map_start = src->map_start;
    dst->map_end = src->map_end;
    dst->refcount = 1;
    dst->global = src->global;
    dst->owns_mapping = src->owns_mapping;
    /* A parent mid-dlclose still owns its pages. The child is a new hold. */
    /* Parent already relocated into shared (COW) pages — do not rewrite. */
    dst->relocated = src->relocated;
    link(child, dst);
  }
  delete[] order;
  return kok();
}

/* First base >= |base| where |span| bytes are free below the stack. */
uintptr_t dso_free_base(const AddrSpace& as, uintptr_t base, uintptr_t span) {
  if (span == 0) {
    return 0;
  }
  if (base < USER_DSO_BASE) {
    base = USER_DSO_BASE;
  }
  return as.find_hole(base, USER_STACK_LIMIT, span);
}

KResult<DynObject*> load_image(Process* p, std::span<const uint8_t> image,
                               const char* name, uintptr_t preferred_base,
                               std::unique_ptr<uint8_t[]> owned) {
  if (p == nullptr || !elf_ok(image)) {
    return kerr_t<DynObject*>(KError::Inval);
  }
  uintptr_t min_va = 0;
  uintptr_t max_va = 0;
  if (!load_extents(image, &min_va, &max_va)) {
    return kerr_t<DynObject*>(KError::Inval);
  }

  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image.data());
  uintptr_t bias = 0;
  if (eh->e_type == ET_DYN) {
    uintptr_t span =
        align_up(max_va, PAGE_SIZE) - align_down(min_va, PAGE_SIZE);
    if (preferred_base != 0) {
      /* Explicit base (e.g. main PIE at USER_CODE_BASE): do not touch the
       * dlopen bump allocator unless the base sits in the DSO arena. */
      uintptr_t base = align_up(preferred_base, PAGE_SIZE);
      if (base + span < base) {
        return kerr_t<DynObject*>(KError::Nomem);
      }
      bias = base - align_down(min_va, PAGE_SIZE);
      if (base >= USER_DSO_BASE && base + span <= USER_STACK_LIMIT) {
        p->dso_next = base + span;
      }
    } else {
      uintptr_t base = p->dso_next != 0 ? p->dso_next : USER_DSO_BASE;
      base = align_up(base, PAGE_SIZE);
      /* ld-daveos maps its own DT_NEEDED DSOs and never reports them here, so
       * dso_next can point at pages that are already in use. */
      base = dso_free_base(p->as, base, span);
      if (base == 0 || base + span < base || base + span > USER_STACK_LIMIT) {
        return kerr_t<DynObject*>(KError::Nomem);
      }
      bias = base - align_down(min_va, PAGE_SIZE);
      p->dso_next = base + span;
    }
  } else if (preferred_base != 0) {
    bias = preferred_base;
  }

  auto* obj = new (std::nothrow) DynObject{};
  if (obj == nullptr) {
    return kerr_t<DynObject*>(KError::Nomem);
  }
  obj->bytes = make_image_bytes();
  if (!obj->bytes) {
    delete obj;
    return kerr_t<DynObject*>(KError::Nomem);
  }
  if (owned && owned.get() == image.data()) {
    obj->bytes->image = std::move(owned);
  } else {
    obj->bytes->image.reset(new (std::nothrow) uint8_t[image.size()]);
    if (!obj->bytes->image) {
      delete obj;
      return kerr_t<DynObject*>(KError::Nomem);
    }
    memcpy(obj->bytes->image.get(), image.data(), image.size());
  }
  obj->bytes->image_len = image.size();
  sync_image_views(obj);
  obj->load_bias = bias;
  obj->map_start = bias + align_down(min_va, PAGE_SIZE);
  obj->map_end = bias + align_up(max_va, PAGE_SIZE);
  if (name != nullptr) {
    size_t n = 0;
    while (n + 1 < sizeof(obj->name) && name[n] != '\0') {
      obj->name[n] = name[n];
      n++;
    }
    obj->name[n] = '\0';
  }

  if (auto st = map_segments(p->as, {obj->image, obj->image_len}, bias); !st) {
    destroy(obj);
    return kerr_t<DynObject*>(st.error());
  }
  obj->owns_mapping = true;
  return obj;
}

KResult<DynObject*> register_mapped_main(Process* p,
                                         std::span<const uint8_t> image,
                                         const char* name,
                                         std::unique_ptr<uint8_t[]>* owned,
                                         uintptr_t load_bias) {
  /* Compact streamed images list PT_DYNAMIC in phdrs but omit its file
   * bytes; image_has_dynamic is false for those. */
  if (p == nullptr || !elf_ok(image) || !image_lists_dynamic(image)) {
    return kerr_t<DynObject*>(KError::Inval);
  }
  uintptr_t min_va = 0;
  uintptr_t max_va = 0;
  if (!load_extents(image, &min_va, &max_va)) {
    return kerr_t<DynObject*>(KError::Inval);
  }
  auto* obj = new (std::nothrow) DynObject{};
  if (obj == nullptr) {
    return kerr_t<DynObject*>(KError::Nomem);
  }
  obj->bytes = make_image_bytes();
  if (!obj->bytes) {
    delete obj;
    return kerr_t<DynObject*>(KError::Nomem);
  }
  /*
   * PT_INTERP mains are already mapped into the user AS; userland ld-daveos
   * relocates DT_NEEDED. Retaining a second tens-of-MiB kernel copy of every
   * live AdAstra process exhausts the fixed guest heap, so large images get
   * a bias-0 link-map stub only. Compact streamed images are ehdr+phdrs
   * (~hundreds of bytes) without PT_DYNAMIC file bytes — read just the
   * dynamic tags from the mapped AS. The caller still needs |image| for
   * AT_PHDR / e_entry even if registering the compact image fails.
   */
  constexpr size_t k_retain_image_max = 1u << 20; /* 1 MiB */
  const bool compact = find_dynamic(image) == nullptr &&
                       find_dynamic_phdr(image) != nullptr;
  obj->map_start = load_bias + align_down(min_va, PAGE_SIZE);
  obj->map_end = load_bias + align_up(max_va, PAGE_SIZE);
  if (compact) {
    retain_dynsym_from_as(p, obj, image, load_bias);
    if (!obj->dyn_cached) {
      delete obj;
      return kerr_t<DynObject*>(KError::Inval);
    }
    if (owned != nullptr && *owned && owned->get() == image.data()) {
      obj->bytes->image = std::move(*owned);
      obj->bytes->image_len = image.size();
    } else {
      obj->bytes->image.reset(new (std::nothrow) uint8_t[image.size()]);
      if (!obj->bytes->image) {
        delete obj;
        return kerr_t<DynObject*>(KError::Nomem);
      }
      memcpy(obj->bytes->image.get(), image.data(), image.size());
      obj->bytes->image_len = image.size();
    }
    sync_image_views(obj);
  } else if (image.size() > k_retain_image_max) {
    sync_image_views(obj);
    retain_dynsym_only(obj, image);
  } else if (owned != nullptr && *owned && owned->get() == image.data()) {
    obj->bytes->image = std::move(*owned);
    obj->bytes->image_len = image.size();
    sync_image_views(obj);
  } else {
    obj->bytes->image.reset(new (std::nothrow) uint8_t[image.size()]);
    if (!obj->bytes->image) {
      delete obj;
      return kerr_t<DynObject*>(KError::Nomem);
    }
    memcpy(obj->bytes->image.get(), image.data(), image.size());
    obj->bytes->image_len = image.size();
    sync_image_views(obj);
  }
  /* Segments already mapped by ElfLoader; PIE mains carry USER_CODE_BASE
   * or the hole chosen for a large image. */
  obj->load_bias = load_bias;
  obj->relocated = false; /* userland ld-daveos relocates the main GOT */
  if (name != nullptr) {
    size_t n = 0;
    while (n + 1 < sizeof(obj->name) && name[n] != '\0') {
      obj->name[n] = name[n];
      n++;
    }
    obj->name[n] = '\0';
  }
  link(p, obj);
  return obj;
}

void set_origin_dir(DynObject* obj, const char* path) {
  if (obj == nullptr || path == nullptr) {
    return;
  }
  const char* slash = nullptr;
  for (const char* s = path; *s != '\0'; s++) {
    if (*s == '/') {
      slash = s;
    }
  }
  if (slash == nullptr) {
    obj->origin_dir[0] = '\0';
    return;
  }
  size_t n = static_cast<size_t>(slash - path);
  if (n == 0) {
    /* Absolute path at root: "/libplug.so" → "/". */
    obj->origin_dir[0] = '/';
    obj->origin_dir[1] = '\0';
    return;
  }
  if (n >= sizeof(obj->origin_dir)) {
    n = sizeof(obj->origin_dir) - 1;
  }
  memcpy(obj->origin_dir, path, n);
  obj->origin_dir[n] = '\0';
}

KResult<DynObject*> load_path(Process* p, const char* path,
                              uintptr_t preferred_base, bool interpreter) {
  if (p == nullptr || path == nullptr || path[0] == '\0') {
    return kerr_t<DynObject*>(KError::Inval);
  }
  /* Already loaded? Match basename or full path via name hash. */
  if (DynObject* existing = find_by_name(p, path); existing != nullptr) {
    existing->refcount++;
    return existing;
  }

  const char* base = path;
  for (const char* s = path; *s != '\0'; s++) {
    if (*s == '/') {
      base = s + 1;
    }
  }

  auto vn = vfs.lookup(path, p->fds.cwd(), true);
  if (!vn) {
    return kerr_t<DynObject*>(KError::NotFound);
  }
  if (!Landlock::allows(vn.get(), interpreter ? Landlock::Execute : Landlock::ReadFile))
    return kerr_t<DynObject*>(KError::Acces);
  if (vn->kind() != VnodeKind::Reg) {
    return kerr_t<DynObject*>(KError::Inval);
  }

  std::unique_ptr<uint8_t[]> owned;
  std::span<const uint8_t> image;
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    DaveWireStatus st{};
    if (auto s = vn->fs()->inode_status(vn->fs_id(), &st); !s) {
      return kerr_t<DynObject*>(s.error());
    }
    size_t sz = static_cast<size_t>(st.size);
    if (sz == 0 || sz > VFS_DISK_FILE_MAX) {
      return kerr_t<DynObject*>(KError::Inval);
    }
    owned.reset(new (std::nothrow) uint8_t[sz]);
    if (!owned) {
      return kerr_t<DynObject*>(KError::Nomem);
    }
    auto n = vn->fs()->read_kernel(vn->fs_id(), 0, owned.get(), sz);
    if (!n || *n != sz) {
      return kerr_t<DynObject*>(KError::Inval);
    }
    image = {owned.get(), sz};
  } else {
    if (vn->data() == nullptr || vn->size() == 0) {
      return kerr_t<DynObject*>(KError::Inval);
    }
    image = vn->bytes();
  }

  auto obj = load_image(p, image, base, preferred_base, std::move(owned));
  if (obj) {
    set_origin_dir(*obj, path);
  }
  return obj;
}

KResult<DynObject*> register_mapped_dso(Process* p, const char* path,
                                        uintptr_t bias, uintptr_t map_start,
                                        uintptr_t map_end) {
  if (p == nullptr || path == nullptr || path[0] == '\0' ||
      map_end <= map_start) {
    return kerr_t<DynObject*>(KError::Inval);
  }
  if (DynObject* existing = find_by_name(p, path); existing != nullptr) {
    return existing;
  }

  const char* base = path;
  for (const char* s = path; *s != '\0'; s++) {
    if (*s == '/') {
      base = s + 1;
    }
  }

  auto vn = vfs.lookup(path, p->fds.cwd(), true);
  if (!vn) {
    return kerr_t<DynObject*>(KError::NotFound);
  }
  if (!Landlock::allows(vn.get(), Landlock::ReadFile))
    return kerr_t<DynObject*>(KError::Acces);
  if (vn->kind() != VnodeKind::Reg) {
    return kerr_t<DynObject*>(KError::Inval);
  }

  /*
   * The DSO is already mapped in |p|->as. Keep only ehdr+phdrs in the
   * kernel and pull dynsym from the mapping — do not slurp multi-MiB
   * libraries into the fixed guest heap.
   */
  std::unique_ptr<uint8_t[]> hdrs;
  std::span<const uint8_t> image;
  bool from_as = false;
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    Elf64_Ehdr eh{};
    auto n = vn->fs()->read_kernel(vn->fs_id(), 0, &eh, sizeof(eh));
    if (!n || *n != sizeof(eh)) {
      return kerr_t<DynObject*>(KError::Inval);
    }
    if (eh.e_ident[EI_MAG0] != ELFMAG0 || eh.e_ident[EI_MAG1] != ELFMAG1 ||
        eh.e_ident[EI_MAG2] != ELFMAG2 || eh.e_ident[EI_MAG3] != ELFMAG3 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum == 0 ||
        eh.e_phnum > 64) {
      return kerr_t<DynObject*>(KError::Inval);
    }
    size_t ph_bytes = static_cast<size_t>(eh.e_phnum) * sizeof(Elf64_Phdr);
    size_t file_phoff = static_cast<size_t>(eh.e_phoff);
    size_t total = sizeof(Elf64_Ehdr) + ph_bytes;
    hdrs.reset(new (std::nothrow) uint8_t[total]);
    if (!hdrs) {
      return kerr_t<DynObject*>(KError::Nomem);
    }
    eh.e_phoff = sizeof(Elf64_Ehdr);
    memcpy(hdrs.get(), &eh, sizeof(eh));
    auto pn = vn->fs()->read_kernel(vn->fs_id(), file_phoff,
                                    hdrs.get() + sizeof(Elf64_Ehdr), ph_bytes);
    if (!pn || *pn != ph_bytes) {
      return kerr_t<DynObject*>(KError::Inval);
    }
    image = {hdrs.get(), total};
    from_as = true;
  } else {
    if (vn->data() == nullptr || vn->size() == 0) {
      return kerr_t<DynObject*>(KError::Inval);
    }
    image = vn->bytes();
  }

  if (!elf_ok(image) || !image_lists_dynamic(image)) {
    return kerr_t<DynObject*>(KError::Inval);
  }
  auto* obj = new (std::nothrow) DynObject{};
  if (obj == nullptr) {
    return kerr_t<DynObject*>(KError::Nomem);
  }
  obj->bytes = make_image_bytes();
  if (!obj->bytes) {
    delete obj;
    return kerr_t<DynObject*>(KError::Nomem);
  }
  if (from_as) {
    obj->bytes->image = std::move(hdrs);
    obj->bytes->image_len = image.size();
    sync_image_views(obj);
    retain_dynsym_from_as(p, obj, image, bias);
  } else {
    retain_dynsym_only(obj, image);
  }
  if (!obj->dyn_cached) {
    delete obj;
    return kerr_t<DynObject*>(KError::Nomem);
  }
  obj->load_bias = bias;
  obj->map_start = align_down(map_start, PAGE_SIZE);
  obj->map_end = align_up(map_end, PAGE_SIZE);
  obj->relocated = true;
  obj->global = true;
  obj->owns_mapping = false;
  obj->refcount = 1;
  size_t nlen = strlen(base);
  if (nlen >= sizeof(obj->name)) {
    nlen = sizeof(obj->name) - 1;
  }
  memcpy(obj->name, base, nlen);
  obj->name[nlen] = '\0';
  set_origin_dir(obj, path);
  if (obj->map_end > p->dso_next) {
    p->dso_next = obj->map_end;
  }
  link(p, obj);
  return obj;
}

uintptr_t find_symbol(Process* p, const char* name, DynObject* only) {
  if (p == nullptr || name == nullptr) {
    return 0;
  }
  for (DynObject* obj = only != nullptr ? only : p->dyn_objects;
       obj != nullptr; obj = only != nullptr ? nullptr : obj->next) {
    if (!obj->global && only == nullptr) {
      continue;
    }
    if (!obj->dyn_cached) {
      cache_dyn_info(obj);
    }
    if (obj->mapped.hash != 0) {
      uintptr_t addr = find_mapped_symbol(p, obj, name);
      if (addr != 0) {
        return addr;
      }
      continue;
    }
    if (obj->cached_syms == nullptr || obj->cached_strtab == nullptr) {
      continue;
    }
    const auto* syms = static_cast<const Elf64_Sym*>(obj->cached_syms);
    const char* strtab = obj->cached_strtab;
    const Elf64_Sym* hit = nullptr;
    if (obj->cached_gnu_hash != nullptr) {
      hit = find_sym_gnu(obj->cached_gnu_hash, syms, strtab, name);
    }
    if (hit == nullptr) {
      hit = find_sym_slow(syms, obj->cached_nsyms, strtab, name);
    }
    if (hit != nullptr) {
      return sym_runtime(obj, hit);
    }
  }
  return 0;
}

KStatus relocate(Process* p, DynObject* obj) {
  if (p == nullptr || obj == nullptr) {
    return kerr(KError::Inval);
  }
  if (obj->relocated) {
    return kok();
  }
  std::span<const uint8_t> image{obj->image, obj->image_len};
  const Elf64_Dyn* dyn = find_dynamic(image);
  if (dyn == nullptr) {
    obj->relocated = true;
    return kok(); /* static image */
  }

  Elf64_Xword rela_va = dyn_val(dyn, DT_RELA);
  Elf64_Xword rela_sz = dyn_val(dyn, DT_RELASZ);
  Elf64_Xword rela_ent = dyn_val(dyn, DT_RELAENT);
  if (rela_ent == 0) {
    rela_ent = sizeof(Elf64_Rela);
  }
  Elf64_Xword jmprel_va = dyn_val(dyn, DT_JMPREL);
  Elf64_Xword pltrelsz = dyn_val(dyn, DT_PLTRELSZ);
  Elf64_Xword symtab_va = dyn_val(dyn, DT_SYMTAB);
  Elf64_Xword strtab_va = dyn_val(dyn, DT_STRTAB);

  size_t sym_off = 0;
  size_t str_off = 0;
  const Elf64_Sym* syms = nullptr;
  const char* strtab = nullptr;
  if (symtab_va != 0 && strtab_va != 0 &&
      va_to_off(image, static_cast<uintptr_t>(symtab_va), &sym_off) &&
      va_to_off(image, static_cast<uintptr_t>(strtab_va), &str_off)) {
    syms = reinterpret_cast<const Elf64_Sym*>(image.data() + sym_off);
    strtab = reinterpret_cast<const char*>(image.data() + str_off);
  }

  auto apply_one = [&](const Elf64_Rela* r) -> KStatus {
    uintptr_t place = obj->load_bias + static_cast<uintptr_t>(r->r_offset);
    uint32_t type = ELF64_R_TYPE(r->r_info);
    uint32_t sym_idx = static_cast<uint32_t>(ELF64_R_SYM(r->r_info));
    uint64_t value = 0;

    const ElfRelocKind kind = elf_reloc_kind(type);
    if (kind == ElfRelocKind::Relative) {
      value = obj->load_bias + static_cast<uint64_t>(r->r_addend);
    } else if (kind == ElfRelocKind::Symbol ||
               kind == ElfRelocKind::JumpSlot) {
      if (syms == nullptr || strtab == nullptr) {
        return kerr(KError::Inval);
      }
      const char* sname = strtab + syms[sym_idx].st_name;
      uintptr_t addr = 0;
      if (syms[sym_idx].st_shndx != SHN_UNDEF) {
        addr = sym_runtime(obj, &syms[sym_idx]);
      } else {
        addr = find_symbol(p, sname, nullptr);
      }
      if (addr == 0) {
        /* Weak undef → 0; strong undef is an error for RTLD_NOW. */
        if (ELF64_ST_BIND(syms[sym_idx].st_info) != STB_WEAK) {
          return kerr(KError::NotFound);
        }
      }
      value = addr + static_cast<uint64_t>(r->r_addend);
      if (kind == ElfRelocKind::JumpSlot) {
        value = addr; /* addend unused for JUMP_SLOT */
      }
    } else if (kind == ElfRelocKind::None) {
      return kok();
    } else {
      return kerr(KError::Inval);
    }
    return write_u64(p, place, value);
  };

  if (rela_va != 0 && rela_sz != 0) {
    size_t rela_off = 0;
    if (!va_to_off(image, static_cast<uintptr_t>(rela_va), &rela_off)) {
      return kerr(KError::Inval);
    }
    size_t n = static_cast<size_t>(rela_sz / rela_ent);
    const auto* rela =
        reinterpret_cast<const Elf64_Rela*>(image.data() + rela_off);
    for (size_t i = 0; i < n; i++) {
      if (auto st = apply_one(&rela[i]); !st) {
        return st;
      }
    }
  }

  if (jmprel_va != 0 && pltrelsz != 0) {
    size_t jmp_off = 0;
    if (!va_to_off(image, static_cast<uintptr_t>(jmprel_va), &jmp_off)) {
      return kerr(KError::Inval);
    }
    size_t n = static_cast<size_t>(pltrelsz / sizeof(Elf64_Rela));
    const auto* rela =
        reinterpret_cast<const Elf64_Rela*>(image.data() + jmp_off);
    for (size_t i = 0; i < n; i++) {
      if (auto st = apply_one(&rela[i]); !st) {
        return st;
      }
    }
  }
  obj->relocated = true;
  return kok();
}

/*
 * Expand one DT_RUNPATH / DT_RPATH component into |out|.
 * Supports $ORIGIN and $ORIGIN/... using |obj|->origin_dir.
 * Returns false if the token cannot be expanded (skip it).
 */
bool expand_rpath_token(const DynObject* obj, const char* tok, size_t tok_len,
                        char* out, size_t out_sz) {
  if (out == nullptr || out_sz == 0 || tok == nullptr) {
    return false;
  }
  if (tok_len >= 7 && memcmp(tok, "$ORIGIN", 7) == 0 &&
      (tok_len == 7 || tok[7] == '/')) {
    if (obj == nullptr || obj->origin_dir[0] == '\0') {
      return false;
    }
    size_t olen = strlen(obj->origin_dir);
    size_t rest = tok_len > 7 ? tok_len - 7 : 0; /* includes leading '/' */
    if (olen + rest + 1 > out_sz) {
      return false;
    }
    memcpy(out, obj->origin_dir, olen);
    if (rest > 0) {
      memcpy(out + olen, tok + 7, rest);
    }
    out[olen + rest] = '\0';
    return true;
  }
  if (tok_len == 0 || tok_len + 1 > out_sz) {
    return false;
  }
  memcpy(out, tok, tok_len);
  out[tok_len] = '\0';
  return true;
}

/* Try to load |need| from |dir|/|need|; returns empty result on miss. */
KResult<DynObject*> try_needed_in_dir(Process* p, const char* dir,
                                      const char* need) {
  if (dir == nullptr || dir[0] == '\0' || need == nullptr || need[0] == '\0') {
    return kerr_t<DynObject*>(KError::NotFound);
  }
  char path[160];
  if (dir[0] == '/' && dir[1] == '\0') {
    snprintf(path, sizeof(path), "/%s", need);
  } else {
    snprintf(path, sizeof(path), "%s/%s", dir, need);
  }
  return load_path(p, path, 0);
}

KResult<DynObject*> resolve_needed(Process* p, DynObject* obj,
                                   const char* need) {
  if (need == nullptr || need[0] == '\0') {
    return kerr_t<DynObject*>(KError::Inval);
  }
  /* Absolute / explicit relative path in DT_NEEDED. */
  if (strchr(need, '/') != nullptr) {
    return load_path(p, need, 0);
  }

  std::span<const uint8_t> image{obj->image, obj->image_len};
  const Elf64_Dyn* dyn = find_dynamic(image);
  Elf64_Xword str_va = dyn != nullptr ? dyn_val(dyn, DT_STRTAB) : 0;
  size_t str_off = 0;
  const char* strtab = nullptr;
  if (str_va != 0 &&
      va_to_off(image, static_cast<uintptr_t>(str_va), &str_off)) {
    strtab = reinterpret_cast<const char*>(image.data() + str_off);
  }

  /*
   * Search order (glibc-like without LD_LIBRARY_PATH):
   *   DT_RUNPATH if present, else DT_RPATH, then /lib, then /bin.
   * DaveCC emits DT_RUNPATH for -rpath.
   */
  Elf64_Xword rpath_off = 0;
  if (dyn != nullptr && strtab != nullptr) {
    rpath_off = dyn_val(dyn, DT_RUNPATH);
    if (rpath_off == 0) {
      rpath_off = dyn_val(dyn, DT_RPATH);
    }
  }
  if (rpath_off != 0 && strtab != nullptr) {
    const char* rp = strtab + rpath_off;
    while (*rp != '\0') {
      const char* start = rp;
      while (*rp != '\0' && *rp != ':') {
        rp++;
      }
      char dir[128];
      if (expand_rpath_token(obj, start, static_cast<size_t>(rp - start), dir,
                             sizeof(dir))) {
        auto dep = try_needed_in_dir(p, dir, need);
        if (dep) {
          return dep;
        }
      }
      if (*rp == ':') {
        rp++;
      }
    }
  }

  auto dep = try_needed_in_dir(p, "/lib", need);
  if (dep) {
    return dep;
  }
  /* Prefer the /lib error over a trailing /bin NotFound miss. */
  KError lib_err = dep.error();
  dep = try_needed_in_dir(p, "/bin", need);
  if (dep) {
    return dep;
  }
  if (lib_err != KError::NotFound) {
    return kerr_t<DynObject*>(lib_err);
  }
  return dep;
}

KStatus load_needed_and_relocate(Process* p, DynObject* obj) {
  if (p == nullptr || obj == nullptr) {
    return kerr(KError::Inval);
  }
  /* Fork-cloned / second dlopen: pages already relocated; avoid COW churn. */
  if (obj->relocated) {
    return kok();
  }
  std::span<const uint8_t> image{obj->image, obj->image_len};
  const Elf64_Dyn* dyn = find_dynamic(image);
  if (dyn != nullptr) {
    Elf64_Xword str_va = dyn_val(dyn, DT_STRTAB);
    size_t str_off = 0;
    if (str_va != 0 &&
        va_to_off(image, static_cast<uintptr_t>(str_va), &str_off)) {
      const char* strtab =
          reinterpret_cast<const char*>(image.data() + str_off);
      for (size_t i = 0; dyn[i].d_tag != DT_NULL; i++) {
        if (dyn[i].d_tag != DT_NEEDED) {
          continue;
        }
        const char* need = strtab + dyn[i].d_un.d_val;
        auto dep = resolve_needed(p, obj, need);
        if (!dep) {
          return kerr(dep.error());
        }
        if (find_by_cookie(p, object_cookie(*dep)) != *dep) {
          link(p, *dep);
          if (auto st = load_needed_and_relocate(p, *dep); !st) {
            return st;
          }
        }
      }
    }
  }
  return relocate(p, obj);
}

KStatus run_init(Process* p, DynObject* obj) {
  (void)p;
  (void)obj;
  /*
   * Calling DT_INIT_ARRAY from the kernel would require a user-mode trampoline
   * call. Constructors for simple -shared plugins are empty; skip for now.
   */
  return kok();
}

}  // namespace DynLoad
