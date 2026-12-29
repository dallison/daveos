#pragma once

#include "kresult.h"

#include <stddef.h>
#include <stdint.h>

/*
 * Portable page-table interface for user address spaces.
 *
 * The descriptor format, table levels, and root switching are implemented
 * per architecture (arch/<isa>/pgtable.cc). Portable code (vmm.cc,
 * uaccess.cc) sees only a root handle and Leaf values, never raw entries.
 *
 * A root covers the user half [0, kUserEnd). Leaves are 4 KiB frames.
 */
namespace Pgtable {

/* Size of the user half a root can map (48-bit VA, TCR T0SZ=16). */
inline constexpr uintptr_t kUserEnd = UINT64_C(1) << 48;

/* One 4 KiB user mapping. The arch encodes it into a descriptor. */
struct Leaf {
  uintptr_t pa = 0;      /* frame physical address (page-aligned) */
  unsigned prot = 0;     /* VMM_PAGE_* access the mapping is for */
  bool cow = false;      /* frame is shared copy-on-write: installed R/O */
  bool want_rw = false;  /* becomes writable once the COW is broken */
  bool shared = false;   /* MAP_SHARED: fork does not copy-on-write it */
  bool locked = false;   /* mlock: private, no demand or COW path */
  bool device = false;   /* Device-nGnRnE MMIO: non-exec, not PMM-owned */

  /* Set by lookup/next only; ignored by install. */
  bool el0_read = false;  /* EL0 may read the page right now */
  bool el0_write = false; /* EL0 may write the page right now */
};

/* Allocate an empty root. */
[[nodiscard]] KStatus create(uint64_t** root) pre(root != nullptr);

/* Free every table under |root| and drop a reference on each leaf frame.
 * Null is accepted. */
void destroy(uint64_t* root);

/* Table frames reachable from |root|, root included. */
[[nodiscard]] size_t table_count(const uint64_t* root);

/* Leaf at |va| (page-aligned). False if unmapped. |out| may be null. */
[[nodiscard]] bool lookup(const uint64_t* root, uintptr_t va, Leaf* out);

/* First leaf at an address in [*va, end). On success *va is that address. */
[[nodiscard]] bool next(const uint64_t* root, uintptr_t* va, uintptr_t end,
                        Leaf* out) pre(out != nullptr);

/* Write |leaf| at |va|, creating intermediate tables. Replaces any leaf
 * there. Nomem if a table cannot be allocated; Inval if |leaf| is not
 * encodable (unknown prot). Does not touch frame reference counts. */
[[nodiscard]] KStatus install(uint64_t* root, uintptr_t va, const Leaf& leaf)
    pre(root != nullptr);

/* Remove the leaf at |va|. Does not touch frame reference counts. */
void clear(uint64_t* root, uintptr_t va) pre(root != nullptr);

/* Make |root| this CPU's user translation table. Hardware PAN writes TTBR0
 * now. Software PAN records it and leaves TTBR0 empty until the return to
 * EL0, so a kernel load of a user address faults. */
void activate(const uint64_t* root) pre(root != nullptr);

/* Kernel context: the next return to EL0 has no user translations. */
void activate_empty();

}  // namespace Pgtable
