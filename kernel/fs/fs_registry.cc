#include "fs_registry.h"

#include <new>
#include <string.h>

namespace {

FsTypeEntry* g_fs_types = nullptr;

}  // namespace

namespace FsRegistry {

KStatus register_filesystem(const char* name, FsMountFn mount) {
  if (name == nullptr || name[0] == '\0' || mount == nullptr) {
    return kerr(KError::Inval);
  }
  if (lookup(name) != nullptr) {
    return kerr(KError::Exist);
  }
  auto* e = new FsTypeEntry{};
  if (e == nullptr) {
    return kerr(KError::Nomem);
  }
  e->name = name;
  e->mount = mount;
  e->next = g_fs_types;
  g_fs_types = e;
  return kok();
}

void unregister_filesystem(const char* name) {
  if (name == nullptr) {
    return;
  }
  FsTypeEntry** link = &g_fs_types;
  while (*link != nullptr) {
    if (strcmp((*link)->name, name) == 0) {
      FsTypeEntry* dead = *link;
      *link = dead->next;
      delete dead;
      return;
    }
    link = &(*link)->next;
  }
}

FsTypeEntry* head() { return g_fs_types; }

FsTypeEntry* lookup(std::string_view name) {
  for (FsTypeEntry* e = g_fs_types; e != nullptr; e = e->next) {
    if (e->name != nullptr && name == e->name) {
      return e;
    }
  }
  return nullptr;
}

}  // namespace FsRegistry
