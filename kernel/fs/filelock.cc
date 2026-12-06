#include "filelock.h"

#include "daveos_syscalls.h"
#include "file.h"
#include "process.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"

#include <cstdint>
#include <stddef.h>
#include <vector>

namespace {

constexpr int kLockSh = 1;
constexpr int kLockEx = 2;
constexpr int kLockNb = 4;
constexpr int kLockUn = 8;

constexpr int kFGetLk = 5;
constexpr int kFSetLk = 6;
constexpr int kFSetLkw = 7;
constexpr int kFOfdGetLk = 36;
constexpr int kFOfdSetLk = 37;
constexpr int kFOfdSetLkw = 38;
constexpr int kFRdLck = 0;
constexpr int kFWrLck = 1;
constexpr int kFUnLck = 2;

constexpr int64_t kLockEnd = INT64_MAX;

enum class LockOp : int {
  Ok = 0,
  Block = 1,
  Again = 2,
  Inval = 3,
  Badf = 4,
  Dead = 5,
  Fault = 6,
};

struct LockKey {
  Filesystem* fs = nullptr;
  FsNodeId id = 0;
  Vnode* vn = nullptr;
  void* dev = nullptr;
};

bool same_key(const LockKey& a, const LockKey& b) {
  if (a.fs != nullptr && a.id != 0) {
    return a.fs == b.fs && a.id == b.id;
  }
  if (a.vn != nullptr) {
    return a.vn == b.vn;
  }
  if (a.dev != nullptr) {
    return a.dev == b.dev;
  }
  return false;
}

bool key_ok(const LockKey& k) {
  return (k.fs != nullptr && k.id != 0) || k.vn != nullptr || k.dev != nullptr;
}

LockKey key_of(File* f) {
  LockKey k;
  if (Vnode* vn = f->vnode(); vn != nullptr) {
    if (vn->fs() != nullptr && vn->fs_id() != 0) {
      k.fs = vn->fs();
      k.id = vn->fs_id();
    } else {
      k.vn = vn;
    }
    return k;
  }
  if (Pipe* pipe = f->pipe()) {
    k.dev = pipe;
    return k;
  }
  k.dev = f->device();
  return k;
}

struct Range {
  LockKey key;
  Process* owner = nullptr; /* POSIX process-associated lock */
  File* ofd = nullptr;      /* OFD lock; mutually exclusive with owner */
  int64_t start = 0;
  int64_t end = 0;
  bool write = false;
};

struct BsdLock {
  LockKey key;
  File* owner = nullptr;
  bool exclusive = false;
};

struct Waiter {
  Thread* thread = nullptr;
  Process* proc = nullptr;
  LockKey key;
  bool record = false;
  bool write = false;
  int64_t start = 0;
  int64_t end = 0;
};

std::vector<Range> g_ranges;
std::vector<BsdLock> g_bsd;
std::vector<Waiter> g_waiters;

bool overlap(int64_t a0, int64_t a1, int64_t b0, int64_t b1) {
  return a0 < b1 && b0 < a1;
}

bool is_self(const Range& r, Process* proc, File* file, bool ofd) {
  if (ofd) {
    return r.ofd == file;
  }
  return r.owner == proc && r.ofd == nullptr;
}

int64_t status_errno(LockOp op) {
  switch (op) {
    case LockOp::Ok:
      return 0;
    case LockOp::Again:
      return -DAVEOS_EAGAIN;
    case LockOp::Badf:
      return -DAVEOS_EBADF;
    case LockOp::Dead:
      return -DAVEOS_EDEADLK;
    case LockOp::Fault:
      return -DAVEOS_EFAULT;
    case LockOp::Inval:
    case LockOp::Block:
      return -DAVEOS_EINVAL;
  }
  return -DAVEOS_EINVAL;
}

void wake_key(const LockKey& key) {
  std::vector<Thread*> threads;
  std::vector<Waiter> rest;
  rest.reserve(g_waiters.size());
  for (const Waiter& w : g_waiters) {
    if (same_key(w.key, key)) {
      threads.push_back(w.thread);
    } else {
      rest.push_back(w);
    }
  }
  g_waiters.swap(rest);
  for (Thread* t : threads) {
    thread_complete_io(*t, 0);
    scheduler.wake_io(*t);
  }
}

bool bsd_conflict(File* self, const LockKey& key, bool exclusive) {
  for (const BsdLock& b : g_bsd) {
    if (b.owner == self || !same_key(b.key, key)) {
      continue;
    }
    if (exclusive || b.exclusive) {
      return true;
    }
  }
  return false;
}

bool range_conflict(Process* proc, File* file, bool ofd, const LockKey& key,
                    int64_t start, int64_t end, bool write) {
  for (const Range& r : g_ranges) {
    if (is_self(r, proc, file, ofd) || !same_key(r.key, key)) {
      continue;
    }
    if (!overlap(start, end, r.start, r.end)) {
      continue;
    }
    if (write || r.write) {
      return true;
    }
  }
  return false;
}

bool chain_reaches(Process* from, Process* target, Process** seen, int* nseen) {
  if (from == nullptr) {
    return false;
  }
  if (from == target) {
    return true;
  }
  for (int i = 0; i < *nseen; i++) {
    if (seen[i] == from) {
      return false;
    }
  }
  if (*nseen >= 64) {
    return false;
  }
  seen[(*nseen)++] = from;
  for (const Waiter& w : g_waiters) {
    if (w.proc != from || !w.record) {
      continue;
    }
    for (const Range& r : g_ranges) {
      /* Deadlock walks process-owned locks only; OFD holders have no pid. */
      if (r.owner == from || r.owner == nullptr || !same_key(r.key, w.key)) {
        continue;
      }
      if (!overlap(w.start, w.end, r.start, r.end)) {
        continue;
      }
      if (!(w.write || r.write)) {
        continue;
      }
      if (chain_reaches(r.owner, target, seen, nseen)) {
        return true;
      }
    }
  }
  return false;
}

bool would_deadlock(Process* self, const LockKey& key, int64_t start, int64_t end,
                    bool write) {
  Process* seen[64];
  for (const Range& r : g_ranges) {
    if (r.owner == self || r.owner == nullptr || !same_key(r.key, key)) {
      continue;
    }
    if (!overlap(start, end, r.start, r.end)) {
      continue;
    }
    if (!(write || r.write)) {
      continue;
    }
    int nseen = 0;
    if (chain_reaches(r.owner, self, seen, &nseen)) {
      return true;
    }
  }
  return false;
}

void coalesce(Process* proc, File* ofd, bool ofd_mode, const LockKey& key) {
  std::vector<Range> mine;
  std::vector<Range> rest;
  rest.reserve(g_ranges.size());
  for (const Range& r : g_ranges) {
    if (is_self(r, proc, ofd, ofd_mode) && same_key(r.key, key)) {
      mine.push_back(r);
    } else {
      rest.push_back(r);
    }
  }
  for (size_t i = 1; i < mine.size(); i++) {
    Range cur = mine[i];
    size_t j = i;
    while (j > 0 && mine[j - 1].start > cur.start) {
      mine[j] = mine[j - 1];
      j--;
    }
    mine[j] = cur;
  }
  std::vector<Range> merged;
  for (const Range& r : mine) {
    if (!merged.empty() && merged.back().write == r.write &&
        merged.back().end >= r.start) {
      if (r.end > merged.back().end) {
        merged.back().end = r.end;
      }
    } else {
      merged.push_back(r);
    }
  }
  for (const Range& r : merged) {
    rest.push_back(r);
  }
  g_ranges.swap(rest);
}

void carve(Process* proc, File* ofd, bool ofd_mode, const LockKey& key,
           int64_t start, int64_t end, bool place, bool write) {
  std::vector<Range> next;
  next.reserve(g_ranges.size() + 2);
  for (const Range& r : g_ranges) {
    if (!is_self(r, proc, ofd, ofd_mode) || !same_key(r.key, key) ||
        !overlap(start, end, r.start, r.end)) {
      next.push_back(r);
      continue;
    }
    if (r.start < start) {
      Range left = r;
      left.end = start;
      next.push_back(left);
    }
    if (end < r.end) {
      Range right = r;
      right.start = end;
      next.push_back(right);
    }
  }
  if (place && start < end) {
    Range neu;
    neu.key = key;
    neu.owner = ofd_mode ? nullptr : proc;
    neu.ofd = ofd_mode ? ofd : nullptr;
    neu.start = start;
    neu.end = end;
    neu.write = write;
    next.push_back(neu);
  }
  g_ranges.swap(next);
  coalesce(proc, ofd, ofd_mode, key);
}

bool cancel_lock_io(Thread* t, void*, int64_t* partial) {
  if (partial != nullptr) {
    *partial = -1;
  }
  return FileLock::cancel_waiter(t);
}

bool queue_waiter(const LockKey& key, bool record, bool write, int64_t start,
                  int64_t end) {
  Thread* self = scheduler.current;
  Process* proc = Process::current;
  if (self == nullptr || proc == nullptr) {
    return false;
  }
  Waiter w;
  w.thread = self;
  w.proc = proc;
  w.key = key;
  w.record = record;
  w.write = write;
  w.start = start;
  w.end = end;
  g_waiters.push_back(w);
  thread_arm_io_cancel(*self, cancel_lock_io, nullptr, 0, false);
  self->state = THREAD_WAITING;
  return true;
}

int64_t finish(LockOp op) {
  if (op != LockOp::Block) {
    return status_errno(op);
  }
  int64_t woke = thread_wait_io();
  if (woke < 0) {
    return woke;
  }
  return 1; /* caller retries */
}

bool resolve_range(File* file, int whence, int64_t start, int64_t len, int64_t* a,
                   int64_t* b) {
  int64_t base = 0;
  if (whence == 0) {
    base = 0;
  } else if (whence == 1) {
    base = file->position();
  } else if (whence == 2) {
    base = file->byte_size();
  } else {
    return false;
  }
  if (start == INT64_MIN && base < 0) {
    return false;
  }
  if (start > 0 && base > kLockEnd - start) {
    return false;
  }
  if (start < 0 && start != INT64_MIN && base < -start) {
    return false;
  }
  int64_t at = base + start;
  if (len == 0) {
    if (at < 0 || at >= kLockEnd) {
      return false;
    }
    *a = at;
    *b = kLockEnd;
    return true;
  }
  if (len > 0) {
    if (at < 0 || len > kLockEnd - at) {
      return false;
    }
    *a = at;
    *b = at + len;
    return true;
  }
  /* Negative length locks backwards from the start. */
  if (at < 0 || len == INT64_MIN || -len > at) {
    return false;
  }
  *a = at + len;
  *b = at;
  return *a < *b;
}

struct GuestFlock {
  int16_t type;
  int16_t whence;
  int32_t pad0;
  int64_t start;
  int64_t len;
  int32_t pid;
  int32_t pad1;
};
static_assert(sizeof(GuestFlock) == 32);
static_assert(offsetof(GuestFlock, start) == 8);
static_assert(offsetof(GuestFlock, pid) == 24);

LockOp try_flock(File* file, int operation) {
  int bits = operation & ~kLockNb;
  bool nonblock = (operation & kLockNb) != 0;
  if (bits != kLockSh && bits != kLockEx && bits != kLockUn) {
    return LockOp::Inval;
  }
  LockKey key = key_of(file);
  if (!key_ok(key)) {
    return LockOp::Inval;
  }
  BsdLock* mine = nullptr;
  for (BsdLock& b : g_bsd) {
    if (b.owner == file && same_key(b.key, key)) {
      mine = &b;
      break;
    }
  }
  if (bits == kLockUn) {
    if (mine != nullptr) {
      size_t idx = static_cast<size_t>(mine - g_bsd.data());
      g_bsd[idx] = g_bsd.back();
      g_bsd.pop_back();
      wake_key(key);
    }
    return LockOp::Ok;
  }
  bool exclusive = bits == kLockEx;
  if (mine != nullptr && mine->exclusive == exclusive) {
    return LockOp::Ok;
  }
  if (mine != nullptr && mine->exclusive && !exclusive) {
    mine->exclusive = false;
    wake_key(key);
    return LockOp::Ok;
  }
  if (bsd_conflict(file, key, exclusive)) {
    if (nonblock) {
      return LockOp::Again;
    }
    if (!queue_waiter(key, false, exclusive, 0, 0)) {
      return LockOp::Inval;
    }
    return LockOp::Block;
  }
  if (mine != nullptr) {
    mine->exclusive = exclusive;
  } else {
    BsdLock neu;
    neu.key = key;
    neu.owner = file;
    neu.exclusive = exclusive;
    g_bsd.push_back(neu);
  }
  return LockOp::Ok;
}

LockOp try_record(File* file, int cmd, GuestFlock* fl) {
  bool ofd = cmd == kFOfdGetLk || cmd == kFOfdSetLk || cmd == kFOfdSetLkw;
  bool getlk = cmd == kFGetLk || cmd == kFOfdGetLk;
  bool setlk = cmd == kFSetLk || cmd == kFOfdSetLk;
  bool setlkw = cmd == kFSetLkw || cmd == kFOfdSetLkw;
  if (!getlk && !setlk && !setlkw) {
    return LockOp::Inval;
  }
  Vnode* vn = file->vnode();
  if (vn == nullptr || vn->kind() != VnodeKind::Reg) {
    return LockOp::Inval;
  }
  LockKey key = key_of(file);
  if (!key_ok(key)) {
    return LockOp::Inval;
  }
  if (fl->type != kFRdLck && fl->type != kFWrLck && fl->type != kFUnLck) {
    return LockOp::Inval;
  }
  if (getlk && fl->type == kFUnLck) {
    return LockOp::Inval;
  }
  int acc = file->status_flags() & VFS_O_ACCMODE;
  if (!getlk && fl->type == kFRdLck && acc == VFS_O_WRONLY) {
    return LockOp::Badf;
  }
  if (!getlk && fl->type == kFWrLck && acc == VFS_O_RDONLY) {
    return LockOp::Badf;
  }
  int64_t start = 0;
  int64_t end = 0;
  if (!resolve_range(file, fl->whence, fl->start, fl->len, &start, &end)) {
    return LockOp::Inval;
  }
  Process* self = Process::current;
  if (self == nullptr) {
    return LockOp::Inval;
  }
  bool write = fl->type == kFWrLck;
  if (getlk) {
    for (const Range& r : g_ranges) {
      if (is_self(r, self, file, ofd) || !same_key(r.key, key)) {
        continue;
      }
      if (!overlap(start, end, r.start, r.end)) {
        continue;
      }
      if (!(write || r.write)) {
        continue;
      }
      fl->type = r.write ? static_cast<int16_t>(kFWrLck)
                         : static_cast<int16_t>(kFRdLck);
      fl->whence = 0;
      fl->start = r.start;
      fl->len = r.end >= kLockEnd ? 0 : r.end - r.start;
      /* OFD conflicting locks report pid 0. */
      fl->pid = r.ofd != nullptr
                    ? 0
                    : (r.owner != nullptr ? static_cast<int32_t>(r.owner->id)
                                         : 0);
      return LockOp::Ok;
    }
    fl->type = kFUnLck;
    return LockOp::Ok;
  }
  if (fl->type == kFUnLck) {
    carve(self, file, ofd, key, start, end, false, false);
    wake_key(key);
    return LockOp::Ok;
  }
  if (range_conflict(self, file, ofd, key, start, end, write)) {
    if (setlk) {
      return LockOp::Again;
    }
    if (!ofd && would_deadlock(self, key, start, end, write)) {
      return LockOp::Dead;
    }
    if (!queue_waiter(key, true, write, start, end)) {
      return LockOp::Inval;
    }
    return LockOp::Block;
  }
  carve(self, file, ofd, key, start, end, true, write);
  return LockOp::Ok;
}

}  // namespace

