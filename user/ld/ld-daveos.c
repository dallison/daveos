/*
 * /lib/ld-daveos.so — freestanding userland dynamic linker.
 *
 * Kernel mapped the executable and this interpreter (unrelocated) and
 * left argc/argv/envp/auxv on the stack. We self-relocate, dlopen() each
 * DT_NEEDED via the kernel, relocate the main image, then return
 * AT_ENTRY to the asm trampoline.
 */
#include <davecc_daveos_syscalls.h>
#include <davecc_guest_syscalls.h>
#include <elf.h>
#include <stddef.h>
#include <stdint.h>

#ifndef PT_LOAD
#define PT_LOAD 1
#endif
#ifndef PT_DYNAMIC
#define PT_DYNAMIC 2
#endif
#ifndef DT_NULL
#define DT_NULL 0
#endif
#ifndef DT_NEEDED
#define DT_NEEDED 1
#endif
#ifndef DT_STRTAB
#define DT_STRTAB 5
#endif
#ifndef DT_SYMTAB
#define DT_SYMTAB 6
#endif
#ifndef DT_RELA
#define DT_RELA 7
#endif
#ifndef DT_RELASZ
#define DT_RELASZ 8
#endif
#ifndef DT_RELAENT
#define DT_RELAENT 9
#endif
#ifndef DT_STRSZ
#define DT_STRSZ 10
#endif
#ifndef DT_SYMENT
#define DT_SYMENT 11
#endif
#ifndef DT_JMPREL
#define DT_JMPREL 23
#endif
#ifndef DT_PLTRELSZ
#define DT_PLTRELSZ 2
#endif
#ifndef R_AARCH64_RELATIVE
#define R_AARCH64_RELATIVE 1027
#endif
#ifndef R_AARCH64_GLOB_DAT
#define R_AARCH64_GLOB_DAT 1025
#endif
#ifndef R_AARCH64_JUMP_SLOT
#define R_AARCH64_JUMP_SLOT 1026
#endif
#ifndef R_AARCH64_ABS64
#define R_AARCH64_ABS64 257
#endif
#ifndef SHN_UNDEF
#define SHN_UNDEF 0
#endif
#ifndef STB_WEAK
#define STB_WEAK 2
#endif
#ifndef ELF64_ST_BIND
#define ELF64_ST_BIND(i) ((i) >> 4)
#endif

long syscall(int n, ...);

static void die(int code) {
  (void)syscall(DAVE_SYS_EXIT, (long)code);
  for (;;) {
  }
}

static size_t str_len(const char* s) {
  size_t n = 0;
  while (s[n] != '\0') {
    n++;
  }
  return n;
}

static void mem_cpy(void* dst, const void* src, size_t n) {
  uint8_t* d = (uint8_t*)dst;
  const uint8_t* s = (const uint8_t*)src;
  for (size_t i = 0; i < n; i++) {
    d[i] = s[i];
  }
}

static Elf64_Xword dyn_val(const Elf64_Dyn* dyn, int64_t tag) {
  for (size_t i = 0; dyn[i].d_tag != DT_NULL; i++) {
    if (dyn[i].d_tag == tag) {
      return dyn[i].d_un.d_val;
    }
  }
  return 0;
}

static const Elf64_Dyn* main_dynamic(const Elf64_Phdr* phdrs, uint64_t phnum) {
  for (uint64_t i = 0; i < phnum; i++) {
    if (phdrs[i].p_type == PT_DYNAMIC) {
      return (const Elf64_Dyn*)(uintptr_t)phdrs[i].p_vaddr;
    }
  }
  return 0;
}

static long sys_dlopen(const char* path) {
  return syscall(DAVEOS_SYS_DLOPEN, (long)path, 2 /* RTLD_NOW */);
}

static long sys_dlsym(long handle, const char* name) {
  return syscall(DAVEOS_SYS_DLSYM, handle, (long)name);
}

static int load_needed(const Elf64_Dyn* dyn) {
  Elf64_Xword str_va = dyn_val(dyn, DT_STRTAB);
  if (str_va == 0) {
    return 0;
  }
  const char* strtab = (const char*)(uintptr_t)str_va;
  for (size_t i = 0; dyn[i].d_tag != DT_NULL; i++) {
    if (dyn[i].d_tag != DT_NEEDED) {
      continue;
    }
    const char* need = strtab + (size_t)dyn[i].d_un.d_val;
    char path[160];
    size_t nlen = str_len(need);
    if (nlen + 6 >= sizeof(path)) {
      return -1;
    }
    path[0] = '/';
    path[1] = 'l';
    path[2] = 'i';
    path[3] = 'b';
    path[4] = '/';
    mem_cpy(path + 5, need, nlen + 1);
    if (sys_dlopen(path) < 0) {
      /* Also try /bin/ for unusual deps. */
      if (nlen + 6 >= sizeof(path)) {
        return -1;
      }
      path[0] = '/';
      path[1] = 'b';
      path[2] = 'i';
      path[3] = 'n';
      path[4] = '/';
      mem_cpy(path + 5, need, nlen + 1);
      if (sys_dlopen(path) < 0) {
        return -1;
      }
    }
  }
  return 0;
}

