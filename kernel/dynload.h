#pragma once

#include "kresult.h"
#include "vmm.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

class Process;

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
  uint8_t* image = nullptr; /* kernel-owned file bytes */
  size_t image_len = 0;
  uintptr_t load_bias = 0;
  uintptr_t map_start = 0; /* page-aligned min VA */
  uintptr_t map_end = 0;   /* page-aligned exclusive max VA */
  int refcount = 1;
  bool global = true;
  DynObject* next = nullptr;
};

namespace DynLoad {

/* True when the ELF has a usable PT_DYNAMIC (needs reloc / DT_NEEDED). */
[[nodiscard]] bool image_has_dynamic(std::span<const uint8_t> image);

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
                                            uintptr_t preferred_base);

/* Apply relocs for |obj| using the process link map for symbol lookup. */
[[nodiscard]] KStatus relocate(Process* p, DynObject* obj);

/* Load DT_NEEDED closure for |obj| (already mapped), then relocate all. */
[[nodiscard]] KStatus load_needed_and_relocate(Process* p, DynObject* obj);

/* Resolve |name| across GLOBAL objects (and |only| if non-null). */
[[nodiscard]] uintptr_t find_symbol(Process* p, const char* name,
                                    DynObject* only = nullptr);

void link(Process* p, DynObject* obj);
void unlink(Process* p, DynObject* obj);
void destroy(DynObject* obj);

/* Run DT_INIT / DT_INIT_ARRAY for |obj| (user call via temporary entry). */
[[nodiscard]] KStatus run_init(Process* p, DynObject* obj);

}  // namespace DynLoad