int64_t FileLock::flock(File* file, int operation) {
  if (file == nullptr) {
    return -DAVEOS_EBADF;
  }
  for (;;) {
    LockOp op = try_flock(file, operation);
    int64_t rc = finish(op);
    if (rc != 1) {
      return rc;
    }
  }
}

int64_t FileLock::fcntl(File* file, int cmd, uintptr_t user_flock) {
  if (file == nullptr) {
    return -DAVEOS_EBADF;
  }
  if (user_flock == 0) {
    return -DAVEOS_EFAULT;
  }
  GuestFlock fl{};
  if (!UAccess::copyin(&fl, user_flock, sizeof(fl))) {
    return -DAVEOS_EFAULT;
  }
  bool getlk = cmd == kFGetLk || cmd == kFOfdGetLk;
  for (;;) {
    LockOp op = try_record(file, cmd, &fl);
    if (op == LockOp::Ok) {
      if (getlk && !UAccess::copyout(user_flock, &fl, sizeof(fl))) {
        return -DAVEOS_EFAULT;
      }
      return 0;
    }
    int64_t rc = finish(op);
    if (rc != 1) {
      return rc;
    }
  }
}

void FileLock::release_posix(Process* proc, File* file) {
  if (proc == nullptr || file == nullptr) {
    return;
  }
  LockKey key = key_of(file);
  if (!key_ok(key)) {
    return;
  }
  std::vector<Range> kept;
  bool dropped = false;
  for (const Range& r : g_ranges) {
    if (r.owner == proc && r.ofd == nullptr && same_key(r.key, key)) {
      dropped = true;
    } else {
      kept.push_back(r);
    }
  }
  if (!dropped) {
    return;
  }
  g_ranges.swap(kept);
  wake_key(key);
}

