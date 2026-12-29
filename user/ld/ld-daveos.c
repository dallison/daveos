/*
 * /lib/ld-daveos.so — freestanding userland dynamic linker.
 *
 * Kernel mapped the executable and this interpreter and left
 * argc/argv/envp/auxv on the stack. We map DT_NEEDED DSOs ourselves
 * (open/mmap), relocate them and the main, mprotect final perms, run
 * constructors, then return AT_ENTRY to the asm trampoline.
 *
 * Afterwards the loader stays mapped and serves dlopen, dlsym, dlclose,
 * dladdr and dl_iterate_phdr through the table in davecc_rtld.h. The kernel
 * has its own loader for statically linked programs, which have no
 * interpreter.
 */
#include <davecc_daveos_syscalls.h>
#include <davecc/linux/aarch64/syscall_numbers.h>
#include <davecc_rtld.h>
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
#ifndef DT_RPATH
#define DT_RPATH 15
#endif
#ifndef DT_RUNPATH
#define DT_RUNPATH 29
#endif
#ifndef DT_GNU_HASH
#define DT_GNU_HASH 0x6ffffef5
#endif
#ifndef DT_SONAME
#define DT_SONAME 14
#endif
#ifndef DT_SYMBOLIC
#define DT_SYMBOLIC 16
#endif
#ifndef DT_FLAGS
#define DT_FLAGS 30
#endif
#ifndef DT_FINI
#define DT_FINI 13
#endif
#ifndef DT_FINI_ARRAY
#define DT_FINI_ARRAY 26
#endif
#ifndef DT_FINI_ARRAYSZ
#define DT_FINI_ARRAYSZ 28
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
#ifndef R_AARCH64_COPY
#define R_AARCH64_COPY 1024
#endif
#ifndef R_AARCH64_TLSDESC
#define R_AARCH64_TLSDESC 1031
#endif
#ifndef R_AARCH64_IRELATIVE
#define R_AARCH64_IRELATIVE 1032
#endif
#ifndef DT_RELRSZ
#define DT_RELRSZ 35
#endif
#ifndef DT_RELR
#define DT_RELR 36
#endif
#ifndef DT_RELRENT
#define DT_RELRENT 37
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

/* daveld's tags for the address and size of .eh_frame. */
#define DT_DAVECC_EH_FRAME 0x6dcc0001
#define DT_DAVECC_EH_FRAMESZ 0x6dcc0002
#ifndef PT_GNU_EH_FRAME
#define PT_GNU_EH_FRAME 0x6474e550
#endif
#ifndef ELF64_ST_TYPE
#define ELF64_ST_TYPE(info) ((info) & 0xf)
#endif
#ifndef STT_TLS
#define STT_TLS 6
#endif
#ifndef STT_GNU_IFUNC
#define STT_GNU_IFUNC 10
#endif
#ifndef R_AARCH64_TLS_DTPMOD64
#define R_AARCH64_TLS_DTPMOD64 1028
#endif
#ifndef R_AARCH64_TLS_DTPREL64
#define R_AARCH64_TLS_DTPREL64 1029
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 02000000
#endif

typedef void (*InitFn)(void);

enum { kMaxPath = 1024, kMaxError = 512 };

struct Object {
  /* First, so a dlopen handle is also a struct link_map*, as in glibc. */
  struct link_map map;
  uintptr_t bias;      /* 0 for a fixed ET_EXEC main */
  uintptr_t map_start; /* page-aligned span of the PT_LOADs */
  uintptr_t map_end;
  const Elf64_Dyn* dyn; /* runtime VA of DT_DYNAMIC */
  const Elf64_Phdr* phdr;
  size_t phnum;
  /* Dynamic symbol table, located once by read_dynamic. */
  const Elf64_Sym* syms;
  const char* strtab;
  size_t nsyms;
  const uint8_t* gnu_hash;
  char* path;
  size_t path_size;
  const char* name;   /* final component of path */
  const char* soname; /* DT_SONAME, or 0 */
  char* origin;       /* directory of the file, for $ORIGIN */
  size_t origin_size;
  uint64_t dev; /* file identity: one file is loaded once */
  uint64_t ino;
  struct Object** deps; /* DT_NEEDED, in order */
  size_t ndeps;
  size_t deps_cap;
  struct Object** bound; /* others this object's relocations resolved to */
  size_t nbound;
  size_t bound_cap;
  struct Object* root;       /* the dlopen that brought this object in */
  struct Object* scope_next; /* current search list, see build_scope */
  unsigned scope_mark;
  unsigned keep_mark;
  unsigned bound_mark;
  unsigned holds; /* dlopen calls not yet closed */
  int is_main;
  int needs_linux_libc;
  int pinned; /* loaded at startup or RTLD_NODELETE: never unloaded */
  int global; /* visible to every object */
  int symbolic;
  int ctors_run;
  int fini_run;
  int dying; /* being unloaded; no longer found by name */
  size_t init_seq;
  /* PT_TLS. tls_src is the .tdata image. tls_module is the value DTPMOD64
   * relocations store. Startup objects live in the static block at tls_off
   * from TP + TLS_TCB_SIZE; for others tls_node describes the block. */
  const uint8_t* tls_src;
  size_t tls_filesz;
  size_t tls_memsz;
  size_t tls_align;
  size_t tls_off;
  uint64_t tls_module;
  struct TlsNode* tls_node;
  size_t tls_refs; /* running initializers and pending/running destructors */
  int tls_deferred; /* a sweep was prevented by another thread's TLS */
  DaveRtldTlsCallbacks tls_callbacks;
  uintptr_t eh_start;
  uintptr_t eh_end;
};

static struct Object** g_objs; /* load order, which is symbol search order */
static size_t g_nobjs;
static size_t g_objs_cap;
static struct Object* g_scope; /* search list after the global objects */
static unsigned g_mark;
static size_t g_init_seq;
static uintptr_t g_dso_next;
static int g_started; /* startup finished; objects now come from dlopen */
static int g_lazy;    /* RTLD_LAZY: missing functions fail when called */
static const char* g_library_path; /* LD_LIBRARY_PATH, or 0 */
static char g_error[kMaxError];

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

static size_t str_len(const char* s);

