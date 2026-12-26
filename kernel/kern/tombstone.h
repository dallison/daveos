#pragma once

#include <stdint.h>

struct TrapFrame;

/* Create /var/crash/tombstone on the root filesystem and keep the previous
 * crash as tombstone.prev. Safe to call once after vfs.init(). */
void tombstone_prepare();

/* True after a kernel crash has started writing a tombstone. Mutexes must
 * not sleep on this path, and other CPUs park in irq_entry. */
[[nodiscard]] bool kernel_panicking();
[[nodiscard]] uint32_t kernel_panic_cpu();

/* Kernel sync fault: dump registers, stacks, processes, threads, and klog. */
void tombstone_kernel_crash(const char* reason, const TrapFrame* tf,
                            uint64_t syndrome, uint64_t far, uint64_t sp,
                            bool overflow, uint64_t overflow_sp);

/* abort / contract / unexpected exception with no trap frame. */
void tombstone_kernel_panic(const char* reason);

/* Write a tombstone and read it back. Prints tombstone: ok on success. */
void tombstone_self_check();
