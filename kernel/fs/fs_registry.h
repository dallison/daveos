#pragma once

#include "fs.h"
#include "kresult.h"

#include <string_view>

class Vnode;

/*
 * Filesystem type plugins. |mount| fills |fs_out|/|root_out|/|owns_out| and
 * a short source label for getmounts. Return kok() on success.
 */
using FsMountFn = KStatus (*)(std::string_view source, Vnode* cwd,
                              Filesystem** fs_out, FsNodeId* root_out,
                              bool* owns_out, char* src_label,
                              size_t src_label_len);

struct FsTypeEntry {
  const char* name;
  FsMountFn mount;
  FsTypeEntry* next;
};

namespace FsRegistry {
/* Release a built-in secondary volume and its backing device, if any. */
void release_builtin(Filesystem* fs);
[[nodiscard]] KStatus register_filesystem(const char* name, FsMountFn mount);
void unregister_filesystem(const char* name);
[[nodiscard]] FsTypeEntry* lookup(std::string_view name);
/* Head of the registered-type list (may be null). */
[[nodiscard]] FsTypeEntry* head();
}  // namespace FsRegistry
