#include "irq_registry.h"

#include <new>

namespace {

IrqEntry* g_irqs = nullptr;

}  // namespace

namespace IrqRegistry {

KStatus register_irq(uint32_t irq, IrqHandlerFn handler, void* arg,
                     const char* name) {
  if (handler == nullptr || irq >= 1020u) {
    return kerr(KError::Inval);
  }
  for (IrqEntry* e = g_irqs; e != nullptr; e = e->next) {
    if (e->irq == irq) {
      return kerr(KError::Exist);
    }
  }
  auto* e = new IrqEntry{};
  if (e == nullptr) {
    return kerr(KError::Nomem);
  }
  e->irq = irq;
  e->handler = handler;
  e->arg = arg;
  e->name = name;
  e->next = g_irqs;
  g_irqs = e;
  return kok();
}

void unregister_irq(uint32_t irq) {
  IrqEntry** link = &g_irqs;
  while (*link != nullptr) {
    if ((*link)->irq == irq) {
      IrqEntry* dead = *link;
      *link = dead->next;
      delete dead;
      return;
    }
    link = &(*link)->next;
  }
}

bool dispatch(uint32_t irq) {
  for (IrqEntry* e = g_irqs; e != nullptr; e = e->next) {
    if (e->irq == irq) {
      e->handler(e->arg);
      return true;
    }
  }
  return false;
}

const char* name_of(uint32_t irq) {
  for (IrqEntry* e = g_irqs; e != nullptr; e = e->next) {
    if (e->irq == irq) {
      return e->name;
    }
  }
  return nullptr;
}

}  // namespace IrqRegistry
