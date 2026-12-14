#pragma once

#include <stdint.h>

namespace Genet {
int init();
void service(uint64_t now_ns);
}  // namespace Genet
