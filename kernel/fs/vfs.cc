#include "vfs.h"

#include "fifo.h"

#include "cgroup.h"
#include "inotify.h"
#include "blkopen.h"
#include "davefs.h"
#include "daveos_syscalls.h"
#if DAVEOS_CONFIG_SERVICES
#include "dev/service_blk.h"
#include "dev/service_net.h"
#endif
#include "ext4.h"
#include "loop.h"
#include "input_abi.h"
#include "pty.h"
#include "fs_registry.h"
#include "irqsave.h"
#include "landlock.h"
#include "directmap.h"
#include "memfd.h"
#include "mutex.h"
#include "pmm.h"
#include "ns.h"
#include "process.h"
#include "procfs.h"
#include "sched.h"
#include "sysfs.h"
#include "timer.h"
#include "tombstone.h"
#include "uaccess.h"
#include "unixsock.h"
#include "vmm.h"

#include <new>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace {

int64_t vfs_now_ns() { return static_cast<int64_t>(timer.realtime_ns()); }

// A writable service returns recyclable inode numbers. Serialize lookup/create
// through publication of a vnode, and last-link checks through the mutation
// reply. Never hold this lock while resolving another path or following a link.
class ServiceNamespaceGuard {
 public:
  explicit ServiceNamespaceGuard(Filesystem* fs)
      : lock_(fs ? fs->service_namespace_lock() : nullptr) {
    if (lock_) {
      pin_ = KRefPtr<Filesystem>::share(fs);
      PollWaitScope unwind;
      lock_->lock();
    }
  }
  ~ServiceNamespaceGuard() {
    if (lock_) lock_->unlock_if_owned();
  }
  ServiceNamespaceGuard(const ServiceNamespaceGuard&) = delete;
  ServiceNamespaceGuard& operator=(const ServiceNamespaceGuard&) = delete;

 private:
  Mutex* lock_;
  KRefPtr<Filesystem> pin_;
};

uint32_t default_mode(VnodeKind kind) {
  switch (kind) {
    case VnodeKind::Dir:
      return VFS_S_IFDIR | 0755;
    case VnodeKind::Console:
      return VFS_S_IFCHR | 0666;
    case VnodeKind::Block:
      return VFS_S_IFBLK | 0666;
    case VnodeKind::Symlink:
      return VFS_S_IFLNK | 0777;
    case VnodeKind::Sock:
      return VFS_S_IFSOCK | 0755;
    case VnodeKind::Fifo:
      return VFS_S_IFIFO | 0666;
    case VnodeKind::Reg:
    default:
      return VFS_S_IFREG | 0644;
  }
}

}  // namespace

namespace {

const char k_msg[] = "vfs hello\n";
/* Temporary shell-based boot (adastra will replace this). */
const char k_rcs[] =
    "#!/bin/sh\n"
#ifdef DAVEOS_BOARD_RPI4
    "/sbin/dhcp eth0 &\n"
#else
    "# Temporary DaveOS boot script (SysV-ish). Replaced by adastra later.\n"
    "/sbin/insmod /lib/modules/virtio_net.ko 2>/dev/null || true\n"
    "/sbin/ifconfig virtio-net0 10.0.2.15 netmask 255.255.255.0 gateway "
    "10.0.2.2 2>/dev/null || true\n"
#endif
    "/sbin/syslogd 2>/dev/null || true\n"
    "/sbin/getty /dev/console\n";
/* Account databases (fallback if image did not seed /etc). */
const char k_passwd[] =
    "root:x:0:0:root:/root:/bin/sh\n"
    "daemon:x:1:1:daemon:/:/bin/false\n"
    "dallison:x:1000:1000:Dave Allison:/home/dallison:/bin/sh\n"
    "nobody:x:65534:65534:nobody:/nonexistent:/bin/false\n";
const char k_group[] =
    "root:x:0:\ndaemon:x:1:\ndallison:x:1000:\nsudo:x:27:dallison\n"
    "nobody:x:65534:\n";
const char k_shadow[] =
    "root:*:19755:0:99999:7:::\n"
    "daemon:*:19755:0:99999:7:::\n"
    "dallison::19755:0:99999:7:::\n"
    "nobody:*:19755:0:99999:7:::\n";
const char k_shells[] = "/bin/sh\n";
const char k_sudoers[] =
    "root ALL=(ALL) ALL\n"
    "dallison ALL=(ALL) NOPASSWD: ALL\n";
#ifdef DAVEOS_BOARD_RPI4
const char k_resolv[] = "# Managed by /sbin/dhcp\n";
#else
/* QEMU user-net DNS proxy; forwards to the host resolver. */
const char k_resolv[] = "nameserver 10.0.2.3\n";
#endif
/* Login-shell startup files; same text as etc/profile and etc/skel/profile.
 * Only seeded when absent, so an image's copies win. */
const char k_profile[] =
    "# /etc/profile - system-wide startup for login shells.\n"
    "export DAVEOS_LOGIN=1\n";
const char k_user_profile[] =
    "# ~/.profile - per-user startup for login shells.\n"
    "if [ -d \"$HOME/bin\" ]; then\n"
    "  export PATH=\"$HOME/bin:$PATH\"\n"
    "fi\n";
const char k_sh_complete[] =
    "# /etc/sh_complete - programmable completion for interactive shells.\n"
    "complete -C 'subspacedump --complete' subspacedump\n";

/* Create |name| under |dir_id| with |data| if it does not exist yet. A
 * non-zero uid/gid is applied to a newly created file. Filesystems without
 * owners (davefs) return an error from set_owner, which is ignored. */
KStatus seed_etc_file(Filesystem& fs, FsNodeId dir_id, const char* name,
                      const char* data, size_t len, uint32_t mode,
                      uint32_t uid = 0, uint32_t gid = 0) {
  auto existing = fs.lookup_at(dir_id, name);
  if (existing) {
    return kok();
  }
  auto id = fs.create_file_at(dir_id, name);
  if (!id) {
    return kerr(id.error());
  }
  (void)fs.set_mode(*id, mode);
  if (uid != 0 || gid != 0) {
    (void)fs.set_owner(*id, uid, gid, true, true);
  }
  (void)fs.write_kernel(*id, 0, data, len);
  return kok();
}

/* Strip leading '/' so "a/b", "/a/b", and "///a/b" share the same walk. */
std::string_view path_skip_slashes(std::string_view path) {
  while (!path.empty() && path.front() == '/') {
    path.remove_prefix(1);
  }
  return path;
}

std::string_view path_next_component(std::string_view* path) {
  *path = path_skip_slashes(*path);
  if (path->empty()) {
    return {};
  }
  size_t slash = path->find('/');
  std::string_view comp;
  if (slash == std::string_view::npos) {
    comp = *path;
    *path = {};
  } else {
    comp = path->substr(0, slash);
    *path = path->substr(slash + 1);
  }
  return comp;
}


/* Leave a floor of free frames so the rest of the kernel can still allocate. */
constexpr size_t k_ramfs_reserve_pages = 256;

bool ramfs_can_grow(size_t have_cap, size_t want) {
  if (want <= have_cap) {
    return true;
  }
  size_t need = want - have_cap;
  size_t free_bytes = pmm.free_count() * PAGE_SIZE;
  size_t reserve = k_ramfs_reserve_pages * PAGE_SIZE;
  if (free_bytes <= reserve) {
    return false;
  }
  return need <= free_bytes - reserve;
}

}  // namespace

KRefPtr<Vnode> Vnode::create(VnodeKind kind, std::string_view name,
                             const void* data, size_t size) {
  if (name.size() > VFS_COMP_MAX) {
    return {};
  }
  if (kind == VnodeKind::Symlink) {
    if (data == nullptr || size == 0 || size > VFS_NAME_MAX) {
      return {};
    }
  }
  Vnode* vn = new (std::nothrow) Vnode();
  if (vn == nullptr) {
    return {};
  }
  vn->kind_ = kind;
  vn->ref_ = 1;
  vn->nlink_ = 0;
  vn->mode_ = default_mode(kind);
  int64_t now = vfs_now_ns();
  vn->atime_ns_ = now;
  vn->mtime_ns_ = now;
  vn->ctime_ns_ = now;
  vn->name_.assign(name.data(), name.size());
  if (kind == VnodeKind::Fifo) {
    vn->fifo_.reset(new (std::nothrow) FifoState());
    if (!vn->fifo_) {
      delete vn;
      return {};
    }
  }
  if (kind == VnodeKind::Reg || kind == VnodeKind::Symlink) {
    size_t cap = size;
    if (cap == 0) {
      cap = 64;
    }
    if (!ramfs_can_grow(0, cap)) {
      delete vn;
      return {};
    }
    vn->buf_.reset(new (std::nothrow) uint8_t[cap]);
    if (!vn->buf_) {
      delete vn;
      return {};
    }
    if (size > 0 && data != nullptr) {
      memcpy(vn->buf_.get(), data, size);
    } else if (cap > 0) {
      memset(vn->buf_.get(), 0, cap);
    }
    vn->capacity_ = cap;
    vn->size_ = size;
  }
  return KRefPtr<Vnode>::adopt(vn);
}

void Vnode::ref() { ref_++; }

void Vnode::put() {
  // A service path can be arbitrarily deep. Unwind its pinned parents
  // without consuming one kernel stack frame per component.
  Vnode* node = this;
  while (node && --node->ref_ == 0) {
    Vnode* parent = node->parent_pin_.release();
    delete node;
    node = parent;
  }
}

std::string_view Vnode::target() const {
  if (kind_ != VnodeKind::Symlink || buf_ == nullptr || size_ == 0) {
    return {};
  }
  return {reinterpret_cast<const char*>(buf_.get()), size_};
}

bool Vnode::dir_empty() const {
  return kind_ == VnodeKind::Dir && child_nodes_.empty();
}

KRefPtr<Vnode> Vnode::child_at(size_t i) const {
  if (kind_ != VnodeKind::Dir || i >= child_nodes_.size()) {
    return {};
  }
  return child_nodes_[i];
}

std::string_view Vnode::child_name_at(size_t i) const {
  if (kind_ != VnodeKind::Dir || i >= child_names_.size()) {
    return {};
  }
  return child_names_[i];
}

KRefPtr<Vnode> Vnode::lookup_child(std::string_view name) const {
  if (kind_ != VnodeKind::Dir || name.empty()) {
    return {};
  }
  for (size_t i = 0; i < child_names_.size(); i++) {
    if (child_names_[i] == name && child_nodes_[i]) {
      return child_nodes_[i];
    }
  }
  return {};
}

KStatus Vnode::add_child(std::string_view name, KRefPtr<Vnode> node) {
  if (kind_ != VnodeKind::Dir || !node || name.empty() ||
      name.size() > VFS_COMP_MAX) {
    return kerr(KError::Inval);
  }
  if (lookup_child(name)) {
    return kerr(KError::Exist);
  }
  /* Directories may only have one parent link. */
  if (node->kind() == VnodeKind::Dir && node->parent_ != nullptr) {
    return kerr(KError::Inval);
  }
  child_names_.emplace_back(name);
  child_nodes_.push_back(node);
  if (node->parent_ == nullptr) {
    node->parent_ = this;
    node->name_.assign(name.data(), name.size());
  }
  node->nlink_++;
  return kok();
}

KStatus Vnode::remove_child(std::string_view name) {
  if (kind_ != VnodeKind::Dir || name.empty()) {
    return kerr(KError::Inval);
  }
  for (size_t i = 0; i < child_names_.size(); i++) {
    if (child_names_[i] == name && child_nodes_[i]) {
      KRefPtr<Vnode> child = child_nodes_[i];
      if (child->kind() == VnodeKind::Sock) {
        if (child->unix_listen_ != nullptr) {
          child->unix_listen_->shutdown();
        }
        if (child->unix_dgram_ != nullptr) {
          child->unix_dgram_->unbind_path();
        }
      }
      if (child->nlink_ > 0) {
        child->nlink_--;
      }
      if (child->parent_ == this) {
        child->parent_ = nullptr;
      }
      if (i + 1 < child_names_.size()) {
        child_names_[i] = std::move(child_names_.back());
        child_nodes_[i] = std::move(child_nodes_.back());
      }
      child_names_.pop_back();
      child_nodes_.pop_back();
      return kok();
    }
  }
  return kerr(KError::NotFound);
}

void Vnode::set_permissions(uint32_t mode) {
  mode_ = (mode_ & VFS_S_IFMT) | (mode & 07777u);
  ctime_ns_ = vfs_now_ns();
}

void Vnode::set_owner(uint32_t uid, uint32_t gid, bool set_uid, bool set_gid) {
  if (set_uid) {
    uid_ = uid;
  }
  if (set_gid) {
    gid_ = gid;
  }
  ctime_ns_ = vfs_now_ns();
}

void Vnode::set_mtime_ns(int64_t ns) {
  mtime_ns_ = ns;
  ctime_ns_ = vfs_now_ns();
}

void Vnode::set_atime_ns(int64_t ns) {
  atime_ns_ = ns;
  ctime_ns_ = vfs_now_ns();
}

void Vnode::touch() {
  int64_t now = vfs_now_ns();
  mtime_ns_ = now;
  ctime_ns_ = now;
}

void Vnode::fill_status(DaveWireStatus* out) const {
  memset(out, 0, sizeof(*out));
  out->device = 1;
  out->inode = reinterpret_cast<uintptr_t>(this);
  out->hard_link_count = nlink_ == 0 ? 1 : nlink_;
  out->access_time_ns = atime_ns_;
  out->modification_time_ns = mtime_ns_;
  out->status_change_time_ns = ctime_ns_;
  out->mode = mode_;
  out->uid = static_cast<uint16_t>(uid_);
  out->gid = static_cast<uint16_t>(gid_);
  out->rdev = rdev_;
  /* Linux reports nlink 0 for an unlinked memfd. */
  if (memfd_ || secret_) {
    out->hard_link_count = 0;
  }
  if (kind_ == VnodeKind::Dir || kind_ == VnodeKind::Console ||
      kind_ == VnodeKind::Block) {
    out->size = 0;
  } else {
    out->size = size_;
  }
}

