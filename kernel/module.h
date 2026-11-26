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

struct Module {
  const char* name;
  ModuleInitFn init;
  ModuleExitFn exit;
  void* base;
  size_t size;
  uint32_t refs;
  bool builtin;
  Module* next;
};

namespace ModuleTable {
void init_builtins();
[[nodiscard]] Module* find(const char* name);
[[nodiscard]] KResult<Module*> register_loaded(const char* name,
                                                 ModuleInitFn init,
                                                 ModuleExitFn exit, void* base,
                                                 size_t size);
[[nodiscard]] KStatus unregister(const char* name);
void get(Module* m);
void put(Module* m);
Module* list_head();
}  // namespace ModuleTable

/* Provided by builtin_mods.cc */
extern const BuiltinModule daveos_builtin_modules[];
extern const size_t daveos_builtin_modules_count;
