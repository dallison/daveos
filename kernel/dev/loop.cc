#include "loop.h"

#include "block.h"
#include "blkopen.h"
#include "daveos_syscalls.h"
#include "file.h"
#include "process.h"
#include "uaccess.h"

#include <new>
#include <stdio.h>
#include <string.h>

namespace {

struct LoopSlot {
  LoopDevice dev;
  bool detaching = false;
  bool automatic = false;
  char path[LOOP_PATH_MAX]{};
  uint32_t rdev = 0;
  char name[8]{};
};

LoopSlot g_loops[VFS_LOOP_MAX];
bool g_ready = false;

void copy_path(char* dst, size_t dst_len, const char* src) {
  if (dst == nullptr || dst_len == 0) {
    return;
  }
  if (src == nullptr) {
    dst[0] = '\0';
    return;
  }
  size_t n = strlen(src);
  if (n >= dst_len) {
    n = dst_len - 1;
  }
  memcpy(dst, src, n);
  dst[n] = '\0';
}

}  // namespace

void LoopDevice::bind(KRefPtr<Vnode> file, uint64_t bytes) {
  file_ = std::move(file);
  size_ = bytes;
}

void LoopDevice::unbind() {
  file_.reset();
  size_ = 0;
}

uint32_t LoopDevice::block_count() const {
  if (!file_ || size_ == 0) {
    return 0;
  }
  uint64_t n = (size_ + BLOCK_SIZE - 1) / BLOCK_SIZE;
  if (n > 0xffffffffu) {
    return 0xffffffffu;
  }
  return static_cast<uint32_t>(n);
}

KStatus LoopDevice::copy_from_file(uint64_t off, void* dst, size_t len) {
  if (!file_) {
    return kerr(KError::Nxio);
  }
  if (len == 0) {
    return kok();
  }
  if (dst == nullptr || off >= size_) {
    return kerr(KError::Inval);
  }
  size_t n = len;
  if (size_ - off < n) {
    n = static_cast<size_t>(size_ - off);
  }
  auto got = file_->kernel_read(static_cast<size_t>(off), dst, n);
  if (!got) {
    return kerr(got.error());
  }
  if (*got != n) {
    return kerr(KError::Inval);
  }
  if (n < len) {
    memset(static_cast<uint8_t*>(dst) + n, 0, len - n);
  }
  return kok();
}

KStatus LoopDevice::copy_to_file(uint64_t off, const void* src, size_t len) {
  if (!file_) {
    return kerr(KError::Nxio);
  }
  if (len == 0) {
    return kok();
  }
  if (src == nullptr || off >= size_) {
    return kerr(KError::Inval);
  }
  size_t n = len;
  if (size_ - off < n) {
    n = static_cast<size_t>(size_ - off);
  }
  auto wrote = file_->kernel_write(static_cast<size_t>(off), src, n);
  if (!wrote) {
    return kerr(wrote.error());
  }
  if (*wrote != n) {
    return kerr(KError::Inval);
  }
  return kok();
}

KStatus LoopDevice::read(uint32_t block, std::span<uint8_t> out) {
  if (out.size() < BLOCK_SIZE) {
    return kerr(KError::Inval);
  }
  return read_sectors(block, 1, out.data());
}

KStatus LoopDevice::write(uint32_t block, std::span<const uint8_t> in) {
  if (in.size() < BLOCK_SIZE) {
    return kerr(KError::Inval);
  }
  return write_sectors(block, 1, in.data());
}

KStatus LoopDevice::read_sectors(uint32_t sector, uint32_t count, void* out) {
  if (count == 0) {
    return kok();
  }
  if (!file_) {
    return kerr(KError::Nxio);
  }
  if (out == nullptr || sector >= block_count() ||
      count > block_count() - sector) {
    return kerr(KError::Inval);
  }
  block_begin_io(false, count);
  const uint64_t off = static_cast<uint64_t>(sector) * BLOCK_SIZE;
  const size_t bytes = static_cast<size_t>(count) * BLOCK_SIZE;
  auto st = copy_from_file(off, out, bytes);
  if (st) {
    block_note_io(false, count);
  }
  return st;
}

