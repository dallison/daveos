#ifndef DAVEOS_USERIMG_H_
#define DAVEOS_USERIMG_H_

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

#endif /* DAVEOS_USERIMG_H_ */
