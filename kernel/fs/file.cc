#include "file.h"

#include "filelock.h"

#include "daveos_syscalls.h"
#include "dev_registry.h"
#include "epoll.h"
#include "eventfd.h"
#include "pipe.h"
#include "pmem.h"
#include "blkopen.h"
#include "loop.h"
#include "module.h"
#include "process.h"
#include "signal.h"
#include "inotify.h"
#include "signalfd.h"
#include "timerfd.h"
#include "uaccess.h"
#include "uart.h"
#include "pidfd.h"
#include "netlink.h"
#include "packet.h"
#include "tcp.h"
#include "udp.h"
#include "unixsock.h"
#include "ns.h"
#include "procfs.h"
#include "vfs.h"

#include <new>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <variant>

namespace Ns {
KRefPtr<File> open_file(KRefPtr<Namespace> ns, int flags);
}

KRefPtr<File> File::open(KRefPtr<Vnode> vnode, int flags) {
  if (vnode->kind() == VnodeKind::Console) {
    uint32_t rdev = vnode->rdev();
    if (rdev == 0) {
      rdev = VFS_RDEV_CONSOLE;
    }
    auto opened = DevRegistry::open(rdev, flags);
    if (opened) {
      return adopt_device(std::move(*opened), flags);
    }
    /* /dev/tty is opened by its driver as the controlling terminal. Any
     * other number that has no driver fails. Only the console still has a
     * builtin fallback, for the moment before its own driver is registered.
     * A loadable framebuffer must not open as the serial console. */
    if (rdev == VFS_RDEV_TTY) {
      return {};
    }
    if (rdev != VFS_RDEV_CONSOLE) {
      return {};
    }
    auto console = open_console(flags);
    if (console && Process::current != nullptr) {
      Process::current->maybe_acquire_ctty(rdev, flags);
    }
    return console;
  }
  if (vnode->kind() == VnodeKind::Block) {
    uint32_t rdev = vnode->rdev();
    if (vnode->fs() != nullptr && vnode->fs_id() != 0) {
      rdev = vnode->fs()->inode_rdev(vnode->fs_id());
    }
    KRefPtr<BlockBinding> pin;
    Module* owner = nullptr;
    BlockDevice* bd = BlockNodes::lookup(rdev, &pin, &owner);
    if (bd == nullptr || (pin && pin->claimed())) {
      return {};
    }
    if (owner != nullptr && !ModuleTable::try_get(owner)) {
      return {};
    }
    if (LoopCtl::is_loop(rdev)) {
      auto* backing = static_cast<LoopDevice*>(bd)->file();
      if (backing && backing->fs() && !Ns::capable(Ns::init_user(), Ns::kCapSysAdmin)) {
        if (owner != nullptr) ModuleTable::put(owner);
        return {};
      }
    }
    auto* open = new (std::nothrow) BlockOpenDevice(bd, rdev, flags, std::move(pin), owner);
    if (open == nullptr) {
      if (owner != nullptr) ModuleTable::put(owner);
      return {};
    }
    return adopt_device(std::unique_ptr<Device>(open), flags);
  }
  if (vnode->kind() == VnodeKind::Dir &&
      (flags & VFS_O_ACCMODE) != VFS_O_RDONLY) {
    return {}; /* directories are read-only handles */
  }
  if (vnode->fs() == static_cast<Filesystem*>(&procfs) &&
      procfs.is_ns_file(vnode->fs_id())) {
    return Ns::open_file(procfs.ns_file(vnode->fs_id()), flags);
  }
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::move(vnode);
  f->offset_ = 0;
  f->flags_ = flags;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KResult<KRefPtr<File>> File::open_service_image(KRefPtr<Vnode> node,
                                                size_t alignment) {
  // Regular files must be ordinary RAM files, never root-backed inodes or
  // previously shared pages.
  if (!node || node->kind() != VnodeKind::Reg || node->fs() ||
      node->is_memfd() || node->is_secret() || !node->size() ||
      !alignment || node->size() % alignment != 0) {
    return kerr_t<KRefPtr<File>>(KError::Inval);
  }
  auto file = open(node, VFS_O_RDWR);
  if (!file) return kerr_t<KRefPtr<File>>(KError::Nomem);
  if (node->image_busy() || node->has_shm_pages()) {
    return kerr_t<KRefPtr<File>>(KError::Busy);
  }
  node->image_writer_ = file.get();
  return file;
}

KResult<KRefPtr<File>> File::open_loop_image(KRefPtr<Vnode> node, uint64_t& bytes) {
  if (!node->fs()) {
    bytes = node->size();
    return open_service_image(std::move(node), /*alignment=*/1);
  }
  auto file = open(node, VFS_O_RDWR);
  if (!file) return kerr_t<KRefPtr<File>>(KError::Nomem);
  if (auto st = node->fs()->claim_image(*node, *file); !st)
    return kerr_t<KRefPtr<File>>(st.error());
  // The original byte_size lookup may have raced a truncate. Only trust
  // the length after acquiring the inode, before publishing the descriptor.
  DaveWireStatus status{};
  if (auto st = node->fs()->inode_status(node->fs_id(), &status); !st)
    return kerr_t<KRefPtr<File>>(st.error());
  if ((status.mode & VFS_S_IFMT) != VFS_S_IFREG || !status.size ||
      status.size > UINT32_MAX) return kerr_t<KRefPtr<File>>(KError::Inval);
  file->image_bytes_ = status.size;
  bytes = status.size;
  return file;
}

KRefPtr<File> File::adopt_device(std::unique_ptr<Device> dev, int flags) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::move(dev);
  f->offset_ = 0;
  f->flags_ = flags;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_console(int flags) {
  auto* dev =
      new (std::nothrow) ConsoleDevice(VFS_RDEV_CONSOLE, "console", flags);
  if (dev == nullptr) {
    return {};
  }
  return adopt_device(std::unique_ptr<Device>(dev), flags);
}

KRefPtr<File> File::open_pipe(const KRefPtr<Pipe>& pipe, bool write_end) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  auto* dev = new (std::nothrow) PipeDevice(pipe, write_end);
  if (dev == nullptr) {
    delete f;
    return {};
  }
  f->open_ = std::unique_ptr<Device>(dev);
  f->flags_ = write_end ? VFS_O_WRONLY : VFS_O_RDONLY;
  f->ref_ = 1;
  pipe->set_end_file(write_end, f);
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_pipe_fanout(const KRefPtr<Pipe>& pipe, int index) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  auto* dev = new (std::nothrow) PipeDevice(pipe, false, index);
  if (dev == nullptr) {
    delete f;
    return {};
  }
  f->open_ = std::unique_ptr<Device>(dev);
  f->flags_ = VFS_O_RDONLY;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

void File::maybe_sigio() {
  if ((flags_ & VFS_O_ASYNC) == 0 || owner_ == 0) {
    return;
  }
  int sig = owner_sig_ == 0 ? DAVEOS_SIGIO : owner_sig_;
  if (owner_ > 0) {
    Process* target = Process::find(static_cast<uint32_t>(owner_));
    /* Skip zombies: do_exit marks ZOMBIE before fds.clear(). */
    if (target == nullptr || target->state != PROC_LIVE) {
      return;
    }
    (void)Process::kill(static_cast<uint32_t>(owner_), sig);
  } else {
    (void)Process::kill_pgrp(static_cast<uint32_t>(-owner_), sig);
  }
}

KRefPtr<File> File::open_eventfd(std::unique_ptr<EventFd> efd) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(efd));
  f->flags_ = VFS_O_RDWR;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_pmem(std::unique_ptr<PmemBuf> buf, int access) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(buf));
  f->flags_ = access & VFS_O_ACCMODE;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_inotify(std::unique_ptr<Inotify> in, int flags) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(in));
  f->flags_ = VFS_O_RDONLY | (flags & VFS_O_NONBLOCK);
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_signalfd(std::unique_ptr<SignalFd> sfd, int flags) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(sfd));
  f->flags_ = VFS_O_RDONLY | (flags & VFS_O_NONBLOCK);
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_timerfd(std::unique_ptr<TimerFd> tfd) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(tfd));
  f->flags_ = VFS_O_RDONLY;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_epoll(std::unique_ptr<Epoll> ep) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(ep));
  f->flags_ = VFS_O_RDWR;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_unix(std::unique_ptr<UnixSock> sock) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(sock));
  f->flags_ = VFS_O_RDWR;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_udp(std::unique_ptr<UdpSock> sock) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(sock));
  f->flags_ = VFS_O_RDWR;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_tcp(std::unique_ptr<TcpSock> sock) {
  return open_inet(std::move(sock));
}

