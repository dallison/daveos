#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Kernel command line from QEMU/firmware DTB /chosen/bootargs (-append).
 * Captured early while the low identity map is still live.
 */
namespace Cmdline {

/* Copy bootargs from |dtb_pa| into a static buffer. Safe if dtb_pa==0. */
void capture(uintptr_t dtb_pa);

const char* raw();

/* True if a whitespace-separated token equals |token| exactly. */
bool has(const char* token);

/*
 * For the first token of the form key=value whose key matches |key|,
 * return a pointer to value (inside the cmdline buffer). Else nullptr.
 */
const char* value(const char* key);

}  // namespace Cmdline

extern "C" void cmdline_capture(uintptr_t dtb_pa);
