#include "inotify.h"

#include "irqsave.h"
#include "poll.h"
#include "process.h"
#include "thread.h"
#include "uaccess.h"
#include "vmm.h"

#include <new>
#include <string.h>

Inotify* Inotify::head_ = nullptr;

namespace {

constexpr uint32_t k_event_mask =
    DAVEOS_IN_ACCESS | DAVEOS_IN_MODIFY | DAVEOS_IN_ATTRIB |
    DAVEOS_IN_CLOSE_WRITE | DAVEOS_IN_CLOSE_NOWRITE | DAVEOS_IN_OPEN |
    DAVEOS_IN_MOVED_FROM | DAVEOS_IN_MOVED_TO | DAVEOS_IN_CREATE |
    DAVEOS_IN_DELETE | DAVEOS_IN_DELETE_SELF | DAVEOS_IN_MOVE_SELF;
constexpr uint32_t k_always =
    DAVEOS_IN_DELETE_SELF | DAVEOS_IN_MOVE_SELF | DAVEOS_IN_UNMOUNT |
    DAVEOS_IN_Q_OVERFLOW | DAVEOS_IN_IGNORED;
constexpr uint32_t k_watch_flags = DAVEOS_IN_ONLYDIR | DAVEOS_IN_DONT_FOLLOW |
                                   DAVEOS_IN_EXCL_UNLINK | DAVEOS_IN_MASK_ADD |
                                   DAVEOS_IN_ONESHOT;
constexpr size_t k_event_align = 16;
constexpr size_t k_watch_cap = 64;
constexpr size_t k_queue_cap = 128;

bool same_inode(const Vnode* a, const Vnode* b) {
  if (a == nullptr || b == nullptr) {
    return false;
  }
  if (a == b) {
    return true;
  }
  return a->fs() != nullptr && a->fs() == b->fs() && a->fs_id() != 0 &&
         a->fs_id() == b->fs_id();
}

bool same_id(const Vnode* vn, Filesystem* fs, FsNodeId id) {
  return vn != nullptr && fs != nullptr && id != 0 && vn->fs() == fs &&
         vn->fs_id() == id;
}

uint32_t dir_bit(const Vnode* vn) {
  return vn != nullptr && vn->kind() == VnodeKind::Dir ? DAVEOS_IN_ISDIR : 0;
}

uint32_t padded_name(std::string_view name) {
  if (name.empty()) {
    return 0;
  }
  size_t n = name.size() + 1;
  n = (n + k_event_align - 1) & ~(k_event_align - 1);
  if (n > 256) {
    n = 256;
  }
  return static_cast<uint32_t>(n);
}

Filesystem* parent_fs(Vnode* vn, FsNodeId* id_out) {
  if (vn == nullptr || id_out == nullptr) {
    return nullptr;
  }
  if (vn->parent() != nullptr && vn->parent()->fs() != nullptr &&
      vn->parent()->fs_id() != 0) {
    *id_out = vn->parent()->fs_id();
    return vn->parent()->fs();
  }
  if (vn->kind() == VnodeKind::Dir && vn->fs() != nullptr && vn->fs_id() != 0) {
    // Service entries pin their named parent. Never issue a new RPC from
    // File destruction for a mount root or a parentless ".." lookup.
    if (vn->fs()->service_backed()) return nullptr;
    auto pid = vn->fs()->lookup_at(vn->fs_id(), "..");
    if (pid) {
      *id_out = *pid;
      return vn->fs();
    }
  }
  return nullptr;
}

uint32_t g_cookie = 1;

uint32_t next_cookie() {
  uint32_t c = g_cookie++;
  if (g_cookie == 0) {
    g_cookie = 1;
  }
  return c == 0 ? 1 : c;
}

size_t snapshot(Inotify** out, size_t cap) {
  size_t n = 0;
  IrqSave lock;
  for (Inotify* in = Inotify::head_; in != nullptr && n < cap; in = in->next_) {
    out[n++] = in;
  }
  return n;
}

void emit_vnode(Vnode* vn, uint32_t mask, std::string_view name,
                uint32_t cookie) {
  if (vn == nullptr || mask == 0) {
    return;
  }
  Inotify* list[32];
  size_t n = snapshot(list, 32);
  for (size_t i = 0; i < n; i++) {
    list[i]->note(vn, mask, name, cookie);
    list[i]->finish_reader();
  }
}

void emit_id(Filesystem* fs, FsNodeId id, uint32_t mask, std::string_view name,
             uint32_t cookie) {
  if (fs == nullptr || id == 0 || mask == 0) {
    return;
  }
  Inotify* list[32];
  size_t n = snapshot(list, 32);
  for (size_t i = 0; i < n; i++) {
    list[i]->note_id(fs, id, mask, name, cookie);
    list[i]->finish_reader();
  }
}

void emit_self_and_parent(Vnode* vn, uint32_t mask) {
  if (vn == nullptr) {
    return;
  }
  emit_vnode(vn, mask | dir_bit(vn), {}, 0);
  if (vn->parent() != nullptr) {
    emit_vnode(vn->parent(), mask | dir_bit(vn), vn->name(), 0);
    return;
  }
  FsNodeId pid = 0;
  if (Filesystem* fs = parent_fs(vn, &pid); fs != nullptr) {
    emit_id(fs, pid, mask | dir_bit(vn), vn->name(), 0);
  }
}

}  // namespace

