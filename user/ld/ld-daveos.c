/*
 * /lib/ld-daveos.so — freestanding userland dynamic linker.
 *
 * Kernel mapped the executable and this interpreter and left
 * argc/argv/envp/auxv on the stack. We map DT_NEEDED DSOs ourselves
 * (open/mmap), relocate them and the main, mprotect final perms, run
 * constructors, then return AT_ENTRY to the asm trampoline.
 *
 * Does not call kernel dlopen/dlsym for the exec path.
 */
#include <davecc_daveos_syscalls.h>
#include <davecc/linux/aarch64/syscall_numbers.h>
#include "exec_profile.h"
#include <fcntl.h>
#ifndef AT_FDCWD
#define AT_FDCWD (-100)
#endif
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
#ifndef DT_INIT
#define DT_INIT 12
#endif
#ifndef DT_INIT_ARRAY
#define DT_INIT_ARRAY 25
#endif
#ifndef DT_INIT_ARRAYSZ
#define DT_INIT_ARRAYSZ 27
#endif
#ifndef DT_PREINIT_ARRAY
#define DT_PREINIT_ARRAY 32
#endif
#ifndef DT_PREINIT_ARRAYSZ
#define DT_PREINIT_ARRAYSZ 33
#endif
#ifndef DT_JMPREL
#define DT_JMPREL 23
#endif
#ifndef DT_PLTRELSZ
#define DT_PLTRELSZ 2
#endif
#ifndef DT_GNU_HASH
#define DT_GNU_HASH 0x6ffffef5
#endif
#ifndef PT_TLS
#define PT_TLS 7
#endif
/* AArch64 variant I: TP points at a 16-byte TCB; TLS data follows it. */
#define TLS_TCB_SIZE 16u
#ifndef R_AARCH64_TLS_TPREL64
#define R_AARCH64_TLS_TPREL64 1030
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
#ifndef ELF64_R_SYM
#define ELF64_R_SYM(info) ((Elf64_Word)((info) >> 32))
#endif
#ifndef ELF64_R_TYPE
#define ELF64_R_TYPE(info) ((Elf64_Word)(info))
#endif
#ifndef ELFMAG0
#define ELFMAG0 0x7f
#endif
#ifndef ET_DYN
#define ET_DYN 3
#endif
#ifndef PF_X
#define PF_X 1
#endif
#ifndef PF_W
#define PF_W 2
#endif
#ifndef PF_R
#define PF_R 4
#endif

#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define PROT_EXEC 0x4
#define MAP_PRIVATE 0x02
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#ifndef O_RDONLY
#define O_RDONLY 0
#endif
#ifndef MADV_WILLNEED
#define MADV_WILLNEED 3
#endif
#ifndef SEEK_SET
#define SEEK_SET 0
#endif
#ifndef SEEK_END
#define SEEK_END 2
#endif
#define PAGE_SIZE 4096u
/* Match kernel USER_STACK_TOP / LIMIT: DSOs bump below the main stack. */
#define USER_STACK_TOP (UINT64_C(1) << 48)
#define USER_STACK_MAX (UINT64_C(8) * 1024u * 1024u)
#define USER_STACK_LIMIT (USER_STACK_TOP - USER_STACK_MAX)

long syscall(int n, ...);

/* DaveOS errors are -1 (or small -errno); user VAs have the high bit set. */
static int sys_is_err(long r) {
  return (unsigned long)r >= (unsigned long)-4095UL;
}

typedef void (*InitFn)(void);

enum { kMaxObjects = 32, kMaxName = 64 };

struct Object {
  char name[kMaxName];
  uintptr_t bias;     /* 0 for fixed ET_EXEC main */
  uintptr_t map_start;
  uintptr_t map_end;
  const Elf64_Dyn* dyn; /* runtime VA of DT_DYNAMIC */
  int is_main;
  /* Static TLS (PT_TLS). tls_src is the .tdata image at runtime; tls_off
   * is the data offset from TP + TLS_TCB_SIZE once setup_static_tls runs. */
  const uint8_t* tls_src;
  size_t tls_filesz;
  size_t tls_memsz;
  size_t tls_align;
  size_t tls_off;
};

static struct Object g_objs[kMaxObjects];
static size_t g_nobjs;
static uintptr_t g_dso_next;

static void die(int code) {
  (void)syscall(SYS_exit_group, (long)code);
  for (;;) {
  }
}

/* Failure with the source line, so a silent exit 127 can be traced. */
static void die_at(int line) {
  static const char pre[] = "ld-daveos: fatal at line ";
  char num[12];
  int n = 0;
  int v = line;
  char rev[12];
  do {
    rev[n++] = (char)('0' + v % 10);
    v /= 10;
  } while (v > 0);
  int k = 0;
  while (n > 0) {
    num[k++] = rev[--n];
  }
  num[k++] = '\n';
  (void)syscall(SYS_write, 2L, (long)pre, (long)(sizeof(pre) - 1));
  (void)syscall(SYS_write, 2L, (long)num, (long)k);
  die(127);
}

static size_t str_len(const char* s) {
  size_t n = 0;
  while (s[n] != '\0') {
    n++;
  }
  return n;
}

