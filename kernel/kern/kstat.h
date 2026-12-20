#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Kernel performance counters for /proc/kstat and /bin/kstat.
 * IRQ/IPI notes run from irq_handle under the kernel lock.
 */
namespace KStat {

void note_irq(uint32_t irq);
void note_ipi(uint32_t sgi);
void note_spurious();

void reset();

/* Format text for /proc/kstat; returns bytes written excluding NUL. */
size_t format(char* buf, size_t buflen);

}  // namespace KStat