// The kernel lock protects this non-owning list, including final put() from
// close, detach and task teardown. No RPC or sleeping lock on that path.
void Vnode::set_fs(Filesystem* fs, FsNodeId id) {
  untrack_live_node();
  fs_ = KRefPtr<Filesystem>::share(fs);
  fs_id_ = id;
  // Builtin ext4 lookups can produce several vnodes for the same inode.
  // A grant must also see shared pages on any of those aliases.
  if (fs && (fs->service_writable() || (fs == &ext4fs && kind_ == VnodeKind::Reg))) {
    live_next_ = fs->live_nodes_;
    fs->live_nodes_ = this;
  }
}

void Vnode::untrack_live_node() {
  if (!fs_ || (!fs_->service_writable() &&
               (fs_.get() != &ext4fs || kind_ != VnodeKind::Reg))) return;
  Vnode** link = &fs_->live_nodes_;
  while (*link != this) link = &(*link)->live_next_;
  *link = live_next_;
  live_next_ = nullptr;
}

const File* Filesystem::image_writer(FsNodeId id) const {
  if (!has_images()) return nullptr;
  for (auto* node = live_nodes_; node; node = node->live_next_) {
    if (node->fs_id() == id && node->image_writer_) return node->image_writer_;
  }
  return nullptr;
}

KStatus Filesystem::acquire_image(Vnode& node, const File& writer) {
  if (node.fs() != this || !node.fs_id() || node.kind() != VnodeKind::Reg)
    return kerr(KError::Inval);
  if (exec_pinned(node.fs_id())) return kerr(KError::Busy);
  for (auto* alias = live_nodes_; alias; alias = alias->live_next_) {
    if (alias->fs_id() == node.fs_id() &&
        (alias->image_writer_ || alias->has_shm_pages())) return kerr(KError::Busy);
  }
  node.image_writer_ = &writer;
  ++image_count_;
  return kok();
}

void Filesystem::release_image(Vnode& node) {
  node.image_writer_ = nullptr;
  --image_count_;
}

KRefPtr<Filesystem::ExecLease> Filesystem::acquire_exec_lease(FsNodeId id) {
  if (image_writer(id)) return {};
  for (auto* p = exec_leases_; p; p = p->next_) {
    if (p->id_ == id) return KRefPtr<ExecLease>::share(p);
  }
  auto* lease = new (std::nothrow) ExecLease{};
  if (!lease) return {};
  ref();
  lease->fs_ = this;
  lease->id_ = id;
  lease->next_ = exec_leases_;
  exec_leases_ = lease;
  return KRefPtr<ExecLease>::adopt(lease);
}

bool Filesystem::service_node_busy(FsNodeId id) const {
  if (exec_pinned(id)) return true;
  for (auto* node = live_nodes_; node; node = node->live_next_) {
    if (node->fs_id() == id) return true;
  }
  return false;
}

Vnode* Filesystem::find_service_node(FsNodeId id) const {
  for (auto* node = live_nodes_; node; node = node->live_next_) {
    if (node->fs_id() == id && node->kind() == VnodeKind::Reg) return node;
  }
  return nullptr;
}

Vnode::~Vnode() {
  untrack_live_node();
  fifo_.reset();
  for (void* page : shm_pages_) {
    if (page != nullptr) {
      pmm.unref(page);
    }
  }
  shm_pages_.clear();
}

KStatus Vnode::truncate() {
  if (kind_ != VnodeKind::Reg) return kerr(KError::Inval);
  if (image_busy()) return kerr(KError::Busy);
  size_ = 0;
  touch();
  return kok();
}

KStatus Vnode::ensure_capacity(size_t n) {
  if (kind_ != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }
  if (!shm_pages_.empty()) {
    return ensure_shm_pages(n);
  }
  if (n <= capacity_) {
    return kok();
  }
  size_t cap = capacity_ == 0 ? 64 : capacity_;
  while (cap < n) {
    if (cap > (SIZE_MAX / 2)) {
      cap = n;
      break;
    }
    cap *= 2;
  }
  if (cap < n) {
    cap = n;
  }
  if (!ramfs_can_grow(capacity_, cap)) {
    return kerr(KError::Nomem);
  }
  auto neu = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[cap]);
  if (!neu) {
    return kerr(KError::Nomem);
  }
  if (size_ > 0 && buf_) {
    memcpy(neu.get(), buf_.get(), size_);
  }
  if (cap > size_) {
    memset(neu.get() + size_, 0, cap - size_);
  }
  buf_ = std::move(neu);
  capacity_ = cap;
  return kok();
}

KStatus Vnode::prepare_shared_pages(size_t byte_len) {
  if (kind_ != VnodeKind::Reg || secret_) {
    return kerr(KError::Inval);
  }
  /* First shared map of a block-backed file seeds the cache from disk.
   * A later map must not reload, or it would wipe stores still in the cache. */
  if (fs_ != nullptr && fs_id_ != 0 && shm_pages_.empty()) {
    DaveWireStatus status{};
    if (auto st = fs_->inode_status(fs_id_, &status); !st) {
      return st;
    }
    if (static_cast<size_t>(status.size) > size_) {
      size_ = static_cast<size_t>(status.size);
    }
  }
  if (fs_ != nullptr && fs_id_ != 0 && shm_pages_.empty() && size_ > 0) {
    size_t seed = size_ > byte_len ? size_ : byte_len;
    if (auto st = ensure_shm_pages(seed); !st) {
      return st;
    }
    for (size_t off = 0; off < size_; off += PAGE_SIZE) {
      void* page = shm_page(off / PAGE_SIZE);
      if (page == nullptr) {
        return kerr(KError::Nomem);
      }
      auto got = fs_->read_kernel(fs_id_, off, page, PAGE_SIZE);
      if (!got) {
        return kerr(got.error());
      }
    }
  }
  return ensure_shm_pages(byte_len);
}

KStatus Vnode::sync_shared_pages() {
  if (fs_ == nullptr || fs_id_ == 0 || shm_pages_.empty() || size_ == 0) {
    return kok();
  }
  for (size_t off = 0; off < size_; off += PAGE_SIZE) {
    void* page = shm_page(off / PAGE_SIZE);
    if (page == nullptr) {
      return kerr(KError::Fault);
    }
    size_t n = PAGE_SIZE;
    if (off + n > size_) {
      n = size_ - off;
    }
    auto wrote = fs_->write_kernel(fs_id_, off, page, n);
    if (!wrote) {
      return kerr(wrote.error());
    }
  }
  return kok();
}

KStatus Vnode::ensure_shm_pages(size_t byte_len) {
  if (image_busy()) return kerr(KError::Busy);
  if (kind_ != VnodeKind::Reg || secret_) {
    return kerr(KError::Inval);
  }
  size_t need = (byte_len + PAGE_SIZE - 1) / PAGE_SIZE;
  if (need == 0) {
    need = 1; /* at least one page once shared */
  }
  while (shm_pages_.size() < need) {
    auto page = pmm.alloc(PageUse::Shm);
    if (!page) {
      return kerr(KError::Nomem);
    }
    size_t idx = shm_pages_.size();
    size_t file_off = idx * PAGE_SIZE;
    if (buf_ && file_off < size_) {
      size_t copy = size_ - file_off;
      if (copy > PAGE_SIZE) {
        copy = PAGE_SIZE;
      }
      memcpy(*page, buf_.get() + file_off, copy);
      if (copy < PAGE_SIZE) {
        memset(static_cast<uint8_t*>(*page) + copy, 0, PAGE_SIZE - copy);
      }
    }
    shm_pages_.push_back(*page);
  }
  /* Drop heap buffer once pages own the content. */
  buf_.reset();
  capacity_ = shm_pages_.size() * PAGE_SIZE;
  return kok();
}

KStatus Vnode::ensure_shm_pages_contiguous(size_t byte_len, uintptr_t prefer_below) {
  if (image_busy()) return kerr(KError::Busy);
  if (kind_ != VnodeKind::Reg || secret_) {
    return kerr(KError::Inval);
  }
  if (!shm_pages_.empty()) {
    /* Already page-backed; only succeed if existing pages are contiguous. */
    return shm_pages_contiguous() ? kok() : kerr(KError::Inval);
  }
  size_t need = (byte_len + PAGE_SIZE - 1) / PAGE_SIZE;
  if (need == 0) {
    need = 1;
  }
  auto base = prefer_below
                  ? pmm.alloc_contiguous_below(need, prefer_below, PageUse::Shm)
                  : pmm.alloc_contiguous(need, PageUse::Shm);
  if (!base && prefer_below) base = pmm.alloc_contiguous(need, PageUse::Shm);
  if (!base) {
    return kerr(base.error());
  }
  auto* first = static_cast<uint8_t*>(*base);
  for (size_t i = 0; i < need; i++) {
    void* page = first + i * PAGE_SIZE;
    size_t file_off = i * PAGE_SIZE;
    if (buf_ && file_off < size_) {
      size_t copy = size_ - file_off;
      if (copy > PAGE_SIZE) {
        copy = PAGE_SIZE;
      }
      memcpy(page, buf_.get() + file_off, copy);
    }
    shm_pages_.push_back(page);
  }
  buf_.reset();
  capacity_ = shm_pages_.size() * PAGE_SIZE;
  return kok();
}

void* Vnode::shm_page(size_t index) const {
  if (index >= shm_pages_.size()) {
    return nullptr;
  }
  return shm_pages_[index];
}

bool Vnode::shm_pages_contiguous() const {
  if (shm_pages_.empty()) {
    return false;
  }
  auto* base = static_cast<uint8_t*>(shm_pages_[0]);
  for (size_t i = 1; i < shm_pages_.size(); i++) {
    if (shm_pages_[i] != base + i * PAGE_SIZE) {
      return false;
    }
  }
  return true;
}

namespace {

const Vnode* g_seal_vn = nullptr;
bool g_seal_busy = false;

void seal_scan(Process* proc) {
  if (g_seal_vn != nullptr && proc->writable_shared_file(g_seal_vn)) {
    g_seal_busy = true;
  }
}

}  // namespace

bool Vnode::denies_shared_write() const {
  return (seals_ & (kFSealWrite | kFSealFutureWrite)) != 0;
}

bool Vnode::exec_denied() const {
  return secret_ || (seals_ & kFSealExec) != 0;
}

void Vnode::init_memfd(uint32_t seals) {
  memfd_ = true;
  secret_ = false;
  seals_ = seals;
  mode_ = (mode_ & ~0777u) | 0600u;
}

void Vnode::init_secret() {
  secret_ = true;
  memfd_ = false;
  seals_ = 0;
  mode_ = (mode_ & ~0777u) | 0600u;
}

KStatus Vnode::add_seals(uint32_t bits) {
  if (!memfd_ || secret_) {
    return kerr(KError::Inval);
  }
  if ((bits & ~kFSealAll) != 0) {
    return kerr(KError::Inval);
  }
  if ((seals_ & kFSealSeal) != 0 && bits != 0) {
    return kerr(KError::Perm);
  }
  if ((bits & kFSealWrite) != 0 && (seals_ & kFSealWrite) == 0) {
    g_seal_vn = this;
    g_seal_busy = false;
    Process::each_live(seal_scan);
    g_seal_vn = nullptr;
    if (g_seal_busy) {
      return kerr(KError::Busy);
    }
  }
  seals_ |= bits;
  return kok();
}

KStatus Vnode::resize(size_t new_size) {
  if (image_busy()) return kerr(KError::Busy);
  if (kind_ != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }
  if (secret_) {
    size_t need = new_size == 0 ? 0 : (new_size + PAGE_SIZE - 1) / PAGE_SIZE;
    while (shm_pages_.size() < need) {
      auto page = pmm.alloc(PageUse::Kernel, true);
      if (!page) {
        return kerr(KError::Nomem);
      }
      /* Tag before hiding so a copy from user space will not use the
       * kernel pointer once the leaf is cleared. */
      pmm.set_use(*page, PageUse::Secret);
      if (!directmap.hide(*page)) {
        pmm.set_use(*page, PageUse::Kernel);
        pmm.free(*page);
        return kerr(KError::Nomem);
      }
      shm_pages_.push_back(*page);
    }
    size_ = new_size;
    touch();
    return kok();
  }
  if (new_size < size_ && (seals_ & kFSealShrink) != 0) {
    return kerr(KError::Perm);
  }
  if (new_size > size_ && (seals_ & kFSealGrow) != 0) {
    return kerr(KError::Perm);
  }
  if (auto st = ensure_capacity(new_size == 0 ? 1 : new_size); !st) {
    return st;
  }
  if (!shm_pages_.empty()) {
    if (new_size > size_) {
      size_t off = size_;
      while (off < new_size) {
        size_t page_i = off / PAGE_SIZE;
        size_t page_off = off % PAGE_SIZE;
        void* page = shm_page(page_i);
        if (page == nullptr) {
          return kerr(KError::Nomem);
        }
        size_t n = PAGE_SIZE - page_off;
        if (n > new_size - off) {
          n = new_size - off;
        }
        memset(static_cast<uint8_t*>(page) + page_off, 0, n);
        off += n;
      }
    }
  } else if (buf_ && new_size > size_) {
    memset(buf_.get() + size_, 0, new_size - size_);
  }
  size_ = new_size;
  touch();
  return kok();
}