KRefPtr<File> File::open_inet(std::unique_ptr<InetSocketBackend> sock) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(sock));
  f->flags_ = VFS_O_RDWR;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_nl(std::unique_ptr<NlSock> sock) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(sock));
  f->flags_ = VFS_O_RDWR;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_packet(std::unique_ptr<PacketSock> sock) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(sock));
  f->flags_ = VFS_O_RDWR;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_pidfd(std::unique_ptr<PidFd> pfd) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(pfd));
  f->flags_ = VFS_O_RDONLY;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

void File::ref() { ref_++; }

void File::put() {
  ref_--;
  // Fork, dup and queued SCM_RIGHTS keep the description open. Waiter
  // snapshots only keep the Device alive until poll_unsubscribe, and
  // must not strand an infinite epoll_wait after the final close.
  if (ref_ == poll_pins_) {
    while (watches_) (void)watches_->owner->del(this, watches_->fd);
  }
  if (ref_ == 0) {
    delete this;
  }
}

void File::put_poll_pin() {
  --poll_pins_;
  put();
}

File::~File() {
  FileLock::drop_bsd(this);
  if (Vnode* vn = vnode(); vn != nullptr) {
    if (vn->image_writer_ == this) {
      if (vn->fs()) vn->fs()->release_image(*vn);
      else vn->image_writer_ = nullptr;
    }
    bool writable = (flags_ & VFS_O_ACCMODE) != VFS_O_RDONLY;
    InotifyNotify::closed(vn, writable);
  }
  if (Device* d = device()) {
    if (Pipe* p = d->as_pipe()) {
      /* Drop the back-pointer before PipeDevice::detach runs wake_pollers. */
      p->clear_end_file(d->pipe_write_end(), this);
    }
  }
}

