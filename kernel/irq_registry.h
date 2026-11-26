#pragma once

#include "kresult.h"

#include <stdint.h>

using IrqHandlerFn = void (*)(void* arg);

struct IrqEntry {
  uint32_t irq;
  IrqHandlerFn handler;
  void* arg;
  IrqEntry* next;
};

namespace IrqRegistry {
[[nodiscard]] KStatus register_irq(uint32_t irq, IrqHandlerFn handler,
                                   void* arg);
void unregister_irq(uint32_t irq);
/* Returns true if a registered handler ran. */
bool dispatch(uint32_t irq);
}  // namespace IrqRegistry
