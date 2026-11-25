#pragma once

#include <stddef.h>

/*
 * Catalog of ELFs embedded in the kernel (.incbin). Used by exec and
 * mounted read-only into the ramfs VFS.
 */
struct UserImage {
  const char* name;
  const void* data;
  size_t len;
};

namespace UserImages {
void init();
const UserImage* find(const char* name);
size_t count();
const UserImage* at(size_t index);
}  // namespace UserImages