std::unique_ptr<Inotify> Inotify::create(uint32_t flags) {
  if ((flags & ~(DAVEOS_IN_NONBLOCK | DAVEOS_IN_CLOEXEC)) != 0) {
    return nullptr;
  }
  auto in = std::unique_ptr<Inotify>(new (std::nothrow) Inotify());
  if (!in) {
    return nullptr;
  }
  in->flags_ = flags;
  IrqSave lock;
  in->next_ = head_;
  head_ = in.get();
  return in;
}

Inotify::~Inotify() {
  Thread* reader = nullptr;
  PollWaiter* pollers = nullptr;
  {
    IrqSave lock;
    Inotify** link = &head_;
    while (*link != nullptr) {
      if (*link == this) {
        *link = next_;
        break;
      }
      link = &(*link)->next_;
    }
    next_ = nullptr;
    nwatch_ = 0;
    qcount_ = 0;
    if (reader_wait_ != nullptr) {
      reader = reader_wait_;
      reader_wait_ = nullptr;
      reader_proc_ = nullptr;
      reader_buf_ = 0;
      reader_len_ = 0;
      thread_complete_io(*reader, -1);
    }
    pollers = pollers_.take_all();
  }
  if (reader != nullptr) {
    scheduler.wake(*reader);
  }
  poll_wake_list(pollers);
}

Inotify::Watch* Inotify::find_wd(int wd) {
  for (size_t i = 0; i < nwatch_; i++) {
    if (watches_[i].wd == wd) {
      return &watches_[i];
    }
  }
  return nullptr;
}

Inotify::Watch* Inotify::find_target(const Vnode* vn) {
  for (size_t i = 0; i < nwatch_; i++) {
    if (same_inode(watches_[i].target.get(), vn)) {
      return &watches_[i];
    }
  }
  return nullptr;
}