int64_t File::byte_size() const {
  if (PmemBuf* buf = pmem()) {
    return static_cast<int64_t>(buf->size());
  }
  Vnode* vn = vnode();
  if (vn == nullptr) {
    return 0;
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    DaveWireStatus st{};
    if (vn->fs()->inode_status(vn->fs_id(), &st)) {
      return st.size;
    }
  }
  return static_cast<int64_t>(vn->size());
}

Device* File::device() const {
  if (auto* p = std::get_if<std::unique_ptr<Device>>(&open_)) {
    return p->get();
  }
  return nullptr;
}

TimerFd* File::timerfd() const {
  return device() != nullptr ? device()->as_timerfd() : nullptr;
}

SignalFd* File::signalfd() const {
  return device() != nullptr ? device()->as_signalfd() : nullptr;
}

Inotify* File::inotify() const {
  return device() != nullptr ? device()->as_inotify() : nullptr;
}

Epoll* File::epoll() const {
  return device() != nullptr ? device()->as_epoll() : nullptr;
}

Pipe* File::pipe() const {
  return device() != nullptr ? device()->as_pipe() : nullptr;
}

bool File::pipe_write_end() const {
  return device() != nullptr ? device()->pipe_write_end() : false;
}

int File::pipe_fanout() const {
  return device() != nullptr ? device()->pipe_fanout() : -1;
}