static void warn2(const char* what, const char* name) {
  static const char pre[] = "ld-daveos: ";
  (void)syscall(SYS_write, 2L, (long)pre, (long)(sizeof(pre) - 1));
  (void)syscall(SYS_write, 2L, (long)what, (long)str_len(what));
  (void)syscall(SYS_write, 2L, (long)name, (long)str_len(name));
  (void)syscall(SYS_write, 2L, (long)"\n", 1L);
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
static void prefault_touchmap(uintptr_t map_start, uintptr_t map_end,
                             const char* argv0) {
  if (!is_adastra_exec(argv0) || map_end <= map_start) {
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
  uint64_t npages = (uint64_t)((map_end - map_start) / PAGE_SIZE);
  if (n != (long)sizeof(hdr) || hdr.npages == 0 || hdr.nbytes == 0 ||
      hdr.map_start != (uint64_t)map_start || hdr.map_end != (uint64_t)map_end ||
      hdr.npages != npages || hdr.nbytes != (hdr.npages + 7) / 8) {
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


/* Describe a failure; the caller prints it (startup) or returns it to
 * dlerror. The first message wins: outer frames know less. */
static void set_error(const char* a, const char* b, const char* c,
                      const char* d) {
  if (g_error[0] != '\0') {
    return;
  }
  const char* parts[4] = {a, b, c, d};
  size_t n = 0;
  for (int i = 0; i < 4; i++) {
    for (const char* s = parts[i]; s != 0 && *s != '\0'; s++) {
      if (n + 1 < sizeof(g_error)) {
        g_error[n++] = *s;
      }
    }
  }
  g_error[n] = '\0';
}

static uintptr_t thread_pointer(void) {
  uintptr_t tp;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
  return tp;
}

/* ---- Locks ------------------------------------------------------------ */

/* 0 free, 1 held, 2 held with waiters. */
static void lock_acquire(int* word) {
  int seen = 0;
  if (__atomic_compare_exchange_n(word, &seen, 1, 0, __ATOMIC_ACQUIRE,
                                  __ATOMIC_RELAXED)) {
    return;
  }
  while (__atomic_exchange_n(word, 2, __ATOMIC_ACQUIRE) != 0) {
    (void)syscall(SYS_futex, (long)word, 0L /* FUTEX_WAIT */, 2L, 0L, 0L, 0L);
  }
}

static void lock_release(int* word) {
  if (__atomic_exchange_n(word, 0, __ATOMIC_RELEASE) == 2) {
    (void)syscall(SYS_futex, (long)word, 1L /* FUTEX_WAKE */, 1L, 0L, 0L, 0L);
  }
}

/* The loader lock is held while constructors and destructors run, and those
 * may call dlopen, so its owner can take it again. The owner is known by TP
 * rather than thread id: a forked child has the same TP. */
static int g_lock;
static uintptr_t g_lock_owner;
static unsigned g_lock_depth;

/* Guards the object list and TLS holds. Never held across user code: a
 * constructor holding g_lock can start and join a worker which needs TLS
 * or unwinds an exception. Taken after g_lock when both are needed. */
static int g_list_lock;
/* Hand off a last TLS release to the loader's owner, which may itself be
 * joining the releasing thread. Protected by g_list_lock. */
static DaveRtldFinalize g_pending_sweep;
/* Reconsider orphaned holds at the next open/close, never by calling user
 * code inside fork or unmapping an initializer's return address. */
static int g_rescan;
static void sweep(DaveRtldFinalize finalize);

static void loader_lock(void) {
  uintptr_t self = thread_pointer();
  if (__atomic_load_n(&g_lock_owner, __ATOMIC_RELAXED) != self) {
    lock_acquire(&g_lock);
    __atomic_store_n(&g_lock_owner, self, __ATOMIC_RELAXED);
  }
  g_lock_depth++;
}

static void loader_unlock(void) {
  if (g_lock_depth > 1) {
    g_lock_depth--;
    return;
  }
  /* Check the queue and release ownership in one critical section, so
   * rtld_tls_unpin cannot miss us just as we finish. */
  lock_acquire(&g_list_lock);
  while (g_pending_sweep != 0) {
    DaveRtldFinalize finalize = g_pending_sweep;
    g_pending_sweep = 0;
    lock_release(&g_list_lock);
    sweep(finalize);
    lock_acquire(&g_list_lock);
  }
  g_lock_depth = 0;
  __atomic_store_n(&g_lock_owner, (uintptr_t)0, __ATOMIC_RELAXED);
  lock_release(&g_lock);
  lock_release(&g_list_lock);
}

/* ---- Memory (under the loader lock) ------------------------------------ */

static void* map_anon(size_t size) {
  long m = syscall(SYS_mmap, 0L, (long)align_up(size, PAGE_SIZE),
                   (long)(PROT_READ | PROT_WRITE),
                   (long)(MAP_PRIVATE | MAP_ANONYMOUS), -1L, 0L);
  return sys_is_err(m) ? 0 : (void*)(uintptr_t)m;
}

static void unmap(uintptr_t start, size_t size) {
  (void)syscall(SYS_munmap, (long)start, (long)align_up(size, PAGE_SIZE));
}

enum { kMinClass = 4, kMaxClass = 11, kChunk = 16384 };
static void* g_free[kMaxClass + 1];
static uint8_t* g_chunk;
static size_t g_chunk_left;

static int size_class(size_t size) {
  int c = kMinClass;
  while (((size_t)1 << c) < size) {
    c++;
  }
  return c;
}

/* Zeroed memory, or 0. ld_free needs the same size. */
static void* ld_alloc(size_t size) {
  if (size > ((size_t)1 << kMaxClass)) {
    return map_anon(size);
  }
  int c = size_class(size);
  size_t bytes = (size_t)1 << c;
  void* p = g_free[c];
  if (p != 0) {
    g_free[c] = *(void**)p;
  } else {
    if (g_chunk_left < bytes) {
      uint8_t* chunk = (uint8_t*)map_anon(kChunk);
      if (chunk == 0) {
        return 0;
      }
      g_chunk = chunk;
      g_chunk_left = kChunk;
    }
    p = g_chunk;
    g_chunk += bytes;
    g_chunk_left -= bytes;
  }
  mem_set(p, 0, bytes);
  return p;
}

static void ld_free(void* p, size_t size) {
  if (p == 0) {
    return;
  }
  if (size > ((size_t)1 << kMaxClass)) {
    unmap((uintptr_t)p, size);
    return;
  }
  int c = size_class(size);
  *(void**)p = g_free[c];
  g_free[c] = p;
}

static char* copy_string(const char* s, size_t len, size_t* size_out) {
  char* out = (char*)ld_alloc(len + 1);
  if (out != 0) {
    mem_cpy(out, s, len);
    out[len] = '\0';
    *size_out = len + 1;
  }
  return out;
}

static int append_object(struct Object*** list, size_t* count, size_t* cap,
                         struct Object* obj) {
  if (*count == *cap) {
    size_t want = *cap == 0 ? 4 : *cap * 2;
    struct Object** grown =
        (struct Object**)ld_alloc(want * sizeof(struct Object*));
    if (grown == 0) {
      return -1;
    }
    struct Object** old = *list;
    mem_cpy(grown, old, *count * sizeof(struct Object*));
    *list = grown;
    ld_free(old, *cap * sizeof(struct Object*));
    *cap = want;
  }
  (*list)[(*count)++] = obj;
  return 0;
}

/* ---- Objects ----------------------------------------------------------- */

static const char* base_name(const char* path) {
  const char* base = path;
  for (const char* s = path; *s != '\0'; s++) {
    if (*s == '/') {
      base = s + 1;
    }
  }
  return base;
}

/* Record the path, its final component and its directory ("." without one). */
static int set_path(struct Object* obj, const char* path) {
  obj->path = copy_string(path, str_len(path), &obj->path_size);
  if (obj->path == 0) {
    return -1;
  }
  obj->name = base_name(obj->path);
  size_t dir = (size_t)(obj->name - obj->path);
  if (dir == 0) {
    obj->origin = copy_string(".", 1, &obj->origin_size);
  } else {
    obj->origin = copy_string(path, dir > 1 ? dir - 1 : 1, &obj->origin_size);
  }
  return obj->origin != 0 ? 0 : -1;
}

/*
 * The .eh_frame of |obj|. DaveCC images give its address and size in dynamic
 * tags; others have PT_GNU_EH_FRAME, whose header points at the start, and a
 * zero-length record at the end.
 */
static void read_eh_frame(struct Object* obj) {
  Elf64_Xword va = dyn_val(obj->dyn, DT_DAVECC_EH_FRAME);
  if (va != 0) {
    obj->eh_start = obj->bias + (uintptr_t)va;
    obj->eh_end = obj->eh_start +
                  (uintptr_t)dyn_val(obj->dyn, DT_DAVECC_EH_FRAMESZ);
    return;
  }
  for (size_t i = 0; i < obj->phnum; i++) {
    const Elf64_Phdr* ph = &obj->phdr[i];
    if (ph->p_type != PT_GNU_EH_FRAME) {
      continue;
    }
    const uint8_t* hdr = (const uint8_t*)(obj->bias + (uintptr_t)ph->p_vaddr);
    if (hdr[0] != 1 || hdr[1] != 0x1b /* pcrel | sdata4 */) {
      return;
    }
    const uint8_t* start = hdr + 4 + *(const int32_t*)(hdr + 4);
    const uint8_t* p = start;
    for (uint32_t len = *(const uint32_t*)p; len != 0 && len != 0xffffffffu;
         len = *(const uint32_t*)p) {
      p += 4 + len;
    }
    obj->eh_start = (uintptr_t)start;
    obj->eh_end = (uintptr_t)p;
    return;
  }
}

/* Locate the tables every lookup needs, and PT_TLS. */
static void read_dynamic(struct Object* obj) {
  for (size_t i = 0; i < obj->phnum; i++) {
    const Elf64_Phdr* ph = &obj->phdr[i];
    if (ph->p_type == PT_DYNAMIC) {
      obj->dyn = (const Elf64_Dyn*)(obj->bias + (uintptr_t)ph->p_vaddr);
    } else if (ph->p_type == PT_TLS) {
      obj->tls_src = (const uint8_t*)(obj->bias + (uintptr_t)ph->p_vaddr);
      obj->tls_filesz = (size_t)ph->p_filesz;
      obj->tls_memsz = (size_t)ph->p_memsz;
      obj->tls_align = (size_t)ph->p_align;
    }
  }
  if (obj->dyn == 0) {
    return;
  }
  Elf64_Xword sym_va = dyn_val(obj->dyn, DT_SYMTAB);
  Elf64_Xword str_va = dyn_val(obj->dyn, DT_STRTAB);
  Elf64_Xword hash_va = dyn_val(obj->dyn, DT_GNU_HASH);
  if (sym_va != 0 && str_va != 0) {
    obj->syms = (const Elf64_Sym*)(obj->bias + (uintptr_t)sym_va);
    obj->strtab = (const char*)(obj->bias + (uintptr_t)str_va);
    if (str_va > sym_va) {
      obj->nsyms = (size_t)(str_va - sym_va) / sizeof(Elf64_Sym);
    }
  }
  if (hash_va != 0) {
    obj->gnu_hash = (const uint8_t*)(obj->bias + (uintptr_t)hash_va);
  }
  Elf64_Xword soname = dyn_val(obj->dyn, DT_SONAME);
  if (soname != 0 && obj->strtab != 0) {
    obj->soname = obj->strtab + (size_t)soname;
  }
  obj->symbolic = (dyn_val(obj->dyn, DT_FLAGS) & 2 /* DF_SYMBOLIC */) != 0;
  for (size_t i = 0; obj->dyn[i].d_tag != DT_NULL; i++) {
    obj->symbolic |= obj->dyn[i].d_tag == DT_SYMBOLIC;
  }
  read_eh_frame(obj);
  obj->map.l_addr = obj->bias;
  obj->map.l_ld = (Elf64_Dyn*)obj->dyn;
}

/* ---- Symbols ----------------------------------------------------------- */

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
static const Elf64_Sym* lookup_def(const struct Object* obj, const char* name,
                                   uint32_t h) {
  const Elf64_Sym* syms = obj->syms;
  const char* strtab = obj->strtab;
  if (syms == 0) {
    return 0;
  }
  if (obj->gnu_hash != 0) {
    const struct GnuHashHdr* hdr = (const struct GnuHashHdr*)obj->gnu_hash;
    if (hdr->nbuckets == 0 || hdr->bloom_size == 0 || hdr->bloom_shift >= 32) {
      return 0;
    }
    const uint64_t* bloom =
        (const uint64_t*)(obj->gnu_hash + sizeof(struct GnuHashHdr));
    uint64_t bits = (UINT64_C(1) << (h % 64)) |
                    (UINT64_C(1) << ((h >> hdr->bloom_shift) % 64));
    if ((bloom[(h / 64) % hdr->bloom_size] & bits) != bits) {
      return 0;
    }
    const uint32_t* buckets = (const uint32_t*)(bloom + hdr->bloom_size);
    const uint32_t* chains = buckets + hdr->nbuckets;
    uint32_t idx = buckets[h % hdr->nbuckets];
    if (idx == 0 || idx < hdr->symoffset) {
      return 0;
    }
    for (;; idx++) {
      uint32_t chain = chains[idx - hdr->symoffset];
      if ((chain | 1u) == (h | 1u) &&
          str_eq(name, strtab + syms[idx].st_name)) {
        return syms[idx].st_shndx == SHN_UNDEF ? 0 : &syms[idx];
      }
      if ((chain & 1u) != 0) {
        /* GNU hash indexes every definition: a miss is final here. */
        return 0;
      }
    }
  }
  /* Objects without DT_GNU_HASH need the linear lookup. */
  linear_probes += obj->nsyms;
  for (size_t i = 0; i < obj->nsyms; i++) {
    if (syms[i].st_shndx != SHN_UNDEF &&
        ELF64_ST_BIND(syms[i].st_info) != 0 /* STB_LOCAL */ &&
        str_eq(name, strtab + syms[i].st_name)) {
      linear_probes -= obj->nsyms - i - 1;
      return &syms[i];
    }
  }
  return 0;
}

struct Def {
  struct Object* obj;
  const Elf64_Sym* sym;
};

static int def_in(struct Object* obj, const char* name, uint32_t h,
                  struct Def* out) {
  const Elf64_Sym* sym = obj->dying ? 0 : lookup_def(obj, name, h);
  if (sym == 0) {
    return 0;
  }
  out->obj = obj;
  out->sym = sym;
  return 1;
}

/* Same search as find_def, but skip |except| so a COPY relocation can take
 * the DSO definition rather than the executable's own reserved copy. */
static int find_def_except(const char* name, const struct Object* except,
                           struct Def* out) {
  uint32_t h = gnu_hash(name);
  for (size_t i = 0; i < g_nobjs; i++) {
    if (g_objs[i] != except && g_objs[i]->global &&
        def_in(g_objs[i], name, h, out)) {
      return 1;
    }
  }
  for (struct Object* o = g_scope; o != 0; o = o->scope_next) {
    if (o != except && !o->global && def_in(o, name, h, out)) {
      return 1;
    }
  }
  return 0;
}

/* ELF search order: the global objects in load order (the program first),
 * then the group of the dlopen being served. */
static int find_def(const char* name, struct Def* out) {
  uint32_t h = gnu_hash(name);
  for (size_t i = 0; i < g_nobjs; i++) {
    if (g_objs[i]->global && def_in(g_objs[i], name, h, out)) {
      return 1;
    }
  }
  for (struct Object* o = g_scope; o != 0; o = o->scope_next) {
    if (!o->global && def_in(o, name, h, out)) {
      return 1;
    }
  }
  return 0;
}

/* Make g_scope |root| and everything it needs, breadth first. */
static void build_scope(struct Object* root) {
  unsigned mark = ++g_mark;
  g_scope = root;
  if (root == 0) {
    return;
  }
  root->scope_mark = mark;
  root->scope_next = 0;
  struct Object* tail = root;
  for (struct Object* o = root; o != 0; o = o->scope_next) {
    for (size_t i = 0; i < o->ndeps; i++) {
      struct Object* dep = o->deps[i];
      if (dep->scope_mark != mark) {
        dep->scope_mark = mark;
        dep->scope_next = 0;
        tail->scope_next = dep;
        tail = dep;
      }
    }
  }
}

/* ---- Thread-local storage ---------------------------------------------- */

/*
 * Objects loaded at startup share one static block after the TCB, which the
 * kernel copies for each new thread. An object loaded later gets a block per
 * thread, allocated when that thread first touches it.
 *
 * The first word of the TCB points at the thread's vector of those blocks.
 * A module id is an index with a generation above it, so a slot left over
 * from a closed object never matches the object that reuses its index.
 */
struct TlsInit {
  InitFn fn;
  struct Object* owner;
  struct TlsInit* next;
};

struct TlsNode {
  struct TlsNode* next;
  uint64_t module;
  const uint8_t* src;
  size_t filesz;
  size_t memsz;
  size_t align;
  int in_use;
  struct TlsInit* inits;
};

struct TlsVector {
  size_t cap;
  struct {
    uint64_t module;
    uint8_t* block;
    struct TlsInit** next_init;
    size_t refs; /* this thread's share of tls_refs, including active calls */
  } slot[];
};

static struct TlsNode* g_tls_nodes; /* only grows; read without a lock */
static size_t g_tls_static;         /* ids 1..n are startup objects */
static size_t g_tls_count;          /* highest index handed out */
static size_t* g_tls_static_off;    /* by id - 1 */
static struct DaveLinuxStartup g_linux_startup;

static void free_tls_block(uint8_t* block) {
  const uint64_t* head = (const uint64_t*)block - 2;
  unmap((uintptr_t)head[0], (size_t)head[1]);
}

static struct TlsVector* tls_vector(uintptr_t tp, size_t index) {
  struct TlsVector* old = *(struct TlsVector**)tp;
  if (old != 0 && index < old->cap) {
    return old;
  }
  size_t bytes = (size_t)align_up(
      sizeof(struct TlsVector) + (index + 1) * sizeof(old->slot[0]), PAGE_SIZE);
  struct TlsVector* grown = (struct TlsVector*)map_anon(bytes);
  if (grown == 0) {
    return 0;
  }
  if (old != 0) {
    mem_cpy(grown->slot, old->slot, old->cap * sizeof(old->slot[0]));
  }
  grown->cap = (bytes - sizeof(struct TlsVector)) / sizeof(old->slot[0]);
  *(struct TlsVector**)tp = grown;
  if (old != 0) {
    unmap((uintptr_t)old,
          sizeof(struct TlsVector) + old->cap * sizeof(old->slot[0]));
  }
  return grown;
}

/* The slot points to the next initializer link, not into the growable
 * vector. A later TU may register after a constructor has already touched
 * this module. Clear the cursor during construction: recursive TLS accesses
 * must see the published block without restarting or advancing the walk. */
static void tls_initialize(uintptr_t tp, size_t index) {
  struct TlsVector* vector = *(struct TlsVector**)tp;
  struct TlsInit** cursor = vector->slot[index].next_init;
  if (cursor == 0 || __atomic_load_n(cursor, __ATOMIC_ACQUIRE) == 0) {
    return;
  }
  vector->slot[index].next_init = 0;
  lock_acquire(&g_list_lock);
  struct Object* owner = (*cursor)->owner;
  vector->slot[index].refs++;
  owner->tls_refs++;
  lock_release(&g_list_lock);
  struct TlsInit* init;
  while ((init = __atomic_load_n(cursor, __ATOMIC_ACQUIRE)) != 0) {
    init->fn();
    cursor = &init->next;
  }
  /* A nested dlopen or access to another module can move the vector. */
  vector = *(struct TlsVector**)tp;
  vector->slot[index].next_init = cursor;
  lock_acquire(&g_list_lock);
  vector->slot[index].refs--;
  if (--owner->tls_refs == 0 && owner->tls_deferred) {
    g_rescan = 1;
  }
  lock_release(&g_list_lock);
}

/* Allocate and publish before running any C++ code. The allocator itself
 * uses only mmap, since the caller may be inside malloc. */
static uint8_t* tls_allocate(uint64_t module, uintptr_t tp) {
  struct TlsNode* node =
      __atomic_load_n(&g_tls_nodes, __ATOMIC_ACQUIRE);
  while (node != 0 &&
         __atomic_load_n(&node->module, __ATOMIC_ACQUIRE) != module) {
    node = node->next;
  }
  if (node == 0) {
    warn2("access to a thread-local variable of a closed library", "");
    die(127);
  }
  size_t index = (size_t)(uint32_t)module - g_tls_static - 1;
  struct TlsVector* vector = tls_vector(tp, index);
  size_t align = node->align > 16 ? node->align : 16;
  size_t size = align_up(16 + (align - 16) + node->memsz + 16, PAGE_SIZE);
  uint8_t* map = vector != 0 ? (uint8_t*)map_anon(size) : 0;
  if (map == 0) {
    warn2("out of memory for thread-local storage", "");
    die(127);
  }
  uint8_t* block = (uint8_t*)align_up((uintptr_t)map + 16, align);
  ((uint64_t*)block)[-2] = (uint64_t)(uintptr_t)map;
  ((uint64_t*)block)[-1] = (uint64_t)size;
  mem_cpy(block, node->src, node->filesz);
  if (vector->slot[index].block != 0) {
    free_tls_block(vector->slot[index].block);
  }
  vector->slot[index].block = block;
  vector->slot[index].module = module;
  vector->slot[index].next_init = &node->inits;
  tls_initialize(tp, index);
  return block;
}

/* __tls_get_addr: ti = { module, offset }, the GOT pair apply_rela wrote. */
static uintptr_t dave_tls_get_addr(const uint64_t* ti) {
  uintptr_t tp = thread_pointer();
  uint64_t module = ti[0];
  if (module <= g_tls_static) {
    return module == 0 ? 0
                       : tp + TLS_TCB_SIZE + g_tls_static_off[module - 1] +
                             (uintptr_t)ti[1];
  }
  const struct TlsVector* vector = *(struct TlsVector* const*)tp;
  size_t index = (size_t)(uint32_t)module - g_tls_static - 1;
  if (vector != 0 && index < vector->cap &&
      vector->slot[index].module == module) {
    uintptr_t block = (uintptr_t)vector->slot[index].block;
    tls_initialize(tp, index);
    return block + (uintptr_t)ti[1];
  }
  return (uintptr_t)tls_allocate(module, tp) + (uintptr_t)ti[1];
}

static void rtld_thread_exit(void) {
  uintptr_t tp = thread_pointer();
  struct TlsVector* vector = *(struct TlsVector**)tp;
  if (vector == 0) {
    return;
  }
  *(struct TlsVector**)tp = 0;
  for (size_t i = 0; i < vector->cap; i++) {
    if (vector->slot[i].block != 0) {
      free_tls_block(vector->slot[i].block);
    }
  }
  unmap((uintptr_t)vector,
        sizeof(struct TlsVector) + vector->cap * sizeof(vector->slot[0]));
}

/* Give a dlopen'd object with PT_TLS a module id. */
static int assign_dynamic_tls(struct Object* obj) {
  if (obj->tls_memsz == 0) {
    return 0;
  }
  struct TlsNode* node = g_tls_nodes;
  while (node != 0 && node->in_use) {
    node = node->next;
  }
  uint64_t module;
  if (node != 0) {
    module = node->module + (UINT64_C(1) << 32);
  } else {
    node = (struct TlsNode*)ld_alloc(sizeof(*node));
    if (node == 0) {
      return -1;
    }
    module = (uint64_t)++g_tls_count;
  }
  node->src = obj->tls_src;
  node->filesz = obj->tls_filesz;
  node->memsz = obj->tls_memsz;
  node->align = obj->tls_align;
  node->in_use = 1;
  if (node->module == 0) {
    node->module = module;
    node->next = g_tls_nodes;
    __atomic_store_n(&g_tls_nodes, node, __ATOMIC_RELEASE);
  } else {
    __atomic_store_n(&node->module, module, __ATOMIC_RELEASE);
  }
  obj->tls_node = node;
  obj->tls_module = module;
  return 0;
}

/*
 * Lay out the static TLS block: objects in load order (main first), each at
 * the next offset that satisfies its alignment, all after TP+16.
 */
static int layout_static_tls(size_t* span_out) {
  size_t off = 0;
  size_t count = 0;
  for (size_t i = 0; i < g_nobjs; i++) {
    count += g_objs[i]->tls_memsz != 0;
  }
  *span_out = 0;
  g_tls_static = count;
  g_tls_count = count;
  if (count == 0) {
    return 0;
  }
  g_tls_static_off = (size_t*)ld_alloc(count * sizeof(size_t));
  if (g_tls_static_off == 0) {
    return -1;
  }
  size_t id = 0;
  for (size_t i = 0; i < g_nobjs; i++) {
    struct Object* o = g_objs[i];
    if (o->tls_memsz == 0) {
      continue;
    }
    size_t align = o->tls_align > TLS_TCB_SIZE ? o->tls_align : TLS_TCB_SIZE;
    /* Block base is TP + align_up(16, A) (ELF TLS ABI). The linker's local
     * exec offsets for the main program use the same base. */
    size_t pos = (size_t)align_up(TLS_TCB_SIZE + off, align) - TLS_TCB_SIZE;
    o->tls_off = pos;
    g_tls_static_off[id++] = pos;
    o->tls_module = (uint64_t)id;
    off = pos + o->tls_memsz;
  }
  *span_out = off;
  return 0;
}

/* Fill the block and install it as this thread's TP. Runs after relocation,
 * which may have changed .tdata. Without TLS the kernel's TP stays. */
static int install_static_tls(size_t span) {
  if (span == 0) {
    return 0;
  }
  uint8_t* tp = (uint8_t*)map_anon(TLS_TCB_SIZE + span);
  /* Initial image, laid out from TP+16 like the block itself. The kernel
   * copies it into every new thread's block. */
  uint8_t* img = (uint8_t*)map_anon(span);
  if (tp == 0 || img == 0) {
    return -1;
  }
  for (size_t i = 0; i < g_nobjs; i++) {
    const struct Object* o = g_objs[i];
    if (o->tls_memsz != 0) {
      mem_cpy(tp + TLS_TCB_SIZE + o->tls_off, o->tls_src, o->tls_filesz);
      mem_cpy(img + o->tls_off, o->tls_src, o->tls_filesz);
    }
  }
  if (g_objs[0]->needs_linux_libc) {
    struct daveos_thread_create main_stack;
    long tid = syscall(__NR_gettid);
    if (syscall(DAVEOS_SYS_THREAD_GETATTR, tid, (long)&main_stack) != 0) {
      return -1;
    }
    g_linux_startup.tls_image = img;
    g_linux_startup.tls_size = span;
    g_linux_startup.stack_base = main_stack.stack_base;
    g_linux_startup.stack_size = main_stack.stack_size;
  }
  return sys_is_err(syscall(DAVEOS_SYS_SET_TP, (long)(uintptr_t)tp, (long)span,
                            (long)(uintptr_t)img))
             ? -1
             : 0;
}

/* ---- Relocation -------------------------------------------------------- */

/* A call through an unresolved RTLD_LAZY slot lands here (ld_start.S). The
 * PLT leaves the slot's address in x16. */
extern void ld_unresolved_call(void);

void ld_report_unresolved(uintptr_t slot) {
  const char* name = "(unknown)";
  for (size_t i = 0; i < g_nobjs; i++) {
    const struct Object* o = g_objs[i];
    if (o->dyn == 0 || o->syms == 0) {
      continue;
    }
    const Elf64_Rela* rela =
        (const Elf64_Rela*)(o->bias + (uintptr_t)dyn_val(o->dyn, DT_JMPREL));
    size_t n = (size_t)dyn_val(o->dyn, DT_PLTRELSZ) / sizeof(Elf64_Rela);
    for (size_t j = 0; j < n; j++) {
      if (o->bias + (uintptr_t)rela[j].r_offset == slot) {
        name = o->strtab + o->syms[ELF64_R_SYM(rela[j].r_info)].st_name;
      }
    }
  }
  warn2("call to undefined symbol ", name);
  die(127);
}

/* |obj| now refers to |def|, which has to stay loaded as long as it does. */
static int note_binding(struct Object* obj, struct Object* def) {
  if (def == obj || def->pinned || def->bound_mark == g_mark) {
    return 0;
  }
  def->bound_mark = g_mark;
  return append_object(&obj->bound, &obj->nbound, &obj->bound_cap, def);
}

/* The definition a relocation's symbol refers to. Returns 0 when found, 1
 * when an undefined weak symbol leaves it zero, -1 when it is missing. */
static int resolve(struct Object* obj, uint32_t symi, struct Def* out) {
  if (obj->syms == 0 || symi == 0 || (size_t)symi >= obj->nsyms) {
    set_error(obj->name, ": bad symbol index in a relocation", 0, 0);
    return -1;
  }
  const Elf64_Sym* sym = &obj->syms[symi];
  const char* name = obj->strtab + sym->st_name;
  int defined = sym->st_shndx != SHN_UNDEF;
  /* Native programs and libc itself use raw kernel errors. Linux programs
   * import the POSIX-style wrapper, which sets errno and returns -1. */
  if (!defined && obj->needs_linux_libc && str_eq(name, "syscall")) {
    name = "__daveos_linux_syscall";
  }
  /* The program is first in the search order, so its own definitions need no
   * lookup (which would fault in much of .dynstr). A definition that is not
   * preemptible always binds to itself. */
  if (defined && (obj->is_main || obj->symbolic || (sym->st_other & 3) != 0 ||
                  ELF64_ST_BIND(sym->st_info) == 0)) {
    out->obj = obj;
    out->sym = sym;
    return 0;
  }
  if (find_def(name, out)) {
    if (note_binding(obj, out->obj) != 0) {
      set_error("out of memory", 0, 0, 0);
      return -1;
    }
    return 0;
  }
  if (defined) {
    out->obj = obj;
    out->sym = sym;
    return 0;
  }
  return ELF64_ST_BIND(sym->st_info) == STB_WEAK ? 1 : -1;
}

static int undefined_error(const struct Object* obj, uint32_t symi) {
  set_error(obj->name, ": undefined symbol: ",
            obj->strtab + obj->syms[symi].st_name, 0);
  return -1;
}

extern void ld_tlsdesc_return(void);
extern void ld_tlsdesc_dynamic(void);

struct TlsDescIndex {
  uint64_t module;
  uint64_t offset;
};

static struct TlsDescIndex g_tlsdesc[512];
static size_t g_ntlsdesc;

uintptr_t ld_tlsdesc_dynamic_addr(const uint64_t* ti) {
  return dave_tls_get_addr(ti) - thread_pointer();
}

static uint64_t call_ifunc(uintptr_t resolver) {
  typedef uint64_t (*Resolver)(uint64_t, const void*);
  return ((Resolver)resolver)(0, 0);
}

static uint64_t symbol_address(const struct Def* def) {
  uint64_t addr;
  if (ELF64_ST_TYPE(def->sym->st_info) == STT_TLS) {
    uint64_t ti[2] = {def->obj->tls_module, def->sym->st_value};
    return dave_tls_get_addr(ti);
  }
  addr = def->sym->st_shndx == 0xfff1 /* SHN_ABS */
             ? def->sym->st_value
             : def->obj->bias + def->sym->st_value;
  if (ELF64_ST_TYPE(def->sym->st_info) == STT_GNU_IFUNC) {
    addr = call_ifunc((uintptr_t)addr);
  }
  return addr;
}

static int apply_rela(const Elf64_Rela* r, struct Object* obj) {
  uint32_t type = ELF64_R_TYPE(r->r_info);
  uint32_t symi = (uint32_t)ELF64_R_SYM(r->r_info);
  uint64_t* place = (uint64_t*)(obj->bias + (uintptr_t)r->r_offset);
  uint64_t addend = (uint64_t)r->r_addend;
  if (type == R_AARCH64_RELATIVE) {
    *place = obj->bias + addend;
    return 0;
  }
  if (type == R_AARCH64_IRELATIVE) {
    *place = call_ifunc((uintptr_t)(obj->bias + addend));
    return 0;
  }
  if (type == 0) {
    return 0;
  }
  if (type == R_AARCH64_COPY) {
    /* The executable reserved space for a DSO data symbol. Copy the
     * defining object's bytes in; later lookups bind to the main's copy. */
    if (obj->syms == 0 || (size_t)symi >= obj->nsyms) {
      set_error(obj->name, ": bad symbol index in a relocation", 0, 0);
      return -1;
    }
    const Elf64_Sym* dst = &obj->syms[symi];
    const char* name = obj->strtab + dst->st_name;
    struct Def def;
    if (!find_def_except(name, obj, &def)) {
      if (ELF64_ST_BIND(dst->st_info) == STB_WEAK) {
        return 0;
      }
      return undefined_error(obj, symi);
    }
    size_t n = (size_t)dst->st_size;
    if (n == 0) {
      n = (size_t)def.sym->st_size;
    }
    if (n != 0) {
      mem_cpy((void*)(obj->bias + (uintptr_t)r->r_offset),
              (const void*)(def.obj->bias + (uintptr_t)def.sym->st_value), n);
    }
    if (note_binding(obj, def.obj) != 0) {
      set_error("out of memory", 0, 0, 0);
      return -1;
    }
    return 0;
  }
  if (type == R_AARCH64_TLS_DTPMOD64 || type == R_AARCH64_TLS_DTPREL64 ||
      type == R_AARCH64_TLS_TPREL64) {
    /* Symbol 0 is the object's own block; the addend carries the offset. */
    struct Object* owner = obj;
    uint64_t value = 0;
    if (symi != 0) {
      struct Def def;
      int status = resolve(obj, symi, &def);
      if (status < 0) {
        return undefined_error(obj, symi);
      }
      owner = status == 0 ? def.obj : 0;
      value = status == 0 ? def.sym->st_value : 0;
    }
    if (type == R_AARCH64_TLS_DTPMOD64) {
      *place = owner != 0 ? owner->tls_module : 0;
    } else if (type == R_AARCH64_TLS_DTPREL64) {
      *place = value + addend;
    } else {
      /* Initial-exec code adds a constant to TP, which only the static block
       * can satisfy. */
      if (owner != 0 && owner->tls_node != 0) {
        set_error(obj->name,
                  ": built with initial-exec TLS, which dlopen cannot provide",
                  0, 0);
        return -1;
      }
      *place = TLS_TCB_SIZE + (owner != 0 ? owner->tls_off : 0) + value + addend;
    }
    return 0;
  }
  if (type == R_AARCH64_TLSDESC) {
    struct Object* owner = obj;
    uint64_t value = 0;
    if (symi != 0) {
      struct Def def;
      int status = resolve(obj, symi, &def);
      if (status < 0) {
        return undefined_error(obj, symi);
      }
      owner = status == 0 ? def.obj : 0;
      value = status == 0 ? def.sym->st_value : 0;
    }
    if (owner != 0 && owner->tls_module != 0 &&
        owner->tls_module <= g_tls_static) {
      place[0] = (uint64_t)(uintptr_t)&ld_tlsdesc_return;
      place[1] = TLS_TCB_SIZE + owner->tls_off + value + addend;
      return 0;
    }
    if (g_ntlsdesc >= sizeof(g_tlsdesc) / sizeof(g_tlsdesc[0])) {
      set_error(obj->name, ": too many TLSDESC entries", 0, 0);
      return -1;
    }
    g_tlsdesc[g_ntlsdesc].module = owner != 0 ? owner->tls_module : 0;
    g_tlsdesc[g_ntlsdesc].offset = value + addend;
    place[0] = (uint64_t)(uintptr_t)&ld_tlsdesc_dynamic;
    place[1] = (uint64_t)(uintptr_t)&g_tlsdesc[g_ntlsdesc];
    g_ntlsdesc++;
    return 0;
  }
  if (type == R_AARCH64_GLOB_DAT || type == R_AARCH64_ABS64 ||
      type == R_AARCH64_JUMP_SLOT) {
    struct Def def;
    uint64_t addr = 0;
    if (obj->syms != 0 && symi != 0 && (size_t)symi < obj->nsyms &&
        str_eq(obj->strtab + obj->syms[symi].st_name, "__tls_get_addr")) {
      /* The loader provides this one; objects must not define it. */
      addr = (uint64_t)(uintptr_t)&dave_tls_get_addr;
    } else {
      int status = resolve(obj, symi, &def);
      if (status == 0) {
        addr = symbol_address(&def);
      } else if (status < 0) {
        if (g_error[0] != '\0') {
          return -1;
        }
        if (type != R_AARCH64_JUMP_SLOT || !g_lazy) {
          return undefined_error(obj, symi);
        }
        addr = (uint64_t)(uintptr_t)&ld_unresolved_call;
      }
    }
    *place = addr + (type == R_AARCH64_JUMP_SLOT ? 0 : addend);
    return 0;
  }
  set_error(obj->name, ": unsupported relocation type", 0, 0);
  return -1;
}

static int relocate_object(struct Object* obj) {
  if (obj->dyn == 0) {
    return 0;
  }
  g_mark++; /* note_binding: one entry per definition's object */
  static const int tables[2][2] = {{DT_RELA, DT_RELASZ},
                                   {DT_JMPREL, DT_PLTRELSZ}};
  for (int t = 0; t < 2; t++) {
    Elf64_Xword va = dyn_val(obj->dyn, tables[t][0]);
    size_t n = (size_t)dyn_val(obj->dyn, tables[t][1]) / sizeof(Elf64_Rela);
    const Elf64_Rela* rela = (const Elf64_Rela*)(obj->bias + (uintptr_t)va);
    for (size_t i = 0; va != 0 && i < n; i++) {
      if (apply_rela(&rela[i], obj) != 0) {
        return -1;
      }
    }
  }
  /* Packed relative relocations used by modern AArch64 toolchains. */
  Elf64_Xword relr_va = dyn_val(obj->dyn, DT_RELR);
  size_t relr_ent = (size_t)dyn_val(obj->dyn, DT_RELRENT);
  if (relr_ent == 0) {
    relr_ent = sizeof(Elf64_Addr);
  }
  size_t relr_n = (size_t)dyn_val(obj->dyn, DT_RELRSZ) / relr_ent;
  const Elf64_Addr* relr =
      (const Elf64_Addr*)(obj->bias + (uintptr_t)relr_va);
  uint64_t* where = 0;
  for (size_t i = 0; relr_va != 0 && i < relr_n; i++) {
    Elf64_Addr entry = relr[i];
    if ((entry & 1u) == 0) {
      where = (uint64_t*)(obj->bias + (uintptr_t)entry);
      *where += obj->bias;
      where++;
    } else {
      uint64_t* p = where;
      for (size_t bit = 0; (entry >>= 1) != 0; bit++) {
        if ((entry & 1u) != 0) {
          p[bit] += obj->bias;
        }
      }
      where += 8 * relr_ent - 1;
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

/* Everything is mapped writable for relocation; give it its real access. */
static int finalize_perms(const struct Object* obj) {
  if (obj->is_main) {
    return 0;
  }
  for (size_t i = 0; i < obj->phnum; i++) {
    const Elf64_Phdr* ph = &obj->phdr[i];
    if (ph->p_type != PT_LOAD || ph->p_memsz == 0) {
      continue;
    }
    uintptr_t seg = obj->bias + (uintptr_t)ph->p_vaddr;
    uintptr_t lo = align_down(seg, PAGE_SIZE);
    uintptr_t hi = align_up(seg + (uintptr_t)ph->p_memsz, PAGE_SIZE);
    if (sys_is_err(syscall(SYS_mprotect, (long)lo, (long)(hi - lo),
                           (long)prot_for_phdr(ph->p_flags)))) {
      set_error(obj->name, ": cannot set memory protection", 0, 0);
      return -1;
    }
  }
  return 0;
}

/* ---- Loading ----------------------------------------------------------- */

static int read_at(long fd, void* out, size_t size, uint64_t offset) {
  size_t got = 0;
  while (got < size) {
    long n = syscall(SYS_pread64, fd, (long)((uint8_t*)out + got),
                     (long)(size - got), (long)(offset + got));
    if (n <= 0) {
      return -1;
    }
    got += (size_t)n;
  }
  return 0;
}

static void free_object(struct Object* obj) {
  if (obj->tls_node != 0) {
    while (obj->tls_node->inits != 0) {
      struct TlsInit* init = obj->tls_node->inits;
      obj->tls_node->inits = init->next;
      ld_free(init, sizeof(*init));
    }
    obj->tls_node->in_use = 0;
  }
  if (!obj->is_main) {
    if (obj->map_end > obj->map_start) {
      unmap(obj->map_start, obj->map_end - obj->map_start);
    }
    ld_free((void*)obj->phdr, obj->phnum * sizeof(Elf64_Phdr));
  }
  ld_free(obj->path, obj->path_size);
  ld_free(obj->origin, obj->origin_size);
  ld_free(obj->deps, obj->deps_cap * sizeof(struct Object*));
  ld_free(obj->bound, obj->bound_cap * sizeof(struct Object*));
  ld_free(obj, sizeof(*obj));
}

/* Reserve the whole span once, then read each segment straight into place. */
static int map_image(long fd, struct Object* obj) {
  uintptr_t lo = ~(uintptr_t)0;
  uintptr_t hi = 0;
  for (size_t i = 0; i < obj->phnum; i++) {
    const Elf64_Phdr* ph = &obj->phdr[i];
    if (ph->p_type != PT_LOAD || ph->p_memsz == 0) {
      continue;
    }
    if (ph->p_filesz > ph->p_memsz ||
        ph->p_vaddr + ph->p_memsz < ph->p_vaddr) {
      return -1;
    }
    if (ph->p_vaddr < lo) {
      lo = (uintptr_t)ph->p_vaddr;
    }
    if (ph->p_vaddr + ph->p_memsz > hi) {
      hi = (uintptr_t)(ph->p_vaddr + ph->p_memsz);
    }
  }
  if (hi == 0) {
    return -1;
  }
  lo = align_down(lo, PAGE_SIZE);
  size_t span = (size_t)(align_up(hi, PAGE_SIZE) - lo);
  uintptr_t base = 0;
  int flags = MAP_PRIVATE | MAP_ANONYMOUS;
  if (!g_started) {
    /* Startup objects sit in order above the loader. */
    base = align_up(g_dso_next, PAGE_SIZE);
    flags |= MAP_FIXED;
    if (base + span > USER_STACK_LIMIT || base + span < base) {
      return -1;
    }
  }
  long m = syscall(SYS_mmap, (long)base, (long)span,
                   (long)(PROT_READ | PROT_WRITE), (long)flags, -1L, 0L);
  if (sys_is_err(m)) {
    return -1;
  }
  base = (uintptr_t)m;
  obj->bias = base - lo;
  obj->map_start = base;
  obj->map_end = base + span;
  if (!g_started) {
    g_dso_next = base + span;
  }
  for (size_t i = 0; i < obj->phnum; i++) {
    const Elf64_Phdr* ph = &obj->phdr[i];
    if (ph->p_type == PT_LOAD && ph->p_filesz != 0 &&
        read_at(fd, (void*)(obj->bias + (uintptr_t)ph->p_vaddr),
                (size_t)ph->p_filesz, ph->p_offset) != 0) {
      return -1;
    }
  }
  return 0;
}

static void link_maps(void) {
  for (size_t i = 0; i < g_nobjs; i++) {
    g_objs[i]->map.l_prev = i > 0 ? &g_objs[i - 1]->map : 0;
    g_objs[i]->map.l_next = i + 1 < g_nobjs ? &g_objs[i + 1]->map : 0;
  }
}

static int add_object(struct Object* obj) {
  lock_acquire(&g_list_lock);
  int status = append_object(&g_objs, &g_nobjs, &g_objs_cap, obj);
  link_maps();
  lock_release(&g_list_lock);
  return status;
}

static struct Object* find_identity(uint64_t dev, uint64_t ino) {
  for (size_t i = 0; i < g_nobjs; i++) {
    struct Object* o = g_objs[i];
    if (!o->dying && !o->is_main && o->dev == dev && o->ino == ino) {
      return o;
    }
  }
  return 0;
}

static struct Object* load_fd(long fd, const char* path) {
  Elf64_Ehdr eh;
  if (read_at(fd, &eh, sizeof(eh), 0) != 0 || eh.e_ident[0] != ELFMAG0 ||
      eh.e_ident[1] != 'E' || eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F') {
    set_error(path, ": not an ELF file", 0, 0);
    return 0;
  }
  if (eh.e_ident[4] != 2 /* 64-bit */ || eh.e_ident[5] != 1 /* LSB */ ||
      eh.e_machine != 183 /* EM_AARCH64 */ || eh.e_type != ET_DYN ||
      eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum == 0) {
    set_error(path, ": not an AArch64 shared library", 0, 0);
    return 0;
  }
  struct Object* obj = (struct Object*)ld_alloc(sizeof(*obj));
  if (obj == 0) {
    set_error("out of memory", 0, 0, 0);
    return 0;
  }
  size_t ph_size = (size_t)eh.e_phnum * sizeof(Elf64_Phdr);
  Elf64_Phdr* phdr = (Elf64_Phdr*)ld_alloc(ph_size);
  obj->phdr = phdr;
  obj->phnum = eh.e_phnum;
  if (phdr == 0 || set_path(obj, path) != 0) {
    set_error("out of memory", 0, 0, 0);
  } else if (read_at(fd, phdr, ph_size, eh.e_phoff) != 0 ||
             map_image(fd, obj) != 0) {
    set_error(path, ": cannot map the file", 0, 0);
  } else {
    obj->map.l_name = obj->path;
    obj->pinned = !g_started;
    obj->global = !g_started;
    read_dynamic(obj);
    if (add_object(obj) == 0) {
      return obj;
    }
    set_error("out of memory", 0, 0, 0);
  }
  free_object(obj);
  return 0;
}

/* The object for the file at |path|, loading it unless it is loaded already
 * or |existing_only|. */
static struct Object* load_path(const char* path, int existing_only) {
  long fd = syscall(SYS_openat, (long)AT_FDCWD, (long)path,
                    (long)(O_RDONLY | O_CLOEXEC), 0L);
  if (sys_is_err(fd)) {
    set_error(path, ": file not found", 0, 0);
    return 0;
  }
  uint64_t st[32]; /* st_dev and st_ino come first */
  struct Object* obj = 0;
  if (sys_is_err(syscall(SYS_fstat, fd, (long)st))) {
    set_error(path, ": cannot read the file", 0, 0);
  } else {
    obj = find_identity(st[0], st[1]);
    if (obj == 0 && !existing_only) {
      obj = load_fd(fd, path);
      if (obj != 0) {
        obj->dev = st[0];
        obj->ino = st[1];
      }
    } else if (obj == 0) {
      set_error(path, ": not loaded", 0, 0);
    }
  }
  (void)syscall(SYS_close, fd);
  return obj;
}

static int file_exists(const char* path) {
  long fd = syscall(SYS_openat, (long)AT_FDCWD, (long)path, (long)O_RDONLY, 0);
  if (sys_is_err(fd)) {
    return 0;
  }
  (void)syscall(SYS_close, fd);
  return 1;
}

/* Length of |tok| when it starts with $ORIGIN or ${ORIGIN}, else 0. */
static size_t origin_token(const char* tok, size_t len) {
  static const char* const names[] = {"$ORIGIN", "${ORIGIN}"};
  for (int n = 0; n < 2; n++) {
    size_t want = str_len(names[n]);
    size_t i = 0;
    while (i < want && i < len && tok[i] == names[n][i]) {
      i++;
    }
    if (i == want && (len == want || tok[want] == '/')) {
      return want;
    }
  }
  return 0;
}

/*
 * Look for |need| in a colon-separated directory list. $ORIGIN is the
 * directory of |obj|. Returns 1 and fills |out| (kMaxPath) when it is there.
 */
static int search_dirs(const struct Object* obj, const char* dirs,
                       const char* need, char* out) {
  size_t need_len = str_len(need);
  for (const char* p = dirs;;) {
    const char* end = p;
    while (*end != '\0' && *end != ':') {
      end++;
    }
    size_t len = (size_t)(end - p);
    size_t token = origin_token(p, len);
    size_t origin_len = token != 0 ? str_len(obj->origin) : 0;
    size_t rest = len - token;
    if (len != 0 && (token == 0 || origin_len != 0) &&
        origin_len + rest + 1 + need_len < kMaxPath) {
      mem_cpy(out, obj->origin, origin_len);
      mem_cpy(out + origin_len, p + token, rest);
      out[origin_len + rest] = '/';
      mem_cpy(out + origin_len + rest + 1, need, need_len + 1);
      if (file_exists(out)) {
        return 1;
      }
    }
    if (*end == '\0') {
      return 0;
    }
    p = end + 1;
  }
}


static int has_slash(const char* s) {
  while (*s != '\0' && *s != '/') {
    s++;
  }
  return *s == '/';
}

static int is_loader_name(const char* name) {
  const char* base = base_name(name);
  return str_eq(base, "ld-daveos.so") ||
         str_eq(base, "ld-linux-aarch64.so.1");
}

/* Linux SONAMEs that DaveOS serves with its own shared libraries. */
static const char* linux_compat_soname(const char* name) {
  static const struct {
    const char* from;
    const char* to;
  } map[] = {
      {"libc.so.6", "libcdaveos.so"},
      {"libm.so.6", "libm.so"},
      {"libpthread.so.0", "libpthread.so"},
      {"libdl.so.2", "libdl.so"},
      {"librt.so.1", "librt.so"},
  };
  const char* base = base_name(name);
  for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
    if (str_eq(base, map[i].from)) {
      return map[i].to;
    }
  }
  return 0;
}

/* The object a DT_NEEDED or dlopen name refers to, as seen from |from|. */
static struct Object* load_name(const struct Object* from, const char* name,
                                int existing_only) {
  const char* mapped = linux_compat_soname(name);
  if (mapped != 0) {
    name = mapped;
  }
  if (has_slash(name)) {
    return load_path(name, existing_only);
  }
  for (size_t i = 0; i < g_nobjs; i++) {
    struct Object* o = g_objs[i];
    if (!o->dying && !o->is_main &&
        (str_eq(o->name, name) || (o->soname != 0 && str_eq(o->soname, name)))) {
      return o;
    }
  }
  /* ELF order: DT_RPATH (only without DT_RUNPATH), LD_LIBRARY_PATH,
   * DT_RUNPATH, then the system directories. */
  char path[kMaxPath];
  Elf64_Xword runpath = 0;
  Elf64_Xword rpath = 0;
  if (from->dyn != 0 && from->strtab != 0) {
    runpath = dyn_val(from->dyn, DT_RUNPATH);
    rpath = runpath == 0 ? dyn_val(from->dyn, DT_RPATH) : 0;
  }
  if ((rpath != 0 && search_dirs(from, from->strtab + rpath, name, path)) ||
      (g_library_path != 0 && search_dirs(from, g_library_path, name, path)) ||
      (runpath != 0 && search_dirs(from, from->strtab + runpath, name, path)) ||
      search_dirs(from,
                  "/lib:/bin:/usr/lib:/lib/aarch64-linux-gnu:/usr/lib/aarch64-linux-gnu",
                  name, path)) {
    return load_path(path, existing_only);
  }
  set_error(name, ": file not found", 0, 0);
  return 0;
}

/* Load what each object from |first| on needs. New ones join the end of the
 * list, so the order is breadth first, as symbol search requires. */
static int load_needed(size_t first) {
  for (size_t i = first; i < g_nobjs; i++) {
    struct Object* obj = g_objs[i];
    for (size_t d = 0; obj->dyn != 0 && obj->dyn[d].d_tag != DT_NULL; d++) {
      if (obj->dyn[d].d_tag != DT_NEEDED) {
        continue;
      }
      const char* need = obj->strtab + (size_t)obj->dyn[d].d_un.d_val;
      if (str_eq(need, "libc.so.6")) {
        obj->needs_linux_libc = 1;
      }
      if (is_loader_name(need)) {
        continue; /* this program */
      }
      struct Object* dep = load_name(obj, need, 0);
      if (dep == 0) {
        size_t n = str_len(g_error);
        const char* tail[] = {" (needed by ", obj->is_main ? "the program" : obj->name,
                              ")"};
        for (int t = 0; t < 3; t++) {
          for (const char* s = tail[t]; *s != '\0' && n + 1 < kMaxError; s++) {
            g_error[n++] = *s;
          }
        }
        g_error[n] = '\0';
        return -1;
      }
      if (append_object(&obj->deps, &obj->ndeps, &obj->deps_cap, dep) != 0) {
        set_error("out of memory", 0, 0, 0);
        return -1;
      }
    }
  }
  return 0;
}

/* ---- Constructors and destructors --------------------------------------- */

static void run_array(const struct Object* obj, int tag, int size_tag,
                      int reverse) {
  Elf64_Xword va = dyn_val(obj->dyn, tag);
  size_t n = (size_t)dyn_val(obj->dyn, size_tag) / sizeof(InitFn);
  const InitFn* fns = (const InitFn*)(obj->bias + (uintptr_t)va);
  for (size_t i = 0; va != 0 && i < n; i++) {
    InitFn fn = fns[reverse ? n - 1 - i : i];
    if (fn != 0) {
      fn();
    }
  }
}

/* Constructors of everything |obj| needs, then its own. */
static void init_object(struct Object* obj) {
  if (obj->ctors_run) {
    return;
  }
  obj->ctors_run = 1; /* before the walk: dependencies may be circular */
  for (size_t i = 0; i < obj->ndeps; i++) {
    init_object(obj->deps[i]);
  }
  obj->init_seq = ++g_init_seq;
  if (obj->dyn == 0) {
    return;
  }
  Elf64_Xword init = dyn_val(obj->dyn, DT_INIT);
  if (init != 0) {
    ((InitFn)(obj->bias + (uintptr_t)init))();
  }
  run_array(obj, DT_INIT_ARRAY, DT_INIT_ARRAYSZ, 0);
  /* Priority-zero registrations must all be published before the first
   * TLS constructor can start a worker. Normal constructors touching TLS
   * already initialize it on demand; finish any untouched entries here. */
  if (obj->tls_node != 0 && obj->tls_node->inits != 0) {
    uint64_t ti[2] = {obj->tls_module, 0};
    (void)dave_tls_get_addr(ti);
  }
}

static size_t drain_tls(struct Object* o) {
  lock_acquire(&g_list_lock);
  DaveRtldTlsCallbacks callbacks = o->tls_refs != 0 ? o->tls_callbacks : 0;
  lock_release(&g_list_lock);
  return callbacks != 0 ? callbacks(o, 1) : 0;
}

/* Destructors of every object that ran constructors, latest first. Only the
 * dying ones, unless |all|. */
static void fini_objects(int all, DaveRtldFinalize finalize) {
  for (;;) {
    struct Object* last = 0;
    for (size_t i = 0; i < g_nobjs; i++) {
      struct Object* o = g_objs[i];
      if ((all || o->dying) && o->init_seq != 0 && !o->fini_run &&
          (last == 0 || o->init_seq > last->init_seq)) {
        last = o;
      }
    }
    if (last == 0) {
      return;
    }
    last->fini_run = 1;
    if (!all) {
      drain_tls(last);
    }
    if (finalize != 0) {
      finalize(last->map_start, last->map_end);
    }
    if (last->dyn == 0) {
      continue;
    }
    run_array(last, DT_FINI_ARRAY, DT_FINI_ARRAYSZ, 1);
    Elf64_Xword fini = dyn_val(last->dyn, DT_FINI);
    if (fini != 0) {
      ((InitFn)(last->bias + (uintptr_t)fini))();
    }
  }
}

/* ---- Unloading ---------------------------------------------------------- */

static int g_sweeping;
static int g_sweep_again;
static int g_exiting;

static void mark_kept(struct Object* obj, unsigned mark) {
  if (obj->keep_mark == mark) {
    return;
  }
  obj->keep_mark = mark;
  for (size_t i = 0; i < obj->ndeps; i++) {
    mark_kept(obj->deps[i], mark);
  }
  for (size_t i = 0; i < obj->nbound; i++) {
    mark_kept(obj->bound[i], mark);
  }
}

/* Unload every object no startup object or open handle needs. */
static void sweep(DaveRtldFinalize finalize) {
  if (g_exiting) {
    return; /* exit callbacks can dlclose even their own image */
  }
  if (g_sweeping) {
    g_sweep_again = 1; /* dlclose from a destructor */
    return;
  }
  g_sweeping = 1;
  do {
    g_sweep_again = 0;
    unsigned mark = ++g_mark;
    lock_acquire(&g_list_lock);
    g_rescan = 0;
    for (size_t i = 0; i < g_nobjs; i++) {
      struct Object* o = g_objs[i];
      /* Only our own queued callbacks can be drained on dlclose. An
       * initializer, an executing destructor, or another thread's callback
       * keeps the DSO and its entire dependency graph alive. */
      o->tls_deferred = !o->pinned && o->holds == 0 && o->tls_refs != 0 &&
                        (o->tls_callbacks == 0 ||
                         o->tls_callbacks(o, 0) != o->tls_refs);
      if (o->pinned || o->holds != 0 || o->tls_deferred) {
        mark_kept(o, mark);
      }
    }
    for (size_t i = 0; i < g_nobjs; i++) {
      /* A finalized image retained by a late hold must stay hidden. */
      g_objs[i]->dying = g_objs[i]->fini_run || g_objs[i]->keep_mark != mark;
    }
    lock_release(&g_list_lock);
    fini_objects(0, finalize);
    /* A fini array can register more exit handlers or first touch TLS,
     * including in a DSO whose finalizers have already run. */
    int drained;
    do {
      drained = 0;
      for (size_t i = 0; i < g_nobjs; i++) {
        struct Object* o = g_objs[i];
        if (o->dying && o->keep_mark != mark) {
          finalize(o->map_start, o->map_end);
          drained |= drain_tls(o) != 0;
        }
      }
    } while (drained);

    struct Object* dead = 0;
    lock_acquire(&g_list_lock);
    /* A finalizer may have started a worker. Recheck under the same lock
     * that removes the images, retaining their dependencies as well. */
    for (size_t i = 0; i < g_nobjs; i++) {
      struct Object* o = g_objs[i];
      if (o->dying && o->tls_refs != 0) {
        o->tls_deferred = 1;
        mark_kept(o, mark);
      }
    }
    size_t kept = 0;
    for (size_t i = 0; i < g_nobjs; i++) {
      struct Object* o = g_objs[i];
      if (o->dying && o->keep_mark != mark) {
        o->scope_next = dead;
        dead = o;
      } else {
        if (o->root != 0 && o->root->dying) {
          o->root = o;
        }
        g_objs[kept++] = o;
      }
    }
    g_nobjs = kept;
    link_maps();
    lock_release(&g_list_lock);
    g_scope = 0;
    while (dead != 0) {
      struct Object* next = dead->scope_next;
      free_object(dead);
      dead = next;
    }
  } while (g_sweep_again);
  g_sweeping = 0;
}

/* ---- dlopen and friends -------------------------------------------------- */

static const struct DaveRtld g_rtld;

/* Let the libc in |obj|, if it has one, find the loader. */
static void publish_rtld(const struct Object* obj) {
  static const char name[] = "__davecc_rtld";
  const Elf64_Sym* sym = lookup_def(obj, name, gnu_hash(name));
  if (sym != 0) {
    *(const struct DaveRtld**)(obj->bias + (uintptr_t)sym->st_value) = &g_rtld;
  }
  if (g_linux_startup.tls_image != 0) {
    static const char startup[] = "__davecc_linux_startup";
    sym = lookup_def(obj, startup, gnu_hash(startup));
    if (sym != 0 && sym->st_size == sizeof(void*)) {
      *(const struct DaveLinuxStartup**)(obj->bias + (uintptr_t)sym->st_value) =
          &g_linux_startup;
    }
  }
}

static struct Object* object_at(uintptr_t address) {
  for (size_t i = 0; i < g_nobjs; i++) {
    struct Object* o = g_objs[i];
    if (address < o->map_start || address >= o->map_end) {
      continue;
    }
    for (size_t p = 0; p < o->phnum; p++) {
      const Elf64_Phdr* ph = &o->phdr[p];
      uintptr_t lo = o->bias + (uintptr_t)ph->p_vaddr;
      if (ph->p_type == PT_LOAD && address >= lo &&
          address - lo < (uintptr_t)ph->p_memsz) {
        return o;
      }
    }
  }
  return 0;
}

/* Called from a TU's init array. Startup objects use libc's permanent list;
 * a late object's list is owned by its module generation. */
static int rtld_tls_register(InitFn fn) {
  loader_lock();
  struct Object* o = object_at((uintptr_t)fn);
  if (o == 0 || (o->tls_node == 0 && !o->pinned)) {
    warn2("thread-local initializer has no TLS module", "");
    die(127);
  }
  if (o->tls_node == 0) {
    loader_unlock();
    return 0;
  }
  struct TlsInit** link = &o->tls_node->inits;
  while (*link != 0) {
    link = &(*link)->next;
  }
  struct TlsInit* init = (struct TlsInit*)ld_alloc(sizeof(*init));
  if (init == 0) {
    warn2("out of memory for thread-local initializers", "");
    die(127);
  }
  init->fn = fn;
  init->owner = o;
  __atomic_store_n(link, init, __ATOMIC_RELEASE);
  loader_unlock();
  return 1;
}

static void* rtld_tls_pin(uintptr_t code, DaveRtldTlsCallbacks callbacks) {
  lock_acquire(&g_list_lock);
  struct Object* o = object_at(code);
  if (o != 0 && o->tls_node != 0) {
    size_t index = (size_t)(uint32_t)o->tls_module - g_tls_static - 1;
    struct TlsVector* vector = tls_vector(thread_pointer(), index);
    if (vector == 0) {
      warn2("out of memory for thread-local storage", "");
      die(127);
    }
    vector->slot[index].refs++;
    o->tls_callbacks = callbacks;
    o->tls_refs++;
  } else {
    o = 0;
  }
  lock_release(&g_list_lock);
  return o;
}

static void rtld_tls_unpin(void* owner, DaveRtldFinalize finalize) {
  lock_acquire(&g_list_lock);
  struct Object* o = (struct Object*)owner;
  struct TlsVector* vector = *(struct TlsVector**)thread_pointer();
  size_t index = (size_t)(uint32_t)o->tls_module - g_tls_static - 1;
  vector->slot[index].refs--;
  int acquired = 0;
  if (--o->tls_refs == 0 && o->tls_deferred && finalize != 0) {
    g_pending_sweep = finalize;
    /* Never wait for g_lock while holding g_list_lock. If the loader is
     * busy its outermost unlock will drain the request. */
    int expected = 0;
    acquired = __atomic_compare_exchange_n(&g_lock, &expected, 1, 0,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    if (acquired) {
      __atomic_store_n(&g_lock_owner, thread_pointer(), __ATOMIC_RELAXED);
      g_lock_depth = 1;
    }
  }
  lock_release(&g_list_lock);
  if (acquired) {
    loader_unlock();
  }
}

static struct Object* from_handle(void* handle) {
  for (size_t i = 0; i < g_nobjs; i++) {
    if ((void*)g_objs[i] == handle) {
      return g_objs[i];
    }
  }
  return 0;
}

static void take_error(char* error, size_t size) {
  if (size == 0) {
    return;
  }
  size_t n = 0;
  while (g_error[n] != '\0' && n + 1 < size) {
    error[n] = g_error[n];
    n++;
  }
  error[n] = '\0';
  g_error[0] = '\0';
}

static struct Object* open_object(const char* path, int mode,
                                  const void* caller, size_t first) {
  if (path == 0 || path[0] == '\0') {
    return g_objs[0];
  }
  if ((mode & (RTLD_LAZY | RTLD_NOW)) == 0) {
    set_error("invalid mode for dlopen", 0, 0, 0);
    return 0;
  }
  const struct Object* from = object_at((uintptr_t)caller);
  struct Object* obj = load_name(from != 0 ? from : g_objs[0], path,
                                 (mode & RTLD_NOLOAD) != 0);
  if (obj == 0 || load_needed(first) != 0) {
    return 0;
  }
  for (size_t i = first; i < g_nobjs; i++) {
    g_objs[i]->root = obj;
    if (assign_dynamic_tls(g_objs[i]) != 0) {
      set_error("out of memory", 0, 0, 0);
      return 0;
    }
  }
  build_scope(obj);
  g_lazy = (mode & RTLD_NOW) == 0;
  for (size_t i = first; i < g_nobjs; i++) {
    if (relocate_object(g_objs[i]) != 0 || finalize_perms(g_objs[i]) != 0) {
      return 0;
    }
    publish_rtld(g_objs[i]);
  }
  if ((mode & RTLD_GLOBAL) != 0) {
    for (struct Object* o = g_scope; o != 0; o = o->scope_next) {
      o->global = 1;
    }
  }
  if ((mode & RTLD_NODELETE) != 0) {
    obj->pinned = 1;
  }
  return obj;
}

static void* rtld_open(const char* path, int mode, const void* caller,
                       DaveRtldFinalize finalize, char* error,
                       size_t error_size) {
  loader_lock();
  lock_acquire(&g_list_lock);
  int rescan = g_rescan;
  lock_release(&g_list_lock);
  if (rescan) {
    sweep(finalize);
  }
  g_error[0] = '\0';
  size_t first = g_nobjs;
  struct Object* obj = open_object(path, mode, caller, first);
  g_scope = 0;
  if (obj != 0) {
    obj->holds++; /* before constructors, which may close other handles */
    init_object(obj);
  } else {
    take_error(error, error_size);
    /* No constructors have run. Roll back just this attempt, even inside
     * another object's destructor: a nested sweep would leave partially
     * relocated objects visible to an immediate retry. */
    size_t end = g_nobjs;
    lock_acquire(&g_list_lock);
    g_nobjs = first;
    link_maps();
    lock_release(&g_list_lock);
    while (end > first) {
      free_object(g_objs[--end]);
    }
  }
  loader_unlock();
  return obj;
}

static uintptr_t def_address(const struct Def* def) {
  return (uintptr_t)symbol_address(def);
}

static int sym_def(void* handle, const char* name, const void* caller,
                   struct Def* def) {
  uint32_t h = gnu_hash(name);
  if (handle == RTLD_DEFAULT || handle == RTLD_NEXT || handle == g_objs[0]) {
    struct Object* from = object_at((uintptr_t)caller);
    /* A library opened RTLD_LOCAL also sees the group it came with. */
    build_scope(from != 0 && handle != g_objs[0] ? from->root : 0);
    if (handle != RTLD_NEXT) {
      return find_def(name, def);
    }
    if (from == 0) {
      set_error("RTLD_NEXT used from code outside any loaded object", 0, 0, 0);
      return 0;
    }
    int after = 0;
    for (size_t i = 0; i < g_nobjs; i++) {
      struct Object* o = g_objs[i];
      if (after && (o->global || (g_scope != 0 && o->scope_mark == g_mark)) &&
          def_in(o, name, h, def)) {
        return 1;
      }
      after |= o == from;
    }
    return 0;
  }
  struct Object* root = from_handle(handle);
  if (root == 0) {
    set_error("bad handle", 0, 0, 0);
    return 0;
  }
  build_scope(root);
  for (struct Object* o = g_scope; o != 0; o = o->scope_next) {
    if (def_in(o, name, h, def)) {
      return 1;
    }
  }
  return 0;
}

static void* rtld_sym(void* handle, const char* name, const void* caller,
                      char* error, size_t error_size) {
  struct Def def;
  uintptr_t address = 0;
  loader_lock();
  g_error[0] = '\0';
  if (str_eq(name, "__tls_get_addr")) {
    address = (uintptr_t)&dave_tls_get_addr;
  } else if (sym_def(handle, name, caller, &def)) {
    address = def_address(&def);
  } else {
    set_error("symbol not found: ", name, 0, 0);
    take_error(error, error_size);
  }
  g_scope = 0;
  loader_unlock();
  return (void*)address;
}

static int rtld_close(void* handle, DaveRtldFinalize finalize, char* error,
                      size_t error_size) {
  loader_lock();
  g_error[0] = '\0';
  struct Object* obj = from_handle(handle);
  int status = 0;
  if (obj == 0 || obj->dying || (obj->holds == 0 && !obj->is_main)) {
    set_error("bad handle", 0, 0, 0);
    take_error(error, error_size);
    status = -1;
  } else if (obj->holds != 0 && --obj->holds == 0) {
    sweep(finalize);
  }
  loader_unlock();
  return status;
}

static int rtld_iterate(int (*callback)(struct dl_phdr_info*, size_t, void*),
                        void* data) {
  int status = 0;
  loader_lock();
  for (size_t i = 0; status == 0 && i < g_nobjs; i++) {
    const struct Object* o = g_objs[i];
    struct dl_phdr_info info;
    info.dlpi_addr = o->bias;
    info.dlpi_name = o->map.l_name;
    info.dlpi_phdr = o->phdr;
    info.dlpi_phnum = (Elf64_Half)o->phnum;
    status = callback(&info, sizeof(info), data);
  }
  loader_unlock();
  return status;
}

static int rtld_address(const void* address, Dl_info* info) {
  uintptr_t want = (uintptr_t)address;
  loader_lock();
  const struct Object* o = object_at(want);
  if (o != 0) {
    info->dli_fname = o->path;
    info->dli_fbase = (void*)o->map_start;
    info->dli_sname = 0;
    info->dli_saddr = 0;
    uintptr_t best = 0;
    for (size_t i = 1; i < o->nsyms; i++) {
      const Elf64_Sym* sym = &o->syms[i];
      if (sym->st_shndx == SHN_UNDEF || sym->st_shndx == 0xfff1 ||
          ELF64_ST_TYPE(sym->st_info) == STT_TLS) {
        continue;
      }
      uintptr_t at = o->bias + (uintptr_t)sym->st_value;
      if (at <= want && at >= best &&
          (at == want || want - at < (uintptr_t)sym->st_size)) {
        best = at;
        info->dli_sname = o->strtab + sym->st_name;
        info->dli_saddr = (void*)at;
      }
    }
  }
  loader_unlock();
  return o != 0;
}

static struct link_map* rtld_link_map(void* handle) {
  loader_lock();
  struct Object* obj = from_handle(handle);
  loader_unlock();
  return obj != 0 ? &obj->map : 0;
}

static int rtld_find_eh(uintptr_t pc, uintptr_t* start, uintptr_t* end) {
  lock_acquire(&g_list_lock);
  const struct Object* o = object_at(pc);
  int found = o != 0 && o->eh_end > o->eh_start;
  if (found) {
    *start = o->eh_start;
    *end = o->eh_end;
  }
  lock_release(&g_list_lock);
  return found;
}

static void rtld_begin_exit(void) {
  loader_lock();
  g_exiting = 1;
  loader_unlock();
}

static void rtld_run_fini(void) {
  loader_lock();
  g_exiting = 1;
  fini_objects(1, 0);
  loader_unlock();
}

static void rtld_fork_prepare(void) {
  loader_lock();
  lock_acquire(&g_list_lock);
}

static void rtld_fork_done(int child) {
  if (child) {
    if (g_pending_sweep != 0) {
      g_pending_sweep = 0;
      g_rescan = 1;
    }
    /* Other threads no longer exist. Counting only queued destructors would
     * miss the caller's own initializer or destructor that called fork. */
    const struct TlsVector* vector = *(struct TlsVector* const*)thread_pointer();
    for (size_t i = 0; i < g_nobjs; i++) {
      struct Object* o = g_objs[i];
      if (o->tls_node != 0) {
        size_t index = (size_t)(uint32_t)o->tls_module - g_tls_static - 1;
        o->tls_refs = vector != 0 && index < vector->cap
                          ? vector->slot[index].refs
                          : 0;
        if (o->tls_deferred && o->tls_refs == 0) {
          g_rescan = 1;
        }
      }
    }
  }
  lock_release(&g_list_lock);
  loader_unlock();
}

static const struct DaveRtld g_rtld = {
    .open = rtld_open,
    .sym = rtld_sym,
    .close = rtld_close,
    .iterate = rtld_iterate,
    .address = rtld_address,
    .link_map = rtld_link_map,
    .find_eh = rtld_find_eh,
    .thread_exit = rtld_thread_exit,
    .begin_exit = rtld_begin_exit,
    .run_fini = rtld_run_fini,
    .fork_prepare = rtld_fork_prepare,
    .fork_done = rtld_fork_done,
    .tls_register = rtld_tls_register,
    .tls_pin = rtld_tls_pin,
    .tls_unpin = rtld_tls_unpin,
};

/* ---- Startup -------------------------------------------------------------- */

/*
 * A PIE is linked near VA 0 and mapped at the fixed user base. An image
 * whose lowest PT_LOAD already sits at that base (today's ET_EXEC) keeps
 * bias 0. Every PIE uses the same base; addresses are not randomized.
 */
static uintptr_t read_main_e_entry(void) {
  char exe[kMaxPath];
  long n = syscall(SYS_readlinkat, (long)AT_FDCWD, (long)"/proc/self/exe",
                   (long)exe, (long)(sizeof(exe) - 1));
  if (sys_is_err(n) || n <= 0) {
    return 0;
  }
  exe[n] = '\0';
  long fd = syscall(SYS_openat, (long)AT_FDCWD, (long)exe, (long)O_RDONLY, 0);
  if (sys_is_err(fd)) {
    return 0;
  }
  Elf64_Ehdr eh;
  long got = syscall(SYS_read, fd, (long)&eh, (long)sizeof(eh));
  syscall(SYS_close, fd);
  if (sys_is_err(got) || got != (long)sizeof(eh)) {
    return 0;
  }
  return (uintptr_t)eh.e_entry;
}

static uintptr_t main_load_bias(const Elf64_Phdr* phdrs, uint64_t phnum,
                               uintptr_t at_entry) {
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
  /* ET_EXEC stays at its link address: DaveOS at 0x80000000, Linux
   * non-PIE at 0x400000. PIE bias is AT_ENTRY minus the file e_entry so
   * a large image mapped above the helper pages still relocates. */
  if (page >= UINT64_C(0x10000)) {
    return 0;
  }
  uintptr_t e_entry = read_main_e_entry();
  if (e_entry != 0 && at_entry >= e_entry) {
    return at_entry - e_entry;
  }
  return UINT64_C(0x80000000) - page;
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

/* $ORIGIN of the program, and LD_LIBRARY_PATH unless this exec gained
 * privilege. */
static void read_startup_paths(uintptr_t sp, struct Object* main_obj) {
  static const char key[] = "LD_LIBRARY_PATH=";
  const uintptr_t* stack = (const uintptr_t*)sp;
  const char* const* env = (const char* const*)(stack + stack[0] + 2);
  const char* library_path = 0;
  for (; *env != 0; ++env) {
    size_t i = 0;
    while (key[i] != '\0' && (*env)[i] == key[i]) {
      i++;
    }
    if (key[i] == '\0' && (*env)[i] != '\0') {
      library_path = *env + i;
    }
  }
  int secure = 0;
  for (const uint64_t* aux = (const uint64_t*)(env + 1); aux[0] != 0;
       aux += 2) {
    if (aux[0] == 23 /* AT_SECURE */) {
      secure = aux[1] != 0;
    }
  }
  /* A privileged program must not take libraries from its caller. */
  g_library_path = secure ? 0 : library_path;
  char exe[kMaxPath];
  long n = syscall(SYS_readlinkat, (long)AT_FDCWD, (long)"/proc/self/exe",
                   (long)exe, (long)(sizeof(exe) - 1));
  exe[!sys_is_err(n) && n > 0 ? n : 0] = '\0';
  if (set_path(main_obj, exe) != 0) {
    die_at(__LINE__);
  }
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
  uintptr_t main_bias = main_load_bias(phdrs, at_phnum, at_entry);

  /* Register the main. Bias is 0 for a fixed ET_EXEC, nonzero for a PIE. */
  struct Object* main_obj = (struct Object*)ld_alloc(sizeof(*main_obj));
  if (main_obj == 0) {
    die_at(__LINE__);
  }
  main_obj->bias = main_bias;
  main_obj->phdr = phdrs;
  main_obj->phnum = (size_t)at_phnum;
  main_obj->is_main = 1;
  main_obj->pinned = 1;
  main_obj->global = 1;
  main_obj->map.l_name = ""; /* as on Linux */
  read_dynamic(main_obj);
  if (main_obj->dyn == 0) {
    return at_entry;
  }
  uintptr_t lo = ~(uintptr_t)0;
  for (uint64_t i = 0; i < at_phnum; i++) {
    if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_memsz == 0) {
      continue;
    }
    uintptr_t seg = main_bias + (uintptr_t)phdrs[i].p_vaddr;
    uintptr_t end = align_up(seg + (uintptr_t)phdrs[i].p_memsz, PAGE_SIZE);
    if (align_down(seg, PAGE_SIZE) < lo) {
      lo = align_down(seg, PAGE_SIZE);
    }
    if (end > main_obj->map_end) {
      main_obj->map_end = end;
    }
  }
  main_obj->map_start = lo;
  if (add_object(main_obj) != 0) {
    die_at(__LINE__);
  }

  read_startup_paths(sp, main_obj);
  size_t tls_span = 0;
  if (load_needed(0) != 0) {
    warn2(g_error, "");
    die(127);
  }
  if (layout_static_tls(&tls_span) != 0) {
    die_at(__LINE__);
  }
  uint64_t loaded = profile ? now_us() : 0;
  struct DaveOsExecProfile before_prefault, after_prefault, before_reloc,
      after_reloc, before_ctors, after_ctors;
  int trace_prefault = profile && text_stats(&before_prefault, 0);
  /* Load the recorded working set before relocation. IFUNC resolvers and
   * reloc otherwise fault those pages in scattered windows. */
  {
    uintptr_t map_start = 0;
    uintptr_t map_end = 0;
    for (uint64_t i = 0; i < at_phnum; i++) {
      const Elf64_Phdr* ph = &phdrs[i];
      if (ph->p_type != PT_LOAD || (ph->p_flags & PF_W) != 0 ||
          (ph->p_flags & (PF_R | PF_X)) != (PF_R | PF_X) ||
          ph->p_filesz < (8u << 20) || ph->p_filesz != ph->p_memsz ||
          (ph->p_vaddr & (PAGE_SIZE - 1u)) != 0 ||
          (ph->p_offset & (PAGE_SIZE - 1u)) != 0) {
        continue;
      }
      map_start = main_bias + (uintptr_t)ph->p_vaddr;
      /* Kernel defers only whole pages; the last partial page is eager. */
      map_end = align_down(map_start + (uintptr_t)ph->p_filesz, PAGE_SIZE);
      break;
    }
    if (map_start != 0) {
      const uintptr_t* stack = (const uintptr_t*)sp;
      const char* argv0 = stack[0] != 0 ? (const char*)stack[1] : 0;
      prefault_touchmap(map_start, map_end, argv0);
    }
  }
  uint64_t prefaulted = profile ? now_us() : 0;
  trace_prefault = trace_prefault && text_stats(&after_prefault, 0);
  int trace_text = profile && text_stats(&before_reloc, 0);

  /* Relocate DSOs first (deps), then main. */
  for (size_t i = g_nobjs; i-- > 0;) {
    if (relocate_object(g_objs[i]) != 0) {
      warn2(g_error, "");
      die(127);
    }
  }
  if (install_static_tls(tls_span) != 0) {
    die_at(__LINE__);
  }
  uint64_t relocated = profile ? now_us() : 0;
  trace_text = trace_text && text_stats(&after_reloc, 0);

  for (size_t i = 0; i < g_nobjs; i++) {
    if (finalize_perms(g_objs[i]) != 0) {
      warn2(g_error, "");
      die(127);
    }
    publish_rtld(g_objs[i]);
  }
  g_started = 1;
  uint64_t prepared = profile ? now_us() : 0;
  trace_text = trace_text && text_stats(&before_ctors, 0);

  /*
   * Run constructors for every object, including the main executable.
   * Dynamically linked DaveOS binaries reach _start via this loader; CRT
   * does not re-run the main .init_array, so ABSL flag registrars and other
   * static constructors live or die here. An object's dependencies run first.
   * (TcParse tables are now emitted
   * as link-time DATA by DaveCC, so they no longer depend on these ctors.)
   */
  if (main_obj->dyn != 0) {
    run_array(main_obj, DT_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ, 0);
  }
  init_object(main_obj);
  if (profile) {
    uint64_t done = now_us();
    /* profile==2 keeps counters for the program (AdAstra phase fills). */
    trace_text = trace_text && text_stats(&after_ctors, profile != 2);
    char buf[256];
    char* end = append_stat(buf, "ld: us deps+tls=", loaded - start);
    end = append_stat(end, " prefault=", prefaulted - loaded);
    end = append_stat(end, " reloc=", relocated - prefaulted);
    end = append_stat(end, " perms+eh=", prepared - relocated);
    end = append_stat(end, " ctors=", done - prepared);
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