KStatus LoopDevice::write_sectors(uint32_t sector, uint32_t count,
                                  const void* in) {
  if (count == 0) {
    return kok();
  }
  if (!file_) {
    return kerr(KError::Nxio);
  }
  if (in == nullptr || sector >= block_count() ||
      count > block_count() - sector) {
    return kerr(KError::Inval);
  }
  block_begin_io(true, count);
  const uint64_t off = static_cast<uint64_t>(sector) * BLOCK_SIZE;
  const size_t bytes = static_cast<size_t>(count) * BLOCK_SIZE;
  auto st = copy_to_file(off, in, bytes);
  if (st) {
    block_note_io(true, count);
  }
  return st;
}

KStatus LoopDevice::flush() {
  if (!file_) {
    return kerr(KError::Nxio);
  }
  if (file_->fs() != nullptr) {
    return file_->fs()->sync();
  }
  return kok();
}

namespace LoopCtl {

void init() {
  if (g_ready) {
    return;
  }
  for (uint32_t i = 0; i < VFS_LOOP_MAX; i++) {
    LoopSlot& slot = g_loops[i];
    /* Boot skips C++ global constructors; materialize the BlockDevice vtable. */
    new (&slot.dev) LoopDevice();
    slot.rdev = VFS_RDEV_LOOP_BASE + i;
    snprintf(slot.name, sizeof(slot.name), "loop%u", i);
    slot.path[0] = '\0';
    (void)BlockNodes::register_plain(slot.name, slot.rdev, &slot.dev);
  }
  g_ready = true;
}

bool is_loop(uint32_t rdev) {
  return rdev >= VFS_RDEV_LOOP_BASE &&
         rdev < VFS_RDEV_LOOP_BASE + VFS_LOOP_MAX;
}

int index_of(uint32_t rdev) {
  if (!is_loop(rdev)) {
    return -1;
  }
  return static_cast<int>(rdev - VFS_RDEV_LOOP_BASE);
}

LoopDevice* device(int index) {
  if (index < 0 || static_cast<uint32_t>(index) >= VFS_LOOP_MAX) {
    return nullptr;
  }
  // An automatic attachment belongs to the VFS. A new service source
  // must not prevent its owner's failure cleanup or unmount from detaching.
  LoopSlot& slot = g_loops[index];
  return slot.detaching || slot.automatic ? nullptr : &slot.dev;
}

bool uses_backing(const Vnode* file) {
  for (const auto& slot : g_loops) {
    if (slot.dev.file() == file) return true;
  }
  return false;
}

const char* path(int index) {
  if (index < 0 || static_cast<uint32_t>(index) >= VFS_LOOP_MAX) {
    return "";
  }
  return g_loops[index].path;
}

KStatus attach_vnode(int index, KRefPtr<Vnode> file, const char* path) {
  if (index < 0 || static_cast<uint32_t>(index) >= VFS_LOOP_MAX || !file) {
    return kerr(KError::Inval);
  }
  if (file->kind() != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }
  LoopSlot& slot = g_loops[index];
  if (slot.detaching || slot.dev.attached()) {
    return kerr(KError::Busy);
  }
  auto bytes = file->byte_size();
  if (!bytes) {
    return kerr(bytes.error());
  }
  if (*bytes == 0) {
    return kerr(KError::Inval);
  }
  // byte_size() can sleep on a filesystem RPC. Recheck the slot and publish
  // the file, size and label without another blocking operation in between.
  if (slot.detaching || slot.dev.attached() || file->image_busy())
    return kerr(KError::Busy);
  slot.dev.bind(std::move(file), *bytes);
  copy_path(slot.path, sizeof(slot.path), path);
  return kok();
}

KStatus attach_path(int index, std::string_view path, Vnode* cwd) {
  auto cwd_pin = KRefPtr<Vnode>::share(cwd);
  auto vn = vfs.lookup(path, cwd, true);
  if (!vn) {
    return kerr(KError::NotFound);
  }
  char abs[LOOP_PATH_MAX];
  abs[0] = '\0';
  if (!vfs.realpath(path, cwd, abs, sizeof(abs))) {
    if (path.size() >= sizeof(abs)) {
      return kerr(KError::Inval);
    }
    memcpy(abs, path.data(), path.size());
    abs[path.size()] = '\0';
  }
  return attach_vnode(index, std::move(vn), abs);
}

KResult<int> attach_free(KRefPtr<Vnode> file, const char* path) {
  for (int i = 0; i < static_cast<int>(VFS_LOOP_MAX); i++) {
    if (!g_loops[i].detaching && !g_loops[i].dev.attached()) {
      if (auto st = attach_vnode(i, file, path); !st) {
        if (st.error() == KError::Busy) continue;
        return kerr_t<int>(st.error());
      }
      g_loops[i].automatic = true;
      return i;
    }
  }
  return kerr_t<int>(KError::Busy);
}

KStatus detach(int index) {
  if (index < 0 || static_cast<uint32_t>(index) >= VFS_LOOP_MAX) {
    return kerr(KError::Inval);
  }
  LoopSlot& slot = g_loops[index];
  if (slot.detaching || slot.dev.pinned()) return kerr(KError::Busy);
  if (!slot.dev.attached()) {
    return kerr(KError::Inval);
  }
  // Don't let a mount pin the old backing while flush or last put sleeps.
  slot.detaching = true;
  (void)slot.dev.flush();
  slot.dev.unbind();
  slot.path[0] = '\0';
  slot.automatic = false;
  slot.detaching = false;
  return kok();
}

KResult<int64_t> ioctl(uint32_t rdev, unsigned long req, uintptr_t arg) {
  const int index = index_of(rdev);
  if (index < 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (req == DAVEOS_LOOP_CLR_FD) {
    if (g_loops[index].automatic) return kerr_t<int64_t>(KError::Busy);
    if (auto st = detach(index); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{0};
  }
  if (req == DAVEOS_LOOP_GET_PATH) {
    char buf[LOOP_PATH_MAX];
    memset(buf, 0, sizeof(buf));
    copy_path(buf, sizeof(buf), g_loops[index].path);
    if (arg == 0 || !UAccess::copyout(arg, buf, sizeof(buf))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    return int64_t{0};
  }
  if (req == DAVEOS_LOOP_SET_PATH) {
    char path_buf[VFS_NAME_MAX];
    if (arg == 0) {
      return kerr_t<int64_t>(KError::Fault);
    }
    if (auto st = UAccess::copyinstr(path_buf, arg, sizeof(path_buf)); !st) {
      return kerr_t<int64_t>(st.error());
    }
    Vnode* cwd =
        Process::current != nullptr ? Process::current->fds.cwd() : nullptr;
    if (auto st = attach_path(index, path_buf, cwd); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{0};
  }
  if (req == DAVEOS_LOOP_SET_FD) {
    if (Process::current == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    File* f = Process::current->fds.file(static_cast<int>(arg));
    if (f == nullptr || f->vnode() == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    Vnode* vn = f->vnode();
    char abs[LOOP_PATH_MAX];
    abs[0] = '\0';
    std::string_view nm = vn->name();
    size_t n = nm.size();
    if (n >= sizeof(abs)) {
      n = sizeof(abs) - 1;
    }
    memcpy(abs, nm.data(), n);
    abs[n] = '\0';
    if (auto st = attach_vnode(index, KRefPtr<Vnode>::share(vn), abs); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{0};
  }
  return kerr_t<int64_t>(KError::Inval);
}

}  // namespace LoopCtl
