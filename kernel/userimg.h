#pragma once

#include <stddef.h>

/*
 * Catalog of ELFs/DSOs embedded in the kernel (.incbin). Published into
 * davefs during Vfs::init() so exec/dlopen work even on a blank volume.
 */
struct UserImage {
  const char* name; /* basename under dir ("hello", "libplug.so", …) */
  const char* dir;  /* "bin", "sbin", "demo" (/bin/demo), "lib", or "modules" */
  const void* data;
  size_t len;
};

namespace UserImages {
void init();
const UserImage* find(const char* name);
size_t count();
const UserImage* at(size_t index);
}  // namespace UserImages
