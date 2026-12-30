#pragma once

#include <stdint.h>

namespace Genet {
int init();
void service(uint64_t now_ns);
/* Mask the controller and stop both DMA engines, whoever drives it. False
 * when they do not stop in time and may still write to memory. */
bool stop_dma();
}  // namespace Genet
