#include "vdso.h"

#include "cpu.h"
#include "mmu.h"
#include "pmm.h"
#include "uart.h"
#include "vmm.h"

#include <elf.h>
#include <string.h>

extern "C" {
extern char user_vdso_so[];
extern char user_vdso_so_end[];
void timer_enable_el0_pct(void);
}

namespace {

constexpr size_t kVdsoMaxPages = 8;

void* vvar_page_ = nullptr;
void* vdso_pages_[kVdsoMaxPages] = {};
size_t vdso_npages_ = 0;
uintptr_t rt_sigreturn_va_ = USER_SIGTRAMP_BASE; /* fallback until init */
bool ready_ = false;

uint64_t dyn_val(const Elf64_Dyn* dyn, int64_t tag) {
  for (const Elf64_Dyn* d = dyn; d->d_tag != DT_NULL; d++) {
    if (d->d_tag == tag) {
      return d->d_un.d_val;
    }
  }
  return 0;
}

const Elf64_Dyn* find_dynamic(const uint8_t* image, size_t len) {
  if (len < sizeof(Elf64_Ehdr)) {
    return nullptr;
  }
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(image);
  if (eh->e_phoff + static_cast<size_t>(eh->e_phnum) * eh->e_phentsize > len) {
    return nullptr;
  }
  const auto* ph =
      reinterpret_cast<const Elf64_Phdr*>(image + eh->e_phoff);
  for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type == PT_DYNAMIC &&
        ph[i].p_offset + ph[i].p_filesz <= len) {
      return reinterpret_cast<const Elf64_Dyn*>(image + ph[i].p_offset);
    }
  }
  return nullptr;
}

uintptr_t find_sym_va(const uint8_t* image, size_t len, const char* name) {
  const Elf64_Dyn* dyn = find_dynamic(image, len);
  if (dyn == nullptr) {
    return 0;
  }
  uint64_t symtab = dyn_val(dyn, DT_SYMTAB);
  uint64_t strtab = dyn_val(dyn, DT_STRTAB);
  uint64_t syment = dyn_val(dyn, DT_SYMENT);
  if (syment == 0) {
    syment = sizeof(Elf64_Sym);
  }
  if (symtab == 0 || strtab == 0) {
    return 0;
  }
  /* PIC DSO: DT_* are vaddrs with load base 0 == file offsets. */
  if (symtab >= len || strtab >= len) {
    return 0;
  }
  const char* strs = reinterpret_cast<const char*>(image + strtab);
  const auto* syms = reinterpret_cast<const Elf64_Sym*>(image + symtab);
  /* Bound by dynstr / remaining image. */
  size_t nsyms = (len - static_cast<size_t>(symtab)) / static_cast<size_t>(syment);
  if (nsyms > 256) {
    nsyms = 256;
  }
  for (size_t i = 0; i < nsyms; i++) {
    if (syms[i].st_name == 0) {
      continue;
    }
    if (strtab + syms[i].st_name >= len) {
      continue;
    }
    if (strcmp(strs + syms[i].st_name, name) == 0) {
      return USER_VDSO_BASE + static_cast<uintptr_t>(syms[i].st_value);
    }
  }
  return 0;
}

}  // namespace

void vdso_update(uint64_t freq, int64_t wall_offset_ns) {
  if (vvar_page_ == nullptr) {
    return;
  }
  auto* vd = static_cast<DaveOsVdsoData*>(vvar_page_);
  uint64_t seq = vd->seq;
  vd->seq = seq + 1; /* odd while updating */
  cpu_memory_barrier();
  vd->freq = freq == 0 ? 1 : freq;
  vd->wall_offset_ns = wall_offset_ns;
  uint64_t res = 1000000000ull / vd->freq;
  if (res == 0) {
    res = 1;
  }
  vd->mono_res_ns = res;
  cpu_memory_barrier();
  vd->seq = seq + 2; /* even = stable */
}

void vdso_init() {
  timer_enable_el0_pct();

  auto vvar = pmm.alloc();
  if (!vvar) {
    uart.puts("vdso: vvar alloc failed\n");
    return;
  }
  vvar_page_ = *vvar;

  const auto* image = reinterpret_cast<const uint8_t*>(user_vdso_so);
  size_t len = static_cast<size_t>(user_vdso_so_end - user_vdso_so);
  if (len == 0 || len > kVdsoMaxPages * PAGE_SIZE) {
    uart.puts("vdso: bad embedded image\n");
    return;
  }

  size_t npages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
  for (size_t i = 0; i < npages; i++) {
    auto page = pmm.alloc();
    if (!page) {
      uart.puts("vdso: page alloc failed\n");
      return;
    }
    vdso_pages_[i] = *page;
    size_t off = i * PAGE_SIZE;
    size_t n = len - off;
    if (n > PAGE_SIZE) {
      n = PAGE_SIZE;
    }
    memcpy(*page, image + off, n);
  }
  vdso_npages_ = npages;
  cpu_icache_sync();

  uintptr_t sig = find_sym_va(image, len, "__kernel_rt_sigreturn");
  if (sig != 0) {
    rt_sigreturn_va_ = sig;
  }

  ready_ = true;
  /* Caller publishes freq via vdso_update after Timer::init. */
}

KStatus vdso_map(AddrSpace& as) {
  if (!ready_ || vvar_page_ == nullptr || vdso_npages_ == 0) {
    return kerr(KError::Inval);
  }

  /*
   * Pin + map like the old sigtramp: pmm.ref per install so as.destroy's
   * unref keeps the global pages alive. Omit VMM_SOFT_SHARED so fork's
   * clone_from shares RO/RX frames the same way as other helper pages.
   */
  pmm.ref(vvar_page_);
  uintptr_t vvar_pa = virt_to_phys(reinterpret_cast<uintptr_t>(vvar_page_));
  if (auto st = as.map_page(USER_VVAR_BASE, vvar_pa, VMM_PAGE_R_EL0); !st) {
    pmm.unref(vvar_page_);
    return st;
  }

  for (size_t i = 0; i < vdso_npages_; i++) {
    void* page = vdso_pages_[i];
    pmm.ref(page);
    uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
    uintptr_t va = USER_VDSO_BASE + i * PAGE_SIZE;
    /* Whole image RX (Linux-style); text and RO dynsym share the mapping. */
    if (auto st = as.map_page(va, pa, VMM_PAGE_RX_EL0); !st) {
      pmm.unref(page);
      as.unmap_page(USER_VVAR_BASE);
      for (size_t j = 0; j < i; j++) {
        as.unmap_page(USER_VDSO_BASE + j * PAGE_SIZE);
      }
      return st;
    }
  }
  if (auto st = as.note_vma(USER_VVAR_BASE, USER_VVAR_BASE + PAGE_SIZE,
                            VMM_PAGE_R_EL0, false);
      !st) {
    return st;
  }
  return as.note_vma(USER_VDSO_BASE, USER_VDSO_BASE + vdso_npages_ * PAGE_SIZE,
                     VMM_PAGE_RX_EL0, false);
}

uintptr_t vdso_rt_sigreturn_va() { return rt_sigreturn_va_; }