Vnode* File::vnode() const {
  if (auto* vn = std::get_if<KRefPtr<Vnode>>(&open_)) {
    return vn->get();
  }
  return nullptr;
}

UnixSock* File::unix_sock() const {
  return device() != nullptr ? device()->as_unix() : nullptr;
}

UdpSock* File::udp_sock() const {
  return device() != nullptr ? device()->as_udp() : nullptr;
}

TcpSock* File::tcp_sock() const {
  return device() != nullptr ? device()->as_tcp() : nullptr;
}

InetSocketBackend* File::inet_sock() const {
  return device() != nullptr ? device()->as_inet() : nullptr;
}

NlSock* File::nl_sock() const {
  return device() != nullptr ? device()->as_nl() : nullptr;
}

PacketSock* File::packet_sock() const {
  return device() != nullptr ? device()->as_packet() : nullptr;
}

PidFd* File::pidfd() const {
  return device() != nullptr ? device()->as_pidfd() : nullptr;
}

PmemBuf* File::pmem() const {
  return device() != nullptr ? device()->as_pmem() : nullptr;
}

KStatus File::fill_status(DaveWireStatus* out) const {
  if (Vnode* vn = vnode()) {
    if (vn->fs() != nullptr && vn->fs_id() != 0) {
      return vn->fs()->inode_status(vn->fs_id(), out);
    }
    vn->fill_status(out);
    return kok();
  }
  if (Device* dev = device()) {
    return dev->fill_status(out);
  }
  return kerr(KError::Inval);
}

uint16_t File::poll(uint16_t events) const {
  if (Device* dev = device()) {
    return dev->poll(events);
  }
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode) {
    return DAVEOS_POLLNVAL;
  }
  uint16_t rev = 0;
  int acc = flags_ & VFS_O_ACCMODE;
  if ((*vnode)->kind() == VnodeKind::Reg) {
    if ((events & DAVEOS_POLLIN) != 0 && acc != VFS_O_WRONLY &&
        offset_ < (*vnode)->size()) {
      rev |= DAVEOS_POLLIN;
    }
    if ((events & DAVEOS_POLLIN) != 0 && acc != VFS_O_WRONLY &&
        offset_ >= (*vnode)->size()) {
      rev |= DAVEOS_POLLHUP; /* EOF */
    }
  }
  return rev;
}

void File::poll_subscribe(PollWaiter& w) {
  if (Device* dev = device()) {
    dev->poll_subscribe(w);
  }
}

void File::poll_unsubscribe(PollWaiter& w) {
  if (Device* dev = device()) {
    dev->poll_unsubscribe(w);
  }
}

KResult<int64_t> File::seek(int64_t offset, int whence) {
  if (Device* dev = device()) {
    auto n = dev->seek(offset, whence);
    if (n) {
      offset_ = static_cast<size_t>(*n);
    }
    return n;
  }
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((*vnode)->kind() != VnodeKind::Reg && (*vnode)->kind() != VnodeKind::Dir) {
    return kerr_t<int64_t>(KError::Inval);
  }
  size_t size = (*vnode)->size();
  if ((*vnode)->fs() != nullptr && (*vnode)->fs_id() != 0) {
    DaveWireStatus st{};
    if (auto s = (*vnode)->fs()->inode_status((*vnode)->fs_id(), &st); !s) {
      return kerr_t<int64_t>(s.error());
    }
    size = static_cast<size_t>(st.size);
  }
  int64_t base = 0;
  if (whence == 0) { /* SEEK_SET */
    base = 0;
  } else if (whence == 1) { /* SEEK_CUR */
    base = static_cast<int64_t>(offset_);
  } else if (whence == 2) { /* SEEK_END */
    base = static_cast<int64_t>(size);
  } else {
    return kerr_t<int64_t>(KError::Inval);
  }
  int64_t neu = base + offset;
  if (neu < 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  offset_ = static_cast<size_t>(neu);
  return neu;
}

bool File::seekable() const {
  if (Device* d = device()) {
    return d->seekable();
  }
  Vnode* vn = vnode();
  return vn != nullptr &&
         (vn->kind() == VnodeKind::Reg || vn->kind() == VnodeKind::Dir);
}

KResult<int64_t> File::read_at_pos(uintptr_t user_buf, size_t len, size_t pos,
                                   bool advance) {
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode || (*vnode)->kind() != VnodeKind::Reg) {
    return kerr_t<int64_t>(KError::Inval);
  }
  KResult<int64_t> n = int64_t{0};
  if ((*vnode)->has_shm_pages()) {
    n = (*vnode)->read_at(pos, user_buf, len);
  } else if ((*vnode)->fs() == &procfs && procfs.is_fdinfo((*vnode)->fs_id())) {
    n = procfs.read_fdinfo(**vnode, pos, user_buf, len);
  } else if ((*vnode)->fs() != nullptr && (*vnode)->fs_id() != 0) {
    n = (*vnode)->fs()->read((*vnode)->fs_id(), pos, user_buf, len);
  } else if ((*vnode)->data() == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  } else {
    n = (*vnode)->read_at(pos, user_buf, len);
  }
  if (advance && n) {
    offset_ += static_cast<size_t>(*n);
  }
  if (n && *n > 0) {
    InotifyNotify::accessed((*vnode).get());
  }
  return n;
}