bool Inotify::queue_locked(int wd, uint32_t mask, uint32_t cookie,
                           std::string_view name) {
  uint32_t plen = padded_name(name);
  if (qcount_ > 0) {
    Event& last = queue_[(qhead_ + qcount_ - 1) % k_queue_cap];
    if (last.wd == wd && last.mask == mask && last.cookie == cookie &&
        last.len == plen &&
        (name.empty() ||
         strncmp(last.name, name.data(), name.size()) == 0)) {
      return true;
    }
  }
  if (qcount_ >= k_queue_cap) {
    Event& last = queue_[(qhead_ + qcount_ - 1) % k_queue_cap];
    last.wd = -1;
    last.mask = DAVEOS_IN_Q_OVERFLOW;
    last.cookie = 0;
    last.len = 0;
    last.name[0] = '\0';
    overflow_ = true;
    return false;
  }
  Event& ev = queue_[(qhead_ + qcount_) % k_queue_cap];
  ev.wd = wd;
  ev.mask = mask;
  ev.cookie = cookie;
  ev.len = plen;
  memset(ev.name, 0, sizeof(ev.name));
  if (!name.empty()) {
    size_t n = name.size() < 255 ? name.size() : 255;
    memcpy(ev.name, name.data(), n);
  }
  qcount_++;
  overflow_ = false;
  return true;
}

void Inotify::drop_watch_locked(Watch* w, bool ignored) {
  if (w == nullptr) {
    return;
  }
  int wd = w->wd;
  size_t idx = static_cast<size_t>(w - watches_);
  if (idx >= nwatch_) {
    return;
  }
  watches_[idx] = std::move(watches_[nwatch_ - 1]);
  watches_[nwatch_ - 1] = Watch{};
  nwatch_--;
  if (ignored) {
    (void)queue_locked(wd, DAVEOS_IN_IGNORED, 0, {});
  }
}

void Inotify::note(Vnode* vn, uint32_t mask, std::string_view name,
                   uint32_t cookie) {
  IrqSave lock;
  for (size_t i = 0; i < nwatch_;) {
    Watch& w = watches_[i];
    if (!same_inode(w.target.get(), vn)) {
      i++;
      continue;
    }
    uint32_t out = mask;
    if ((mask & k_always) == 0) {
      uint32_t want = w.mask & k_event_mask;
      out = (mask & want) | (mask & DAVEOS_IN_ISDIR);
      if ((out & k_event_mask) == 0) {
        i++;
        continue;
      }
    }
    (void)queue_locked(w.wd, out, cookie, name);
    pollers_.wake_all();
    if (w.oneshot && (out & k_event_mask) != 0) {
      drop_watch_locked(&w, true);
      continue;
    }
    i++;
  }
}

void Inotify::note_id(Filesystem* fs, FsNodeId id, uint32_t mask,
                      std::string_view name, uint32_t cookie) {
  IrqSave lock;
  for (size_t i = 0; i < nwatch_;) {
    Watch& w = watches_[i];
    if (!same_id(w.target.get(), fs, id)) {
      i++;
      continue;
    }
    uint32_t want = w.mask & k_event_mask;
    uint32_t out = (mask & want) | (mask & DAVEOS_IN_ISDIR);
    if ((mask & k_always) == 0 && (out & k_event_mask) == 0) {
      i++;
      continue;
    }
    if ((mask & k_always) != 0) {
      out = mask;
    }
    (void)queue_locked(w.wd, out, cookie, name);
    pollers_.wake_all();
    if (w.oneshot && (out & k_event_mask) != 0) {
      drop_watch_locked(&w, true);
      continue;
    }
    i++;
  }
}

void Inotify::drop_inode(Vnode* vn) {
  IrqSave lock;
  for (size_t i = 0; i < nwatch_;) {
    if (same_inode(watches_[i].target.get(), vn)) {
      drop_watch_locked(&watches_[i], true);
      continue;
    }
    i++;
  }
  pollers_.wake_all();
}