static int str_eq(const char* a, const char* b) {
  while (*a != '\0' && *a == *b) {
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

/* No libc or TLS yet. Only issue timing syscalls for a profiled exec. */
static int profile_enabled(uintptr_t sp) {
  static const char key[] = "DAVEOS_EXEC_PROFILE=";
  const uintptr_t* stack = (const uintptr_t*)sp;
  const char* const* env = (const char* const*)(stack + stack[0] + 2);
  for (; *env != 0; ++env) {
    const char* value = *env;
    size_t i = 0;
    while (key[i] && key[i] == value[i]) {
      ++i;
    }
    if (key[i]) {
      continue;
    }
    value += i;
    if (str_eq(value, "1")) {
      return 1;
    }
    /* Target one argv[0] without profiling every service it starts. */
    if (*value == '/' && stack[0] && str_eq(value, (const char*)stack[1])) {
      return 2;
    }
  }
  return 0;
}

static uint64_t now_us(void) {
  long ts[2];
  if (syscall(SYS_clock_gettime, 1L, (long)ts) != 0) {
    return 0;
  }
  return (uint64_t)ts[0] * 1000000 + (uint64_t)ts[1] / 1000;
}

static char* append_stat(char* out, const char* label, uint64_t value) {
  while (*label) {
    *out++ = *label++;
  }
  char digits[20];
  int n = 0;
  do {
    digits[n++] = '0' + value % 10;
    value /= 10;
  } while (value);
  while (n) {
    *out++ = digits[--n];
  }
  return out;
}

static uint64_t linear_probes;

static int text_stats(struct DaveOsExecProfile* out, int finish) {
  return syscall(DAVEOS_SYS_EXEC_PROFILE, (long)out, (long)sizeof(*out),
                 (long)finish) == 0;
}

/* These are subsets of the phase times, not additional wall time. */
static void report_text(const char* phase, const struct DaveOsExecProfile* a,
                        const struct DaveOsExecProfile* b) {
  char buf[224];
  char* end = append_stat(buf, phase, b->fills - a->fills);
  end = append_stat(end, " bytes=", b->bytes - a->bytes);
  end = append_stat(end, " us fill=", (b->fill_ns - a->fill_ns) / 1000);
  end = append_stat(end, " alloc=", (b->alloc_ns - a->alloc_ns) / 1000);
  end = append_stat(end, " read=", (b->read_ns - a->read_ns) / 1000);
  end = append_stat(end, " hits=", b->cache_hits - a->cache_hits);
  end = append_stat(end, " misses=", b->cache_misses - a->cache_misses);
  *end++ = '\n';
  (void)syscall(SYS_write, 2L, (long)buf, (long)(end - buf));
}

static void mem_cpy(void* dst, const void* src, size_t n) {
  uint8_t* d = (uint8_t*)dst;
  const uint8_t* s = (const uint8_t*)src;
  for (size_t i = 0; i < n; i++) {
    d[i] = s[i];
  }
}

static void mem_set(void* dst, int v, size_t n) {
  uint8_t* d = (uint8_t*)dst;
  for (size_t i = 0; i < n; i++) {
    d[i] = (uint8_t)v;
  }
}

static uintptr_t align_down(uintptr_t v, uintptr_t a) { return v & ~(a - 1u); }
static uintptr_t align_up(uintptr_t v, uintptr_t a) {
  return (v + a - 1u) & ~(a - 1u);
}

/* True when argv0's final path component is "adastra". */
static int is_adastra_exec(const char* argv0) {
  if (argv0 == 0 || argv0[0] == '\0') {
    return 0;
  }
  const char* base = argv0;
  for (const char* s = argv0; *s != '\0'; s++) {
    if (*s == '/') {
      base = s + 1;
    }
  }
  return str_eq(base, "adastra");
}

/*
 * Prefault pages listed in /etc/adastra.touchmap (header + page bitmap from
 * a prior profiled AdAstra boot). Only applied to /bin/adastra — other
 * ET_EXECs share the same load address and must not consume this map.
 */
static void prefault_touchmap(uintptr_t map_start, const char* argv0) {
  if (!is_adastra_exec(argv0)) {
    return;
  }
  static const char path[] = "/etc/adastra.touchmap";
  long fd = syscall(SYS_openat, (long)AT_FDCWD, (long)path, (long)O_RDONLY, 0);
  if (sys_is_err(fd)) {
    return;
  }
  struct {
    uint64_t map_start;
    uint64_t map_end;
    uint64_t npages;
    uint64_t nbytes;
  } hdr;
  long n = syscall(SYS_read, fd, (long)&hdr, (long)sizeof(hdr));
  if (n != (long)sizeof(hdr) || hdr.npages == 0 || hdr.nbytes == 0 ||
      hdr.map_start != (uint64_t)map_start ||
      hdr.nbytes != (hdr.npages + 7) / 8) {
    (void)syscall(SYS_close, fd);
    return;
  }
  size_t bit_bytes = (size_t)hdr.nbytes;
  long bits_map =
      syscall(SYS_mmap, (long)0, (long)align_up(bit_bytes, PAGE_SIZE),
              PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, (long)-1,
              (long)0);
  if (sys_is_err(bits_map)) {
    (void)syscall(SYS_close, fd);
    return;
  }
  size_t got = 0;
  while (got < bit_bytes) {
    long r = syscall(SYS_read, fd, (long)((uint8_t*)(uintptr_t)bits_map + got),
                     (long)(bit_bytes - got));
    if (r <= 0) {
      (void)syscall(SYS_munmap, bits_map, (long)align_up(bit_bytes, PAGE_SIZE));
      (void)syscall(SYS_close, fd);
      return;
    }
    got += (size_t)r;
  }
  (void)syscall(SYS_close, fd);
  const uint8_t* bits = (const uint8_t*)(uintptr_t)bits_map;
  uintptr_t run_lo = 0;
  int in_run = 0;
  for (uint64_t i = 0; i <= hdr.npages; i++) {
    int set = 0;
    if (i < hdr.npages) {
      set = (bits[i / 8] & (uint8_t)(1u << (i % 8))) != 0;
    }
    if (set && !in_run) {
      run_lo = map_start + (uintptr_t)i * PAGE_SIZE;
      in_run = 1;
    } else if (!set && in_run) {
      uintptr_t run_hi = map_start + (uintptr_t)i * PAGE_SIZE;
      (void)syscall(SYS_madvise, (long)run_lo, (long)(run_hi - run_lo),
                    (long)MADV_WILLNEED);
      in_run = 0;
    }
  }
  (void)syscall(SYS_munmap, bits_map, (long)align_up(bit_bytes, PAGE_SIZE));
}

static Elf64_Xword dyn_val(const Elf64_Dyn* dyn, int64_t tag) {
  for (size_t i = 0; dyn[i].d_tag != DT_NULL; i++) {
    if (dyn[i].d_tag == tag) {
      return dyn[i].d_un.d_val;
    }
  }
  return 0;
}

/*
 * A PIE is linked near VA 0 and mapped at the fixed user base. An image
 * whose lowest PT_LOAD already sits at that base (today's ET_EXEC) keeps
 * bias 0. Every PIE uses the same base; addresses are not randomized.
 */
static uintptr_t main_load_bias(const Elf64_Phdr* phdrs, uint64_t phnum) {
  uintptr_t min_va = ~(uintptr_t)0;
  int saw = 0;
  for (uint64_t i = 0; i < phnum; i++) {
    if (phdrs[i].p_type != PT_LOAD) {
      continue;
    }
    if ((uintptr_t)phdrs[i].p_vaddr < min_va) {
      min_va = (uintptr_t)phdrs[i].p_vaddr;
    }
    saw = 1;
  }
  if (!saw) {
    return 0;
  }
  uintptr_t page = align_down(min_va, PAGE_SIZE);
  if (page < UINT64_C(0x80000000)) {
    return UINT64_C(0x80000000) - page;
  }
  return 0;
}

static const Elf64_Dyn* main_dynamic(const Elf64_Phdr* phdrs, uint64_t phnum,
                                     uintptr_t bias) {
  for (uint64_t i = 0; i < phnum; i++) {
    if (phdrs[i].p_type == PT_DYNAMIC) {
      return (const Elf64_Dyn*)(bias + (uintptr_t)phdrs[i].p_vaddr);
    }
  }
  return 0;
}

static const Elf64_Dyn* dso_dynamic(uintptr_t bias) {
  if (bias == 0) {
    return 0;
  }
  const Elf64_Ehdr* eh = (const Elf64_Ehdr*)bias;
  if (eh->e_ident[0] != ELFMAG0 || eh->e_phoff == 0 || eh->e_phnum == 0) {
    return 0;
  }
  const Elf64_Phdr* phdrs = (const Elf64_Phdr*)(bias + (uintptr_t)eh->e_phoff);
  for (uint16_t i = 0; i < eh->e_phnum; i++) {
    if (phdrs[i].p_type == PT_DYNAMIC) {
      return (const Elf64_Dyn*)(bias + (uintptr_t)phdrs[i].p_vaddr);
    }
  }
  return 0;
}

static void run_ctors(const Elf64_Dyn* dyn, uintptr_t bias, int preinit) {
  if (dyn == 0) {
    return;
  }
  if (preinit) {
    Elf64_Xword arr = dyn_val(dyn, DT_PREINIT_ARRAY);
    Elf64_Xword sz = dyn_val(dyn, DT_PREINIT_ARRAYSZ);
    if (arr != 0 && sz != 0) {
      InitFn* fns = (InitFn*)(bias + (uintptr_t)arr);
      size_t n = (size_t)sz / sizeof(InitFn);
      for (size_t i = 0; i < n; i++) {
        if (fns[i] != 0) {
          fns[i]();
        }
      }
    }
  }
  Elf64_Xword init = dyn_val(dyn, DT_INIT);
  if (init != 0) {
    InitFn fn = (InitFn)(bias + (uintptr_t)init);
    fn();
  }
  Elf64_Xword arr = dyn_val(dyn, DT_INIT_ARRAY);
  Elf64_Xword sz = dyn_val(dyn, DT_INIT_ARRAYSZ);
  if (arr != 0 && sz != 0) {
    InitFn* fns = (InitFn*)(bias + (uintptr_t)arr);
    size_t n = (size_t)sz / sizeof(InitFn);
    for (size_t i = 0; i < n; i++) {
      if (fns[i] != 0) {
        fns[i]();
      }
    }
  }
}

static uint32_t gnu_hash(const char* name) {
  uint32_t h = 5381;
  while (*name != '\0') {
    h = (h << 5) + h + (uint8_t)*name++;
  }
  return h;
}

struct GnuHashHdr {
  uint32_t nbuckets;
  uint32_t symoffset;
  uint32_t bloom_size;
  uint32_t bloom_shift;
};

/* Defined dynamic symbol |name| in |obj|, or 0 if missing. */
static const Elf64_Sym* lookup_def(const struct Object* obj, const char* name) {
  const Elf64_Dyn* dyn = obj->dyn;
  if (dyn == 0) {
    return 0;
  }
  Elf64_Xword sym_va = dyn_val(dyn, DT_SYMTAB);
  Elf64_Xword str_va = dyn_val(dyn, DT_STRTAB);
  if (sym_va == 0 || str_va == 0) {
    return 0;
  }
  const Elf64_Sym* syms =
      (const Elf64_Sym*)(obj->bias + (uintptr_t)sym_va);
  const char* strtab = (const char*)(obj->bias + (uintptr_t)str_va);
  Elf64_Xword gnu_va = dyn_val(dyn, DT_GNU_HASH);
  if (gnu_va != 0) {
    const uint8_t* hash_base =
        (const uint8_t*)(obj->bias + (uintptr_t)gnu_va);
    const struct GnuHashHdr* hdr = (const struct GnuHashHdr*)hash_base;
    if (hdr->nbuckets == 0 || hdr->bloom_size == 0 || hdr->bloom_shift >= 32) {
      return 0;
    }
    uint32_t h = gnu_hash(name);
    const uint64_t* bloom =
        (const uint64_t*)(hash_base + sizeof(struct GnuHashHdr));
    uint64_t bits = (UINT64_C(1) << (h % 64)) |
                    (UINT64_C(1) << ((h >> hdr->bloom_shift) % 64));
    size_t bloom_idx = (h / 64) % hdr->bloom_size;
    if ((bloom[bloom_idx] & bits) == bits) {
      const uint32_t* buckets =
          (const uint32_t*)(bloom + hdr->bloom_size);
      uint32_t idx = buckets[h % hdr->nbuckets];
      if (idx != 0 && idx >= hdr->symoffset) {
        const uint32_t* chains = buckets + hdr->nbuckets;
        for (;;) {
          const Elf64_Sym* sym = &syms[idx];
          uint32_t chain = chains[idx - hdr->symoffset];
          if ((chain | 1u) == (h | 1u) &&
              str_eq(name, strtab + sym->st_name)) {
            if (sym->st_shndx == SHN_UNDEF) {
              return 0;
            }
            return sym;
          }
          if ((chain & 1u) != 0) {
            break;
          }
          idx++;
        }
      }
    }
    /* GNU hash indexes the searchable definitions. DaveCC puts undefined
     * symbols before symoffset. A miss is final for this object; continue
     * interposition in the next object, not with a second dynsym walk. */
    return 0;
  }
  /* Legacy objects without DT_GNU_HASH still need the linear lookup. */
  Elf64_Xword syment = dyn_val(dyn, DT_SYMENT);
  if (syment == 0) {
    syment = sizeof(Elf64_Sym);
  }
  size_t nsyms = 0;
  if (str_va > sym_va && syment != 0) {
    nsyms = (size_t)(str_va - sym_va) / (size_t)syment;
  }
  /* fido/protobuf dynsym is >64K; an old cap skipped high JUMP_SLOTs and
   * left GOT entries aimed at the lazy PLT resolver (null on DaveOS). */
  if (nsyms > (1u << 20)) {
    nsyms = (1u << 20);
  }
  linear_probes += nsyms;
  for (size_t i = 0; i < nsyms; i++) {
    if (syms[i].st_shndx == SHN_UNDEF) {
      continue;
    }
    if (str_eq(name, strtab + syms[i].st_name)) {
      linear_probes -= nsyms - i - 1;
      return &syms[i];
    }
  }
  return 0;
}

/* Address of a defined symbol in |obj|, or 0 if missing. */
static uintptr_t lookup_in(const struct Object* obj, const char* name) {
  const Elf64_Sym* sym = lookup_def(obj, name);
  return sym != 0 ? obj->bias + (uintptr_t)sym->st_value : 0;
}

#ifndef ELF64_ST_TYPE
#define ELF64_ST_TYPE(info) ((info) & 0xf)
#endif
#ifndef STT_TLS
#define STT_TLS 6
#endif
#ifndef R_AARCH64_TLS_DTPMOD64
#define R_AARCH64_TLS_DTPMOD64 1028
#endif
#ifndef R_AARCH64_TLS_DTPREL64
#define R_AARCH64_TLS_DTPREL64 1029
#endif

/*
 * Find a TLS symbol by name: main first, then the rest, the same order as
 * find_symbol. module is the object's id (index in g_objs, plus one).
 */
static int find_tls_def(const char* name, size_t* module_out,
                        uint64_t* value_out) {
  for (int pass = 0; pass < 2; pass++) {
    for (size_t i = 0; i < g_nobjs; i++) {
      if ((pass == 0) != (g_objs[i].is_main != 0)) {
        continue;
      }
      const Elf64_Sym* sym = lookup_def(&g_objs[i], name);
      if (sym != 0 && ELF64_ST_TYPE(sym->st_info) == STT_TLS) {
        *module_out = i + 1;
        *value_out = sym->st_value;
        return 0;
      }
    }
  }
  return -1;
}

/*
 * Resolve the (module, offset) a TLS relocation refers to. symi == 0 means
 * the object's own local TLS symbol (the addend carries the offset).
 */
static int tls_ref(const struct Object* obj, const Elf64_Sym* syms,
                   const char* strtab, size_t nsyms, uint32_t symi,
                   size_t* module_out, uint64_t* value_out) {
  if (symi == 0) {
    *module_out = (size_t)(obj - g_objs) + 1;
    *value_out = 0;
    return 0;
  }
  if (syms == 0 || strtab == 0 || (size_t)symi >= nsyms) {
    return -1;
  }
  const char* name = strtab + syms[symi].st_name;
  if (find_tls_def(name, module_out, value_out) == 0) {
    return 0;
  }
  if (ELF64_ST_BIND(syms[symi].st_info) == STB_WEAK) {
    *module_out = 0;
    *value_out = 0;
    return 0;
  }
  static const char pre[] = "ld-daveos: undefined TLS symbol ";
  (void)syscall(SYS_write, 2L, (long)pre, (long)(sizeof(pre) - 1));
  (void)syscall(SYS_write, 2L, (long)name, (long)str_len(name));
  (void)syscall(SYS_write, 2L, (long)"\n", 1L);
  return -1;
}

/*
 * __tls_get_addr for general-dynamic code (DaveCC's non-local-exec model).
 * ti = { module, offset } as in the GOT pair written by apply_rela.
 */
static uintptr_t dave_tls_get_addr(const uint64_t* ti) {
  uintptr_t tp;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
  size_t module = (size_t)ti[0];
  if (module == 0 || module > g_nobjs) {
    return 0;
  }
  return tp + TLS_TCB_SIZE + g_objs[module - 1].tls_off + (uintptr_t)ti[1];
}

static uintptr_t find_symbol(const char* name) {
  /* The loader provides __tls_get_addr; DSOs and main must not define it. */
  if (str_eq(name, "__tls_get_addr")) {
    return (uintptr_t)&dave_tls_get_addr;
  }
  /* Main first so CRT in the executable wins for libcdaveos. */
  for (size_t i = 0; i < g_nobjs; i++) {
    if (g_objs[i].is_main) {
      uintptr_t a = lookup_in(&g_objs[i], name);
      if (a != 0) {
        return a;
      }
    }
  }
  for (size_t i = 0; i < g_nobjs; i++) {
    if (g_objs[i].is_main) {
      continue;
    }
    uintptr_t a = lookup_in(&g_objs[i], name);
    if (a != 0) {
      return a;
    }
  }
  return 0;
}

static int apply_rela(const Elf64_Rela* r, uintptr_t bias, const Elf64_Sym* syms,
                      const char* strtab, size_t nsyms,
                      const struct Object* obj) {
  uint32_t type = ELF64_R_TYPE(r->r_info);
  uint32_t symi = (uint32_t)ELF64_R_SYM(r->r_info);
  uint64_t* place = (uint64_t*)(bias + (uintptr_t)r->r_offset);
  if (type == R_AARCH64_RELATIVE) {
    *place = bias + (uint64_t)r->r_addend;
    return 0;
  }
  if (type == R_AARCH64_TLS_DTPMOD64 || type == R_AARCH64_TLS_DTPREL64 ||
      type == R_AARCH64_TLS_TPREL64) {
    size_t module = 0;
    uint64_t value = 0;
    if (tls_ref(obj, syms, strtab, nsyms, symi, &module, &value) != 0) {
      return -1;
    }
    if (type == R_AARCH64_TLS_DTPMOD64) {
      *place = (uint64_t)module;
    } else if (type == R_AARCH64_TLS_DTPREL64) {
      *place = value + (uint64_t)r->r_addend;
    } else {
      /* Initial-exec: TP-relative offset. */
      uint64_t base = module != 0 ? g_objs[module - 1].tls_off : 0;
      *place = (uint64_t)TLS_TCB_SIZE + base + value + (uint64_t)r->r_addend;
    }
    return 0;
  }
  if (type == R_AARCH64_GLOB_DAT || type == R_AARCH64_ABS64 ||
      type == R_AARCH64_JUMP_SLOT) {
    if (syms == 0 || strtab == 0) {
      return -1;
    }
    /* Poison/missing dynsym index from older daveld (0xffffffff or 0). */
    if (symi == 0 || (size_t)symi >= nsyms) {
      if (type == R_AARCH64_JUMP_SLOT) {
        /* Leave existing GOT contents; do not fail the whole image. */
        return 0;
      }
      return -1;
    }
    const Elf64_Sym* sym = &syms[symi];
    const char* name = strtab + sym->st_name;
    /* Main is first in the search order. Its own definitions need no
     * name lookup (which would fault in much of .dynstr). DSOs must
     * still search main first, even for symbols they define themselves. */
    uintptr_t addr = obj->is_main && sym->st_shndx != SHN_UNDEF
                         ? bias + (uintptr_t)sym->st_value
                         : find_symbol(name);
    if (addr == 0) {
      if (sym->st_shndx != SHN_UNDEF) {
        addr = bias + (uintptr_t)sym->st_value;
      } else if (ELF64_ST_BIND(sym->st_info) != STB_WEAK) {
        static const char pre[] = "ld-daveos: undefined symbol ";
        (void)syscall(SYS_write, 2L, (long)pre, (long)(sizeof(pre) - 1));
        (void)syscall(SYS_write, 2L, (long)name, (long)str_len(name));
        (void)syscall(SYS_write, 2L, (long)"\n", 1L);
        return -1;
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

static int relocate_object(const struct Object* obj) {
  const Elf64_Dyn* dyn = obj->dyn;
  if (dyn == 0) {
    return 0;
  }
  uintptr_t bias = obj->bias;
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
  const Elf64_Sym* syms =
      sym_va != 0 ? (const Elf64_Sym*)(bias + (uintptr_t)sym_va) : 0;
  const char* strtab =
      str_va != 0 ? (const char*)(bias + (uintptr_t)str_va) : 0;
  size_t nsyms = 0;
  if (sym_va != 0 && str_va > sym_va) {
    nsyms = (size_t)(str_va - sym_va) / sizeof(Elf64_Sym);
  }
  if (nsyms > (1u << 20)) {
    nsyms = (1u << 20);
  }

  if (rela_va != 0 && rela_sz != 0) {
    const Elf64_Rela* rela = (const Elf64_Rela*)(bias + (uintptr_t)rela_va);
    size_t n = (size_t)(rela_sz / rela_ent);
    for (size_t i = 0; i < n; i++) {
      if (apply_rela(&rela[i], bias, syms, strtab, nsyms, obj) != 0) {
        return -1;
      }
    }
  }
  if (jmprel != 0 && pltrelsz != 0) {
    const Elf64_Rela* rela = (const Elf64_Rela*)(bias + (uintptr_t)jmprel);
    size_t n = (size_t)(pltrelsz / sizeof(Elf64_Rela));
    for (size_t i = 0; i < n; i++) {
      if (apply_rela(&rela[i], bias, syms, strtab, nsyms, obj) != 0) {
        return -1;
      }
    }
  }
  return 0;
}

static int prot_for_phdr(uint32_t p_flags) {
  int prot = 0;
  if (p_flags & PF_R) {
    prot |= PROT_READ;
  }
  if (p_flags & PF_W) {
    prot |= PROT_WRITE;
  }
  if (p_flags & PF_X) {
    prot |= PROT_EXEC;
  }
  if (prot == 0) {
    prot = PROT_READ;
  }
  return prot;
}

/* Map whole image span once (avoids MAP_FIXED clobbering overlap pages). */
static int map_loads(const uint8_t* file, size_t file_len, uintptr_t bias,
                     uintptr_t* map_start_out, uintptr_t* map_end_out) {
  const Elf64_Ehdr* eh = (const Elf64_Ehdr*)file;
  const Elf64_Phdr* ph =
      (const Elf64_Phdr*)(file + (size_t)eh->e_phoff);
  uintptr_t mn = 0;
  uintptr_t mx = 0;
  int any = 0;
  for (uint16_t i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD || ph[i].p_memsz == 0) {
      continue;
    }
    uintptr_t lo = bias + (uintptr_t)ph[i].p_vaddr;
    uintptr_t hi = lo + (uintptr_t)ph[i].p_memsz;
    if (!any || lo < mn) {
      mn = lo;
    }
    if (!any || hi > mx) {
      mx = hi;
    }
    any = 1;
  }
  if (!any) {
    return -1;
  }
  uintptr_t page_lo = align_down(mn, PAGE_SIZE);
  uintptr_t page_hi = align_up(mx, PAGE_SIZE);
  *map_start_out = page_lo;
  *map_end_out = page_hi;
  size_t map_len = (size_t)(page_hi - page_lo);
  long m = syscall(SYS_mmap, (long)page_lo, (long)map_len,
                   PROT_READ | PROT_WRITE,
                   MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, (long)-1,
                   (long)0);
  if (sys_is_err(m)) {
    return -1;
  }
  for (uint16_t i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD || ph[i].p_memsz == 0) {
      continue;
    }
    uintptr_t seg = bias + (uintptr_t)ph[i].p_vaddr;
    uintptr_t file_hi = seg + (uintptr_t)ph[i].p_filesz;
    if (ph[i].p_filesz > 0) {
      size_t off = (size_t)ph[i].p_offset;
      size_t n = (size_t)ph[i].p_filesz;
      if (off + n > file_len) {
        return -1;
      }
      mem_cpy((void*)seg, file + off, n);
    }
    if (ph[i].p_memsz > ph[i].p_filesz) {
      mem_set((void*)file_hi, 0,
              (size_t)(ph[i].p_memsz - ph[i].p_filesz));
    }
  }
  return 0;
}

static int mprotect_loads(const uint8_t* file, uintptr_t bias) {
  const Elf64_Ehdr* eh = (const Elf64_Ehdr*)file;
  const Elf64_Phdr* ph =
      (const Elf64_Phdr*)(file + (size_t)eh->e_phoff);
  for (uint16_t i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD || ph[i].p_memsz == 0) {
      continue;
    }
    uintptr_t seg = bias + (uintptr_t)ph[i].p_vaddr;
    uintptr_t page_lo = align_down(seg, PAGE_SIZE);
    uintptr_t page_hi = align_up(seg + (uintptr_t)ph[i].p_memsz, PAGE_SIZE);
    int prot = prot_for_phdr(ph[i].p_flags);
    /* Writable segments stay RW; others drop write after reloc. */
    if ((ph[i].p_flags & PF_W) == 0 && (prot & PROT_WRITE) != 0) {
      prot &= ~PROT_WRITE;
    }
    long rc = syscall(SYS_mprotect, (long)page_lo,
                      (long)(page_hi - page_lo), prot);
    if (sys_is_err(rc)) {
      return -1;
    }
  }
  return 0;
}

static int read_file(const char* path, uint8_t** out, size_t* out_len) {
  long fd = syscall(SYS_openat, (long)AT_FDCWD, (long)path, (long)O_RDONLY, 0);
  if (sys_is_err(fd)) {
    return -1;
  }
  long end = syscall(SYS_lseek, fd, (long)0, (long)SEEK_END);
  if (sys_is_err(end) || end <= 0) {
    (void)syscall(SYS_close, fd);
    return -1;
  }
  if (sys_is_err(syscall(SYS_lseek, fd, (long)0, (long)SEEK_SET))) {
    (void)syscall(SYS_close, fd);
    return -1;
  }
  size_t sz = (size_t)end;
  long buf = syscall(SYS_mmap, (long)0, (long)align_up(sz, PAGE_SIZE),
                     PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                     (long)-1, (long)0);
  if (sys_is_err(buf)) {
    (void)syscall(SYS_close, fd);
    return -1;
  }
  size_t got = 0;
  while (got < sz) {
    long n = syscall(SYS_read, fd, (long)((uint8_t*)buf + got),
                     (long)(sz - got));
    if (n <= 0) {
      (void)syscall(SYS_munmap, buf, (long)align_up(sz, PAGE_SIZE));
      (void)syscall(SYS_close, fd);
      return -1;
    }
    got += (size_t)n;
  }
  (void)syscall(SYS_close, fd);
  *out = (uint8_t*)(uintptr_t)buf;
  *out_len = sz;
  return 0;
}

static struct Object* find_by_name(const char* name) {
  const char* base = name;
  for (const char* s = name; *s != '\0'; s++) {
    if (*s == '/') {
      base = s + 1;
    }
  }
  for (size_t i = 0; i < g_nobjs; i++) {
    if (str_eq(g_objs[i].name, base)) {
      return &g_objs[i];
    }
  }
  return 0;
}

static int load_needed_from(const Elf64_Dyn* dyn, uintptr_t str_bias);

/* Remember PT_TLS of an object. bias maps the ELF's link VAs to memory. */
static void record_tls(struct Object* obj, const Elf64_Phdr* ph, uint16_t phnum,
                       uintptr_t bias) {
  for (uint16_t i = 0; i < phnum; i++) {
    if (ph[i].p_type != PT_TLS) {
      continue;
    }
    obj->tls_src = (const uint8_t*)(bias + (uintptr_t)ph[i].p_vaddr);
    obj->tls_filesz = (size_t)ph[i].p_filesz;
    obj->tls_memsz = (size_t)ph[i].p_memsz;
    obj->tls_align = (size_t)ph[i].p_align;
    return;
  }
}

/*
 * Build one static TLS block for every object with PT_TLS and install it
 * as this thread's TP. Layout: objects in g_objs order (main first), each
 * at the next offset that satisfies its alignment, all after TP+16.
 *
 * Only done when some object has TLS; otherwise the kernel's TP stays.
 * Local-exec code in a DSO still assumes offset 0 (see libcdaveos notes),
 * so a DSO with TLS next to a main with TLS overlaps the main until the
 * DSO is built initial-exec.
 */
static int setup_static_tls(void) {
  size_t off = 0;
  int any = 0;
  for (size_t i = 0; i < g_nobjs; i++) {
    struct Object* o = &g_objs[i];
    o->tls_off = 0;
    if (o->tls_memsz == 0) {
      continue;
    }
    size_t align = o->tls_align > TLS_TCB_SIZE ? o->tls_align : TLS_TCB_SIZE;
    /* Block base is TP + align_up(16, A) (ELF TLS ABI). The linker's local
     * exec offsets for the main program use the same base. */
    size_t pos = (size_t)align_up(TLS_TCB_SIZE + off, align) - TLS_TCB_SIZE;
    o->tls_off = pos;
    off = pos + o->tls_memsz;
    any = 1;
  }
  if (!any) {
    return 0;
  }
  size_t block = (size_t)align_up(TLS_TCB_SIZE + off, PAGE_SIZE);
  long m = syscall(SYS_mmap, (long)0, (long)block, (long)(PROT_READ | PROT_WRITE),
                   (long)(MAP_PRIVATE | MAP_ANONYMOUS), (long)-1, (long)0);
  if (sys_is_err(m)) {
    return -1;
  }
  uint8_t* tp = (uint8_t*)(uintptr_t)m;
  /* Initial image, laid out from TP+16 like the block itself. The kernel
   * copies it into every new thread's block. */
  long mi = syscall(SYS_mmap, (long)0, (long)align_up(off, PAGE_SIZE),
                    (long)(PROT_READ | PROT_WRITE),
                    (long)(MAP_PRIVATE | MAP_ANONYMOUS), (long)-1, (long)0);
  if (sys_is_err(mi)) {
    return -1;
  }
  uint8_t* img = (uint8_t*)(uintptr_t)mi;
  for (size_t i = 0; i < g_nobjs; i++) {
    const struct Object* o = &g_objs[i];
    if (o->tls_memsz == 0) {
      continue;
    }
    mem_cpy(tp + TLS_TCB_SIZE + o->tls_off, o->tls_src, o->tls_filesz);
    mem_cpy(img + o->tls_off, o->tls_src, o->tls_filesz);
  }
  /* Kernel threads get TLS blocks sized from the process; give it the span
   * and the image to start from. */
  if (sys_is_err(syscall(DAVEOS_SYS_SET_TP, (long)(uintptr_t)tp, (long)off,
                         (long)(uintptr_t)img))) {
    return -1;
  }
  return 0;
}

static int load_dso(const char* path) {
  const char* base = path;
  for (const char* s = path; *s != '\0'; s++) {
    if (*s == '/') {
      base = s + 1;
    }
  }
  if (find_by_name(base) != 0) {
    return 0;
  }
  if (g_nobjs >= kMaxObjects) {
    return -1;
  }

  uint8_t* file = 0;
  size_t file_len = 0;
  if (read_file(path, &file, &file_len) != 0) {
    return -1;
  }
  if (file_len < sizeof(Elf64_Ehdr) || file[0] != ELFMAG0) {
    (void)syscall(SYS_munmap, (long)file,
                  (long)align_up(file_len, PAGE_SIZE));
    return -1;
  }
  const Elf64_Ehdr* eh = (const Elf64_Ehdr*)file;
  uintptr_t min_va = 0;
  uintptr_t max_va = 0;
  int any = 0;
  const Elf64_Phdr* ph =
      (const Elf64_Phdr*)(file + (size_t)eh->e_phoff);
  for (uint16_t i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD || ph[i].p_memsz == 0) {
      continue;
    }
    uintptr_t lo = (uintptr_t)ph[i].p_vaddr;
    uintptr_t hi = lo + (uintptr_t)ph[i].p_memsz;
    if (!any || lo < min_va) {
      min_va = lo;
    }
    if (!any || hi > max_va) {
      max_va = hi;
    }
    any = 1;
  }
  if (!any) {
    (void)syscall(SYS_munmap, (long)file,
                  (long)align_up(file_len, PAGE_SIZE));
    return -1;
  }
  uintptr_t span =
      align_up(max_va, PAGE_SIZE) - align_down(min_va, PAGE_SIZE);
  uintptr_t base_va = align_up(g_dso_next, PAGE_SIZE);
  if (base_va + span > USER_STACK_LIMIT || base_va + span < base_va) {
    (void)syscall(SYS_munmap, (long)file,
                  (long)align_up(file_len, PAGE_SIZE));
    return -1;
  }
  uintptr_t bias = base_va - align_down(min_va, PAGE_SIZE);
  uintptr_t map_start = 0;
  uintptr_t map_end = 0;
  if (map_loads(file, file_len, bias, &map_start, &map_end) != 0) {
    (void)syscall(SYS_munmap, (long)file,
                  (long)align_up(file_len, PAGE_SIZE));
    return -1;
  }
  g_dso_next = map_end;

  struct Object* obj = &g_objs[g_nobjs++];
  mem_set(obj, 0, sizeof(*obj));
  size_t nlen = str_len(base);
  if (nlen >= kMaxName) {
    nlen = kMaxName - 1;
  }
  mem_cpy(obj->name, base, nlen);
  obj->name[nlen] = '\0';
  obj->bias = bias;
  obj->map_start = map_start;
  obj->map_end = map_end;
  obj->dyn = dso_dynamic(bias);
  obj->is_main = 0;
  record_tls(obj, ph, eh->e_phnum, bias);
  (void)syscall(DAVEOS_SYS_DLREGISTER, (long)path, (long)bias,
                (long)map_start, (long)map_end);

  (void)syscall(SYS_munmap, (long)file,
                (long)align_up(file_len, PAGE_SIZE));

  /* Recurse into this DSO's DT_NEEDED before returning. */
  if (obj->dyn != 0 && load_needed_from(obj->dyn, bias) != 0) {
    return -1;
  }
  return 0;
}

/*
 * mprotect after relocate: use mapped ELF header at bias (ET_DYN with
 * min VA 0) or the object's recorded dyn. We stored map before dropping
 * write — call this after relocate with image at bias.
 */
static int finalize_perms(const struct Object* obj) {
  if (obj->is_main || obj->bias == 0) {
    return 0;
  }
  return mprotect_loads((const uint8_t*)obj->bias, obj->bias);
}

static int try_load_needed(const char* need) {
  /* Interpreter is already mapped; never load it as a DT_NEEDED. */
  if (str_eq(need, "ld-daveos.so")) {
    return 0;
  }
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
  if (load_dso(path) == 0) {
    return 0;
  }
  path[1] = 'b';
  path[2] = 'i';
  path[3] = 'n';
  path[4] = '/';
  mem_cpy(path + 5, need, nlen + 1);
  return load_dso(path);
}

static int load_needed_from(const Elf64_Dyn* dyn, uintptr_t str_bias) {
  Elf64_Xword str_va = dyn_val(dyn, DT_STRTAB);
  if (str_va == 0) {
    return 0;
  }
  const char* strtab = (const char*)(str_bias + (uintptr_t)str_va);
  for (size_t i = 0; dyn[i].d_tag != DT_NULL; i++) {
    if (dyn[i].d_tag != DT_NEEDED) {
      continue;
    }
    const char* need = strtab + (size_t)dyn[i].d_un.d_val;
    if (try_load_needed(need) != 0) {
      return -1;
    }
  }
  return 0;
}

/* Advance g_dso_next past the interpreter image at AT_BASE. */
static void init_dso_bump(uintptr_t at_base) {
  if (at_base == 0) {
    g_dso_next = UINT64_C(0x90100000);
    return;
  }
  const Elf64_Ehdr* eh = (const Elf64_Ehdr*)at_base;
  if (eh->e_ident[0] != ELFMAG0) {
    g_dso_next = at_base + UINT64_C(0x100000);
    return;
  }
  const Elf64_Phdr* ph =
      (const Elf64_Phdr*)(at_base + (uintptr_t)eh->e_phoff);
  uintptr_t mx = at_base;
  for (uint16_t i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD) {
      continue;
    }
    uintptr_t hi =
        at_base + (uintptr_t)ph[i].p_vaddr + (uintptr_t)ph[i].p_memsz;
    /* Fixed-address ld: p_vaddr is absolute. */
    if (ph[i].p_vaddr >= UINT64_C(0x90000000)) {
      hi = (uintptr_t)ph[i].p_vaddr + (uintptr_t)ph[i].p_memsz;
    }
    if (hi > mx) {
      mx = hi;
    }
  }
  g_dso_next = align_up(mx, PAGE_SIZE);
}

/*
 * Register every loaded object's .eh_frame and .gcc_except_table ranges with
 * libcdaveos's unwinder (__davecc_eh_modules / __davecc_eh_module_count) so
 * C++ exception unwinding works across the main executable and all DSOs.
 */
static void register_eh_modules(void) {
  uintptr_t mods_addr = find_symbol("__davecc_eh_modules");
  uintptr_t cnt_addr = find_symbol("__davecc_eh_module_count");
  if (mods_addr == 0 || cnt_addr == 0) {
    return;
  }
  struct {
    uintptr_t eh_frame_start;
    uintptr_t eh_frame_end;
    uintptr_t gcc_except_table_start;
    uintptr_t gcc_except_table_end;
    uintptr_t arm_exidx_start;
    uintptr_t arm_exidx_end;
  }* mods = (void*)mods_addr;
  size_t* cnt = (size_t*)cnt_addr;
  size_t n = 0;
  for (size_t i = 0; i < g_nobjs && n < 32; i++) {
    const struct Object* obj = &g_objs[i];
    const Elf64_Sym* eh_s = lookup_def(obj, "__eh_frame_start");
    const Elf64_Sym* eh_e = lookup_def(obj, "__eh_frame_end");
    if (eh_s == 0 || eh_e == 0 || eh_s->st_value == 0 ||
        eh_e->st_value <= eh_s->st_value) {
      continue;
    }
    uintptr_t eh_start = obj->bias + (uintptr_t)eh_s->st_value;
    uintptr_t eh_end = obj->bias + (uintptr_t)eh_e->st_value;
    const Elf64_Sym* lsda_s = lookup_def(obj, "__gcc_except_table_start");
    const Elf64_Sym* lsda_e = lookup_def(obj, "__gcc_except_table_end");
    uintptr_t lsda_start = 0;
    uintptr_t lsda_end = 0;
    if (lsda_s != 0 && lsda_e != 0 && lsda_s->st_value != 0 &&
        lsda_e->st_value > lsda_s->st_value) {
      lsda_start = obj->bias + (uintptr_t)lsda_s->st_value;
      lsda_end = obj->bias + (uintptr_t)lsda_e->st_value;
    }
    mods[n].eh_frame_start = eh_start;
    mods[n].eh_frame_end = eh_end;
    mods[n].gcc_except_table_start = lsda_start;
    mods[n].gcc_except_table_end = lsda_end;
    mods[n].arm_exidx_start = 0;
    mods[n].arm_exidx_end = 0;
    n++;
  }
  *cnt = n;
}

uintptr_t ld_main(uintptr_t sp, uintptr_t at_base, uintptr_t at_entry,
                  uintptr_t at_phdr, uint64_t at_phnum) {
  int profile = profile_enabled(sp);
  uint64_t start = profile ? now_us() : 0;
  if (at_phdr == 0 || at_phnum == 0 || at_entry == 0) {
    die_at(__LINE__);
  }
  init_dso_bump(at_base);

  const Elf64_Phdr* phdrs = (const Elf64_Phdr*)at_phdr;
  uintptr_t main_bias = main_load_bias(phdrs, at_phnum);
  const Elf64_Dyn* dyn = main_dynamic(phdrs, at_phnum, main_bias);
  if (dyn == 0) {
    return at_entry;
  }

  /* Register the main. Bias is 0 for a fixed ET_EXEC, nonzero for a PIE. */
  if (g_nobjs >= kMaxObjects) {
    die_at(__LINE__);
  }
  struct Object* main_obj = &g_objs[g_nobjs++];
  mem_set(main_obj, 0, sizeof(*main_obj));
  main_obj->name[0] = 'm';
  main_obj->name[1] = 'a';
  main_obj->name[2] = 'i';
  main_obj->name[3] = 'n';
  main_obj->name[4] = '\0';
  main_obj->bias = main_bias;
  main_obj->dyn = dyn;
  main_obj->is_main = 1;
  record_tls(main_obj, phdrs, (uint16_t)at_phnum, main_bias);

  if (load_needed_from(dyn, main_bias) != 0) {
    die_at(__LINE__);
  }
  if (setup_static_tls() != 0) {
    die_at(__LINE__);
  }
  uint64_t loaded = profile ? now_us() : 0;
  struct DaveOsExecProfile before_reloc, after_reloc, before_ctors, after_ctors;
  int trace_text = profile && text_stats(&before_reloc, 0);

  /* Relocate DSOs first (deps), then main. */
  for (size_t i = 0; i < g_nobjs; i++) {
    if (g_objs[i].is_main) {
      continue;
    }
    if (relocate_object(&g_objs[i]) != 0) {
      die_at(__LINE__);
    }
  }
  if (relocate_object(main_obj) != 0) {
    die_at(__LINE__);
  }
  uint64_t relocated = profile ? now_us() : 0;
  trace_text = trace_text && text_stats(&after_reloc, 0);

  for (size_t i = 0; i < g_nobjs; i++) {
    if (g_objs[i].is_main) {
      continue;
    }
    if (finalize_perms(&g_objs[i]) != 0) {
      die_at(__LINE__);
    }
  }

  register_eh_modules();
  uint64_t prepared = profile ? now_us() : 0;
  struct DaveOsExecProfile before_prefault, after_prefault;
  int trace_prefault = profile && text_stats(&before_prefault, 0);
  {
    uintptr_t map_start = main_bias;
    if (map_start == 0) {
      uintptr_t lo = 0;
      int any = 0;
      for (uint64_t i = 0; i < at_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_memsz == 0) {
          continue;
        }
        uintptr_t seg = (uintptr_t)phdrs[i].p_vaddr;
        if (!any || seg < lo) {
          lo = seg;
          any = 1;
        }
      }
      map_start = any ? lo : 0;
    }
    if (map_start != 0) {
      const uintptr_t* stack = (const uintptr_t*)sp;
      const char* argv0 = stack[0] != 0 ? (const char*)stack[1] : 0;
      prefault_touchmap(map_start, argv0);
    }
  }
  uint64_t prefaulted = profile ? now_us() : 0;
  trace_prefault = trace_prefault && text_stats(&after_prefault, 0);
  trace_text = trace_text && text_stats(&before_ctors, 0);

  /*
   * Run constructors for every object, including the main executable.
   * Dynamically linked DaveOS binaries reach _start via this loader; CRT
   * does not re-run the main .init_array, so ABSL flag registrars and other
   * static constructors live or die here.  (TcParse tables are now emitted
   * as link-time DATA by DaveCC, so they no longer depend on these ctors.)
   */
  for (size_t i = 0; i < g_nobjs; i++) {
    run_ctors(g_objs[i].dyn, g_objs[i].bias, 0);
  }
  if (profile) {
    uint64_t done = now_us();
    /* profile==2 keeps counters for the program (AdAstra phase fills). */
    trace_text = trace_text && text_stats(&after_ctors, profile != 2);
    char buf[256];
    char* end = append_stat(buf, "ld: us deps+tls=", loaded - start);
    end = append_stat(end, " reloc=", relocated - loaded);
    end = append_stat(end, " perms+eh=", prepared - relocated);
    end = append_stat(end, " prefault=", prefaulted - prepared);
    end = append_stat(end, " ctors=", done - prefaulted);
    end = append_stat(end, " linear_probes=", linear_probes);
    *end++ = '\n';
    (void)syscall(SYS_write, 2L, (long)buf, (long)(end - buf));
    if (trace_prefault && after_prefault.fills != before_prefault.fills) {
      report_text("ld: prefault fills=", &before_prefault, &after_prefault);
    }
    if (trace_text && after_ctors.fills != before_ctors.fills) {
      report_text("ld: reloc fills=", &before_reloc, &after_reloc);
      report_text("ld: ctors fills=", &before_ctors, &after_ctors);
    }
    if (profile == 2) {
      end = append_stat(buf, "ld: handoff_us=", now_us());
      *end++ = '\n';
      (void)syscall(SYS_write, 2L, (long)buf, (long)(end - buf));
    }
  }
  return at_entry;
}