KResult<int64_t> Vnode::read_at(size_t offset, uintptr_t user_buf,
                                size_t len) const {
  if (kind_ != VnodeKind::Reg || secret_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if (offset >= size_) {
    return int64_t{0};
  }
  size_t done = 0;
  uint8_t bounce[512];
  while (done < len) {
    if (offset + done >= size_) {
      break;
    }
    size_t avail = size_ - (offset + done);
    size_t chunk = len - done;
    if (chunk > avail) {
      chunk = avail;
    }
    if (chunk > sizeof(bounce)) {
      chunk = sizeof(bounce);
    }
    if (!shm_pages_.empty()) {
      size_t page_i = (offset + done) / PAGE_SIZE;
      size_t page_off = (offset + done) % PAGE_SIZE;
      void* page = shm_page(page_i);
      if (page == nullptr) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (chunk > PAGE_SIZE - page_off) {
        chunk = PAGE_SIZE - page_off;
      }
      memcpy(bounce, static_cast<uint8_t*>(page) + page_off, chunk);
    } else {
      const uint8_t* src = data();
      if (src == nullptr) {
        return kerr_t<int64_t>(KError::Inval);
      }
      memcpy(bounce, src + offset + done, chunk);
    }
    if (!UAccess::copyout(user_buf + done, bounce, chunk)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    done += chunk;
  }
  return static_cast<int64_t>(done);
}

KResult<int64_t> Vnode::write_at(size_t offset, uintptr_t user_buf, size_t len,
                                const File* writer) {
  if (image_busy()) {
    if (writer != image_writer_) return kerr_t<int64_t>(KError::Busy);
    if (offset > size_ || len > size_ - offset) return kerr_t<int64_t>(KError::Inval);
  }
  if (kind_ != VnodeKind::Reg || secret_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if ((seals_ & (kFSealWrite | kFSealFutureWrite)) != 0) {
    return kerr_t<int64_t>(KError::Perm);
  }
  if (len > SIZE_MAX - offset) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  size_t end = offset + len;
  if (end > size_ && (seals_ & kFSealGrow) != 0) {
    return kerr_t<int64_t>(KError::Perm);
  }
  size_t done = 0;
  uint8_t bounce[512];
  while (done < len) {
    size_t chunk = len - done;
    if (chunk > sizeof(bounce)) {
      chunk = sizeof(bounce);
    }
    if (!UAccess::copyin(bounce, user_buf + done, chunk)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    size_t chunk_end = offset + done + chunk;
    if (auto st = ensure_capacity(chunk_end); !st) {
      return kerr_t<int64_t>(st.error());
    }
    if (!shm_pages_.empty()) {
      size_t copied = 0;
      while (copied < chunk) {
        size_t pos = offset + done + copied;
        size_t page_i = pos / PAGE_SIZE;
        size_t page_off = pos % PAGE_SIZE;
        void* page = shm_page(page_i);
        if (page == nullptr) {
          return kerr_t<int64_t>(KError::Fault);
        }
        size_t part = PAGE_SIZE - page_off;
        if (part > chunk - copied) {
          part = chunk - copied;
        }
        memcpy(static_cast<uint8_t*>(page) + page_off, bounce + copied, part);
        copied += part;
      }
    } else {
      memcpy(buf_.get() + offset + done, bounce, chunk);
    }
    if (chunk_end > size_) {
      size_ = chunk_end;
    }
    done += chunk;
  }
  touch();
  return static_cast<int64_t>(len);
}

KResult<uint64_t> Vnode::byte_size() const {
  if (kind_ != VnodeKind::Reg || secret_) {
    return kerr_t<uint64_t>(KError::Inval);
  }
  if (fs_ != nullptr && fs_id_ != 0) {
    DaveWireStatus st{};
    if (auto status = fs_->inode_status(fs_id_, &st); !status) {
      return kerr_t<uint64_t>(status.error());
    }
    return st.size;
  }
  return static_cast<uint64_t>(size_);
}

KResult<size_t> Vnode::kernel_read(size_t offset, void* kbuf, size_t len) const {
  if (kind_ != VnodeKind::Reg || secret_ || (len > 0 && kbuf == nullptr)) {
    return kerr_t<size_t>(KError::Inval);
  }
  if (len == 0) {
    return size_t{0};
  }
  // Loop I/O borrows its backing vnode; detach can run while we sleep.
  auto pin = KRefPtr<Vnode>::share(const_cast<Vnode*>(this));
  auto bytes = byte_size();
  if (!bytes) {
    return kerr_t<size_t>(bytes.error());
  }
  if (offset >= *bytes) {
    return size_t{0};
  }
  size_t avail = static_cast<size_t>(*bytes - offset);
  size_t n = len < avail ? len : avail;
  if (!shm_pages_.empty()) {
    size_t done = 0;
    while (done < n) {
      size_t page_i = (offset + done) / PAGE_SIZE;
      size_t page_off = (offset + done) % PAGE_SIZE;
      void* page = shm_page(page_i);
      if (page == nullptr) {
        return kerr_t<size_t>(KError::Fault);
      }
      size_t chunk = PAGE_SIZE - page_off;
      if (chunk > n - done) {
        chunk = n - done;
      }
      memcpy(static_cast<uint8_t*>(kbuf) + done,
             static_cast<uint8_t*>(page) + page_off, chunk);
      done += chunk;
    }
    return n;
  }
  if (fs_ != nullptr && fs_id_ != 0) {
    return fs_->read_kernel(fs_id_, offset, kbuf, n);
  }
  if (data() == nullptr) {
    return kerr_t<size_t>(KError::Inval);
  }
  memcpy(kbuf, data() + offset, n);
  return n;
}

KResult<size_t> Vnode::kernel_write(size_t offset, const void* kbuf,
                                    size_t len) {
  if (image_busy()) return kerr_t<size_t>(KError::Busy);
  if (kind_ != VnodeKind::Reg || secret_ || (len > 0 && kbuf == nullptr)) {
    return kerr_t<size_t>(KError::Inval);
  }
  // A loop attachment is not a writable open of a service file.
  if (fs_ && fs_->service_writable()) return kerr_t<size_t>(KError::Notsup);
  if (len == 0) {
    return size_t{0};
  }
  if ((seals_ & (kFSealWrite | kFSealFutureWrite)) != 0) {
    return kerr_t<size_t>(KError::Perm);
  }
  auto pin = KRefPtr<Vnode>::share(this);
  auto bytes = byte_size();
  if (!bytes) {
    return kerr_t<size_t>(bytes.error());
  }
  if (offset >= *bytes || len > *bytes - offset) {
    return kerr_t<size_t>(KError::Inval);
  }
  if (!shm_pages_.empty()) {
    size_t done = 0;
    while (done < len) {
      size_t page_i = (offset + done) / PAGE_SIZE;
      size_t page_off = (offset + done) % PAGE_SIZE;
      void* page = shm_page(page_i);
      if (page == nullptr) {
        return kerr_t<size_t>(KError::Fault);
      }
      size_t chunk = PAGE_SIZE - page_off;
      if (chunk > len - done) {
        chunk = len - done;
      }
      memcpy(static_cast<uint8_t*>(page) + page_off,
             static_cast<const uint8_t*>(kbuf) + done, chunk);
      done += chunk;
    }
  }
  if (fs_ != nullptr && fs_id_ != 0) {
    auto wrote = fs_->write_kernel(fs_id_, offset, kbuf, len);
    if (wrote) {
      touch();
    }
    return wrote;
  }
  if (buf_ == nullptr) {
    return kerr_t<size_t>(KError::Inval);
  }
  memcpy(buf_.get() + offset, kbuf, len);
  touch();
  return len;
}

KRefPtr<Vnode> Vfs::add(VnodeKind kind, std::string_view name, const void* data,
                        size_t size) {
  return Vnode::create(kind, name, data, size);
}

KStatus Vfs::link_child(Vnode* dir, std::string_view name,
                        KRefPtr<Vnode> child) {
  return dir->add_child(name, child);
}

Filesystem* Vfs::fs_of(const Vnode* vn) const {
  return vn != nullptr ? vn->fs() : nullptr;
}

FsNodeId Vfs::fs_dir_id(const Vnode* vn) const {
  if (vn != nullptr && vn->fs() != nullptr && vn->fs_id() != 0 &&
      vn->kind() == VnodeKind::Dir) {
    return vn->fs_id();
  }
  return 0;
}

bool Vfs::mount_in_current_ns(const Mount& m) const {
  MountNamespace* cur = Ns::current_mnt();
  return m.ns == nullptr || cur == nullptr || m.ns == cur;
}

const Vfs::Mount* Vfs::find_mount_root(const Vnode* vn) const {
  if (vn == nullptr) {
    return nullptr;
  }
  for (const auto& m : mounts_) {
    if (!mount_in_current_ns(m)) {
      continue;
    }
    if (m.root_vn && m.root_vn.get() == vn) {
      return &m;
    }
  }
  return nullptr;
}

const Vfs::Mount* Vfs::find_cover_mount(Filesystem* fs, FsNodeId id,
                                        bool all_namespaces) const {
  if (fs == nullptr || id == 0) {
    return nullptr;
  }
  for (const auto& m : mounts_) {
    if (!all_namespaces && !mount_in_current_ns(m)) {
      continue;
    }
    if (m.cover_id != 0 && m.cover_fs == fs && m.cover_id == id) {
      return &m;
    }
  }
  return nullptr;
}

void Vfs::copy_cstr(char* dst, size_t dst_len, const char* src) {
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

KStatus Vfs::add_mount(Filesystem* fs, Filesystem* cover_fs, FsNodeId cover_id,
                       KRefPtr<Vnode> root_vn, bool owns_fs, const char* source,
                       const char* fstype, bool permanent) {
  /* |fs| may be null for vnode-backed tmpfs/ramfs mounts. */
  if (!root_vn) {
    return kerr(KError::Nomem);
  }
  // The source lookup or mount RPC may have slept since sys_mount checked.
  // The caller still pins the target until the mount takes its own pin.
  ServiceNamespaceGuard guard(cover_fs);
  if (find_cover_mount(cover_fs, cover_id)) return kerr(KError::Exist);
  Mount m{};
  m.permanent = permanent;
  if (cover_fs && cover_fs->service_writable()) {
    m.cover_pin = pin_fs_dir(cover_fs, cover_id);
    if (!m.cover_pin) return kerr(KError::Nomem);
  }
  m.fs = fs;
  m.cover_fs = cover_fs;
  m.cover_id = cover_id;
  m.root_vn = std::move(root_vn);
  m.owns_fs = owns_fs;
  copy_cstr(m.source, sizeof(m.source), source != nullptr ? source : "");
  copy_cstr(m.fstype, sizeof(m.fstype), fstype != nullptr ? fstype : "");
  m.ns = Ns::current_mnt();
  mounts_.push_back(std::move(m));
  return kok();
}

KStatus Vfs::clone_mounts(MountNamespace* from, MountNamespace* to) {
  if (from == nullptr || to == nullptr) {
    return kerr(KError::Inval);
  }
  const size_t n = mounts_.size();
  for (size_t i = 0; i < n; i++) {
    if (mounts_[i].ns != from) {
      continue;
    }
    Mount copy = mounts_[i];
    copy.ns = to;
    copy.owns_fs = false;
    copy.auto_loop = -1;
    mounts_.push_back(std::move(copy));
  }
  return kok();
}

void Vfs::remove_mount(size_t index) {
  Mount removed = std::move(mounts_[index]);
  mounts_.erase(mounts_.begin() + static_cast<std::ptrdiff_t>(index));
  if (!removed.owns_fs && removed.auto_loop < 0) return;
  // Namespace copies share a root vnode, but only one owns the volume
  // and automatic loop. Pass cleanup to a surviving copy, if any.
  for (auto& m : mounts_) {
    if (m.root_vn == removed.root_vn) {
      m.owns_fs = removed.owns_fs;
      m.auto_loop = removed.auto_loop;
      return;
    }
  }
  if (removed.owns_fs) FsRegistry::release_builtin(removed.fs);
  if (removed.auto_loop >= 0) (void)LoopCtl::detach(removed.auto_loop);
}

void Vfs::drop_mounts(MountNamespace* ns) {
  if (ns == nullptr || ns == Ns::init_mnt()) {
    return;
  }
  for (size_t i = mounts_.size(); i > 0;) {
    --i;
    if (mounts_[i].ns != ns) continue;
    // Last-proxy release can sleep. Don't resume with a stale index.
    remove_mount(i);
    i = mounts_.size();
  }
}

bool Vfs::cwd_under_mount(const Mount& m, Vnode* cwd) const {
  if (cwd == nullptr || !m.root_vn) {
    return false;
  }
  /* Mount-root cwd is always busy. Real volumes: any cwd on that FS. */
  if (cwd == m.root_vn.get()) {
    return true;
  }
  if (m.fs && (m.owns_fs || m.fs->service_backed()) && cwd->fs() == m.fs) {
    return true;
  }
  /* tmpfs: walk the vnode parent_ chain up to the mount root. */
  if (m.fs == nullptr) {
    for (Vnode* cur = cwd; cur != nullptr; cur = cur->parent()) {
      if (cur == m.root_vn.get()) {
        return true;
      }
    }
  }
  return false;
}

KStatus Vfs::sys_mount(std::string_view source, std::string_view target,
                       std::string_view fstype, unsigned long flags,
                       uintptr_t data, Vnode* cwd) {
  (void)data;
  if (source.empty() || target.empty()) {
    return kerr(KError::Inval);
  }
#if DAVEOS_CONFIG_SERVICES
  if (g_service_root_boot && !g_root_fs && target == "/" && source == "/dev/vda" &&
      fstype == "svcext4" && !flags && Process::current && Process::current->id == 1 &&
      Ns::current_mnt() == Ns::init_mnt()) {
    return mount_service_root();
  }
#endif

  auto cwd_pin = KRefPtr<Vnode>::share(cwd);
  auto tgt = lookup(target, cwd, true);
  if (!tgt || tgt->kind() != VnodeKind::Dir || tgt->fs() == nullptr ||
      tgt->fs_id() == 0) {
    return kerr(KError::Inval);
  }
  if (tgt.get() == root_.get()) {
    return kerr(KError::Inval); /* refuse covering / */
  }
  if (find_cover_mount(tgt->fs(), tgt->fs_id()) != nullptr ||
      find_mount_root(tgt.get()) != nullptr) {
    return kerr(KError::Exist);
  }
  const bool bind = (flags & DAVEOS_MS_BIND) != 0 || fstype == "bind";
  // Removable services must remain detachable even after driver death.
  // Only the permanent root can host local tmpfs and independent volumes.
  // The root may itself be a service mount (daveos.ext4d_root), so bind
  // mounts onto it are allowed just like tmpfs and service volumes.
  if (tgt->fs()->service_backed() &&
      (tgt->fs() != g_root_fs ||
       (!bind && fstype != "tmpfs" && fstype != "ramfs" &&
        fstype != "svcfs" && fstype != "svcext4"))) return kerr(KError::Notsup);
  if (bind) {
    auto src = lookup(source, cwd, true);
    if (!src || src->kind() != VnodeKind::Dir || src->fs() == nullptr ||
        src->fs_id() == 0) {
      return kerr(KError::Inval);
    }
    if (src.get() == tgt.get() ||
        (src->fs() == tgt->fs() && src->fs_id() == tgt->fs_id())) {
      return kerr(KError::Inval);
    }
    auto bind_root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
    if (!bind_root) {
      return kerr(KError::Nomem);
    }
    bind_root->set_fs(src->fs(), src->fs_id());
    char src_path[VFS_NAME_MAX];
    if (!format_path(src.get(), src_path, sizeof(src_path))) {
      copy_cstr(src_path, sizeof(src_path), source.data());
    }
    return add_mount(src->fs(), tgt->fs(), tgt->fs_id(), std::move(bind_root),
                     false, src_path, "bind");
  }

  /* In-memory ramfs (Linux tmpfs/ramfs); |source| is a label only. */
  if (fstype == "tmpfs" || fstype == "ramfs") {
    auto tmp_root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
    if (!tmp_root) {
      return kerr(KError::Nomem);
    }
    char src_label[64];
    copy_cstr(src_label, sizeof(src_label),
              source.empty() ? "none" : source.data());
    return add_mount(nullptr, tgt->fs(), tgt->fs_id(), std::move(tmp_root),
                     true, src_label, fstype == "ramfs" ? "ramfs" : "tmpfs");
  }

  /* Service factories grant the original source in the caller's namespace. */
  char loop_dev[16];
  char file_label[64];
  std::string_view mount_source = source;
  int auto_loop = -1;
  file_label[0] = '\0';
  loop_dev[0] = '\0';
  KRefPtr<Vnode> src_vn;
  if (fstype != "svcfs" && fstype != "svcext4") {
    src_vn = lookup(source, cwd, true);
  }
  if (src_vn && src_vn->kind() == VnodeKind::Reg) {
    if (!realpath(source, cwd, file_label, sizeof(file_label))) {
      copy_cstr(file_label, sizeof(file_label), source.data());
    }
    auto attached = LoopCtl::attach_free(src_vn, file_label);
    if (!attached) {
      return kerr(attached.error());
    }
    auto_loop = *attached;
    snprintf(loop_dev, sizeof(loop_dev), "/dev/loop%d", auto_loop);
    mount_source = loop_dev;
  }

  /* Registered filesystem types (proc, ext4, davefs, loadable demofs, …). */
  std::string_view type_name = fstype;
  auto try_one = [&](std::string_view name) -> KStatus {
    FsTypeEntry* ft = FsRegistry::lookup(name);
    if (ft == nullptr) {
      return kerr(KError::Inval);
    }
    auto mnt_root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
    if (!mnt_root) return kerr(KError::Nomem);
    FsMountFn mount = ft->mount;
    char type[16];
    copy_cstr(type, sizeof(type), ft->name);
    Filesystem* mfs = nullptr;
    FsNodeId root_id = 0;
    bool owns = false;
    char src_label[64];
    src_label[0] = '\0';
    if (auto st = mount(mount_source, cwd, &mfs, &root_id, &owns, src_label,
                        sizeof(src_label));
        !st) {
      return st;
    }
    // A service factory transfers a +1. The root vnode takes its own
    // reference, so a failed publication drops both automatically.
    KRefPtr<Filesystem> proxy;
    if (owns && mfs && mfs->service_backed()) {
      proxy = KRefPtr<Filesystem>::adopt(mfs);
    }
    mnt_root->set_fs(mfs, root_id);
    const char* label =
        auto_loop >= 0 && file_label[0] != '\0' ? file_label : src_label;
    if (auto st = add_mount(mfs, tgt->fs(), tgt->fs_id(), std::move(mnt_root),
                            owns, label, type);
        !st) {
      if (owns) FsRegistry::release_builtin(mfs);
      return st;
    }
    mounts_.back().auto_loop = auto_loop;
    return kok();
  };
  KStatus mounted = kerr(KError::Inval);
  if (type_name.empty() || type_name == "auto") {
    if (auto st = try_one("ext4"); st) {
      mounted = st;
    } else if (auto st = try_one("squashfs"); st) {
      mounted = st;
    } else {
      mounted = try_one("davefs");
    }
  } else {
    mounted = try_one(type_name);
  }
  if (!mounted && auto_loop >= 0) {
    (void)LoopCtl::detach(auto_loop);
  }
  return mounted;
}

KStatus Vfs::statfs(std::string_view path, DaveOsStatFs* out, Vnode* cwd) const {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  auto vn = lookup(path, cwd, true);
  if (!vn) {
    return kerr(KError::NotFound);
  }
  Filesystem* fs = vn->fs();
  if (fs != nullptr) {
    return fs->statfs(out);
  }
  /* Vnode-backed mounts (tmpfs/ramfs/bind): report free PMM as capacity. */
  memset(out, 0, sizeof(*out));
  out->bsize = PAGE_SIZE;
  out->blocks = pmm.total_count();
  out->bfree = pmm.free_count();
  out->bavail = out->bfree;
  out->files = 0;
  out->ffree = 0;
  const Mount* m = find_mount_root(vn.get());
  if (m != nullptr && m->fstype[0] != '\0') {
    copy_cstr(out->fstype, sizeof(out->fstype), m->fstype);
  } else {
    copy_cstr(out->fstype, sizeof(out->fstype), "tmpfs");
  }
  return kok();
}

KResult<int> Vfs::getmounts(uintptr_t buf_uaddr, int max) const {
  if (buf_uaddr == 0 || max <= 0) {
    return kerr_t<int>(KError::Inval);
  }
  constexpr int k_max = 16;
  if (max > k_max) {
    max = k_max;
  }
  DaveOsMountInfo local[k_max]{};
  int n = 0;
  for (size_t i = 0; i < mounts_.size() && n < max; i++) {
    // Formatting the cover path can block and invalidate mounts_ references.
    Mount m = mounts_[i];
    if (!mount_in_current_ns(m)) {
      continue;
    }
    copy_cstr(local[n].source, sizeof(local[n].source), m.source);
    copy_cstr(local[n].fstype, sizeof(local[n].fstype), m.fstype);
    if (m.cover_id == 0 || m.cover_fs == nullptr) {
      if (!format_vnode_path(m.root_vn.get(), local[n].target, sizeof(local[n].target)))
        copy_cstr(local[n].target, sizeof(local[n].target), "?");
    } else if (!format_fs_path(m.cover_fs, m.cover_id, local[n].target,
                               sizeof(local[n].target))) {
      copy_cstr(local[n].target, sizeof(local[n].target), "?");
    }
    n++;
  }
  if (n > 0 && !UAccess::copyout(buf_uaddr, local,
                                 static_cast<size_t>(n) * sizeof(local[0]))) {
    return kerr_t<int>(KError::Fault);
  }
  return n;
}

size_t Vfs::format_mounts(char* buf, size_t buflen) const {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  size_t used = 0;
  buf[0] = '\0';
  for (size_t i = 0; i < mounts_.size(); i++) {
    Mount m = mounts_[i];
    if (!mount_in_current_ns(m)) {
      continue;
    }
    char target[VFS_NAME_MAX];
    if (m.cover_id == 0 || m.cover_fs == nullptr) {
      if (!format_vnode_path(m.root_vn.get(), target, sizeof(target)))
        copy_cstr(target, sizeof(target), "?");
    } else if (!format_fs_path(m.cover_fs, m.cover_id, target,
                               sizeof(target))) {
      copy_cstr(target, sizeof(target), "?");
    }
    const char* source = m.source[0] != '\0' ? m.source : "none";
    const char* fstype = m.fstype[0] != '\0' ? m.fstype : "tmpfs";
    char line[320];
    int n = snprintf(line, sizeof(line), "%s %s %s rw 0 0\n", source, target,
                     fstype);
    if (n < 0) {
      continue;
    }
    size_t ln = static_cast<size_t>(n);
    if (ln >= sizeof(line)) {
      ln = sizeof(line) - 1;
    }
    if (used + ln + 1 >= buflen) {
      break;
    }
    memcpy(buf + used, line, ln);
    used += ln;
  }
  buf[used] = '\0';
  return used;
}

KStatus Vfs::sys_umount(std::string_view target, int flags, Vnode* cwd) {
  (void)flags;
  (void)cwd;
  if (target.empty()) {
    return kerr(KError::Inval);
  }
  auto tgt = lookup(target, cwd, true);
  if (!tgt) {
    return kerr(KError::NotFound);
  }
  /* Prefer mount-point match (cover), then mount-root vnode. */
  size_t idx = mounts_.size();
  if (tgt->fs() != nullptr && tgt->fs_id() != 0) {
    for (size_t i = 0; i < mounts_.size(); i++) {
      if (!mount_in_current_ns(mounts_[i])) {
        continue;
      }
      if (mounts_[i].cover_id != 0 && mounts_[i].cover_fs == tgt->fs() &&
          mounts_[i].cover_id == tgt->fs_id()) {
        idx = i;
        break;
      }
    }
  }
  if (idx >= mounts_.size()) {
    for (size_t i = 0; i < mounts_.size(); i++) {
      if (!mount_in_current_ns(mounts_[i])) {
        continue;
      }
      if (mounts_[i].root_vn && mounts_[i].root_vn.get() == tgt.get()) {
        idx = i;
        break;
      }
    }
  }
  if (idx >= mounts_.size()) {
    return kerr(KError::Inval);
  }
  if (mounts_[idx].cover_id == 0 || mounts_[idx].permanent) {
    return kerr(KError::Inval); /* root and permanent service boot mounts */
  }

  Vnode* cur =
      Process::current != nullptr ? Process::current->fds.cwd() : nullptr;
  if (cwd_under_mount(mounts_[idx], cur)) {
    return kerr(KError::Again);
  }

  remove_mount(idx);
  return kok();
}

KRefPtr<Vnode> Vfs::pin_fs_dir(Filesystem* fs, FsNodeId id) const {
  if (fs == nullptr || id == 0) {
    return {};
  }
  // Do not keep service nodes in the permanent overlay cache or reparent
  // a bind root that appeared while inode_mode() was blocked.
  if (fs->service_backed()) {
    auto vn = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
    if (vn) vn->set_fs(fs, id);
    return vn;
  }
  if (fs == &procfs && procfs.is_fd_dir(id)) {
    return KRefPtr<Vnode>::share(procfs.pin_fd_dir(id));
  }
  for (const auto& m : mounts_) {
    if (!mount_in_current_ns(m)) {
      continue;
    }
    if (m.root_vn && m.root_vn->fs() == fs && m.root_vn->fs_id() == id) {
      return m.root_vn;
    }
  }
  if (tmp_ && tmp_->fs() == fs && tmp_->fs_id() == id) {
    return tmp_;
  }
  for (const auto& p : fs_pins_) {
    if (p && p->fs() == fs && p->fs_id() == id) {
      return p;
    }
  }
  auto vn = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
  if (!vn) {
    return {};
  }
  vn->set_fs(fs, id);
  fs_pins_.push_back(vn);
  return vn;
}

KResult<size_t> Filesystem::readlink_at(FsNodeId id, std::string_view,
                                        char* buf, size_t cap) const {
  /* Block filesystems can zero-pad read_kernel past the end of a link. */
  DaveWireStatus st{};
  if (auto status = inode_status(id, &st); !status) {
    return kerr_t<size_t>(status.error());
  }
  size_t len = static_cast<size_t>(st.size);
  return read_kernel(id, 0, buf, len < cap ? len : cap);
}

void Vnode::bind_parent(Vnode* parent, std::string_view name) {
  // Pinned disk directories can be looked up again after inode reuse.
  if (parent && (!parent_ || (fs_ && kind_ == VnodeKind::Dir))) {
    parent_ = parent;
    if ((fs_ && fs_->service_backed()) ||
        (fs_.get() == &procfs && parent->fs() == &procfs &&
         procfs.is_fd_dir(parent->fs_id()))) {
      parent_pin_ = KRefPtr<Vnode>::share(parent);
    }
  }
  if (!name.empty() && name_.empty()) {
    name_.assign(name.data(), name.size());
  }
}

KRefPtr<Vnode> Vfs::vnode_from_fs(Filesystem* fs, FsNodeId id,
                                  std::string_view name, Vnode* parent,
                                  KError* error) const {
  if (fs == nullptr || id == 0) {
    if (error && fs && fs->service_writable()) *error = KError::Io;
    return {};
  }
  if (const Mount* cover = find_cover_mount(fs, id)) {
    return cover->root_vn;
  }
  for (const auto& m : mounts_) {
    if (!mount_in_current_ns(m)) {
      continue;
    }
    if (m.root_vn && m.root_vn->fs() == fs && m.root_vn->fs_id() == id) {
      return m.root_vn;
    }
  }
  if (tmp_ && tmp_->fs() == fs && tmp_->fs_id() == id) {
    return tmp_;
  }
  uint32_t mode;
  if (fs->service_writable()) {
    // inode_mode() loses the RPC error. Never turn it into a create retry.
    DaveWireStatus st{};
    if (auto status = fs->inode_status(id, &st); !status) {
      if (error) *error = status.error();
      return {};
    }
    mode = st.mode;
    const uint32_t type = mode & VFS_S_IFMT;
    if (type != VFS_S_IFREG && type != VFS_S_IFDIR && type != VFS_S_IFLNK) {
      if (error) *error = KError::Notsup;
      return {};
    }
  } else {
    mode = fs->inode_mode(id);
  }
  if (mode == 0) {
    return {};
  }
  uint32_t type = mode & VFS_S_IFMT;
  if (type == VFS_S_IFDIR) {
    auto vn = pin_fs_dir(fs, id);
    if (vn) {
      vn->bind_parent(parent, name);
    } else if (error && fs->service_writable()) {
      *error = KError::Nomem;
    }
    return vn;
  }
  VnodeKind kind = VnodeKind::Reg;
  if (type == VFS_S_IFCHR) {
    kind = VnodeKind::Console;
  } else if (type == VFS_S_IFBLK) {
    kind = VnodeKind::Block;
  } else if (type == VFS_S_IFLNK) {
    kind = VnodeKind::Symlink;
  } else if (fs->service_writable()) {
    // Share one live vnode per regular inode so MAP_SHARED, read, write,
    // truncate and fsync operate on a single coherent page cache.
    if (Vnode* existing = fs->find_service_node(id)) {
      return KRefPtr<Vnode>::share(existing);
    }
  }
  KRefPtr<Vnode> vn;
  if (kind == VnodeKind::Symlink) {
    char tgt[VFS_NAME_MAX];
    auto len = fs->readlink_at(id, name, tgt, sizeof(tgt));
    if (!len || *len > sizeof(tgt)) {
      if (error && fs->service_writable()) *error = len ? KError::Io : len.error();
      return {};
    }
    vn = Vnode::create(kind, name, tgt, *len);
  } else {
    vn = Vnode::create(kind, name, nullptr, 0);
  }
  if (!vn) {
    if (error && fs->service_writable()) *error = KError::Nomem;
    return {};
  }
  vn->set_fs(fs, id);
  vn->set_permissions(mode);
  vn->bind_parent(parent, name);
  if (type == VFS_S_IFCHR || type == VFS_S_IFBLK) {
    vn->set_rdev(fs->inode_rdev(id));
  }
  return vn;
}

KStatus Vfs::ensure_dir(Filesystem& fs, FsNodeId parent, const char* name,
                        FsNodeId* out_id) {
  auto existing = fs.lookup_at(parent, name);
  if (existing) {
    if (out_id != nullptr) {
      *out_id = *existing;
    }
    return kok();
  }
  if (auto st = fs.mkdir_at(parent, name); !st) {
    return st;
  }
  auto created = fs.lookup_at(parent, name);
  if (!created) {
    return kerr(created.error());
  }
  if (out_id != nullptr) {
    *out_id = *created;
  }
  return kok();
}

KStatus Vfs::ensure_special(Filesystem& fs, FsNodeId parent, const char* name,
                            uint32_t mode, uint32_t rdev) {
  auto existing = fs.lookup_at(parent, name);
  if (existing) {
    return kok();
  }
  auto id = fs.create_special_at(parent, name, mode, rdev);
  if (!id) {
    return kerr(id.error());
  }
  return kok();
}

void Vfs::seed_bin(Filesystem& fs) {
  FsNodeId bin_id = 0;
  FsNodeId lib_id = 0;
  FsNodeId root = fs.root_id();
  if (!ensure_dir(fs, root, "bin", &bin_id) ||
      !ensure_dir(fs, bin_id, "demo", nullptr) ||
      !ensure_dir(fs, root, "sbin", nullptr) ||
      !ensure_dir(fs, root, "lib", &lib_id) ||
      !ensure_dir(fs, lib_id, "modules", nullptr)) {
    return;
  }
  /* Programs, libraries, and modules come from the root filesystem image.
   * The kernel does not carry a second copy. /msg is a tiny demo payload
   * for user/fs.S (open "msg" from /). */
  auto msg = fs.lookup_at(root, "msg");
  if (!msg) {
    auto id = fs.create_file_at(root, "msg");
    if (id) {
      (void)fs.write_kernel(*id, 0, k_msg, sizeof(k_msg) - 1u);
    }
  }

  /* Homes + /etc account DBs + init.d/rcS for shell-based /sbin/init. */
  FsNodeId root_home_id = 0;
  if (ensure_dir(fs, root, "root", &root_home_id)) {
    (void)seed_etc_file(fs, root_home_id, ".profile", k_user_profile,
                        sizeof(k_user_profile) - 1u, 0644);
  }
  FsNodeId home_id = 0;
  if (ensure_dir(fs, root, "home", &home_id)) {
    FsNodeId dallison_id = 0;
    if (ensure_dir(fs, home_id, "dallison", &dallison_id)) {
      /* Owned by dallison (uid/gid 1000) so the user can edit it. */
      (void)seed_etc_file(fs, dallison_id, ".profile", k_user_profile,
                          sizeof(k_user_profile) - 1u, 0644, 1000, 1000);
    }
  }
  FsNodeId etc_id = 0;
  FsNodeId initd_id = 0;
  if (ensure_dir(fs, root, "etc", &etc_id)) {
    (void)seed_etc_file(fs, etc_id, "passwd", k_passwd, sizeof(k_passwd) - 1u,
                        0644);
    (void)seed_etc_file(fs, etc_id, "group", k_group, sizeof(k_group) - 1u,
                        0644);
    (void)seed_etc_file(fs, etc_id, "shadow", k_shadow, sizeof(k_shadow) - 1u,
                        0600);
    (void)seed_etc_file(fs, etc_id, "shells", k_shells, sizeof(k_shells) - 1u,
                        0644);
    (void)seed_etc_file(fs, etc_id, "sudoers", k_sudoers,
                        sizeof(k_sudoers) - 1u, 0440);
    (void)seed_etc_file(fs, etc_id, "profile", k_profile,
                        sizeof(k_profile) - 1u, 0644);
    (void)seed_etc_file(fs, etc_id, "sh_complete", k_sh_complete,
                        sizeof(k_sh_complete) - 1u, 0644);
    (void)seed_etc_file(fs, etc_id, "resolv.conf", k_resolv,
                        sizeof(k_resolv) - 1u, 0644);
    if (ensure_dir(fs, etc_id, "init.d", &initd_id)) {
      auto rcs = fs.lookup_at(initd_id, "rcS");
      if (!rcs) {
        auto id = fs.create_file_at(initd_id, "rcS");
        if (id) {
          (void)fs.set_mode(*id, 0755);
          (void)fs.write_kernel(*id, 0, k_rcs, sizeof(k_rcs) - 1u);
        }
      }
    }
  }
}

#if DAVEOS_CONFIG_SERVICES
// Never interpret on-disk device nodes from an RPC. /dev is local, including
// the console and shared memory needed when the storage service is unavailable.
KStatus Vfs::setup_service_devices() {
  for (auto path : {"/dev/dma_heap", "/dev/input"}) {
    if (auto st = mkdir(path, nullptr, 0755); !st) {
      printf("rootfs: mkdir %s failed\n", path);
      return st;
    }
  }
  auto dev = lookup("/dev");
  auto pts = pty_make_pts_root();
  if (!dev || !pts) return kerr(KError::Nomem);
  if (auto st = link_child(dev.get(), "pts", pts); !st) return st;
  // These permanent mounts have ramfs parents, not disk cover inode IDs.
  if (auto st = add_mount(nullptr, nullptr, 0, std::move(pts), true, "devpts", "tmpfs");
      !st) return st;
  if (auto st = add_mount(nullptr, nullptr, 0, dev->lookup_child("shm"), true,
                          "tmpfs", "tmpfs"); !st) return st;
  struct Special { const char* path; uint32_t rdev; };
  constexpr Special nodes[] = {
      {"/dev/console", VFS_RDEV_CONSOLE}, {"/dev/tty", VFS_RDEV_TTY},
      {"/dev/null", VFS_RDEV_NULL}, {"/dev/urandom", VFS_RDEV_URANDOM},
      {"/dev/random", VFS_RDEV_RANDOM}, {"/dev/kmsg", VFS_RDEV_KMSG},
      {"/dev/pcm0", VFS_RDEV_PCM0}, {"/dev/ptmx", VFS_RDEV_PTMX},
      {"/dev/dma_heap/system", VFS_RDEV_DMA_HEAP},
      {"/dev/input/event0", DAVEOS_INPUT_EVENT0_RDEV},
  };
  for (const auto& node : nodes) {
    uint32_t mode = node.rdev == VFS_RDEV_KMSG ? 0644 : 0666;
    if (auto st = mknod(node.path, nullptr, VFS_S_IFCHR | mode, node.rdev); !st) {
      printf("rootfs: mknod %s failed\n", node.path);
      return st;
    }
  }
  // g_block_dev has been consumed by the exclusive grant. No /dev/vda alias.
  BlockNodes::init_disks();
  LoopCtl::init();
  for (uint32_t i = 0; i < VFS_LOOP_MAX; ++i) {
    char path[24];
    snprintf(path, sizeof(path), "/dev/loop%u", i);
    if (auto st = mknod(path, nullptr, VFS_S_IFBLK | 0666, VFS_RDEV_LOOP_BASE + i);
        !st) {
      printf("rootfs: mknod %s failed\n", path);
      return st;
    }
  }
  if (g_ram_dev) {
    if (auto st = mknod("/dev/ramdisk", nullptr, VFS_S_IFBLK | 0666,
                        VFS_RDEV_RAMDISK); !st) return st;
  }
  console_ = lookup("/dev/console");
  return console_ ? kok() : kerr(KError::Io);
}

KStatus Vfs::mount_service_root() {
  if (!root_) return kerr(KError::NotFound);
  auto disk = service_blk_take();
  if (!disk) disk = std::move(g_block_dev);
  if (!disk) return kerr(KError::NotFound);
  auto mounted = service_ext4_root(std::move(disk));
  if (!mounted) return kerr(mounted.error());
  auto fs = KRefPtr<Filesystem>::adopt(*mounted);
  auto id = fs->root_id();
  DaveWireStatus st{};
  if (!fs->inode_status(id, &st) || (st.mode & VFS_S_IFMT) != VFS_S_IFDIR)
    return kerr(KError::Inval);
  auto sbin = fs->lookup_at(id, "sbin");
  if (!sbin) return kerr(sbin.error());
  auto init = fs->lookup_at(*sbin, "init");
  if (!init || !fs->inode_status(*init, &st) || (st.mode & VFS_S_IFMT) != VFS_S_IFREG ||
      !st.size || !(st.mode & 0111)) return kerr(KError::Inval);

  // PID 1 and its resident child are the only tasks. Keep the same root
  // vnode for their cwd. Any setup failure stops boot, never falls back.
  root_->set_fs(fs.get(), id);
  g_root_fs = fs.get();
  g_root_fstype = "svcext4";
  if (auto r = add_mount(fs.get(), nullptr, 0, root_, true, "/dev/vda", g_root_fstype);
      !r) return r;
  auto cover = [&](const char* name, Filesystem* local, const char* type) -> KStatus {
    FsNodeId child = 0;
    if (auto r = ensure_dir(*fs, id, name, &child); !r) {
      printf("rootfs: missing mount point %s\n", name);
      return r;
    }
    if (!fs->inode_status(child, &st) || (st.mode & VFS_S_IFMT) != VFS_S_IFDIR)
      return kerr(KError::NotDir);
    auto vn = strcmp(name, "dev") == 0 ? root_->lookup_child("dev")
                                        : add(VnodeKind::Dir, "", nullptr, 0);
    if (!vn) return kerr(KError::Nomem);
    if (local) vn->set_fs(local, local->root_id());
    if (strcmp(name, "tmp") == 0) tmp_ = vn;
    return add_mount(local, fs.get(), child, std::move(vn), !local, type, type, true);
  };
  for (auto name : {"dev", "tmp", "run"}) {
    if (auto r = cover(name, nullptr, "tmpfs"); !r) return r;
  }
  if (auto r = cover("proc", &procfs, "proc"); !r) return r;
  if (auto r = cover("sys", &sysfs, "sysfs"); !r) return r;
  auto cg = add(VnodeKind::Dir, "", nullptr, 0);
  if (!cg) return kerr(KError::Nomem);
  cg->set_fs(&cgroupfs, cgroupfs.root_id());
  if (auto r = add_mount(&cgroupfs, &sysfs, sysfs.cgroup_cover_id(),
                         std::move(cg), false, "cgroup2", "cgroup2", true); !r) return r;
  if (auto r = setup_service_devices(); !r) return r;
  seed_bin(*fs);
  tombstone_prepare();
  return kok();
}
#endif

void Vfs::init() {
  block_fs_init();
  root_ = add(VnodeKind::Dir, "", nullptr, 0);
  if (g_service_root_boot) {
    CgroupCtl::init();
    // Subspace creates its named objects before the root service starts.
    // Preserve this same /dev and /dev/shm when mounting the disk.
    if (root_ && mkdir("/dev", nullptr, 0755))
      (void)mkdir("/dev/shm", nullptr, 01777);
    return;
  }
  if (!root_) {
    return;
  }
  if (g_root_fs == nullptr || g_root_fstype == nullptr) {
    /* No block device: empty ramfs root (should not happen with RamDisk). */
    return;
  }
  Filesystem& rootfs = *g_root_fs;
  root_->set_fs(&rootfs, rootfs.root_id());
  (void)add_mount(&rootfs, nullptr, 0, root_, true,
                  g_ramdisk_is_root ? "ramdisk" : "virtio-blk", g_root_fstype);

  FsNodeId dev_id = 0;
  FsNodeId tmp_id = 0;
  FsNodeId root_id = rootfs.root_id();
  (void)ensure_dir(rootfs, root_id, "dev", &dev_id);
  (void)ensure_dir(rootfs, root_id, "bin", nullptr);
  (void)ensure_dir(rootfs, root_id, "lib", nullptr);
  (void)ensure_dir(rootfs, root_id, "etc", nullptr);
  (void)ensure_dir(rootfs, root_id, "tmp", &tmp_id);
  if (tmp_id != 0) {
    tmp_ = pin_fs_dir(&rootfs, tmp_id);
    if (tmp_) tmp_->bind_parent(root_.get(), "tmp");
  }

  if (dev_id != 0) {
    (void)ensure_special(rootfs, dev_id, "console", VFS_S_IFCHR | 0666,
                         VFS_RDEV_CONSOLE);
    (void)ensure_special(rootfs, dev_id, "tty", VFS_S_IFCHR | 0666,
                         VFS_RDEV_TTY);
    (void)ensure_special(rootfs, dev_id, "null", VFS_S_IFCHR | 0666,
                         VFS_RDEV_NULL);
    (void)ensure_special(rootfs, dev_id, "urandom", VFS_S_IFCHR | 0666,
                         VFS_RDEV_URANDOM);
    (void)ensure_special(rootfs, dev_id, "random", VFS_S_IFCHR | 0666,
                         VFS_RDEV_RANDOM);
    (void)ensure_special(rootfs, dev_id, "kmsg", VFS_S_IFCHR | 0644,
                         VFS_RDEV_KMSG);
    (void)ensure_special(rootfs, dev_id, "pcm0", VFS_S_IFCHR | 0666,
                         VFS_RDEV_PCM0);
    FsNodeId heap_id = 0;
    if (ensure_dir(rootfs, dev_id, "dma_heap", &heap_id) && heap_id != 0) {
      (void)ensure_special(rootfs, heap_id, "system", VFS_S_IFCHR | 0666,
                           VFS_RDEV_DMA_HEAP);
    }
    (void)ensure_special(rootfs, dev_id, "ptmx", VFS_S_IFCHR | 0666,
                         VFS_RDEV_PTMX);
    /* Input event nodes (USB mouse via xhci). */
    FsNodeId input_id = 0;
    if (ensure_dir(rootfs, dev_id, "input", &input_id) && input_id != 0) {
      (void)ensure_special(rootfs, input_id, "event0", VFS_S_IFCHR | 0666,
                           DAVEOS_INPUT_EVENT0_RDEV);
    }
    /* devpts-style /dev/pts: tmpfs holding one slave node per pty index. */
    FsNodeId pts_cover = 0;
    if (ensure_dir(rootfs, dev_id, "pts", &pts_cover)) {
      auto pts_root = pty_make_pts_root();
      if (pts_root) {
        (void)add_mount(nullptr, &rootfs, pts_cover, std::move(pts_root), true,
                        "devpts", "tmpfs");
      }
    }
    /* Linux-style POSIX shm: tmpfs at /dev/shm. */
    FsNodeId shm_cover = 0;
    if (ensure_dir(rootfs, dev_id, "shm", &shm_cover)) {
      auto shm_root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
      if (shm_root) {
        (void)add_mount(nullptr, &rootfs, shm_cover, std::move(shm_root), true,
                        "tmpfs", "tmpfs");
      }
    }
    /* Refresh /dev mtime: a prior boot may have stamped it before the
     * wall clock was seeded, and ensure_* is a no-op when nodes exist. */
    (void)rootfs.set_mtime(dev_id, vfs_now_ns());
  }

  /* Synthetic /proc (meminfo, cpuinfo, per-pid status/comm/fd). */
  FsNodeId proc_cover = 0;
  if (ensure_dir(rootfs, root_id, "proc", &proc_cover)) {
    auto proc_root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
    if (proc_root) {
      proc_root->set_fs(&procfs, procfs.root_id());
      (void)add_mount(&procfs, &rootfs, proc_cover, std::move(proc_root), false,
                      "proc", "proc");
    }
  }

  /* Synthetic /sys (class/net, class/tty, block). */
  FsNodeId sys_cover = 0;
  if (ensure_dir(rootfs, root_id, "sys", &sys_cover)) {
    auto sys_root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
    if (sys_root) {
      sys_root->set_fs(&sysfs, sysfs.root_id());
      (void)add_mount(&sysfs, &rootfs, sys_cover, std::move(sys_root), false,
                      "sysfs", "sysfs");
    }
  }

  /* cgroup v2 hierarchy over /sys/fs/cgroup. */
  CgroupCtl::init();
  {
    auto cg_root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
    if (cg_root) {
      cg_root->set_fs(&cgroupfs, cgroupfs.root_id());
      (void)add_mount(&cgroupfs, &sysfs, sysfs.cgroup_cover_id(),
                      std::move(cg_root), false, "cgroup2", "cgroup2");
    }
  }

  /* Block device nodes: whole disks, then MBR partitions if present. */
  BlockNodes::init_disks();
  LoopCtl::init();
  if (dev_id != 0) {
    for (uint32_t i = 0; i < VFS_LOOP_MAX; i++) {
      char loop_name[8];
      snprintf(loop_name, sizeof(loop_name), "loop%u", i);
      (void)ensure_special(rootfs, dev_id, loop_name, VFS_S_IFBLK | 0666,
                           VFS_RDEV_LOOP_BASE + i);
    }
    if (!g_ramdisk_is_root && g_block_dev) {
      (void)ensure_special(rootfs, dev_id, "vda", VFS_S_IFBLK | 0666,
                           VFS_RDEV_VDA);
      (void)BlockNodes::rescan_mbr(VFS_RDEV_VDA);
    }
    if (!g_ramdisk_is_root && g_ram_dev) {
      (void)ensure_dir(rootfs, root_id, "ramdisk", nullptr);
      (void)ensure_special(rootfs, dev_id, "ramdisk", VFS_S_IFBLK | 0666,
                           VFS_RDEV_RAMDISK);
      (void)BlockNodes::rescan_mbr(VFS_RDEV_RAMDISK);
    } else if (g_ramdisk_is_root && g_block_dev) {
      (void)ensure_special(rootfs, dev_id, "ramdisk", VFS_S_IFBLK | 0666,
                           VFS_RDEV_RAMDISK);
    }
  }

  seed_bin(rootfs);
  console_ = lookup("/dev/console");
  tombstone_prepare();
}

KRefPtr<Vnode> Vfs::lookup(std::string_view path, Vnode* cwd,
                           bool follow, KRefPtr<Vnode>* leaf_parent,
                           KError* error) const {
  if (error) *error = KError::NotFound;
  if (!leaf_parent) return lookup_ex(path, cwd, follow, 0, nullptr, error);
  ResolvedLeaf entry;
  auto node = lookup_ex(path, cwd, follow, 0, &entry, error);
  *leaf_parent = std::move(entry.parent);
  return node;
}

KStatus Vfs::sync() const {
  if (g_root_fs == nullptr) {
    return kok();
  }
  return g_root_fs->sync();
}

static KRefPtr<Vnode> process_lookup_root(const KRefPtr<Vnode>& vfs_root) {
  if (Process::current != nullptr) {
    if (Vnode* r = Process::current->fds.root(); r != nullptr) {
      return KRefPtr<Vnode>::share(r);
    }
  }
  return vfs_root;
}

static bool stale_proc_dir(const Vnode* dir) {
  return dir->fs() == &procfs && procfs.inode_mode(dir->fs_id()) == 0;
}

KRefPtr<Vnode> Vfs::lookup_ex(std::string_view path, Vnode* cwd,
                              bool follow_last, unsigned depth,
                              ResolvedLeaf* leaf, KError* error) const {
  if (!root_) {
    return {};
  }
  KRefPtr<Vnode> abs_root = process_lookup_root(root_);
  KRefPtr<Vnode> cur;
  if (!path.empty() && path.front() == '/') {
    cur = abs_root;
  } else if (cwd != nullptr && cwd->kind() == VnodeKind::Dir) {
    cur = KRefPtr<Vnode>::share(cwd);
  } else if (cwd != nullptr && cwd->kind() == VnodeKind::Symlink) {
    /* Relative symlink resolution uses the link's parent as base. */
    Vnode* p = cwd->parent();
    cur = p != nullptr ? KRefPtr<Vnode>::share(p) : abs_root;
  } else {
    cur = abs_root;
  }
  if (stale_proc_dir(cur.get())) return {};
  std::string_view rest = path_skip_slashes(path);
  if (rest.empty()) {
    return cur;
  }
  while (!rest.empty()) {
    std::string_view comp = path_next_component(&rest);
    if (comp.empty() || comp == ".") {
      continue;
    }
    if (comp == "..") {
      // Uncached service directories need inode identity for the chroot
      // boundary, even after walking back up from a child.
      if (cur.get() == abs_root.get() ||
          (cur->fs() && cur->fs()->service_backed() &&
           cur->fs() == abs_root->fs() && cur->fs_id() == abs_root->fs_id())) {
        continue;
      }
      if (const Mount* m = find_mount_root(cur.get())) {
        /* Ascend out of a non-root mount onto the cover's parent FS. */
        if (m->cover_id != 0 && m->cover_fs != nullptr) {
          auto cover = m->cover_fs;
          auto cover_id = m->cover_id;
          auto pin = m->cover_pin;
          ServiceNamespaceGuard guard(cover);
          auto parent = cover->lookup_at(cover_id, "..");
          if (!parent) {
            return {};
          }
          auto vn = vnode_from_fs(cover, *parent);
          if (!vn) {
            return {};
          }
          cur = std::move(vn);
          continue;
        }
        /* Root itself or a permanent submount of a local ramfs directory. */
        cur = cur->parent() ? KRefPtr<Vnode>::share(cur->parent()) : root_;
        continue;
      }
      if (Filesystem* fs = cur->fs(); fs != nullptr && cur->fs_id() != 0) {
        ServiceNamespaceGuard guard(fs);
        auto parent = fs->lookup_at(cur->fs_id(), "..");
        if (!parent) {
          if (error && fs->service_writable()) *error = parent.error();
          return {};
        }
        if (*parent == fs->root_id() && !fs->service_backed()) {
          cur = vnode_from_fs(fs, *parent);
          if (!cur) {
            cur = root_;
          }
        } else {
          auto vn = vnode_from_fs(fs, *parent, {}, nullptr, error);
          if (!vn) {
            return {};
          }
          cur = std::move(vn);
        }
        continue;
      }
      if (Vnode* p = cur->parent(); p != nullptr) {
        cur = KRefPtr<Vnode>::share(p);
      }
      continue;
    }
    if (cur->kind() != VnodeKind::Dir) {
      return {};
    }
    /* Ramfs overlay children (AF_UNIX socks, etc.) win over davefs. */
    auto next = cur->lookup_child(comp);
    /* Component walk through the mounted Filesystem. Davefs enforces its
     * own 28-byte names in lookup_at. Ext4 names go up to 255. */
    if (Filesystem* fs = cur->fs(); !next && fs != nullptr && cur->fs_id() != 0) {
      if (comp.size() > VFS_COMP_MAX) {
        return {};
      }
      ServiceNamespaceGuard guard(fs);
      auto id = fs->lookup_at(cur->fs_id(), comp);
      if (!id) {
        if (error && fs->service_writable()) *error = id.error();
        // Only a miss on the original leaf names the caller's O_CREAT
        // component. A recursive symlink walk may have a different leaf.
        if (leaf && depth == 0 && rest.empty() && fs->service_backed() &&
            id.error() == KError::NotFound) {
          leaf->parent = cur;
        }
        return {};
      }
      next = vnode_from_fs(fs, *id, comp, cur.get(), error);
    }
    if (!next) {
      return {};
    }
    std::string_view more = path_skip_slashes(rest);
    const bool follow_this = !more.empty() || follow_last;
    if (next->kind() == VnodeKind::Symlink && follow_this) {
      if (next->fs() == static_cast<Filesystem*>(&procfs) &&
          procfs.is_ns_file(next->fs_id())) {
        cur = std::move(next);
        continue;
      }
      if (depth >= VFS_SYMLINK_MAX) {
        return {};
      }
      std::string_view tgt = next->target();
      if (tgt.empty()) {
        return {};
      }
      auto resolved = lookup_ex(tgt, cur.get(), true, depth + 1,
                                more.empty() ? leaf : nullptr, error);
      if (!resolved) {
        return {};
      }
      next = std::move(resolved);
    } else if (leaf != nullptr && more.empty() && next->kind() != VnodeKind::Dir) {
      // A file inode has no unique parent. Keep the actual directory entry
      // used by this walk, before a symlink's target buffer goes away.
      leaf->parent = cur;
      leaf->name.assign(comp.data(), comp.size());
    }
    cur = std::move(next);
  }
  return cur;
}

KStatus Vfs::walk_parent(std::string_view path, Vnode* cwd, Vnode** parent_out,
                         std::string_view* name_out) const {
  if (!parent_out) return kerr(KError::Inval);
  KRefPtr<Vnode> parent;
  if (auto st = walk_create_parent(path, cwd, &parent, name_out); !st) return st;
  // Borrowed parents must be stable; local overlays (including AF_UNIX)
  // must not land on a service mount.
  if (parent->fs() && parent->fs()->service_backed()) return kerr(KError::Notsup);
  *parent_out = parent.get();
  return kok();
}

KStatus Vfs::walk_create_parent(std::string_view path, Vnode* cwd,
                                KRefPtr<Vnode>* parent_out,
                                std::string_view* name_out) const {
  if (!root_ || parent_out == nullptr || name_out == nullptr) {
    return kerr(KError::Inval);
  }
  bool absolute = !path.empty() && path.front() == '/';
  std::string_view rest = path_skip_slashes(path);
  if (rest.empty()) {
    return kerr(KError::Inval); /* cannot create/unlink the root */
  }
  size_t last_slash = std::string_view::npos;
  for (size_t i = 0; i < rest.size(); i++) {
    if (rest[i] == '/') {
      last_slash = i;
    }
  }
  std::string_view parent_path;
  std::string_view name;
  if (last_slash == std::string_view::npos) {
    parent_path = {};
    name = rest;
  } else {
    parent_path = rest.substr(0, last_slash);
    name = rest.substr(last_slash + 1);
  }
  name = path_skip_slashes(name);
  if (name.empty() || name == "." || name == ".." ||
      name.size() > VFS_COMP_MAX) {
    return kerr(KError::Inval);
  }
  KRefPtr<Vnode> abs_root = process_lookup_root(root_);
  KRefPtr<Vnode> parent;
  KError error = KError::NotFound;
  if (parent_path.empty() && !absolute) {
    parent = cwd != nullptr ? KRefPtr<Vnode>::share(cwd) : abs_root;
  } else if (parent_path.empty()) {
    parent = abs_root;
  } else {
    parent = lookup(parent_path, absolute ? nullptr : cwd, true, nullptr, &error);
  }
  if (!parent || stale_proc_dir(parent.get())) {
    return kerr(error);
  }
  if (parent->kind() != VnodeKind::Dir) {
    return kerr(KError::Inval);
  }
  if (auto* fs = parent->fs(); fs && fs->service_backed() &&
      (!fs->service_writable() || !parent->fs_id())) {
    return kerr(KError::Notsup);
  }
  *parent_out = std::move(parent);
  *name_out = name;
  return kok();
}

namespace {

void stamp_mode(Vnode* vn, uint32_t mode) {
  if (vn->fs() != nullptr && vn->fs_id() != 0 && !vn->fs()->service_writable()) {
    (void)vn->fs()->set_mode(vn->fs_id(), mode);
  }
  vn->set_permissions(mode);
}

}  // namespace

KResult<KRefPtr<Vnode>> Vfs::create_file(std::string_view path, Vnode* cwd,
                                         uint32_t mode, uint64_t open_access) {
  KRefPtr<Vnode> parent_pin;
  std::string_view name;
  if (auto st = walk_create_parent(path, cwd, &parent_pin, &name); !st) {
    return kerr_t<KRefPtr<Vnode>>(st.error());
  }
  Vnode* parent = parent_pin.get();
  // Check the requested open as well as creation before modifying the tree.
  if (!Landlock::allows(parent, Landlock::MakeReg | open_access))
    return kerr_t<KRefPtr<Vnode>>(KError::Acces);
  if (Filesystem* fs = fs_of(parent); fs != nullptr) {
    if (uint32_t dir = fs_dir_id(parent); dir != 0) {
      ServiceNamespaceGuard guard(fs);
      auto ino = fs->service_writable() ? fs->create_with_mode(dir, name, false, mode)
                                        : fs->create_file_at(dir, name);
      if (!ino) {
        return kerr_t<KRefPtr<Vnode>>(ino.error());
      }
      KError error = KError::Nomem;
      auto vn = vnode_from_fs(fs, *ino, name, parent, &error);
      if (!vn) return kerr_t<KRefPtr<Vnode>>(error);
      if (fs->service_writable() && vn->kind() != VnodeKind::Reg) {
        return kerr_t<KRefPtr<Vnode>>(KError::Io);
      }
      stamp_mode(vn.get(), mode);
      InotifyNotify::created(parent, vn.get(), name);
      return vn;
    }
  }
  if (parent->lookup_child(name)) {
    return kerr_t<KRefPtr<Vnode>>(KError::Exist);
  }
  auto vn = add(VnodeKind::Reg, name, nullptr, 0);
  if (!vn) {
    return kerr_t<KRefPtr<Vnode>>(KError::Nomem);
  }
  if (auto st = link_child(parent, name, vn); !st) {
    return kerr_t<KRefPtr<Vnode>>(st.error());
  }
  vn->set_permissions(mode);
  InotifyNotify::created(parent, vn.get(), name);
  return vn;
}

KStatus Vfs::mkdir(std::string_view path, Vnode* cwd, uint32_t mode) {
  auto cwd_pin = KRefPtr<Vnode>::share(cwd);
  KRefPtr<Vnode> parent_pin;
  std::string_view name;
  if (auto st = walk_create_parent(path, cwd, &parent_pin, &name); !st) {
    return st;
  }
  Vnode* parent = parent_pin.get();
  if (!Landlock::allows(parent, Landlock::MakeDir)) return kerr(KError::Acces);
  if (Filesystem* fs = fs_of(parent); fs != nullptr) {
    if (uint32_t dir = fs_dir_id(parent); dir != 0) {
      KRefPtr<Vnode> vn;
      if (fs->service_writable()) {
        ServiceNamespaceGuard guard(fs);
        auto id = fs->create_with_mode(dir, name, true, mode);
        if (!id) return kerr(id.error());
        KError error = KError::Nomem;
        vn = vnode_from_fs(fs, *id, name, parent, &error);
        if (!vn) return kerr(error);
        if (vn->kind() != VnodeKind::Dir) return kerr(KError::Io);
      } else {
        if (auto st = fs->mkdir_at(dir, name); !st) return st;
        vn = lookup(path, cwd, false);
      }
      if (vn) {
        stamp_mode(vn.get(), mode);
        InotifyNotify::created(parent, vn.get(), name);
      }
      return kok();
    }
  }
  if (parent->lookup_child(name)) {
    return kerr(KError::Exist);
  }
  auto vn = add(VnodeKind::Dir, name, nullptr, 0);
  if (!vn) {
    return kerr(KError::Nomem);
  }
  if (auto st = link_child(parent, name, vn); !st) {
    return st;
  }
  vn->set_permissions(mode);
  InotifyNotify::created(parent, vn.get(), name);
  return kok();
}

KStatus Vfs::mkfifo(std::string_view path, Vnode* cwd, uint32_t mode) {
  return mknod(path, cwd, VFS_S_IFIFO | (mode & 07777u), 0);
}

KStatus Vfs::mknod(std::string_view path, Vnode* cwd, uint32_t mode,
                   uint32_t rdev) {
  uint32_t type = mode & VFS_S_IFMT;
  VnodeKind kind = VnodeKind::Fifo;
  if (type == VFS_S_IFIFO) {
    kind = VnodeKind::Fifo;
  } else if (type == VFS_S_IFCHR) {
    kind = VnodeKind::Console;
  } else if (type == VFS_S_IFBLK) {
    kind = VnodeKind::Block;
  } else {
    return kerr(KError::Inval);
  }
  Vnode* parent = nullptr;
  std::string_view name;
  if (auto st = walk_parent(path, cwd, &parent, &name); !st) {
    return st;
  }
  const auto right = type == VFS_S_IFIFO ? Landlock::MakeFifo :
                     type == VFS_S_IFCHR ? Landlock::MakeChar : Landlock::MakeBlock;
  if (!Landlock::allows(parent, right)) return kerr(KError::Acces);
  if (parent->lookup_child(name)) {
    return kerr(KError::Exist);
  }
  if (Filesystem* fs = fs_of(parent); fs != nullptr) {
    if (uint32_t dir = fs_dir_id(parent); dir != 0) {
      auto existing = fs->lookup_at(dir, name);
      if (existing) {
        return kerr(KError::Exist);
      }
    }
  }
  auto vn = Vnode::create(kind, name, nullptr, 0);
  if (!vn) {
    return kerr(KError::Nomem);
  }
  vn->set_permissions(mode);
  if (kind != VnodeKind::Fifo) {
    vn->set_rdev(rdev);
  }
  return parent->add_child(name, vn);
}

KStatus Vfs::symlink(std::string_view target, std::string_view link,
                     Vnode* cwd) {
  if (target.empty() || target.size() > VFS_NAME_MAX) {
    return kerr(KError::Inval);
  }
  KRefPtr<Vnode> parent_pin;
  std::string_view name;
  if (auto st = walk_create_parent(link, cwd, &parent_pin, &name); !st) {
    return st;
  }
  Vnode* parent = parent_pin.get();
  if (!Landlock::allows(parent, Landlock::MakeSym)) return kerr(KError::Acces);
  if (Filesystem* fs = fs_of(parent); fs != nullptr) {
    if (uint32_t dir = fs_dir_id(parent); dir != 0) {
      ServiceNamespaceGuard guard(fs);
      auto ino = fs->create_symlink_at(dir, name, target);
      if (!ino) {
        return kerr(ino.error());
      }
      return kok();
    }
  }
  if (parent->lookup_child(name)) {
    return kerr(KError::Exist);
  }
  auto vn = add(VnodeKind::Symlink, name, target.data(), target.size());
  if (!vn) {
    return kerr(KError::Nomem);
  }
  return link_child(parent, name, vn);
}

KStatus Vfs::hardlink(std::string_view target, std::string_view link,
                      Vnode* cwd) {
  return hardlink(target, cwd, link, cwd);
}

KStatus Vfs::hardlink(std::string_view target, Vnode* target_base,
                      std::string_view link, Vnode* link_base) {
  auto link_pin = KRefPtr<Vnode>::share(link_base);
  KRefPtr<Vnode> src_parent;
  KError error;
  auto src = lookup(target, target_base, true,
                    Landlock::active() ? &src_parent : nullptr, &error);
  if (!src) {
    return kerr(error);
  }
  if (src->kind() != VnodeKind::Reg) {
    return kerr(KError::Inval); /* no directory hard links */
  }
  if (src->fs() && src->fs()->service_backed() && !src->fs()->service_writable())
    return kerr(KError::Xdev);
  KRefPtr<Vnode> parent_pin;
  std::string_view name;
  if (auto st = walk_create_parent(link, link_base, &parent_pin, &name); !st) {
    return st;
  }
  Vnode* parent = parent_pin.get();
  const bool service = parent->fs() && parent->fs()->service_writable();
  if ((service || (src->fs() && src->fs()->service_writable())) &&
      src->fs() != parent->fs()) return kerr(KError::Xdev);
  if (Landlock::active()) {
    if (src_parent.get() != parent &&
        !(service && src_parent && src_parent->fs() == parent->fs() &&
          src_parent->fs_id() == parent->fs_id())) return kerr(KError::Xdev);
    if (!Landlock::allows(parent, Landlock::MakeReg)) return kerr(KError::Acces);
  }
  if (Filesystem* fs = fs_of(parent); fs != nullptr && src->fs() == fs &&
      src->fs_id() != 0) {
    if (uint32_t dir = fs_dir_id(parent); dir != 0) {
      ServiceNamespaceGuard guard(fs);
      return fs->hardlink_at(dir, name, src->fs_id());
    }
  }
  if (parent->lookup_child(name)) {
    return kerr(KError::Exist);
  }
  return link_child(parent, name, src);
}

KResult<int64_t> Vfs::readlink(std::string_view path, uintptr_t buf_uaddr,
                               size_t buflen, Vnode* cwd) const {
  if (buf_uaddr == 0 || buflen == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  KError error;
  auto vn = lookup(path, cwd, false, nullptr, &error);
  if (!vn) {
    return kerr_t<int64_t>(error);
  }
  if (vn->kind() != VnodeKind::Symlink) {
    return kerr_t<int64_t>(KError::Inval);
  }
  std::string_view tgt = vn->target();
  if (tgt.size() >= buflen) {
    return kerr_t<int64_t>(KError::Nomem); /* ENAMETOOLONG-ish */
  }
  if (tgt.size() > 0 &&
      !UAccess::copyout(buf_uaddr, tgt.data(), tgt.size())) {
    return kerr_t<int64_t>(KError::Fault);
  }
  char nul = '\0';
  if (!UAccess::copyout(buf_uaddr + tgt.size(), &nul, 1)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(tgt.size());
}

namespace {
// No delayed orphan reclamation in ext4d. A live descriptor, cwd, rule,
// watch or concurrent walk may outlive an RPC. Keep its inode allocated;
// removing one of several hard links is still safe.
KStatus check_pinned_removal(Filesystem& fs, FsNodeId id) {
  DaveWireStatus st{};
  if (auto r = fs.inode_status(id, &st); !r) return r;
  if ((st.mode & VFS_S_IFMT) == VFS_S_IFDIR || st.hard_link_count <= 1)
    return kerr(KError::Busy);
  return kok();
}
}  // namespace

KStatus Vfs::unlink(std::string_view path, Vnode* cwd, bool directory) {
  auto cwd_pin = KRefPtr<Vnode>::share(cwd);
  KRefPtr<Vnode> parent_pin;
  std::string_view name;
  if (auto st = walk_create_parent(path, cwd, &parent_pin, &name); !st) {
    return st;
  }
  Vnode* parent = parent_pin.get();
  if (auto* fs = parent->fs(); fs && fs->service_writable()) {
    ServiceNamespaceGuard guard(fs);
    const auto dir = parent->fs_id();
    auto id = fs->lookup_at(dir, name);
    if (!id) return kerr(id.error());
    if (find_cover_mount(fs, *id, true)) return kerr(KError::Busy);
    const bool pinned = fs->service_node_busy(*id);
    if (pinned) {
      if (auto st = check_pinned_removal(*fs, *id); !st) return st;
    }
    KError error = KError::Io;
    auto victim = vnode_from_fs(fs, *id, name, parent, &error);
    if (!victim) return kerr(error);
    if (directory != (victim->kind() == VnodeKind::Dir))
      return kerr(directory ? KError::NotDir : KError::IsDir);
    if (!Landlock::allows(parent, directory ? Landlock::RemoveDir
                                            : Landlock::RemoveFile))
      return kerr(KError::Acces);
    auto st = fs->unlink_at(dir, name);
    // An existing inode watch pins the vnode. If unlink succeeded despite
    // a pin, another hard link survives; don't retire that watch.
    if (st) InotifyNotify::deleted(parent, pinned ? nullptr : victim.get(), name);
    return st;
  }
  if (Landlock::active()) {
    auto victim = lookup(path, cwd, false);
    if (!victim) return kerr(KError::NotFound);
    if (!Landlock::allows(parent, victim->kind() == VnodeKind::Dir
                                     ? Landlock::RemoveDir : Landlock::RemoveFile))
      return kerr(KError::Acces);
  }
  if (Filesystem* fs = fs_of(parent); fs != nullptr) {
    if (uint32_t dir = fs_dir_id(parent); dir != 0) {
      /* Prefer overlay unlink for AF_UNIX socks living on pinned dirs. */
      if (auto child = parent->lookup_child(name)) {
        if (child->kind() == VnodeKind::Sock ||
            child->kind() == VnodeKind::Fifo) {
          auto st = parent->remove_child(name);
          if (st) {
            InotifyNotify::deleted(parent, child.get(), name);
          }
          return st;
        }
      }
      auto child = lookup(path, cwd, false);
      auto st = fs->unlink_at(dir, name);
      if (st) {
        InotifyNotify::deleted(parent, child ? child.get() : nullptr, name);
      }
      return st;
    }
  }
  auto child = parent->lookup_child(name);
  if (!child) {
    return kerr(KError::NotFound);
  }
  if (child->kind() == VnodeKind::Dir && !child->dir_empty()) {
    return kerr(KError::Inval); /* not empty */
  }
  if (child->kind() == VnodeKind::Console || child->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }
  if (find_mount_root(child.get()) != nullptr) {
    return kerr(KError::Inval);
  }
  auto st = parent->remove_child(name);
  if (st) {
    InotifyNotify::deleted(parent, child.get(), name);
  }
  return st;
}

KStatus Vfs::rename(std::string_view from, std::string_view to, Vnode* cwd) {
  return rename(from, cwd, to, cwd);
}

KStatus Vfs::rename(std::string_view from, Vnode* from_base,
                    std::string_view to, Vnode* to_base) {
  auto from_pin = KRefPtr<Vnode>::share(from_base);
  auto to_pin = KRefPtr<Vnode>::share(to_base);
  KRefPtr<Vnode> from_parent_pin;
  std::string_view from_name;
  if (auto st = walk_create_parent(from, from_base, &from_parent_pin, &from_name);
      !st) {
    return st;
  }
  KRefPtr<Vnode> to_parent_pin;
  std::string_view to_name;
  if (auto st = walk_create_parent(to, to_base, &to_parent_pin, &to_name); !st) {
    return st;
  }
  Vnode* from_parent = from_parent_pin.get();
  Vnode* to_parent = to_parent_pin.get();
  Filesystem* from_fs = fs_of(from_parent);
  Filesystem* to_fs = fs_of(to_parent);
  if ((from_fs && from_fs->service_writable()) ||
      (to_fs && to_fs->service_writable())) {
    if (from_fs != to_fs) return kerr(KError::Xdev);
    ServiceNamespaceGuard guard(from_fs);
    const auto src_dir = from_parent->fs_id();
    const auto dst_dir = to_parent->fs_id();
    if (Landlock::active() && src_dir != dst_dir) return kerr(KError::Xdev);
    auto src = from_fs->lookup_at(src_dir, from_name);
    if (!src) return kerr(src.error());
    auto dst = from_fs->lookup_at(dst_dir, to_name);
    if (!dst && dst.error() != KError::NotFound) return kerr(dst.error());
    if (dst && *dst == *src) return kok();
    if (find_cover_mount(from_fs, *src, true) ||
        (dst && find_cover_mount(from_fs, *dst, true)))
      return kerr(KError::Busy);
    if (dst && from_fs->service_node_busy(*dst)) {
      if (auto st = check_pinned_removal(*from_fs, *dst); !st) return st;
    }
    const bool pinned = from_fs->service_node_busy(*src);
    KError error = KError::Io;
    auto node = vnode_from_fs(from_fs, *src, from_name, from_parent, &error);
    if (!node) return kerr(error);
    const bool directory = node->kind() == VnodeKind::Dir;
    // A live directory (including an ancestor pinned by an open child)
    // retains its parent chain for Landlock. Don't move it across parents.
    if (directory && pinned && src_dir != dst_dir) {
      for (auto* p = to_parent; p; p = p->parent()) {
        if (p->fs() == from_fs && p->fs_id() == *src) return kerr(KError::Inval);
      }
      return kerr(KError::Busy);
    }
    const auto rights = Landlock::make_access(node.get()) |
                        (directory ? Landlock::RemoveDir : Landlock::RemoveFile);
    if (!Landlock::allows(from_parent, rights)) return kerr(KError::Acces);
    auto st = from_fs->rename_at(src_dir, from_name, dst_dir, to_name);
    if (st) InotifyNotify::moved(from_parent, from_name, to_parent, to_name,
                                 node.get());
    return st;
  }
  if (from_parent == to_parent && from_name == to_name) {
    return kok();
  }
  if (Landlock::active()) {
    if (from_parent != to_parent) return kerr(KError::Xdev);
    auto source = lookup(from, from_base, false);
    if (!source) return kerr(KError::NotFound);
    auto replaced = lookup(to, to_base, false);
    uint64_t rights = Landlock::make_access(source.get());
    rights |= source->kind() == VnodeKind::Dir ? Landlock::RemoveDir : Landlock::RemoveFile;
    if (replaced)
      rights |= replaced->kind() == VnodeKind::Dir ? Landlock::RemoveDir : Landlock::RemoveFile;
    if (!Landlock::allows(from_parent, rights)) return kerr(KError::Acces);
  }

  if (from_fs != nullptr && from_fs == to_fs) {
    uint32_t from_dir = fs_dir_id(from_parent);
    uint32_t to_dir = fs_dir_id(to_parent);
    if (from_dir == 0 || to_dir == 0) {
      return kerr(KError::Inval);
    }
    auto src_ino = from_fs->lookup_at(from_dir, from_name);
    if (!src_ino) {
      return kerr(src_ino.error());
    }
    uint32_t mode = from_fs->inode_mode(*src_ino);
    if ((mode & VFS_S_IFMT) == VFS_S_IFDIR) {
      return kerr(KError::Inval); /* no davefs directory rename yet */
    }
    if ((mode & VFS_S_IFMT) == VFS_S_IFCHR ||
        (mode & VFS_S_IFMT) == VFS_S_IFBLK) {
      return kerr(KError::Inval);
    }
    auto existing = from_fs->lookup_at(to_dir, to_name);
    if (existing) {
      if (*existing == *src_ino) {
        return kok();
      }
      if (auto st = from_fs->unlink_at(to_dir, to_name); !st) {
        return st;
      }
    }
    if (auto st = from_fs->hardlink_at(to_dir, to_name, *src_ino); !st) {
      return st;
    }
    auto st = from_fs->unlink_at(from_dir, from_name);
    if (st) {
      auto node = lookup(to, to_base, false);
      InotifyNotify::moved(from_parent, from_name, to_parent, to_name,
                           node ? node.get() : nullptr);
    }
    return st;
  }

  auto src = from_parent->lookup_child(from_name);
  if (!src) {
    return kerr(KError::NotFound);
  }
  if (find_mount_root(src.get())) return kerr(KError::Busy);
  if (src->kind() == VnodeKind::Console || src->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }

  /* Refuse to move a directory into itself or a descendant. */
  if (src->kind() == VnodeKind::Dir) {
    for (Vnode* p = to_parent; p != nullptr; p = p->parent()) {
      if (p == src.get()) {
        return kerr(KError::Inval);
      }
    }
  }

  auto dst = to_parent->lookup_child(to_name);
  if (dst) {
    if (find_mount_root(dst.get())) return kerr(KError::Busy);
    if (dst.get() == src.get()) {
      return kok();
    }
    if (dst->kind() != src->kind()) {
      return kerr(KError::Exist);
    }
    if (dst->kind() == VnodeKind::Dir && !dst->dir_empty()) {
      return kerr(KError::Inval);
    }
    if (auto st = to_parent->remove_child(to_name); !st) {
      return st;
    }
  }

  if (auto st = from_parent->remove_child(from_name); !st) {
    return st;
  }
  auto st = to_parent->add_child(to_name, src);
  if (st) {
    InotifyNotify::moved(from_parent, from_name, to_parent, to_name, src.get());
  }
  return st;
}

KStatus Vfs::status(std::string_view path, bool follow, DaveWireStatus* out,
                    Vnode* cwd) const {
  auto cwd_pin = KRefPtr<Vnode>::share(cwd);
  KError error;
  auto vn = lookup(path, cwd, false, nullptr, &error);
  if (follow && vn && vn->kind() == VnodeKind::Symlink) {
    // /proc/self/fd/N is a magic link. Its displayed name may not even be
    // a path (socket, pipe, memfd), or may lie outside the current chroot.
    if (vn->fs() == &procfs && procfs.is_fd_link(vn->fs_id()))
      return procfs.fd_status(*vn, out);
    vn = lookup(path, cwd, true, nullptr, &error);
  }
  if (!vn) {
    return kerr(error);
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    auto st = vn->fs()->inode_status(vn->fs_id(), out);
    if (st && vn->kind() == VnodeKind::Symlink) {
      out->size = vn->target().size();
    }
    return st;
  }
  vn->fill_status(out);
  return kok();
}

KStatus Vfs::set_permissions(std::string_view path, uint32_t mode, bool follow,
                             Vnode* cwd) {
  KError error;
  auto vn = lookup(path, cwd, follow, nullptr, &error);
  if (!vn) return kerr(error);
  /* Block nodes stay immutable; character devices (including /dev/pts/N)
   * accept chmod so Dropbear can set slave ownership/mode. */
  if (vn->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    if (auto st = vn->fs()->set_mode(vn->fs_id(), mode); !st) {
      return st;
    }
  }
  vn->set_permissions(mode);
  InotifyNotify::attrib(vn.get());
  return kok();
}

KStatus Vfs::set_owner(std::string_view path, uint32_t uid, uint32_t gid,
                       bool follow, Vnode* cwd) {
  KError error;
  auto vn = lookup(path, cwd, follow, nullptr, &error);
  if (!vn) {
    return kerr(error);
  }
  if (vn->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }
  constexpr uint32_t kLeave = 0xffffffffu;
  bool set_uid = uid != kLeave;
  bool set_gid = gid != kLeave;
  if (!set_uid && !set_gid) {
    return kok();
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    if (auto st = vn->fs()->set_owner(vn->fs_id(), set_uid ? uid : 0,
                                      set_gid ? gid : 0, set_uid, set_gid);
        !st) {
      return st;
    }
  }
  vn->set_owner(set_uid ? uid : 0, set_gid ? gid : 0, set_uid, set_gid);
  InotifyNotify::attrib(vn.get());
  return kok();
}

KStatus Vfs::set_mtime_ns(std::string_view path, int64_t ns, Vnode* cwd) {
  KError error;
  auto vn = lookup(path, cwd, true, nullptr, &error);
  if (!vn) {
    return kerr(error);
  }
  if (vn->kind() == VnodeKind::Console || vn->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    if (auto st = vn->fs()->set_mtime(vn->fs_id(), ns); !st) {
      return st;
    }
  }
  vn->set_mtime_ns(ns);
  return kok();
}

KStatus Vfs::format_fs_path(Filesystem* fs, FsNodeId id, char* buf,
                            size_t buflen) const {
  if (fs == nullptr || buf == nullptr || buflen == 0) {
    return kerr(KError::Inval);
  }
  auto pin = KRefPtr<Filesystem>::share(fs);
  ServiceNamespaceGuard guard(fs);
  constexpr size_t k_name_max = 64;
  char names[8][k_name_max];
  size_t depths = 0;
  FsNodeId cur = id;
  const auto process_root = process_lookup_root(root_);
  const bool local_root = process_root && process_root->fs() == fs;
  FsNodeId root = local_root ? process_root->fs_id() : fs->root_id();
  while (cur != root && depths < 8) {
    auto parent = fs->lookup_at(cur, "..");
    if (!parent) {
      return kerr(parent.error());
    }
    if (*parent == cur) return kerr(KError::NotFound);
    auto n = fs->child_name(*parent, cur, names[depths], k_name_max);
    if (!n) {
      return kerr(n.error());
    }
    depths++;
    cur = *parent;
  }
  if (local_root && root != fs->root_id() && cur != root)
    return kerr(KError::NotFound);

  /* Mount prefix: path of the covered directory (empty for the root mount). */
  size_t pos = 0;
  const Mount* mount = nullptr;
  for (const auto& m : mounts_) {
    if (!mount_in_current_ns(m)) {
      continue;
    }
    if (m.fs == fs) {
      mount = &m;
      break;
    }
  }
  if (!local_root && !mount && fs->service_backed()) return kerr(KError::NotFound);
  if (!local_root && mount != nullptr && mount->cover_id != 0 &&
      mount->cover_fs != nullptr) {
    auto cover_pin = mount->cover_pin;
    if (auto st = format_fs_path(mount->cover_fs, mount->cover_id, buf, buflen);
        !st) {
      return st;
    }
    pos = strlen(buf);
    if (pos == 1 && buf[0] == '/') pos = 0;
  }

  for (size_t i = depths; i > 0; i--) {
    size_t len = 0;
    while (len < k_name_max && names[i - 1][len] != '\0') {
      len++;
    }
    if (pos + 1 + len + 1 > buflen) {
      return kerr(KError::Nomem);
    }
    buf[pos++] = '/';
    memcpy(buf + pos, names[i - 1], len);
    pos += len;
  }
  if (pos == 0) {
    if (buflen < 2) {
      return kerr(KError::Nomem);
    }
    buf[0] = '/';
    buf[1] = '\0';
    return kok();
  }
  buf[pos] = '\0';
  return kok();
}

KStatus Vfs::format_vnode_path(Vnode* dir, char* buf, size_t buflen) const {
  /* Keep this helper separate so format_path's davefs path does not allocate
   * a large stack frame on the kernel stack. */
  constexpr size_t k_max_depth = 16;
  constexpr size_t k_name_max = 64;
  char names[k_max_depth][k_name_max];
  size_t depths = 0;
  Vnode* cur = dir;
  const Mount* mount = nullptr;
  auto process_root = process_lookup_root(root_);
  while (cur != nullptr && cur != process_root.get() && depths < k_max_depth) {
    if (const Mount* m = find_mount_root(cur); m && m->cover_id) {
      mount = m;
      break;
    }
    if (cur->parent() == nullptr) {
      break;
    }
    std::string_view nm = cur->name();
    size_t n = nm.size();
    if (n >= k_name_max) {
      n = k_name_max - 1;
    }
    if (n > 0) {
      memcpy(names[depths], nm.data(), n);
    }
    names[depths][n] = '\0';
    depths++;
    cur = cur->parent();
  }

  size_t pos = 0;
  if (mount != nullptr && mount->cover_id != 0 && mount->cover_fs != nullptr) {
    auto cover_pin = mount->cover_pin;
    if (auto st =
            format_fs_path(mount->cover_fs, mount->cover_id, buf, buflen);
        !st) {
      return st;
    }
    pos = strlen(buf);
  } else if (depths == 0) {
    if (buflen < 2) {
      return kerr(KError::Nomem);
    }
    buf[0] = '/';
    buf[1] = '\0';
    return kok();
  }

  for (size_t i = depths; i > 0; i--) {
    size_t len = strlen(names[i - 1]);
    if (pos + 1 + len + 1 > buflen) {
      return kerr(KError::Nomem);
    }
    buf[pos++] = '/';
    memcpy(buf + pos, names[i - 1], len);
    pos += len;
  }
  buf[pos] = '\0';
  return kok();
}

KStatus Vfs::format_path(Vnode* dir, char* buf, size_t buflen) const {
  if (dir == nullptr || buf == nullptr || buflen == 0) {
    return kerr(KError::Inval);
  }
  if (stale_proc_dir(dir)) return kerr(KError::NotFound);
  if (dir == process_lookup_root(root_).get()) {
    if (buflen < 2) {
      return kerr(KError::Nomem);
    }
    buf[0] = '/';
    buf[1] = '\0';
    return kok();
  }
  if (dir->fs() != nullptr && dir->fs_id() != 0) {
    // getcwd may pass a borrowed cwd from a shared FdTable. Keep the inode
    // pinned even while waiting to enter the service namespace.
    auto pin = KRefPtr<Vnode>::share(dir);
    return format_fs_path(dir->fs(), dir->fs_id(), buf, buflen);
  }
  return format_vnode_path(dir, buf, buflen);
}

KStatus Vfs::realpath(std::string_view path, Vnode* cwd, char* buf,
                      size_t buflen, KRefPtr<Vnode>* resolved) const {
  if (buf == nullptr || buflen == 0) {
    return kerr(KError::Inval);
  }
  ResolvedLeaf entry;
  auto vn = lookup_ex(path, cwd, true, 0, &entry);
  if (resolved != nullptr) {
    *resolved = vn;
  }
  if (!vn) {
    return kerr(KError::NotFound);
  }
  if (vn->kind() == VnodeKind::Dir) {
    return format_path(vn.get(), buf, buflen);
  }

  if (!entry.parent) {
    return kerr(KError::NotFound);
  }
  if (auto st = format_path(entry.parent.get(), buf, buflen); !st) {
    return st;
  }
  std::string_view leaf = entry.name;
  size_t pos = 0;
  while (buf[pos] != '\0') {
    pos++;
  }
  if (pos == 1 && buf[0] == '/') {
    /* "/note" */
  } else {
    if (pos + 1 >= buflen) {
      return kerr(KError::Nomem);
    }
    buf[pos++] = '/';
  }
  if (pos + leaf.size() + 1 > buflen) {
    return kerr(KError::Nomem);
  }
  memcpy(buf + pos, leaf.data(), leaf.size());
  pos += leaf.size();
  buf[pos] = '\0';
  return kok();
}

Vfs vfs;
