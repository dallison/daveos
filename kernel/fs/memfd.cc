#include "memfd.h"

#include "fdtable.h"
#include "file.h"
#include "process.h"
#include "uaccess.h"
#include "vfs.h"

#include <string.h>

namespace {

KResult<int> install_anon(KRefPtr<Vnode> vn, unsigned flags) {
  auto file = File::open(std::move(vn), VFS_O_RDWR);
  if (!file) {
    return kerr_t<int>(KError::Nomem);
  }
  auto fd = Process::current->fds.adopt_file(file.release());
  if (!fd) {
    return fd;
  }
  if ((flags & kMfdCloexec) != 0) {
    Process::current->fds.set_cloexec(*fd, true);
  }
  return fd;
}

}  // namespace

KResult<int> memfd_sys_create(uintptr_t name_uaddr, unsigned flags) {
  if (Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  constexpr unsigned kKnown =
      kMfdCloexec | kMfdAllowSealing | kMfdNoexecSeal | kMfdExec;
  if ((flags & ~kKnown) != 0 ||
      ((flags & kMfdExec) != 0 && (flags & kMfdNoexecSeal) != 0)) {
    return kerr_t<int>(KError::Inval);
  }
  char name[VFS_COMP_MAX + 1];
  if (auto st = UAccess::copyinstr(name, name_uaddr, sizeof(name)); !st) {
    return kerr_t<int>(st.error());
  }
  for (const char* p = name; *p != '\0'; p++) {
    if (*p == '/') {
      return kerr_t<int>(KError::Inval);
    }
  }
  auto vn = Vnode::create(VnodeKind::Reg, name, nullptr, 0);
  if (!vn) {
    return kerr_t<int>(KError::Nomem);
  }
  uint32_t seals = 0;
  if ((flags & (kMfdAllowSealing | kMfdNoexecSeal)) == 0) {
    seals = kFSealSeal;
  }
  if ((flags & kMfdNoexecSeal) != 0) {
    seals |= kFSealExec;
  }
  vn->init_memfd(seals);
  return install_anon(std::move(vn), flags);
}

KResult<int> memfd_sys_secret(unsigned flags) {
  if (Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  if ((flags & ~kMfdCloexec) != 0) {
    return kerr_t<int>(KError::Inval);
  }
  auto vn = Vnode::create(VnodeKind::Reg, "secretmem", nullptr, 0);
  if (!vn) {
    return kerr_t<int>(KError::Nomem);
  }
  vn->init_secret();
  return install_anon(std::move(vn), flags);
}
