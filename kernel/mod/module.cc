#include "module.h"

#include "dev_registry.h"
#include "export.h"
#include "thread.h"

#include <new>
#include <stdio.h>
#include <string.h>

namespace {

Module* g_modules = nullptr;
const KernelExport* g_exports = nullptr;
size_t g_exports_n = 0;

}  // namespace

void daveos_export_init();

extern "C" void daveos_set_exports(const KernelExport* begin, size_t n) {
  g_exports = begin;
  g_exports_n = n;
}

const KernelExport* kernel_exports_begin() { return g_exports; }

const KernelExport* kernel_exports_end() {
  return g_exports != nullptr ? g_exports + g_exports_n : nullptr;
}

void* kernel_export_lookup(const char* name) {
  if (name == nullptr || g_exports == nullptr) {
    return nullptr;
  }
  for (size_t i = 0; i < g_exports_n; i++) {
    if (g_exports[i].name != nullptr && strcmp(g_exports[i].name, name) == 0) {
      return g_exports[i].addr;
    }
  }
  return nullptr;
}

namespace ModuleTable {

void init_builtins() {
  daveos_export_init();
  for (size_t i = 0; i < daveos_builtin_modules_count; i++) {
    const BuiltinModule* b = &daveos_builtin_modules[i];
    if (b->name == nullptr || b->init == nullptr) {
      continue;
    }
    printf("builtin module: %s\n", b->name);
    int rc = b->init();
    if (rc != 0) {
      printf("builtin module %s init failed (%d)\n", b->name, rc);
      continue;
    }
    Module* m = new Module{};
    if (m == nullptr) {
      printf("builtin module %s: OOM tracking\n", b->name);
      continue;
    }
    m->name = b->name;
    m->init = b->init;
    m->exit = b->exit;
    m->base = nullptr;
    m->size = 0;
    m->refs = 1;
    m->builtin = true;
    m->next = g_modules;
    g_modules = m;
  }
}

static Module* find(const char* name) {
  if (name == nullptr) {
    return nullptr;
  }
  for (Module* m = g_modules; m != nullptr; m = m->next) {
    if (m->name != nullptr && strcmp(m->name, name) == 0) {
      return m;
    }
  }
  return nullptr;
}

KResult<Module*> begin_load(const char* name, ModuleInitFn init,
                           ModuleExitFn exit, void* base, size_t size) {
  if (name == nullptr || name[0] == '\0' || init == nullptr ||
      scheduler.current == nullptr) {
    return kerr_t<Module*>(KError::Inval);
  }
  if (find(name) != nullptr) {
    return kerr_t<Module*>(KError::Exist);
  }
  Module* m = new (std::nothrow) Module{};
  if (m == nullptr) {
    return kerr_t<Module*>(KError::Nomem);
  }
  m->name = name;
  m->init = init;
  m->exit = exit;
  m->base = base;
  m->size = size;
  m->refs = 1;
  m->builtin = false;
  m->lifecycle_thread = scheduler.current;
  m->next = g_modules;
  g_modules = m;
  return m;
}

KResult<Module*> begin_unload(const char* name) {
  Module* m = find(name);
  if (m == nullptr) {
    return kerr_t<Module*>(KError::NotFound);
  }
  if (m->builtin || scheduler.current == nullptr) {
    return kerr_t<Module*>(KError::Inval);
  }
  if (m->lifecycle_thread != nullptr || m->refs != 1) {
    return kerr_t<Module*>(KError::Busy);
  }
  m->lifecycle_thread = scheduler.current;
  return m;
}

void unregister(Module* m) {
  /* Also covers partial init and modules without an exit hook. */
  DevRegistry::remove_module_devices(m);
  for (Module** link = &g_modules; *link != nullptr; link = &(*link)->next) {
    if (*link == m) {
      *link = m->next;
      delete m;
      return;
    }
  }
}

Module* lifecycle_owner() {
  Thread* self = scheduler.current;
  for (Module* m = g_modules; m != nullptr; m = m->next) {
    if (self != nullptr && m->lifecycle_thread == self) {
      return m;
    }
  }
  return nullptr;
}

bool try_get(Module* m) {
  if (m->lifecycle_thread != nullptr || m->refs == UINT32_MAX) {
    return false;
  }
  m->refs++;
  return true;
}

void put(Module* m) {
  if (m->refs > 1) {
    m->refs--;
  }
}

Module* list_head() { return g_modules; }

}  // namespace ModuleTable