void FileLock::drop_process(Process* proc) {
  if (proc == nullptr) {
    return;
  }
  std::vector<Waiter> wait_kept;
  for (const Waiter& w : g_waiters) {
    if (w.proc != proc) {
      wait_kept.push_back(w);
    }
  }
  g_waiters.swap(wait_kept);
  std::vector<LockKey> keys;
  std::vector<Range> kept;
  for (const Range& r : g_ranges) {
    if (r.owner == proc && r.ofd == nullptr) {
      keys.push_back(r.key);
    } else {
      kept.push_back(r);
    }
  }
  g_ranges.swap(kept);
  for (const LockKey& key : keys) {
    wake_key(key);
  }
}

void FileLock::drop_bsd(File* file) {
  if (file == nullptr) {
    return;
  }
  std::vector<LockKey> keys;
  std::vector<BsdLock> kept;
  for (const BsdLock& b : g_bsd) {
    if (b.owner == file) {
      keys.push_back(b.key);
    } else {
      kept.push_back(b);
    }
  }
  g_bsd.swap(kept);

  std::vector<Range> range_kept;
  for (const Range& r : g_ranges) {
    if (r.ofd == file) {
      keys.push_back(r.key);
    } else {
      range_kept.push_back(r);
    }
  }
  if (!keys.empty() || range_kept.size() != g_ranges.size()) {
    g_ranges.swap(range_kept);
  }
  for (const LockKey& key : keys) {
    wake_key(key);
  }
}

bool FileLock::cancel_waiter(Thread* thread) {
  for (size_t i = 0; i < g_waiters.size(); i++) {
    if (g_waiters[i].thread == thread) {
      g_waiters[i] = g_waiters.back();
      g_waiters.pop_back();
      return true;
    }
  }
  return false;
}