KResult<int> Inotify::add_watch(Vnode* target, uint32_t mask) {
  if (target == nullptr) {
    return kerr_t<int>(KError::NotFound);
  }
  if ((mask & k_event_mask) == 0) {
    return kerr_t<int>(KError::Inval);
  }
  if ((mask & ~(k_event_mask | k_watch_flags | DAVEOS_IN_ISDIR)) != 0) {
    return kerr_t<int>(KError::Inval);
  }
  if ((mask & DAVEOS_IN_ONLYDIR) != 0 && target->kind() != VnodeKind::Dir) {
    return kerr_t<int>(KError::NotDir);
  }
  IrqSave lock;
  if (Watch* existing = find_target(target); existing != nullptr) {
    if ((mask & DAVEOS_IN_MASK_ADD) != 0) {
      existing->mask |= mask;
    } else {
      existing->mask = mask;
    }
    existing->oneshot = (existing->mask & DAVEOS_IN_ONESHOT) != 0;
    return existing->wd;
  }
  if (nwatch_ >= k_watch_cap) {
    return kerr_t<int>(KError::Nomem);
  }
  Watch& w = watches_[nwatch_++];
  w.wd = next_wd_++;
  w.mask = mask;
  w.oneshot = (mask & DAVEOS_IN_ONESHOT) != 0;
  w.target = KRefPtr<Vnode>::share(target);
  return w.wd;
}

KStatus Inotify::rm_watch(int wd) {
  {
    IrqSave lock;
    Watch* w = find_wd(wd);
    if (w == nullptr) {
      return kerr(KError::Inval);
    }
    drop_watch_locked(w, true);
    pollers_.wake_all();
  }
  finish_reader();
  return kok();
}

size_t Inotify::event_bytes(const Event& ev) const { return 16 + ev.len; }

bool Inotify::copy_event(uintptr_t user_buf, size_t* used, size_t cap,
                         const Event& ev) const {
  size_t need = event_bytes(ev);
  if (*used + need > cap) {
    return false;
  }
  struct Wire {
    int32_t wd;
    uint32_t mask;
    uint32_t cookie;
    uint32_t len;
  } wire{ev.wd, ev.mask, ev.cookie, ev.len};
  if (!UAccess::copyout(user_buf + *used, &wire, sizeof(wire))) {
    return false;
  }
  if (ev.len > 0 &&
      !UAccess::copyout(user_buf + *used + sizeof(wire), ev.name, ev.len)) {
    return false;
  }
  *used += need;
  return true;
}

KResult<int64_t> Inotify::drain_locked(uintptr_t user_buf, size_t len) {
  if (qcount_ == 0) {
    return kerr_t<int64_t>(KError::Again);
  }
  if (len < event_bytes(queue_[qhead_])) {
    return kerr_t<int64_t>(KError::Inval);
  }
  size_t used = 0;
  while (qcount_ > 0) {
    Event ev = queue_[qhead_];
    size_t before = used;
    if (!copy_event(user_buf, &used, len, ev)) {
      if (before == 0) {
        return kerr_t<int64_t>(KError::Fault);
      }
      break;
    }
    qhead_ = (qhead_ + 1) % k_queue_cap;
    qcount_--;
  }
  return static_cast<int64_t>(used);
}

void Inotify::wake_locked() { pollers_.wake_all(); }

bool Inotify::cancel_reader_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<Inotify*>(ctx);
  IrqSave lock;
  if (self->reader_wait_ != t) {
    return false;
  }
  self->reader_wait_ = nullptr;
  self->reader_proc_ = nullptr;
  self->reader_buf_ = 0;
  self->reader_len_ = 0;
  return true;
}

void Inotify::finish_reader() {
  Thread* reader = nullptr;
  Process* proc = nullptr;
  uintptr_t buf = 0;
  size_t len = 0;
  {
    IrqSave lock;
    if (reader_wait_ == nullptr || qcount_ == 0) {
      return;
    }
    reader = reader_wait_;
    proc = reader_proc_;
    buf = reader_buf_;
    len = reader_len_;
    reader_wait_ = nullptr;
    reader_proc_ = nullptr;
    reader_buf_ = 0;
    reader_len_ = 0;
  }
  Process* saved = Process::current;
  Process::current = proc;
  if (proc != nullptr && proc->as.root != nullptr) {
    proc->as.activate();
  }
  KResult<int64_t> n;
  {
    IrqSave lock;
    n = drain_locked(buf, len);
  }
  Process::current = saved;
  if (saved != nullptr && saved->as.root != nullptr) {
    saved->as.activate();
  } else {
    AddrSpace::activate_kernel();
  }
  thread_complete_io(*reader, n ? *n : -1);
  scheduler.wake(*reader);
}

