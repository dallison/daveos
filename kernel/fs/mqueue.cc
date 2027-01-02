#include "mqueue.h"

#include "daveos_syscalls.h"
#include "fdtable.h"
#include "file.h"
#include "irqsave.h"
#include "mutex.h"
#include "poll.h"
#include "process.h"
#include "signal.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "vfs.h"

#include <new>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace {

constexpr int kMqCap = 16;
constexpr int kWaiters = 4;
constexpr uint32_t kDefaultMaxMsg = 8;
constexpr uint32_t kDefaultMsgSize = 256;
constexpr uint32_t kLimitMaxMsg = 32;
constexpr uint32_t kLimitMsgSize = 4096;
constexpr unsigned kPrioMax = 32768;
constexpr int kNameMax = 32;
constexpr int kSigevSignal = 0;
constexpr int kSigevNone = 1;
constexpr int kSigevThread = 2;

struct Slot {
  uint32_t prio;
  uint32_t len;
  uint32_t seq;
  uint8_t used;
};

struct Attr {
  int64_t flags;
  int64_t maxmsg;
  int64_t msgsize;
  int64_t curmsgs;
};

struct Sev {
  uint64_t value;
  int32_t signo;
  int32_t notify;
};

static_assert(sizeof(Attr) == 32, "mq_attr is four 64-bit fields");
static_assert(sizeof(Sev) == 16, "sigevent prefix is value, signo, notify");

}  // namespace

/* Shared by every descriptor of one named queue. */
class PosixMq {
 public:
  char name[kNameMax]{};
  bool linked = false;
  int refs = 0;
  uint32_t maxmsg = 0;
  uint32_t msgsize = 0;
  uint32_t count = 0;
  uint32_t next_seq = 0;
  Slot* slots = nullptr;
  uint8_t* bytes = nullptr;
  Thread* readers[kWaiters]{};
  Thread* writers[kWaiters]{};
  mutable Mutex lock;
  PollWaitQueue pollers;
  int notify_on = 0;
  int notify_sig = 0;
  uint32_t notify_pid = 0;

  ~PosixMq() {
    delete[] slots;
    delete[] bytes;
  }

  static bool cancel(Thread* t, void* ctx, int64_t* partial_out);
};

