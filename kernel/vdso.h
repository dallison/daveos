#pragma once

#include "kresult.h"

#include <cstddef>
#include <cstdint>

/* Must match user/vdso/vdso_data.h. */
struct DaveOsVdsoData {
  uint64_t seq;
  uint64_t freq;
  int64_t wall_offset_ns;
  uint64_t mono_res_ns;
};

inline constexpr uintptr_t USER_VVAR_BASE = UINT64_C(0x80403000);
inline constexpr uintptr_t USER_VDSO_BASE = UINT64_C(0x80404000);

/* Boot: embed pages, parse ELF, enable EL0 CNTPCT, publish first vvar. */
void vdso_init();

/* Refresh vvar after timer freq / wall-offset changes. */
void vdso_update(uint64_t freq, int64_t wall_offset_ns);

/* Map shared vvar + vdso ELF into a user address space. */
[[nodiscard]] KStatus vdso_map(class AddrSpace& as);

/* Absolute EL0 VA of __kernel_rt_sigreturn (for signal LR). */
[[nodiscard]] uintptr_t vdso_rt_sigreturn_va();