KResult<int64_t> File::write_at_pos(uintptr_t user_buf, size_t len, size_t pos,
                                    bool advance) {
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode || (*vnode)->kind() != VnodeKind::Reg) {
    return kerr_t<int64_t>(KError::Inval);
  }
  KResult<int64_t> n = int64_t{0};
  // Never acknowledge a service write that the daemon rejected. If the
  // vnode has an active shared page cache, mirror the accepted bytes into it.
  Filesystem* fs = (*vnode)->fs();
  if (image_bytes_ && (pos > image_bytes_ || len > image_bytes_ - pos))
    return kerr_t<int64_t>(KError::Inval);
  if (fs && fs->service_backed()) {
    if (!fs->service_writable()) return kerr_t<int64_t>(KError::Notsup);
    n = fs->write_file((*vnode)->fs_id(), pos, user_buf, len, this);
    if (n && *n > 0 && (*vnode)->has_shm_pages()) {
      (void)(*vnode)->write_at(pos, user_buf, static_cast<size_t>(*n), this);
    }
  } else if ((*vnode)->has_shm_pages()) {
    n = (*vnode)->write_at(pos, user_buf, len, this);
  } else if (fs && (*vnode)->fs_id() != 0) {
    n = fs->write_file((*vnode)->fs_id(), pos, user_buf, len, this);
  } else {
    n = (*vnode)->write_at(pos, user_buf, len, this);
  }
  if (advance && n) {
    offset_ += static_cast<size_t>(*n);
  }
  if (n && *n > 0) {
    InotifyNotify::modified((*vnode).get());
  }
  if (n && (flags_ & (VFS_O_SYNC | VFS_O_DSYNC)) != 0) {
    if (auto st = sync_now(); !st) {
      return kerr_t<int64_t>(st.error());
    }
  }
  return n;
}

KStatus File::sync_now() {
  if (Device* dev = device(); dev && (dev->mode() & VFS_S_IFMT) == VFS_S_IFBLK) {
    auto st = dev->ioctl(DAVEOS_BLKFLSBUF, 0);
    return st ? kok() : kerr(st.error());
  }
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode) {
    return kok();
  }
  if ((*vnode)->kind() != VnodeKind::Reg && (*vnode)->kind() != VnodeKind::Dir) {
    return kok();
  }
  if (auto st = (*vnode)->sync_shared_pages(); !st) {
    return st;
  }
  if ((*vnode)->fs() != nullptr) {
    return (*vnode)->fs()->sync();
  }
  return kok();
}

