#pragma once

#include "kref.h"
#include "kresult.h"
#include "vmm.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

class Process;

/* Shared ELF image bytes / compact dynsym blob across fork-cloned DynObjects. */
struct DynImageBytes {
  void ref() { ++ref_; }
  void put() {
    if (--ref_ <= 0) {
      delete this;
    }
  }

  std::unique_ptr<uint8_t[]> image;
  size_t image_len = 0;
  std::unique_ptr<uint8_t[]> sym_blob;
  int ref_ = 1;
};

static_assert(IntrusiveRefCounted<DynImageBytes>);

/*
 * In-process dynamic linker (DaveCC Loader-inspired).
 *
 * Loads ET_DYN / PT_DYNAMIC images into a process address space, applies
 * AArch64 RELA (RELATIVE / GLOB_DAT / ABS64 / JUMP_SLOT), resolves via
 * GNU hash (or linear dynsym), and tracks a per-process link map for
 * dlopen / dlsym / dlclose and DT_NEEDED at exec.
 */
struct DynObject {
  char name[64]{};
  /* Directory of the loaded path for $ORIGIN in DT_RUNPATH / DT_RPATH. */
  char origin_dir[64]{};
  /* Owning hold for |image| / |sym_blob|; shared across fork clones. */
  KRefPtr<DynImageBytes> bytes;
  uint8_t* image = nullptr; /* view into bytes->image */
  size_t image_len = 0;
  /* Compact copy of .dynsym + .dynstr (+ optional .gnu.hash) for large
   * PT_INTERP mains where retaining the full ELF would exhaust kernel heap. */
  uint8_t* sym_blob = nullptr; /* view into bytes->sym_blob */
  uintptr_t load_bias = 0;
  uintptr_t map_start = 0; /* page-aligned min VA */
  uintptr_t map_end = 0;   /* page-aligned exclusive max VA */
  int refcount = 1;        /* per-process dlopen holds */
  bool global = true;
  bool relocated = false;  /* GOT/RELA already applied in this VA */
  /* load_image mapped these pages. The exec image is registered, not owned. */
  bool owns_mapping = false;
  /* Last dlclose is waiting for userspace to run fini before unmap. */
  bool unloading = false;
  DynObject* next = nullptr; /* link-map search order */

  /* Cached DT_SYMTAB / DT_GNU_HASH (filled on link / first lookup). */
  const void* cached_syms = nullptr; /* Elf64_Sym* */
  const char* cached_strtab = nullptr;
  const uint8_t* cached_gnu_hash = nullptr;
  size_t cached_nsyms = 0;
  bool dyn_cached = false;

  /* Streamed main: link-time addresses in the process, never kernel
   * pointers. The image stays mapped at the same VAs across fork. */
  struct MappedSymbols {
    uintptr_t syms = 0;
    uintptr_t strings = 0;
    size_t strsz = 0;
    uintptr_t hash = 0;
  } mapped;
};

namespace DynLoad {

/* True when the ELF has a usable PT_DYNAMIC payload in |image|. */
[[nodiscard]] bool image_has_dynamic(std::span<const uint8_t> image);
/* True when program headers list PT_DYNAMIC (payload may live only in the
 * mapped address space — compact streamed ET_EXEC headers omit file bytes). */
[[nodiscard]] bool image_lists_dynamic(std::span<const uint8_t> image);

/* e_entry + load_bias (0 if |obj| is null). */
[[nodiscard]] uintptr_t entry(const DynObject* obj);

/* Map |image| into |p| at |preferred_base| (0 = auto for ET_DYN).
 * If |owned| holds the same bytes as |image|, take ownership instead of
 * allocating a second kernel copy. */
[[nodiscard]] KResult<DynObject*> load_image(
    Process* p, std::span<const uint8_t> image, const char* name,
    uintptr_t preferred_base, std::unique_ptr<uint8_t[]> owned = {});

/* Read path from VFS (cwd-relative) and load. */
[[nodiscard]] KResult<DynObject*> load_path(Process* p, const char* path,
                                            uintptr_t preferred_base,
                                            bool interpreter = false);

/*
 * Register an already-mapped ET_EXEC main (fixed link VAs, bias 0) on the
 * process link map for symbol lookup only. Does not remap or relocate —
 * used by the PT_INTERP path so dlopen'd DT_NEEDED can resolve CRT symbols
 * that live in the main (libcdaveos_crt.a) before userland ld.so relocates.
 * Large full-file images (>1 MiB) register a bias-0 stub and keep only
 * dynsym in the kernel (userland ld owns reloc). Compact streamed images
 * (phdrs only) use the GNU hash in the user mapping on demand. Legacy
 * objects without GNU hash still retain the compact symbol blob.
 * |owned| is only released when this function retains the buffer.
 */
[[nodiscard]] KResult<DynObject*> register_mapped_main(
    Process* p, std::span<const uint8_t> image, const char* name,
    std::unique_ptr<uint8_t[]>* owned = nullptr, uintptr_t load_bias = 0);

/*
 * Register an already-mapped ET_DYN DSO (loaded by userland ld-daveos) on the
 * process link map for dlsym(RTLD_DEFAULT, ...) and dlopen cache hits. Reads
 * only ehdr+phdrs from the file and pulls dynsym from the user mapping —
 * does not slurp the whole library into the kernel heap.
 */
[[nodiscard]] KResult<DynObject*> register_mapped_dso(
    Process* p, const char* path, uintptr_t bias, uintptr_t map_start,
    uintptr_t map_end);

/* Apply relocs for |obj| using the process link map for symbol lookup. */
[[nodiscard]] KStatus relocate(Process* p, DynObject* obj);

/* Load DT_NEEDED closure for |obj| (already mapped), then relocate all. */
[[nodiscard]] KStatus load_needed_and_relocate(Process* p, DynObject* obj);

/* Resolve |name| across GLOBAL objects (and |only| if non-null). */
[[nodiscard]] uintptr_t find_symbol(Process* p, const char* name,
                                    DynObject* only = nullptr);

/* O(1) average link-map lookups (hash by cookie / basename). */
[[nodiscard]] uintptr_t object_cookie(const DynObject* obj);
[[nodiscard]] DynObject* find_by_cookie(Process* p, uintptr_t cookie);
[[nodiscard]] DynObject* find_by_name(Process* p, const char* name);

void link(Process* p, DynObject* obj);
void unlink(Process* p, DynObject* obj);
void destroy(DynObject* obj);

/* Basename index only. The cookie stays so the handle still resolves. */
void forget_name(Process* p, DynObject* obj);
void remember_name(Process* p, DynObject* obj);

/* Runtime addresses of DT_FINI and DT_FINI_ARRAY (count is a pointer count). */
struct DynFini {
  uintptr_t fini = 0;
  uintptr_t array = 0;
  uint64_t count = 0;
};
void object_fini(const DynObject* obj, DynFini* out);
void clear_link_map(Process* p);

/*
 * Zygote / fork: copy parent's link map onto |child| after as.clone_from.
 * Shares ELF image bytes (refcounted); keeps load_bias / cookies so the
 * child's dlopen hits find_by_name and does not remap. Child starts each
 * object at refcount 1. |child| must have an empty link map.
 */
[[nodiscard]] KStatus clone_link_map(Process* parent, Process* child);

/* Run DT_INIT / DT_INIT_ARRAY for |obj| (user call via temporary entry). */
[[nodiscard]] KStatus run_init(Process* p, DynObject* obj);

}  // namespace DynLoad
