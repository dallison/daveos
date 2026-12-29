#pragma once

#include "kresult.h"

#include <stddef.h>
#include <stdint.h>

inline constexpr uint32_t DAVEOS_MODULE_ABI = 1;

using ModuleInitFn = int (*)();
using ModuleExitFn = void (*)();

struct BuiltinModule {
  const char* name;
  ModuleInitFn init;
  ModuleExitFn exit;
};

/* Built-ins are registered via daveos_builtin_modules[] in builtin_mods.cc. */
#define DAVEOS_BUILTIN_MODULE(modname, init_fn, exit_fn)                      \
  static_assert(true, "use daveos_builtin_modules[] for " #modname)

struct Thread;

struct Module {
  const char* name;
  ModuleInitFn init;
  ModuleExitFn exit;
  void* base;
  size_t size;
  uint32_t refs;
  bool builtin;
  /* Non-null during init/exit, including while that thread sleeps. */
  Thread* lifecycle_thread;
  Module* next;
};

/* kernel_lock protects the table, lifecycle transitions and refs. No
 * blocking calls between checking a live module and taking its pin. */
namespace ModuleTable {
void init_builtins();
[[nodiscard]] KResult<Module*> begin_load(const char* name, ModuleInitFn init,
                                         ModuleExitFn exit, void* base,
                                         size_t size);
[[nodiscard]] KResult<Module*> begin_unload(const char* name);
void unregister(Module* m);
[[nodiscard]] Module* lifecycle_owner();
[[nodiscard]] bool try_get(Module* m);
void put(Module* m);
Module* list_head();
}  // namespace ModuleTable

/* Provided by builtin_mods.cc */
extern const BuiltinModule daveos_builtin_modules[];
extern const size_t daveos_builtin_modules_count;