KResult<int64_t> File::read(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_WRONLY) {
    return kerr_t<int64_t>(KError::Badf);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if ((flags_ & VFS_O_RSYNC) != 0) {
    if (auto st = sync_now(); !st) {
      return kerr_t<int64_t>(st.error());
    }
  }
  if (Device* dev = device()) {
    return dev->read(user_buf, len);
  }
  return read_at_pos(user_buf, len, offset_, true);
}

KResult<int64_t> File::write(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return kerr_t<int64_t>(KError::Badf);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if (Device* dev = device()) {
    return dev->write(user_buf, len);
  }
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((*vnode)->kind() != VnodeKind::Reg) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((flags_ & VFS_O_APPEND) != 0) {
    /* O_APPEND: every write goes to the current end of file. */
    size_t end = (*vnode)->size();
    if ((*vnode)->fs() != nullptr && (*vnode)->fs_id() != 0) {
      DaveWireStatus st{};
      if (auto s = (*vnode)->fs()->inode_status((*vnode)->fs_id(), &st); !s) {
        return kerr_t<int64_t>(s.error());
      }
      end = static_cast<size_t>(st.size);
    }
    offset_ = end;
  }
  return write_at_pos(user_buf, len, offset_, true);
}

KResult<int64_t> File::pread(uintptr_t user_buf, size_t len, size_t pos) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_WRONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (device() != nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if ((flags_ & VFS_O_RSYNC) != 0) {
    if (auto st = sync_now(); !st) {
      return kerr_t<int64_t>(st.error());
    }
  }
  return read_at_pos(user_buf, len, pos, false);
}

KResult<int64_t> File::pwrite(uintptr_t user_buf, size_t len, size_t pos) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (device() != nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  /* O_APPEND does not move a positioned write. */
  return write_at_pos(user_buf, len, pos, false);
}