namespace {

/* Global constructors do not run at boot. A zeroed Mutex is unlocked. */
Mutex g_mq_lock;
PosixMq* g_mqs[kMqCap];

bool add_waiter(Thread** slots, Thread* t) {
  for (int i = 0; i < kWaiters; i++) {
    if (slots[i] == nullptr) {
      slots[i] = t;
      return true;
    }
  }
  return false;
}

bool waiter_free(Thread** slots) {
  for (int i = 0; i < kWaiters; i++) {
    if (slots[i] == nullptr) {
      return true;
    }
  }
  return false;
}

void clear_waiter(Thread** slots, Thread* t) {
  for (int i = 0; i < kWaiters; i++) {
    if (slots[i] == t) {
      slots[i] = nullptr;
    }
  }
}

void wake_one(Thread** slots) {
  for (int i = 0; i < kWaiters; i++) {
    if (slots[i] == nullptr) {
      continue;
    }
    Thread* t = slots[i];
    slots[i] = nullptr;
    thread_complete_io(*t, 0);
    scheduler.wake(*t);
    return;
  }
}

PosixMq* mq_create(const char* name, uint32_t maxmsg, uint32_t msgsize) {
  PosixMq* q = new (std::nothrow) PosixMq();
  if (q == nullptr) {
    return nullptr;
  }
  size_t nlen = 0;
  while (name[nlen] != '\0' && nlen + 1 < static_cast<size_t>(kNameMax)) {
    q->name[nlen] = name[nlen];
    nlen++;
  }
  q->name[nlen] = '\0';
  q->maxmsg = maxmsg;
  q->msgsize = msgsize;
  q->slots = new (std::nothrow) Slot[maxmsg];
  q->bytes = new (std::nothrow) uint8_t[static_cast<size_t>(maxmsg) * msgsize];
  if (q->slots == nullptr || q->bytes == nullptr) {
    delete q;
    return nullptr;
  }
  memset(q->slots, 0, sizeof(Slot) * maxmsg);
  return q;
}

PosixMq* mq_find(const char* name) {
  for (int i = 0; i < kMqCap; i++) {
    if (g_mqs[i] != nullptr && strcmp(g_mqs[i]->name, name) == 0) {
      return g_mqs[i];
    }
  }
  return nullptr;
}

bool mq_insert(PosixMq* q) {
  for (int i = 0; i < kMqCap; i++) {
    if (g_mqs[i] == nullptr) {
      g_mqs[i] = q;
      return true;
    }
  }
  return false;
}

void mq_remove(PosixMq* q) {
  for (int i = 0; i < kMqCap; i++) {
    if (g_mqs[i] == q) {
      g_mqs[i] = nullptr;
    }
  }
}

void mq_unref(PosixMq* q) {
  if (q == nullptr) {
    return;
  }
  PosixMq* dead = nullptr;
  {
    MutexGuard g(g_mq_lock);
    q->refs--;
    if (q->refs <= 0 && !q->linked) {
      mq_remove(q);
      dead = q;
    }
  }
  delete dead;
}

int copy_name(uintptr_t uaddr, char* out) {
  auto copied = UAccess::copyinstr(out, uaddr, kNameMax);
  if (!copied) {
    return copied.error() == KError::Fault ? -DAVEOS_EFAULT : -DAVEOS_EINVAL;
  }
  if (out[0] != '/' || out[1] == '\0') {
    return -DAVEOS_EINVAL;
  }
  for (int i = 1; out[i] != '\0'; i++) {
    if (out[i] == '/') {
      return -DAVEOS_EINVAL;
    }
  }
  return 0;
}

int parse_timeout(uintptr_t uaddr, int64_t* remaining_us) {
  if (uaddr == 0) {
    *remaining_us = -1;
    return 0;
  }
  uint8_t ts[16]{};
  if (!UAccess::copyin(ts, uaddr, sizeof(ts))) {
    return -DAVEOS_EFAULT;
  }
  int64_t sec = 0;
  int64_t nsec = 0;
  memcpy(&sec, ts, sizeof(sec));
  memcpy(&nsec, ts + sizeof(sec), sizeof(nsec));
  if (nsec < 0 || nsec >= 1000000000) {
    return -DAVEOS_EINVAL;
  }
  if (sec < 0) {
    *remaining_us = 0;
    return 0;
  }
  const uint64_t now = timer.realtime_ns();
  const uint64_t deadline = static_cast<uint64_t>(sec) * 1000000000ull +
                            static_cast<uint64_t>(nsec);
  if (deadline <= now) {
    *remaining_us = 0;
    return 0;
  }
  uint64_t us = (deadline - now) / 1000ull;
  if (us > static_cast<uint64_t>(INT64_MAX)) {
    us = static_cast<uint64_t>(INT64_MAX);
  }
  *remaining_us = static_cast<int64_t>(us);
  return 0;
}

void arm_park(PosixMq* q, Thread* self, Thread** slots, uintptr_t tag,
              int64_t remaining_us) {
  add_waiter(slots, self);
  thread_arm_io_cancel(*self, &PosixMq::cancel, q, tag, false);
  if (remaining_us >= 0) {
    self->io_timed = 1;
    self->io_timeout_result = -static_cast<int64_t>(DAVEOS_ETIMEDOUT);
  } else {
    self->state = THREAD_WAITING;
  }
}

int64_t finish_park(PosixMq* q, Thread** slots, int64_t remaining_us,
                    bool* expired) {
  if (remaining_us >= 0) {
    uint32_t ticks = 1;
    if (remaining_us > 10000) {
      uint64_t t = (static_cast<uint64_t>(remaining_us) + 9999ull) / 10000ull;
      if (t > 0xffffffffull) {
        t = 0xffffffffull;
      }
      ticks = static_cast<uint32_t>(t);
    }
    scheduler.sleep_current(ticks);
  }
  const int64_t waited = thread_wait_io();
  {
    MutexGuard g(q->lock);
    clear_waiter(slots, scheduler.current);
  }
  if (waited == -static_cast<int64_t>(DAVEOS_ETIMEDOUT)) {
    *expired = true;
  }
  return waited;
}

int free_slot(PosixMq* q) {
  for (uint32_t i = 0; i < q->maxmsg; i++) {
    if (q->slots[i].used == 0) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

int best_slot(PosixMq* q) {
  int best = -1;
  for (uint32_t i = 0; i < q->maxmsg; i++) {
    if (q->slots[i].used == 0) {
      continue;
    }
    if (best < 0 || q->slots[i].prio > q->slots[best].prio ||
        (q->slots[i].prio == q->slots[best].prio &&
         q->slots[i].seq < q->slots[best].seq)) {
      best = static_cast<int>(i);
    }
  }
  return best;
}

}  // namespace

bool PosixMq::cancel(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* q = static_cast<PosixMq*>(ctx);
  MutexGuard g(q->lock);
  uintptr_t tag = 0;
  {
    IrqSave irq;
    tag = t->io_cancel_tag;
  }
  Thread** slots = tag == 0 ? q->readers : q->writers;
  for (int i = 0; i < kWaiters; i++) {
    if (slots[i] == t) {
      slots[i] = nullptr;
      return true;
    }
  }
  return false;
}

MqDevice::MqDevice(PosixMq* queue, int access, bool nonblock)
    : queue_(queue), access_(access), nonblock_(nonblock) {}

MqDevice::~MqDevice() {
  if (queue_ != nullptr) {
    MutexGuard g(queue_->lock);
    queue_->pollers.wake_all();
  }
  mq_unref(queue_);
  queue_ = nullptr;
}

uint32_t MqDevice::mode() const { return VFS_S_IFCHR | 0666; }

uint16_t MqDevice::poll(uint16_t events) const {
  MutexGuard g(queue_->lock);
  uint16_t ready = 0;
  if (queue_->count > 0 && access_ != VFS_O_WRONLY) {
    ready = static_cast<uint16_t>(ready | DAVEOS_POLLIN);
  }
  if (queue_->count < queue_->maxmsg && access_ != VFS_O_RDONLY) {
    ready = static_cast<uint16_t>(ready | DAVEOS_POLLOUT);
  }
  return static_cast<uint16_t>(ready & events);
}

void MqDevice::poll_subscribe(PollWaiter& w) {
  MutexGuard g(queue_->lock);
  queue_->pollers.add(&w);
}

void MqDevice::poll_unsubscribe(PollWaiter& w) {
  MutexGuard g(queue_->lock);
  queue_->pollers.remove(&w);
}

int64_t MqDevice::timedsend(uintptr_t buf, size_t len, unsigned prio,
                            uintptr_t timeout_uaddr) {
  if (access_ == VFS_O_RDONLY) {
    return -DAVEOS_EBADF;
  }
  if (prio >= kPrioMax) {
    return -DAVEOS_EINVAL;
  }
  if (len > queue_->msgsize) {
    return -DAVEOS_EMSGSIZE;
  }
  int64_t remaining = -1;
  const int timeout_st = parse_timeout(timeout_uaddr, &remaining);
  if (timeout_st != 0) {
    return timeout_st;
  }
  uint8_t* tmp = nullptr;
  if (len > 0) {
    tmp = new (std::nothrow) uint8_t[len];
    if (tmp == nullptr) {
      return -DAVEOS_ENOMEM;
    }
    if (!UAccess::copyin(tmp, buf, len)) {
      delete[] tmp;
      return -DAVEOS_EFAULT;
    }
  }
  bool expired = false;
  for (;;) {
    uint32_t note_pid = 0;
    int note_sig = 0;
    bool sent = false;
    bool parked = false;
    {
      MutexGuard g(queue_->lock);
      const int slot =
          queue_->count < queue_->maxmsg ? free_slot(queue_) : -1;
      if (slot >= 0) {
        Slot* s = &queue_->slots[slot];
        s->prio = prio;
        s->len = static_cast<uint32_t>(len);
        s->seq = queue_->next_seq++;
        s->used = 1;
        if (len > 0) {
          memcpy(queue_->bytes + static_cast<size_t>(slot) * queue_->msgsize,
                 tmp, len);
        }
        if (queue_->count == 0 && queue_->notify_on) {
          note_pid = queue_->notify_pid;
          note_sig = queue_->notify_sig;
          queue_->notify_on = 0;
        }
        queue_->count++;
        wake_one(queue_->readers);
        queue_->pollers.wake_all();
        sent = true;
      } else if (nonblock_ || io_nonblock_now() || expired) {
        delete[] tmp;
        return expired ? -static_cast<int64_t>(DAVEOS_ETIMEDOUT)
                       : -DAVEOS_EAGAIN;
      } else if (remaining == 0) {
        delete[] tmp;
        return -DAVEOS_ETIMEDOUT;
      } else if (scheduler.current == nullptr ||
                 !waiter_free(queue_->writers)) {
        delete[] tmp;
        return -DAVEOS_EAGAIN;
      } else {
        arm_park(queue_, scheduler.current, queue_->writers, 1, remaining);
        parked = true;
      }
    }
    if (sent) {
      delete[] tmp;
      if (note_pid != 0 && note_sig != 0) {
        (void)Process::kill(note_pid, note_sig);
      }
      return 0;
    }
    if (!parked) {
      delete[] tmp;
      return -DAVEOS_EAGAIN;
    }
    const int64_t waited =
        finish_park(queue_, queue_->writers, remaining, &expired);
    if (waited == -static_cast<int64_t>(DAVEOS_EINTR)) {
      delete[] tmp;
      return waited;
    }
    if (waited < 0 && waited != -static_cast<int64_t>(DAVEOS_ETIMEDOUT)) {
      delete[] tmp;
      return waited;
    }
  }
}

int64_t MqDevice::timedreceive(uintptr_t buf, size_t len, uintptr_t prio_uaddr,
                               uintptr_t timeout_uaddr) {
  if (access_ == VFS_O_WRONLY) {
    return -DAVEOS_EBADF;
  }
  if (len < queue_->msgsize) {
    return -DAVEOS_EMSGSIZE;
  }
  int64_t remaining = -1;
  const int timeout_st = parse_timeout(timeout_uaddr, &remaining);
  if (timeout_st != 0) {
    return timeout_st;
  }
  bool expired = false;
  for (;;) {
    bool parked = false;
    int64_t got = -1;
    {
      MutexGuard g(queue_->lock);
      const int slot = queue_->count > 0 ? best_slot(queue_) : -1;
      if (slot >= 0) {
        Slot* s = &queue_->slots[slot];
        const uint32_t n = s->len;
        const uint32_t prio = s->prio;
        uint8_t* src =
            queue_->bytes + static_cast<size_t>(slot) * queue_->msgsize;
        if (n > 0 && !UAccess::copyout(buf, src, n)) {
          return -DAVEOS_EFAULT;
        }
        if (prio_uaddr != 0 &&
            !UAccess::copyout(prio_uaddr, &prio, sizeof(prio))) {
          return -DAVEOS_EFAULT;
        }
        s->used = 0;
        queue_->count--;
        wake_one(queue_->writers);
        queue_->pollers.wake_all();
        got = static_cast<int64_t>(n);
      } else if (nonblock_ || io_nonblock_now() || expired) {
        return expired ? -static_cast<int64_t>(DAVEOS_ETIMEDOUT)
                       : -DAVEOS_EAGAIN;
      } else if (remaining == 0) {
        return -DAVEOS_ETIMEDOUT;
      } else if (scheduler.current == nullptr ||
                 !waiter_free(queue_->readers)) {
        return -DAVEOS_EAGAIN;
      } else {
        arm_park(queue_, scheduler.current, queue_->readers, 0, remaining);
        parked = true;
      }
    }
    if (got >= 0) {
      return got;
    }
    if (!parked) {
      return -DAVEOS_EAGAIN;
    }
    const int64_t waited =
        finish_park(queue_, queue_->readers, remaining, &expired);
    if (waited == -static_cast<int64_t>(DAVEOS_EINTR)) {
      return waited;
    }
    if (waited < 0 && waited != -static_cast<int64_t>(DAVEOS_ETIMEDOUT)) {
      return waited;
    }
  }
}

int64_t MqDevice::getsetattr(uintptr_t new_uaddr, uintptr_t old_uaddr) {
  Attr cur{};
  {
    MutexGuard g(queue_->lock);
    cur.flags = nonblock_ ? VFS_O_NONBLOCK : 0;
    cur.maxmsg = queue_->maxmsg;
    cur.msgsize = queue_->msgsize;
    cur.curmsgs = queue_->count;
  }
  if (old_uaddr != 0 && !UAccess::copyout(old_uaddr, &cur, sizeof(cur))) {
    return -DAVEOS_EFAULT;
  }
  if (new_uaddr == 0) {
    return 0;
  }
  Attr neu{};
  if (!UAccess::copyin(&neu, new_uaddr, sizeof(neu))) {
    return -DAVEOS_EFAULT;
  }
  if ((neu.flags & ~static_cast<int64_t>(VFS_O_NONBLOCK)) != 0) {
    return -DAVEOS_EINVAL;
  }
  MutexGuard g(queue_->lock);
  nonblock_ = (neu.flags & VFS_O_NONBLOCK) != 0;
  return 0;
}

int64_t MqDevice::notify(uintptr_t sev_uaddr) {
  MutexGuard g(queue_->lock);
  Process* self = Process::current;
  if (self == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if (sev_uaddr == 0) {
    if (queue_->notify_on && queue_->notify_pid != self->id) {
      return -DAVEOS_EBUSY;
    }
    queue_->notify_on = 0;
    queue_->notify_sig = 0;
    queue_->notify_pid = 0;
    return 0;
  }
  if (queue_->notify_on && queue_->notify_pid != self->id) {
    return -DAVEOS_EBUSY;
  }
  Sev sev{};
  if (!UAccess::copyin(&sev, sev_uaddr, sizeof(sev))) {
    return -DAVEOS_EFAULT;
  }
  if (sev.notify == kSigevThread) {
    return -DAVEOS_ENOTSUP;
  }
  if (sev.notify == kSigevNone) {
    queue_->notify_on = 1;
    queue_->notify_sig = 0;
    queue_->notify_pid = self->id;
    return 0;
  }
  if (sev.notify != kSigevSignal || !daveos_sig_valid(sev.signo)) {
    return -DAVEOS_EINVAL;
  }
  queue_->notify_on = 1;
  queue_->notify_sig = sev.signo;
  queue_->notify_pid = self->id;
  return 0;
}

int64_t FdTable::mq_open(uintptr_t name_uaddr, int oflag, uint32_t mode,
                         uintptr_t attr_uaddr) {
  (void)mode;
  char name[kNameMax];
  if (int st = copy_name(name_uaddr, name); st != 0) {
    return st;
  }
  const int access = oflag & VFS_O_ACCMODE;
  const bool nonblock = (oflag & VFS_O_NONBLOCK) != 0;
  bool have_attr = false;
  Attr attr{};
  if (attr_uaddr != 0) {
    if (!UAccess::copyin(&attr, attr_uaddr, sizeof(attr))) {
      return -DAVEOS_EFAULT;
    }
    have_attr = true;
  }
  PosixMq* q = nullptr;
  {
    MutexGuard g(g_mq_lock);
    q = mq_find(name);
    if (q == nullptr) {
      if ((oflag & VFS_O_CREAT) == 0) {
        return -DAVEOS_ENOENT;
      }
      uint32_t maxmsg = kDefaultMaxMsg;
      uint32_t msgsize = kDefaultMsgSize;
      if (have_attr) {
        if (attr.maxmsg <= 0 || attr.msgsize <= 0 ||
            static_cast<uint64_t>(attr.maxmsg) > kLimitMaxMsg ||
            static_cast<uint64_t>(attr.msgsize) > kLimitMsgSize) {
          return -DAVEOS_EINVAL;
        }
        maxmsg = static_cast<uint32_t>(attr.maxmsg);
        msgsize = static_cast<uint32_t>(attr.msgsize);
      }
      q = mq_create(name, maxmsg, msgsize);
      if (q == nullptr) {
        return -DAVEOS_ENOMEM;
      }
      if (!mq_insert(q)) {
        delete q;
        return -DAVEOS_ENOSPC;
      }
      q->linked = true;
    } else if ((oflag & VFS_O_CREAT) != 0 && (oflag & VFS_O_EXCL) != 0) {
      return -DAVEOS_EEXIST;
    }
    q->refs++;
  }
  auto* dev = new (std::nothrow) MqDevice(q, access, nonblock);
  if (dev == nullptr) {
    mq_unref(q);
    return -DAVEOS_ENOMEM;
  }
  const int file_flags = access | (nonblock ? VFS_O_NONBLOCK : 0);
  auto f = File::adopt_device(std::unique_ptr<Device>(dev), file_flags);
  if (!f) {
    return -DAVEOS_ENOMEM;
  }
  const int fd = alloc_fd();
  if (fd < 0) {
    f.reset();
    return -DAVEOS_ENOMEM;
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  apply_open_flags(fd, oflag & (VFS_O_NONBLOCK | 02000000));
  return fd;
}

int64_t FdTable::mq_unlink(uintptr_t name_uaddr) {
  char name[kNameMax];
  if (int st = copy_name(name_uaddr, name); st != 0) {
    return st;
  }
  PosixMq* dead = nullptr;
  {
    MutexGuard g(g_mq_lock);
    PosixMq* q = mq_find(name);
    if (q == nullptr || !q->linked) {
      return -DAVEOS_ENOENT;
    }
    q->linked = false;
    mq_remove(q);
    if (q->refs <= 0) {
      dead = q;
    }
  }
  delete dead;
  return 0;
}

int64_t FdTable::mq_timedsend(int fd, uintptr_t buf, size_t len, unsigned prio,
                              uintptr_t timeout_uaddr) {
  KRefPtr<File> f = file_ref(fd);
  MqDevice* dev = f && f->device() != nullptr ? f->device()->as_mqueue() : nullptr;
  if (dev == nullptr) {
    return -DAVEOS_EBADF;
  }
  return dev->timedsend(buf, len, prio, timeout_uaddr);
}

int64_t FdTable::mq_timedreceive(int fd, uintptr_t buf, size_t len,
                                 uintptr_t prio_uaddr,
                                 uintptr_t timeout_uaddr) {
  KRefPtr<File> f = file_ref(fd);
  MqDevice* dev = f && f->device() != nullptr ? f->device()->as_mqueue() : nullptr;
  if (dev == nullptr) {
    return -DAVEOS_EBADF;
  }
  return dev->timedreceive(buf, len, prio_uaddr, timeout_uaddr);
}

int64_t FdTable::mq_getsetattr(int fd, uintptr_t new_uaddr,
                               uintptr_t old_uaddr) {
  /* Pin the file across the user copies in getsetattr. */
  KRefPtr<File> f = file_ref(fd);
  MqDevice* dev = f && f->device() != nullptr ? f->device()->as_mqueue() : nullptr;
  if (dev == nullptr) {
    return -DAVEOS_EBADF;
  }
  return dev->getsetattr(new_uaddr, old_uaddr);
}

int64_t FdTable::mq_notify(int fd, uintptr_t sev_uaddr) {
  KRefPtr<File> f = file_ref(fd);
  MqDevice* dev = f && f->device() != nullptr ? f->device()->as_mqueue() : nullptr;
  if (dev == nullptr) {
    return -DAVEOS_EBADF;
  }
  return dev->notify(sev_uaddr);
}
