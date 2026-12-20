#pragma once

#include "kresult.h"

#include <stdint.h>

using IrqHandlerFn = void (*)(void* arg);

struct IrqEntry {
  uint32_t irq;
  IrqHandlerFn handler;
  void* arg;
  const char* name;
  IrqEntry* next;
};

namespace IrqRegistry {
[[nodiscard]] KStatus register_irq(uint32_t irq, IrqHandlerFn handler,
                                   void* arg, const char* name = nullptr);
void unregister_irq(uint32_t irq);
/* Returns true if a registered handler ran. */
bool dispatch(uint32_t irq);
/* Registered name, or nullptr. */
const char* name_of(uint32_t irq);
}  // namespace IrqRegistry
