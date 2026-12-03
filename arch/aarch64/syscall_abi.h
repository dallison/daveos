#pragma once

/*
 * AArch64 system call numbers (the __NR_* names the kernel dispatches on).
 * Portable code includes this header rather than a per-ABI libc path, so an
 * ISA port supplies its own table here.
 */
#include <davecc/linux/aarch64/syscall_numbers.h>