KResult<int64_t> Inotify::read(uintptr_t user_buf, size_t len) {
  if (len < 16) {
    return kerr_t<int64_t>(KError::Inval);
  }
  IrqSave lock;
  if (qcount_ == 0) {
    if ((flags_ & DAVEOS_IN_NONBLOCK) != 0 || io_nonblock_now() ||
        scheduler.current == nullptr || Process::current == nullptr) {
      return kerr_t<int64_t>(KError::Again);
    }
    if (reader_wait_ != nullptr) {
      return kerr_t<int64_t>(KError::Again);
    }
    reader_wait_ = scheduler.current;
    reader_proc_ = Process::current;
    reader_buf_ = user_buf;
    reader_len_ = len;
    thread_arm_io_cancel(*scheduler.current, &Inotify::cancel_reader_io, this);
    scheduler.current->state = THREAD_WAITING;
    return kerr_t<int64_t>(KError::IoBlock);
  }
  return drain_locked(user_buf, len);
}

uint16_t Inotify::poll(uint16_t events) const {
  IrqSave lock;
  uint16_t rev = 0;
  if ((events & DAVEOS_POLLIN) != 0 && qcount_ > 0) {
    rev |= DAVEOS_POLLIN;
  }
  return rev;
}

void Inotify::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.add(&w);
}

void Inotify::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.remove(&w);
}

uint32_t Inotify::mode() const { return VFS_S_IFCHR | 0600; }

namespace InotifyNotify {

void created(Vnode* parent, Vnode* child, std::string_view name) {
  emit_vnode(parent, DAVEOS_IN_CREATE | dir_bit(child), name, 0);
}

void deleted(Vnode* parent, Vnode* child, std::string_view name) {
  emit_vnode(parent, DAVEOS_IN_DELETE | dir_bit(child), name, 0);
  if (child == nullptr) {
    return;
  }
  emit_vnode(child, DAVEOS_IN_DELETE_SELF | dir_bit(child), {}, 0);
  Inotify* list[32];
  size_t n = snapshot(list, 32);
  for (size_t i = 0; i < n; i++) {
    list[i]->drop_inode(child);
    list[i]->finish_reader();
  }
}

void moved(Vnode* from_parent, std::string_view from_name, Vnode* to_parent,
           std::string_view to_name, Vnode* node) {
  uint32_t cookie = next_cookie();
  uint32_t isdir = dir_bit(node);
  emit_vnode(from_parent, DAVEOS_IN_MOVED_FROM | isdir, from_name, cookie);
  emit_vnode(to_parent, DAVEOS_IN_MOVED_TO | isdir, to_name, cookie);
  if (node != nullptr) {
    emit_vnode(node, DAVEOS_IN_MOVE_SELF | isdir, {}, cookie);
  }
}

void accessed(Vnode* vn) { emit_self_and_parent(vn, DAVEOS_IN_ACCESS); }
void modified(Vnode* vn) { emit_self_and_parent(vn, DAVEOS_IN_MODIFY); }
void opened(Vnode* vn) { emit_self_and_parent(vn, DAVEOS_IN_OPEN); }
void closed(Vnode* vn, bool writable) {
  emit_self_and_parent(
      vn, writable ? DAVEOS_IN_CLOSE_WRITE : DAVEOS_IN_CLOSE_NOWRITE);
}
void attrib(Vnode* vn) { emit_self_and_parent(vn, DAVEOS_IN_ATTRIB); }

}  // namespace InotifyNotify