KResult<int64_t> File::ioctl(unsigned long req, uintptr_t arg) {
  if (req == DAVEOS_FIONBIO) {
    /* Sets/clears O_NONBLOCK on the open file (shared across dup'd fds). */
    int32_t on = 0;
    if (arg == 0 || !UAccess::copyin(&on, arg, sizeof(on))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    int fl = status_flags();
    set_status_flags(on != 0 ? (fl | VFS_O_NONBLOCK) : (fl & ~VFS_O_NONBLOCK));
    return int64_t{0};
  }
  if (Device* dev = device()) {
    return dev->ioctl(req, arg);
  }
  if (req == DAVEOS_FIONREAD) {
    auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
    if (vnode == nullptr || !*vnode || (*vnode)->kind() != VnodeKind::Reg) {
      return kerr_t<int64_t>(KError::Inval);
    }
    size_t size = (*vnode)->size();
    if ((*vnode)->fs() != nullptr && (*vnode)->fs_id() != 0) {
      DaveWireStatus st{};
      if (auto s = (*vnode)->fs()->inode_status((*vnode)->fs_id(), &st); !s) {
        return kerr_t<int64_t>(s.error());
      }
      size = static_cast<size_t>(st.size);
    }
    size_t avail = size > offset_ ? size - offset_ : 0;
    int32_t n = avail > static_cast<size_t>(INT32_MAX)
                    ? INT32_MAX
                    : static_cast<int32_t>(avail);
    if (arg == 0 || !UAccess::copyout(arg, &n, sizeof(n))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    return int64_t{0};
  }
  return kerr_t<int64_t>(KError::Inval);
}

namespace {

uint32_t vnode_dirent_type(VnodeKind kind) {
  switch (kind) {
    case VnodeKind::Dir:
      return VFS_DT_DIR;
    case VnodeKind::Reg:
      return VFS_DT_REG;
    case VnodeKind::Console:
      return VFS_DT_CHR;
    case VnodeKind::Block:
      return VFS_DT_BLK;
    case VnodeKind::Symlink:
      return VFS_DT_LNK;
    case VnodeKind::Fifo:
      return VFS_DT_FIFO;
    default:
      return VFS_DT_UNKNOWN;
  }
}

void fill_child_dirent(DaveGuestDirEntry* entry, Vnode* child,
                       std::string_view nm) {
  *entry = {};
  entry->type = vnode_dirent_type(child->kind());
  size_t n = nm.size();
  if (n >= VFS_GUEST_DIR_NAME_MAX) {
    n = VFS_GUEST_DIR_NAME_MAX - 1;
  }
  if (n > 0) {
    memcpy(entry->name, nm.data(), n);
  }
  entry->name[n] = '\0';
}

}  // namespace

KResult<int64_t> File::next_dirent(DaveGuestDirEntry* out) {
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode || (*vnode)->kind() != VnodeKind::Dir) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (out == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((*vnode)->fs() != nullptr && (*vnode)->fs_id() != 0) {
    /* Merge ramfs overlay children (socks) before disk dirents. */
    while (offset_ < (*vnode)->child_count()) {
      auto child = (*vnode)->child_at(offset_);
      offset_++;
      if (!child) {
        continue;
      }
      fill_child_dirent(out, child.get(),
                        (*vnode)->child_name_at(offset_ - 1));
      return int64_t{1};
    }
    size_t dave_off = offset_ - (*vnode)->child_count();
    auto n = (*vnode)->fs()->readdir((*vnode)->fs_id(), &dave_off, out);
    if (n) {
      offset_ = (*vnode)->child_count() + dave_off;
    }
    return n;
  }
  while (offset_ < (*vnode)->child_count()) {
    auto child = (*vnode)->child_at(offset_);
    offset_++;
    if (!child) {
      continue;
    }
    fill_child_dirent(out, child.get(), (*vnode)->child_name_at(offset_ - 1));
    return int64_t{1};
  }
  return int64_t{0};
}

KResult<int64_t> File::readdir(uintptr_t entry_uaddr) {
  if (entry_uaddr == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  DaveGuestDirEntry entry{};
  auto n = next_dirent(&entry);
  if (!n || *n == 0) {
    return n;
  }
  if (!UAccess::copyout(entry_uaddr, &entry, sizeof(entry))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return int64_t{1};
}

KResult<int64_t> File::getdents64(uintptr_t buf_uaddr, size_t count) {
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode || (*vnode)->kind() != VnodeKind::Dir) {
    return kerr_t<int64_t>(KError::NotDir);
  }
  if (buf_uaddr == 0) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (count == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }

  size_t written = 0;
  for (;;) {
    size_t saved = offset_;
    DaveGuestDirEntry entry{};
    auto n = next_dirent(&entry);
    if (!n) {
      return written > 0 ? static_cast<int64_t>(written) : n;
    }
    if (*n == 0) {
      return static_cast<int64_t>(written);
    }
    size_t namelen = 0;
    while (namelen < sizeof(entry.name) && entry.name[namelen] != '\0') {
      namelen++;
    }
    if (namelen > 255) {
      namelen = 255;
    }
    size_t reclen = (19 + namelen + 1 + 7) & ~static_cast<size_t>(7);
    if (written + reclen > count) {
      offset_ = saved;
      if (written == 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      return static_cast<int64_t>(written);
    }
    uint8_t rec[19 + 256 + 7]{};
    uint64_t d_ino = offset_ == 0 ? 1 : static_cast<uint64_t>(offset_);
    int64_t d_off = static_cast<int64_t>(offset_);
    uint16_t d_reclen = static_cast<uint16_t>(reclen);
    uint8_t d_type = static_cast<uint8_t>(entry.type);
    memcpy(rec + 0, &d_ino, sizeof(d_ino));
    memcpy(rec + 8, &d_off, sizeof(d_off));
    memcpy(rec + 16, &d_reclen, sizeof(d_reclen));
    rec[18] = d_type;
    memcpy(rec + 19, entry.name, namelen);
    rec[19 + namelen] = '\0';
    if (!UAccess::copyout(buf_uaddr + written, rec, reclen)) {
      offset_ = saved;
      return written > 0 ? static_cast<int64_t>(written)
                         : kerr_t<int64_t>(KError::Fault);
    }
    written += reclen;
  }
}
