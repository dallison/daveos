#pragma once

#include <stddef.h>

/*
 * Catalog of ELFs embedded in the kernel (.incbin). Published into the
 * ramfs root during Vfs::init() so Process::exec can load them by path.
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