#ifndef ELF64_R_SYM
#define ELF64_R_SYM(info) ((Elf64_Word)((info) >> 32))
#endif

static int apply_main_rela(const Elf64_Rela* r, const Elf64_Sym* syms,
                           const char* strtab) {
  uint32_t type = ELF64_R_TYPE(r->r_info);
  uint32_t symi = (uint32_t)ELF64_R_SYM(r->r_info);
  uint64_t* place = (uint64_t*)(uintptr_t)r->r_offset;
  if (type == R_AARCH64_RELATIVE) {
    /* ET_EXEC mains: bias 0. */
    *place = (uint64_t)r->r_addend;
    return 0;
  }
  if (type == R_AARCH64_GLOB_DAT || type == R_AARCH64_ABS64 ||
      type == R_AARCH64_JUMP_SLOT) {
    if (syms == 0 || strtab == 0) {
      return -1;
    }
    const char* name = strtab + syms[symi].st_name;
    uintptr_t addr = 0;
    if (syms[symi].st_shndx != SHN_UNDEF) {
      addr = (uintptr_t)syms[symi].st_value;
    } else {
      long s = sys_dlsym(0, name);
      if (s < 0) {
        if (ELF64_ST_BIND(syms[symi].st_info) == STB_WEAK) {
          addr = 0;
        } else {
          return -1;
        }
      } else {
        addr = (uintptr_t)s;
      }
    }
    if (type == R_AARCH64_JUMP_SLOT) {
      *place = addr;
    } else {
      *place = addr + (uint64_t)r->r_addend;
    }
    return 0;
  }
  if (type == 0) {
    return 0;
  }
  return -1;
}

static int relocate_main(const Elf64_Dyn* dyn) {
  Elf64_Xword rela_va = dyn_val(dyn, DT_RELA);
  Elf64_Xword rela_sz = dyn_val(dyn, DT_RELASZ);
  Elf64_Xword rela_ent = dyn_val(dyn, DT_RELAENT);
  if (rela_ent == 0) {
    rela_ent = sizeof(Elf64_Rela);
  }
  Elf64_Xword jmprel = dyn_val(dyn, DT_JMPREL);
  Elf64_Xword pltrelsz = dyn_val(dyn, DT_PLTRELSZ);
  Elf64_Xword sym_va = dyn_val(dyn, DT_SYMTAB);
  Elf64_Xword str_va = dyn_val(dyn, DT_STRTAB);
  const Elf64_Sym* syms = (const Elf64_Sym*)(uintptr_t)sym_va;
  const char* strtab = (const char*)(uintptr_t)str_va;

  if (rela_va != 0 && rela_sz != 0) {
    const Elf64_Rela* rela = (const Elf64_Rela*)(uintptr_t)rela_va;
    size_t n = (size_t)(rela_sz / rela_ent);
    for (size_t i = 0; i < n; i++) {
      if (apply_main_rela(&rela[i], syms, strtab) != 0) {
        return -1;
      }
    }
  }
  if (jmprel != 0 && pltrelsz != 0) {
    const Elf64_Rela* rela = (const Elf64_Rela*)(uintptr_t)jmprel;
    size_t n = (size_t)(pltrelsz / sizeof(Elf64_Rela));
    for (size_t i = 0; i < n; i++) {
      if (apply_main_rela(&rela[i], syms, strtab) != 0) {
        return -1;
      }
    }
  }
  return 0;
}

/*
 * Returns the executable entry point (AT_ENTRY). Asm jumps there with
 * the original SP.
 */
uintptr_t ld_main(uintptr_t sp, uintptr_t at_base, uintptr_t at_entry,
                  uintptr_t at_phdr, uint64_t at_phnum) {
  (void)sp;
  (void)at_base;
  if (at_phdr == 0 || at_phnum == 0 || at_entry == 0) {
    die(127);
  }
  const Elf64_Phdr* phdrs = (const Elf64_Phdr*)at_phdr;
  const Elf64_Dyn* dyn = main_dynamic(phdrs, at_phnum);
  if (dyn == 0) {
    /* No DYNAMIC — nothing to link. */
    return at_entry;
  }
  if (load_needed(dyn) != 0) {
    die(127);
  }
  if (relocate_main(dyn) != 0) {
    die(127);
  }
  return at_entry;
}
