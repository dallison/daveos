#include "subspace/shm_file.h"

#include "pmm.h"

#include <cstring>
#include <stdio.h>

namespace subspace {

namespace {

constexpr size_t kPage = PAGE_SIZE;

KStatus write_pages(Vnode* vn, size_t offset, const uint8_t* src, size_t len,
                    uint8_t fill, bool use_fill) {
  if (vn == nullptr || !vn->has_shm_pages()) {
    return kerr(KError::Inval);
  }
  if (offset > vn->size() || len > vn->size() - offset) {
    return kerr(KError::Inval);
  }
  size_t done = 0;
  while (done < len) {
    size_t off = offset + done;
    size_t page_i = off / kPage;
    size_t page_off = off % kPage;
    void* page = vn->shm_page(page_i);
    if (page == nullptr) {
      return kerr(KError::Nomem);
    }
    size_t n = kPage - page_off;
    if (n > len - done) {
      n = len - done;
    }
    if (use_fill) {
      std::memset(static_cast<uint8_t*>(page) + page_off, fill, n);
    } else {
      std::memcpy(static_cast<uint8_t*>(page) + page_off, src + done, n);
    }
    done += n;
  }
  return kok();
}

KResult<ShmFile> prepare_shm(KRefPtr<Vnode> vn, size_t size, bool contiguous,
                             uintptr_t prefer_below) {
  if (!vn) {
    return kerr_t<ShmFile>(KError::Nomem);
  }
  auto pages = contiguous ? vn->ensure_shm_pages_contiguous(size, prefer_below)
                          : vn->ensure_shm_pages(size);
  if (!pages) {
    return kerr_t<ShmFile>(pages.error());
  }
  if (auto st = vn->resize(size); !st) {
    return kerr_t<ShmFile>(st.error());
  }
  if (auto st = write_pages(vn.get(), 0, nullptr, size, 0, true); !st) {
    return kerr_t<ShmFile>(st.error());
  }
  auto file = File::open(vn, VFS_O_RDWR);
  if (!file) {
    return kerr_t<ShmFile>(KError::Nomem);
  }
  return ShmFile{std::move(file), std::move(vn), size};
}

}  // namespace

KResult<ShmFile> shm_create(const char* name, size_t size, bool contiguous,
                            bool anonymous, uintptr_t prefer_below) {
  if (name == nullptr || name[0] == '\0' || size == 0) {
    return kerr_t<ShmFile>(KError::Inval);
  }
  if (anonymous) {
    return prepare_shm(Vnode::create(VnodeKind::Reg, name, nullptr, 0), size,
                       contiguous, prefer_below);
  }

  char path[VFS_NAME_MAX];
  const char prefix[] = "/dev/shm/";
  size_t nlen = std::strlen(name);
  if (sizeof(prefix) - 1 + nlen + 1 > sizeof(path)) {
    return kerr_t<ShmFile>(KError::Inval);
  }
  std::memcpy(path, prefix, sizeof(prefix) - 1);
  std::memcpy(path + sizeof(prefix) - 1, name, nlen + 1);

  /*
   * Ensure /dev/shm exists. Normal boots mount tmpfs there in Vfs::init;
   * empty/failed rootfs leaves a bare ramfs root with neither /dev nor shm.
   */
  if (!vfs.lookup("/dev/shm", nullptr, true)) {
    (void)vfs.mkdir("/dev", nullptr);
    (void)vfs.mkdir("/dev/shm", nullptr);
  }

  /* Replace any leftover object from a prior boot of the same name. */
  (void)vfs.unlink(path, nullptr);

  auto created = vfs.create_file(path, nullptr);
  if (!created) {
    return kerr_t<ShmFile>(created.error());
  }
  auto out = prepare_shm(*created, size, contiguous, prefer_below);
  if (!out) {
    (void)vfs.unlink(path, nullptr);
  }
  return out;
}

KStatus shm_kfill(Vnode* vn, size_t offset, uint8_t value, size_t len) {
  return write_pages(vn, offset, nullptr, len, value, true);
}

KStatus shm_kwrite(Vnode* vn, size_t offset, const void* src, size_t len) {
  return write_pages(vn, offset, static_cast<const uint8_t*>(src), len, 0,
                     false);
}

KStatus shm_kread(Vnode* vn, size_t offset, void* dst, size_t len) {
  if (vn == nullptr || !vn->has_shm_pages()) {
    return kerr(KError::Inval);
  }
  if (offset > vn->size() || len > vn->size() - offset) {
    return kerr(KError::Inval);
  }
  auto* out = static_cast<uint8_t*>(dst);
  size_t done = 0;
  while (done < len) {
    size_t off = offset + done;
    size_t page_i = off / kPage;
    size_t page_off = off % kPage;
    void* page = vn->shm_page(page_i);
    if (page == nullptr) {
      return kerr(KError::Nomem);
    }
    size_t n = kPage - page_off;
    if (n > len - done) {
      n = len - done;
    }
    std::memcpy(out + done, static_cast<uint8_t*>(page) + page_off, n);
    done += n;
  }
  return kok();
}

void* shm_kptr(Vnode* vn, size_t offset, size_t len) {
  if (vn == nullptr || !vn->has_shm_pages() || len == 0) {
    return nullptr;
  }
  if (offset > vn->size() || len > vn->size() - offset) {
    return nullptr;
  }
  size_t first = offset / kPage;
  size_t last = (offset + len - 1) / kPage;
  void* base = vn->shm_page(first);
  if (base == nullptr) {
    return nullptr;
  }
  for (size_t i = first + 1; i <= last; i++) {
    void* page = vn->shm_page(i);
    if (page != static_cast<uint8_t*>(base) + (i - first) * kPage) {
      return nullptr; /* range not virtually contiguous */
    }
  }
  return static_cast<uint8_t*>(base) + (offset % kPage);
}

}  // namespace subspace
