#include "pty.h"

#include "cpu.h"
#include "daveos_syscalls.h"
#include "dev_registry.h"
#include "irqsave.h"
#include "poll.h"
#include "poll_wait.h"
#include "process.h"
#include "sched.h"
#include "signal.h"
#include "thread.h"
#include "timer.h"
#include "tty_vmin.h"
#include "uaccess.h"
#include "vfs.h"

#include <new>
#include <stdio.h>
#include <string.h>

namespace {

/* Linux termios bits (asm-generic), matching libc's termios.h on DaveOS. */
constexpr uint32_t kIcrnl = 0000400;
constexpr uint32_t kIgncr = 0000200;
constexpr uint32_t kInlcr = 0000100;
constexpr uint32_t kOpost = 0000001;
constexpr uint32_t kOnlcr = 0000004;
constexpr uint32_t kIsig = 0000001;
constexpr uint32_t kIcanon = 0000002;
constexpr uint32_t kEcho = 0000010;
constexpr uint32_t kEchoe = 0000020;
constexpr uint32_t kEchok = 0000040;
constexpr uint32_t kEchonl = 0000100;
constexpr uint32_t kEchoctl = 0001000;
constexpr uint32_t kTostop = 0000400;
constexpr uint32_t kCs8 = 0000060;
constexpr uint32_t kCread = 0000200;

constexpr size_t kVtime = 5;
constexpr size_t kVmin = 6;
constexpr size_t kVintr = 0;
constexpr size_t kVquit = 1;
constexpr size_t kVerase = 2;
constexpr size_t kVkill = 3;
constexpr size_t kVeof = 4;
constexpr size_t kVsusp = 10;

constexpr size_t kInCap = 4096;
constexpr size_t kOutCap = 16384;
constexpr size_t kLineCap = 4096;
constexpr size_t kChunk = 256;

constexpr DaveOsTermios default_termios() {
  DaveOsTermios t{};
  t.c_iflag = kIcrnl;
  t.c_oflag = kOpost | kOnlcr;
  t.c_cflag = kCs8 | kCread;
  t.c_lflag = kIsig | kIcanon | kEcho | kEchoe | kEchok | kEchoctl;
  t.c_cc[kVintr] = 0x03;  /* ^C */
  t.c_cc[kVquit] = 0x1c;  /* ^\ */
  t.c_cc[kVerase] = 0x7f; /* DEL */
  t.c_cc[kVkill] = 0x15;  /* ^U */
  t.c_cc[kVeof] = 0x04;   /* ^D */
  t.c_cc[kVmin] = 1;
  t.c_cc[kVtime] = 0;
  t.c_cc[kVsusp] = 0x1a; /* ^Z */
  t.c_ispeed = 38400;
  t.c_ospeed = 38400;
  return t;
}

/* Byte ring with a fixed capacity. Caller checks space before push. */
class Ring {
 public:
  bool init(size_t cap) {
    buf_.reset(new (std::nothrow) uint8_t[cap]);
    cap_ = buf_ ? cap : 0;
    head_ = 0;
    used_ = 0;
    return buf_ != nullptr;
  }
  [[nodiscard]] size_t used() const { return used_; }
  [[nodiscard]] size_t space() const { return cap_ - used_; }
  void push(uint8_t c) {
    buf_[(head_ + used_) % cap_] = c;
    used_++;
  }
  void pop_back() { used_--; }
  [[nodiscard]] uint8_t back() const { return buf_[(head_ + used_ - 1) % cap_]; }
  /* Copy the first |n| bytes (n <= used) without consuming them. */
  size_t peek(uint8_t* dst, size_t n) const {
    if (n > used_) {
      n = used_;
    }
    for (size_t i = 0; i < n; i++) {
      dst[i] = buf_[(head_ + i) % cap_];
    }
    return n;
  }
  /* Copy up to |max_len| bytes directly to user space without dropping. */
  KResult<size_t> copyout(Process* proc, uintptr_t user_buf,
                          size_t max_len) const {
    const size_t n = max_len < used_ ? max_len : used_;
    const size_t first = n < cap_ - head_ ? n : cap_ - head_;
    if (first > 0) {
      auto st = proc != nullptr
                    ? UAccess::copyout_process(proc, user_buf,
                                               buf_.get() + head_, first)
                    : UAccess::copyout(user_buf, buf_.get() + head_, first);
      if (kfailed(st)) {
        return kerr_t<size_t>(st.error());
      }
    }
    if (n > first) {
      const size_t second = n - first;
      auto st = proc != nullptr
                    ? UAccess::copyout_process(proc, user_buf + first,
                                               buf_.get(), second)
                    : UAccess::copyout(user_buf + first, buf_.get(), second);
      if (kfailed(st)) {
        return kerr_t<size_t>(st.error());
      }
    }
    return n;
  }
  void drop(size_t n) {
    head_ = (head_ + n) % cap_;
    used_ -= n;
  }
  void clear() {
    head_ = 0;
    used_ = 0;
  }
  /* Move every byte to |dst| (caller ensures dst.space() >= used()). */
  void move_to(Ring& dst) {
    for (size_t i = 0; i < used_; i++) {
      dst.push(buf_[(head_ + i) % cap_]);
    }
    clear();
  }

 private:
  std::unique_ptr<uint8_t[]> buf_;
  size_t cap_ = 0;
  size_t head_ = 0;
  size_t used_ = 0;
};

/* A blocked read or write. The data for a write stays in the user buffer;
 * |off| counts the bytes already consumed. */
struct Pending {
  Thread* t = nullptr;
  Process* proc = nullptr;
  uintptr_t buf = 0;
  size_t len = 0;
  size_t off = 0;
};

}  // namespace

struct Pair {
  uint32_t index = 0;
  bool master_open = true;
  int slave_open = 0;
  bool slave_opened = false;
  bool locked = true;
  DaveOsTermios term = default_termios();
  uint16_t rows = 24;
  uint16_t cols = 80;
  uint32_t fg_pgid = 0;
  /* in: cooked input for slave reads. out: processed output for master reads.
   * line: the canonical line being edited (not yet visible to readers). */
  Ring in;
  Ring out;
  Ring line;
  PollWaitQueue master_pollers;
  PollWaitQueue slave_pollers;
  Pending slave_read;
  Pending master_read;
  Pending slave_write;
  Pending master_write;
  /* Non-canonical VTIME. Armed only while a slave read is waiting on it. */
  bool vtime_armed = false;
  uint64_t vtime_deadline_ns = 0;
  bool vtime_touch = false;
};

namespace {

Pair* g_pairs[kPtyCount] = {};
/* Pty whose foreground group receives keyboard SIGINT/SIGQUIT/SIGTSTP. */
Pair* g_kbd_focus = nullptr;

constexpr uintptr_t kPtyTagSlaveRead = 0;
constexpr uintptr_t kPtyTagMasterRead = 1;
constexpr uintptr_t kPtyTagSlaveWrite = 2;
constexpr uintptr_t kPtyTagMasterWrite = 3;

void publish_result(Thread* t, int64_t result) {
  thread_complete_io(*t, result);
  scheduler.wake(*t);
}

void finish(Pending& w, int64_t result) {
  Thread* t = w.t;
  w = Pending{};
  publish_result(t, result);
}

bool cancel_pty_io(Thread* t, void* ctx, int64_t* partial_out) {
  auto* p = static_cast<Pair*>(ctx);
  IrqSave lock;
  const uintptr_t tag = t->io_cancel_tag;
  Pending* slot = nullptr;
  bool is_write = false;
  switch (tag) {
    case kPtyTagSlaveRead:
      slot = &p->slave_read;
      break;
    case kPtyTagMasterRead:
      slot = &p->master_read;
      break;
    case kPtyTagSlaveWrite:
      slot = &p->slave_write;
      is_write = true;
      break;
    case kPtyTagMasterWrite:
      slot = &p->master_write;
      is_write = true;
      break;
    default:
      return false;
  }
  if (slot->t != t) {
    return false;
  }
  if (is_write && slot->off > 0 && partial_out != nullptr) {
    *partial_out = static_cast<int64_t>(slot->off);
  }
  *slot = Pending{};
  if (tag == kPtyTagSlaveRead) {
    p->vtime_armed = false;
    p->vtime_touch = false;
  }
  return true;
}

/* Output side. Writes as many bytes of |src| as fit; ONLCR expands '\n'
 * to CR LF and needs two slots. Returns the number consumed. */
size_t emit_out(Pair* p, const uint8_t* src, size_t n) {
  const bool onlcr = (p->term.c_oflag & kOpost) != 0 &&
                     (p->term.c_oflag & kOnlcr) != 0;
  size_t i = 0;
  for (; i < n; i++) {
    const uint8_t c = src[i];
    const size_t need = (onlcr && c == '\n') ? 2 : 1;
    if (p->out.space() < need) {
      break;
    }
    if (need == 2) {
      p->out.push('\r');
    }
    p->out.push(c);
  }
  return i;
}

/* Throw away output the terminal has not read, and wake a slave writer
 * blocked on a full ring so it cannot fill the ring again. A scrolling
 * program otherwise keeps appearing on screen until this backlog drains,
 * which is several frames after the signal is already pending. */
void drop_pending_output(Pair* p) {
  p->out.clear();
  Pending& w = p->slave_write;
  if (w.t == nullptr) {
    return;
  }
  const int64_t n = static_cast<int64_t>(w.off);
  finish(w, n > 0 ? n : -static_cast<int64_t>(DAVEOS_EINTR));
}

/* Echo one input byte (ECHOCTL prints control characters as ^X). Dropped
 * if the output ring has no room, as Linux drops echo when the buffer is
 * full. */
void echo_byte(Pair* p, uint8_t c) {
  const bool ctl = (p->term.c_lflag & kEchoctl) != 0 &&
                   ((c < 0x20 && c != '\n' && c != '\t') || c == 0x7f);
  if (ctl) {
    if (p->out.space() < 2) {
      return;
    }
    p->out.push('^');
    p->out.push(c == 0x7f ? '?' : static_cast<uint8_t>(c + 0x40));
    return;
  }
  (void)emit_out(p, &c, 1);
}

/* Visually erase the last character echoed (BS SP BS). */
void echo_erase(Pair* p) {
  if (p->out.space() < 3) {
    return;
  }
  p->out.push('\b');
  p->out.push(' ');
  p->out.push('\b');
}

/* Input side. Consumes bytes from a master write and feeds the slave's
 * input ring (or the canonical line). Stops before a byte it cannot store,
 * so the caller can block the writer and resume at the returned offset. */
size_t consume_in(Pair* p, const uint8_t* src, size_t n) {
  const uint32_t ifl = p->term.c_iflag;
  const uint32_t lfl = p->term.c_lflag;
  size_t i = 0;
  while (i < n) {
    uint8_t c = src[i];
    if (c == '\r') {
      if ((ifl & kIgncr) != 0) {
        i++;
        continue;
      }
      if ((ifl & kIcrnl) != 0) {
        c = '\n';
      }
    } else if (c == '\n' && (ifl & kInlcr) != 0) {
      c = '\r';
    }

    if ((lfl & kIsig) != 0) {
      int sig = 0;
      if (c != 0 && c == p->term.c_cc[kVintr]) {
        sig = DAVEOS_SIGINT;
      } else if (c != 0 && c == p->term.c_cc[kVquit]) {
        sig = DAVEOS_SIGQUIT;
      } else if (c != 0 && c == p->term.c_cc[kVsusp]) {
        sig = DAVEOS_SIGTSTP;
      }
      if (sig != 0) {
        /* A shell that ignores SIGINT cancels the line from the byte
         * itself. Deliver it now, ahead of any partial canonical line. */
        if (!Process::pgrp_takes_signal(p->fg_pgid, sig)) {
          p->line.clear();
          if (p->in.space() < 1) {
            break;
          }
          p->in.push(c);
          i++;
          continue;
        }
        /* Signals discard the partial line, as Linux does. SIGINT and
         * SIGQUIT also drop unread output so the screen stops with the
         * process instead of draining the ring. The shell prints ^C when
         * it returns to the prompt; echoing here lands inside the program's
         * last write. */
        p->line.clear();
        if (sig != DAVEOS_SIGTSTP) {
          drop_pending_output(p);
        }
        if (p->fg_pgid != 0) {
          (void)Process::kill_pgrp(p->fg_pgid, sig);
        }
        i++;
        continue;
      }
    }

    if ((lfl & kIcanon) != 0) {
      const uint8_t erase = p->term.c_cc[kVerase];
      const uint8_t kill = p->term.c_cc[kVkill];
      const uint8_t eof = p->term.c_cc[kVeof];
      if (erase != 0 && c == erase) {
        if (p->line.used() > 0) {
          p->line.pop_back();
          if ((lfl & kEcho) != 0 && (lfl & kEchoe) != 0) {
            echo_erase(p);
          }
        }
        i++;
        continue;
      }
      if (kill != 0 && c == kill) {
        while (p->line.used() > 0) {
          p->line.pop_back();
          if ((lfl & kEcho) != 0 && (lfl & kEchok) != 0) {
            echo_erase(p);
          }
        }
        i++;
        continue;
      }
      if (eof != 0 && c == eof) {
        /* ^D delivers the partial line without a newline. */
        if (p->line.used() > 0) {
          if (p->in.space() < p->line.used()) {
            break;
          }
          p->line.move_to(p->in);
        }
        i++;
        continue;
      }
      if (c == '\n') {
        if (p->in.space() < p->line.used() + 1) {
          break;
        }
        p->line.push('\n');
        p->line.move_to(p->in);
        if ((lfl & (kEcho | kEchonl)) != 0) {
          (void)emit_out(p, &c, 1);
        }
        i++;
        continue;
      }
      /* Keep one slot free for the newline that completes the line. */
      if (p->line.space() > 1) {
        p->line.push(c);
        if ((lfl & kEcho) != 0) {
          echo_byte(p, c);
        }
      }
      i++;
      continue;
    }

    /* Non-canonical: the byte is available to the slave immediately. */
    if (p->in.space() < 1) {
      break;
    }
    p->in.push(c);
    p->vtime_touch = true;
    if ((lfl & kEcho) != 0) {
      echo_byte(p, c);
    }
    i++;
  }
  return i;
}

void disarm_vtime(Pair* p) {
  p->vtime_armed = false;
  p->vtime_touch = false;
}

/* Arm VTIME from now. The caller is under IrqSave; reprogram nests. */
void arm_vtime(Pair* p) {
  const uint8_t vt = p->term.c_cc[kVtime];
  if (vt == 0 || (p->term.c_lflag & kIcanon) != 0) {
    p->vtime_armed = false;
    return;
  }
  const uint64_t now = timer.monotonic_ns();
  const uint64_t add = static_cast<uint64_t>(vt) * kTtyDecisecondNs;
  p->vtime_deadline_ns = now > UINT64_MAX - add ? UINT64_MAX : now + add;
  p->vtime_armed = true;
  cpu_memory_barrier();
  timer.reprogram();
}

/* Copy queued slave input to the blocked reader. Zero bytes is success. */
bool finish_slave_bytes(Pair* p) {
  Pending& r = p->slave_read;
  disarm_vtime(p);
  if (p->in.used() == 0) {
    finish(r, 0);
    return true;
  }
  auto n = p->in.copyout(r.proc, r.buf, r.len);
  if (!n) {
    finish(r, -1);
    return true;
  }
  p->in.drop(*n);
  finish(r, static_cast<int64_t>(*n));
  return true;
}

/* Slave writer: user data into the output ring. */
bool pump_slave_writer(Pair* p) {
  Pending& w = p->slave_write;
  if (w.t == nullptr) {
    return false;
  }
  if (!p->master_open) {
    finish(w, -1);
    return true;
  }
  bool moved = false;
  uint8_t tmp[kChunk];
  while (w.off < w.len) {
    const size_t chunk = w.len - w.off < kChunk ? w.len - w.off : kChunk;
    if (kfailed(UAccess::copyin_process(w.proc, tmp, w.buf + w.off, chunk))) {
      finish(w, -1);
      return true;
    }
    const size_t took = emit_out(p, tmp, chunk);
    w.off += took;
    moved = moved || took > 0;
    if (took < chunk) {
      break;
    }
  }
  if (w.off >= w.len) {
    finish(w, static_cast<int64_t>(w.len));
    return true;
  }
  return moved;
}

/* Master writer: user data through the line discipline. */
bool pump_master_writer(Pair* p) {
  Pending& w = p->master_write;
  if (w.t == nullptr) {
    return false;
  }
  if (p->slave_opened && p->slave_open == 0) {
    finish(w, -1);
    return true;
  }
  bool moved = false;
  uint8_t tmp[kChunk];
  while (w.off < w.len) {
    const size_t chunk = w.len - w.off < kChunk ? w.len - w.off : kChunk;
    if (kfailed(UAccess::copyin_process(w.proc, tmp, w.buf + w.off, chunk))) {
      finish(w, -1);
      return true;
    }
    const size_t took = consume_in(p, tmp, chunk);
    w.off += took;
    moved = moved || took > 0;
    if (took < chunk) {
      break;
    }
  }
  if (w.off >= w.len) {
    finish(w, static_cast<int64_t>(w.len));
    return true;
  }
  return moved;
}

/* Master reader: output ring to the blocked master read. */
bool pump_master_reader(Pair* p) {
  Pending& r = p->master_read;
  if (r.t == nullptr) {
    return false;
  }
  if (p->out.used() == 0) {
    if (p->slave_opened && p->slave_open == 0) {
      finish(r, 0); /* slave closed: end of file */
      return true;
    }
    return false;
  }
  auto n = p->out.copyout(r.proc, r.buf, r.len);
  if (!n) {
    finish(r, -1);
    return true;
  }
  p->out.drop(*n);
  finish(r, static_cast<int64_t>(*n));
  return true;
}

/* Slave reader: input ring to the blocked slave read.
 * Canonical mode completes as soon as a line byte is queued. Non-canonical
 * mode waits for VMIN/VTIME. */
bool pump_slave_reader(Pair* p) {
  Pending& r = p->slave_read;
  if (r.t == nullptr) {
    return false;
  }
  const bool canon = (p->term.c_lflag & kIcanon) != 0;
  const uint8_t vmin = p->term.c_cc[kVmin];
  const uint8_t vtime = p->term.c_cc[kVtime];
  const TtyMin d = tty_min_decision(canon, vmin, vtime, p->in.used(), r.len,
                                    false, !p->master_open);
  if (d == TtyMin::Wait) {
    p->vtime_touch = false;
    return false;
  }
  if (d == TtyMin::WaitTimer) {
    const bool restart = p->vtime_touch && vmin > 0;
    p->vtime_touch = false;
    if (restart || !p->vtime_armed) {
      arm_vtime(p);
    }
    return false;
  }
  return finish_slave_bytes(p);
}

/* Run every pending transfer until none makes progress, then wake pollers.
 * Output can unblock input and the reverse, so the passes repeat. */
void service(Pair* p) {
  for (int pass = 0; pass < 4; pass++) {
    bool progressed = false;
    progressed = pump_slave_writer(p) || progressed;
    progressed = pump_master_writer(p) || progressed;
    progressed = pump_master_reader(p) || progressed;
    progressed = pump_slave_reader(p) || progressed;
    if (!progressed) {
      break;
    }
  }
  p->master_pollers.wake_all();
  p->slave_pollers.wake_all();
}

class PtyPrototype final : public LoadedDevice {
 public:
  PtyPrototype(uint32_t rdev, const char* name) : LoadedDevice(rdev, name) {}

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override;
};

KResult<std::unique_ptr<LoadedDevice>> open_master(int flags) {
  IrqSave lock;
  unsigned idx = 0;
  while (idx < kPtyCount && g_pairs[idx] != nullptr) {
    idx++;
  }
  if (idx == kPtyCount) {
    return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Again);
  }
  Pair* p = new (std::nothrow) Pair();
  if (p == nullptr) {
    return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
  }
  p->index = idx;
  if (!p->in.init(kInCap) || !p->out.init(kOutCap) || !p->line.init(kLineCap)) {
    delete p;
    return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
  }
  auto* end = new (std::nothrow) PtyEnd(VFS_RDEV_PTMX, "ptmx", p, true, flags);
  if (end == nullptr) {
    delete p;
    return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
  }
  g_pairs[idx] = p;
  return std::unique_ptr<LoadedDevice>(end);
}

KResult<std::unique_ptr<LoadedDevice>> PtyPrototype::open(int flags) const {
  if (rdev_ == VFS_RDEV_PTMX) {
    return open_master(flags);
  }
  if (rdev_ < VFS_RDEV_PTS_BASE || rdev_ - VFS_RDEV_PTS_BASE >= kPtyCount) {
    return kerr_t<std::unique_ptr<LoadedDevice>>(KError::NotFound);
  }
  Pair* p = nullptr;
  {
    IrqSave lock;
    p = g_pairs[rdev_ - VFS_RDEV_PTS_BASE];
    /* No slave without a live master, and a locked pair cannot be opened. */
    if (p == nullptr || !p->master_open || p->locked) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::NotFound);
    }
    p->slave_open++;
    p->slave_opened = true;
  }
  auto* end = new (std::nothrow) PtyEnd(rdev_, "pts", p, false, flags);
  if (end == nullptr) {
    IrqSave lock;
    p->slave_open--;
    service(p);
    return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
  }
  if (Process::current != nullptr) {
    Process::current->maybe_acquire_ctty(rdev_, flags);
  }
  return std::unique_ptr<LoadedDevice>(end);
}

}  // namespace

PtyEnd::PtyEnd(uint32_t rdev, const char* name, Pair* pair, bool master,
               int flags)
    : LoadedDevice(rdev, name, flags), pair_(pair), master_(master) {}

PtyEnd::~PtyEnd() {
  Pair* dead = nullptr;
  {
    IrqSave lock;
    if (master_) {
      if (g_kbd_focus == pair_) {
        g_kbd_focus = nullptr;
      }
      pair_->master_open = false;
      if (pair_->master_read.t != nullptr) {
        finish(pair_->master_read, -1);
      }
      if (pair_->master_write.t != nullptr) {
        finish(pair_->master_write, -1);
      }
    } else {
      pair_->slave_open--;
      if (pair_->slave_open == 0) {
        pair_->vtime_armed = false;
        pair_->vtime_touch = false;
        if (pair_->slave_read.t != nullptr) {
          finish(pair_->slave_read, -1);
        }
        if (pair_->slave_write.t != nullptr) {
          finish(pair_->slave_write, -1);
        }
      }
    }
    service(pair_);
    if (!pair_->master_open && pair_->slave_open == 0) {
      pair_->vtime_armed = false;
      g_pairs[pair_->index] = nullptr;
      dead = pair_;
    }
  }
  delete dead;
}

KResult<std::unique_ptr<LoadedDevice>> PtyEnd::open(int flags) const {
  (void)flags;
  /* An open end cannot be re-opened; /dev/ptmx and /dev/pts/N do that. */
  return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Inval);
}

KResult<int64_t> PtyEnd::read(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return int64_t{0};
  }
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_WRONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (!master_) {
    if (auto st = Process::tty_check_read(); !st) {
      return kerr_t<int64_t>(st.error());
    }
  }
  IrqSave lock;
  if (!master_) {
    const bool canon = (pair_->term.c_lflag & kIcanon) != 0;
    const uint8_t vmin = pair_->term.c_cc[kVmin];
    const uint8_t vtime = pair_->term.c_cc[kVtime];
    const bool nb = io_nonblock_now();
    const TtyMin d =
        tty_min_decision(canon, vmin, vtime, pair_->in.used(), len, nb,
                         !pair_->master_open);
    if (d == TtyMin::ReadyZero) {
      disarm_vtime(pair_);
      return int64_t{0};
    }
    if (d == TtyMin::Ready) {
      auto n = pair_->in.copyout(nullptr, user_buf, len);
      if (!n) {
        return kerr_t<int64_t>(KError::Fault);
      }
      pair_->in.drop(*n);
      disarm_vtime(pair_);
      service(pair_);
      return static_cast<int64_t>(*n);
    }
    if (pair_->slave_read.t != nullptr || nb || scheduler.current == nullptr ||
        Process::current == nullptr) {
      return kerr_t<int64_t>(KError::Again);
    }
    pair_->slave_read =
        Pending{scheduler.current, Process::current, user_buf, len, 0};
    thread_arm_io_cancel(*scheduler.current, &cancel_pty_io, pair_,
                         kPtyTagSlaveRead, true);
    scheduler.current->state = THREAD_WAITING;
    if (d == TtyMin::WaitTimer) {
      arm_vtime(pair_);
    }
    return kerr_t<int64_t>(KError::IoBlock);
  }

  if (pair_->out.used() > 0) {
    auto n = pair_->out.copyout(nullptr, user_buf, len);
    if (!n) {
      return kerr_t<int64_t>(KError::Fault);
    }
    pair_->out.drop(*n);
    service(pair_);
    return static_cast<int64_t>(*n);
  }
  if (pair_->slave_opened && pair_->slave_open == 0) {
    return int64_t{0};
  }
  if (pair_->master_read.t != nullptr || io_nonblock_now() ||
      scheduler.current == nullptr || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Again);
  }
  pair_->master_read =
      Pending{scheduler.current, Process::current, user_buf, len, 0};
  thread_arm_io_cancel(*scheduler.current, &cancel_pty_io, pair_,
                       kPtyTagMasterRead, false);
  scheduler.current->state = THREAD_WAITING;
  return kerr_t<int64_t>(KError::IoBlock);
}

KResult<int64_t> PtyEnd::write(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return int64_t{0};
  }
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (!master_) {
    if (auto st = Process::tty_check_write(); !st) {
      return kerr_t<int64_t>(st.error());
    }
  }
  IrqSave lock;
  Pending& pend = master_ ? pair_->master_write : pair_->slave_write;
  if (pend.t != nullptr) {
    return kerr_t<int64_t>(KError::Again);
  }
  /* EIO in Linux terms: the other end has gone away. */
  if (!master_ && !pair_->master_open) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (master_ && pair_->slave_opened && pair_->slave_open == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }

  size_t off = 0;
  uint8_t tmp[kChunk];
  while (off < len) {
    const size_t chunk = len - off < kChunk ? len - off : kChunk;
    if (kfailed(UAccess::copyin(tmp, user_buf + off, chunk))) {
      if (off > 0) {
        break;
      }
      return kerr_t<int64_t>(KError::Fault);
    }
    const size_t took = master_ ? consume_in(pair_, tmp, chunk)
                                : emit_out(pair_, tmp, chunk);
    off += took;
    if (took < chunk) {
      break;
    }
  }
  service(pair_);
  if (off == len) {
    return static_cast<int64_t>(len);
  }
  if (io_nonblock_now()) {
    if (off > 0) {
      return static_cast<int64_t>(off); /* short write, as on pipes */
    }
    return kerr_t<int64_t>(KError::Again);
  }
  if (scheduler.current == nullptr || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Again);
  }
  pend = Pending{scheduler.current, Process::current, user_buf, len, off};
  thread_arm_io_cancel(*scheduler.current, &cancel_pty_io, pair_,
                       master_ ? kPtyTagMasterWrite : kPtyTagSlaveWrite,
                       !master_);
  scheduler.current->state = THREAD_WAITING;
  return kerr_t<int64_t>(KError::IoBlock);
}

uint16_t PtyEnd::poll(uint16_t events) const {
  IrqSave lock;
  uint16_t rev = 0;
  if (master_) {
    if ((events & DAVEOS_POLLIN) != 0 &&
        (pair_->out.used() > 0 ||
         (pair_->slave_opened && pair_->slave_open == 0))) {
      rev |= DAVEOS_POLLIN;
    }
    if ((events & DAVEOS_POLLOUT) != 0 && pair_->in.space() > 0) {
      rev |= DAVEOS_POLLOUT;
    }
  } else {
    const bool canon = (pair_->term.c_lflag & kIcanon) != 0;
    const size_t need = tty_poll_need(canon, pair_->term.c_cc[kVmin],
                                      pair_->term.c_cc[kVtime]);
    if ((events & DAVEOS_POLLIN) != 0 &&
        (pair_->in.used() >= need || !pair_->master_open)) {
      rev |= DAVEOS_POLLIN;
    }
    if ((events & DAVEOS_POLLOUT) != 0 && pair_->out.space() > 1 &&
        pair_->master_open) {
      rev |= DAVEOS_POLLOUT;
    }
  }
  return rev;
}

void PtyEnd::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  (master_ ? pair_->master_pollers : pair_->slave_pollers).add(&w);
}

void PtyEnd::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  (master_ ? pair_->master_pollers : pair_->slave_pollers).remove(&w);
}

KResult<int64_t> PtyEnd::ioctl(unsigned long req, uintptr_t arg) {
  Process* self = Process::current;
  switch (req) {
    case DAVEOS_TCGETS: {
      DaveOsTermios t{};
      {
        IrqSave lock;
        t = pair_->term;
      }
      if (kfailed(UAccess::copyout(arg, &t, sizeof(t)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    case DAVEOS_TCSETS:
    case DAVEOS_TCSETSW:
    case DAVEOS_TCSETSF: {
      DaveOsTermios t{};
      if (kfailed(UAccess::copyin(&t, arg, sizeof(t)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      IrqSave lock;
      pair_->term = t;
      if (req == DAVEOS_TCSETSF) {
        /* TCSAFLUSH discards pending input. */
        pair_->in.clear();
        pair_->line.clear();
        pair_->vtime_armed = false;
        pair_->vtime_touch = false;
      }
      service(pair_);
      return int64_t{0};
    }
    case DAVEOS_TCSBRK:
    case DAVEOS_TCXONC:
      return int64_t{0};
    case DAVEOS_TCFLSH: {
      if (arg > 2) {
        return kerr_t<int64_t>(KError::Inval);
      }
      IrqSave lock;
      if (arg == 0 || arg == 2) { /* TCIFLUSH / TCIOFLUSH */
        pair_->in.clear();
        pair_->line.clear();
        pair_->vtime_armed = false;
        pair_->vtime_touch = false;
      }
      if (arg == 1 || arg == 2) { /* TCOFLUSH / TCIOFLUSH */
        pair_->out.clear();
      }
      service(pair_);
      return int64_t{0};
    }
    case DAVEOS_TIOCGPTN: {
      if (!master_) {
        return kerr_t<int64_t>(KError::Inval);
      }
      uint32_t idx = pair_->index;
      if (kfailed(UAccess::copyout(arg, &idx, sizeof(idx)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    case DAVEOS_TIOCSPTLCK: {
      if (!master_) {
        return kerr_t<int64_t>(KError::Inval);
      }
      int32_t v = 0;
      if (kfailed(UAccess::copyin(&v, arg, sizeof(v)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      IrqSave lock;
      pair_->locked = v != 0;
      return int64_t{0};
    }
    case DAVEOS_TIOCGWINSZ: {
      struct {
        uint16_t rows;
        uint16_t cols;
        uint16_t xpixel;
        uint16_t ypixel;
      } ws{};
      {
        IrqSave lock;
        ws.rows = pair_->rows;
        ws.cols = pair_->cols;
      }
      if (kfailed(UAccess::copyout(arg, &ws, sizeof(ws)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    case DAVEOS_TIOCFOCUS: {
      if (!master_) {
        return kerr_t<int64_t>(KError::Inval);
      }
      IrqSave lock;
      if (arg != 0) {
        g_kbd_focus = pair_;
      } else if (g_kbd_focus == pair_) {
        g_kbd_focus = nullptr;
      }
      return int64_t{0};
    }
    case DAVEOS_TIOCSWINSZ: {
      struct {
        uint16_t rows;
        uint16_t cols;
        uint16_t xpixel;
        uint16_t ypixel;
      } ws{};
      if (kfailed(UAccess::copyin(&ws, arg, sizeof(ws)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      uint32_t fg = 0;
      {
        IrqSave lock;
        pair_->rows = ws.rows;
        pair_->cols = ws.cols;
        fg = pair_->fg_pgid;
      }
      if (fg != 0) {
        (void)Process::kill_pgrp(fg, DAVEOS_SIGWINCH);
      }
      return int64_t{0};
    }
    case DAVEOS_FIONREAD: {
      int32_t n = 0;
      {
        IrqSave lock;
        n = static_cast<int32_t>(master_ ? pair_->out.used() : pair_->in.used());
      }
      if (kfailed(UAccess::copyout(arg, &n, sizeof(n)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    case DAVEOS_TIOCSCTTY: {
      if (master_ || self == nullptr || self->sid() != self->id ||
          self->ctty_rdev() != 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      self->maybe_acquire_ctty(rdev(), 0);
      if (self->ctty_rdev() != rdev()) {
        return kerr_t<int64_t>(KError::Inval);
      }
      return int64_t{0};
    }
    case DAVEOS_TIOCGSID: {
      if (master_ || self == nullptr || self->ctty_rdev() != rdev()) {
        return kerr_t<int64_t>(KError::Inval);
      }
      int32_t sid = static_cast<int32_t>(self->sid());
      if (kfailed(UAccess::copyout(arg, &sid, sizeof(sid)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    case DAVEOS_TIOCGPGRP: {
      if (master_ || self == nullptr || self->ctty_rdev() != rdev()) {
        return kerr_t<int64_t>(KError::Inval);
      }
      int32_t fg = 0;
      {
        IrqSave lock;
        fg = static_cast<int32_t>(pair_->fg_pgid);
      }
      if (kfailed(UAccess::copyout(arg, &fg, sizeof(fg)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    case DAVEOS_TIOCSPGRP: {
      if (master_ || self == nullptr || self->ctty_rdev() != rdev()) {
        return kerr_t<int64_t>(KError::Inval);
      }
      int32_t pg = 0;
      if (kfailed(UAccess::copyin(&pg, arg, sizeof(pg))) || pg <= 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      if (!Process::tty_set_fg_pgid(static_cast<uint32_t>(pg))) {
        return kerr_t<int64_t>(KError::Inval);
      }
      return int64_t{0};
    }
    default:
      return kerr_t<int64_t>(KError::Inval);
  }
}

bool pty_register() {
  auto ptmx = std::unique_ptr<LoadedDevice>(
      new (std::nothrow) PtyPrototype(VFS_RDEV_PTMX, "ptmx"));
  if (!ptmx || !DevRegistry::add(std::move(ptmx))) {
    return false;
  }
  for (uint32_t i = 0; i < kPtyCount; i++) {
    auto slave = std::unique_ptr<LoadedDevice>(
        new (std::nothrow) PtyPrototype(VFS_RDEV_PTS_BASE + i, "pts"));
    if (!slave || !DevRegistry::add(std::move(slave))) {
      DevRegistry::remove(VFS_RDEV_PTMX);
      for (uint32_t j = 0; j < i; j++) {
        DevRegistry::remove(VFS_RDEV_PTS_BASE + j);
      }
      return false;
    }
  }
  return true;
}

bool pty_keyboard_signal(uint8_t c) {
  IrqSave lock;
  Pair* p = g_kbd_focus;
  if (p == nullptr || !p->master_open || c == 0 ||
      (p->term.c_lflag & kIsig) == 0) {
    return false;
  }
  int sig = 0;
  if (c == p->term.c_cc[kVintr]) {
    sig = DAVEOS_SIGINT;
  } else if (c == p->term.c_cc[kVquit]) {
    sig = DAVEOS_SIGQUIT;
  } else if (c == p->term.c_cc[kVsusp]) {
    sig = DAVEOS_SIGTSTP;
  }
  if (sig == 0) {
    return false;
  }
  const uint32_t pg = p->fg_pgid;
  /* The shell ignores SIGINT and prints ^C from the byte. A program that
   * takes the signal is stopped here; the shell prints ^C after it exits,
   * so the marker is not buried in that program's output. */
  if (!Process::pgrp_takes_signal(pg, sig)) {
    p->line.clear();
    if (p->in.space() >= 1) {
      p->in.push(c);
    }
    service(p);
    return true;
  }
  p->line.clear();
  if (sig != DAVEOS_SIGTSTP) {
    drop_pending_output(p);
  }
  service(p);
  if (pg != 0) {
    (void)Process::kill_pgrp(pg, sig);
  }
  return true;
}

uint64_t pty_next_deadline_ns() {
  IrqSave lock;
  uint64_t soon = UINT64_MAX;
  for (uint32_t i = 0; i < kPtyCount; i++) {
    Pair* p = g_pairs[i];
    if (p != nullptr && p->vtime_armed && p->vtime_deadline_ns < soon) {
      soon = p->vtime_deadline_ns;
    }
  }
  return soon;
}

void pty_service_timeouts(uint64_t now_mono_ns) {
  IrqSave lock;
  for (uint32_t i = 0; i < kPtyCount; i++) {
    Pair* p = g_pairs[i];
    if (p == nullptr || !p->vtime_armed || p->vtime_deadline_ns > now_mono_ns) {
      continue;
    }
    p->vtime_armed = false;
    if (p->slave_read.t == nullptr) {
      continue;
    }
    /* No first byte yet, or still canonical: do not succeed with zero.
     * MIN > 0 waits forever for that first byte. */
    if (p->in.used() == 0 && p->master_open &&
        ((p->term.c_lflag & kIcanon) != 0 || p->term.c_cc[kVmin] > 0)) {
      continue;
    }
    (void)finish_slave_bytes(p);
    service(p);
  }
}

void pty_kernel_output(uint32_t rdev, const char* data, size_t len) {
  if (data == nullptr || len == 0 || rdev < VFS_RDEV_PTS_BASE ||
      rdev - VFS_RDEV_PTS_BASE >= kPtyCount) {
    return;
  }
  Pair* p = g_pairs[rdev - VFS_RDEV_PTS_BASE];
  if (p == nullptr) {
    return;
  }
  IrqSave lock;
  size_t off = 0;
  while (off < len) {
    size_t n = emit_out(p, reinterpret_cast<const uint8_t*>(data) + off,
                        len - off);
    if (n == 0) {
      break;
    }
    off += n;
    service(p);
  }
}

uint32_t* pty_fg_slot(uint32_t rdev) {
  if (rdev < VFS_RDEV_PTS_BASE || rdev - VFS_RDEV_PTS_BASE >= kPtyCount) {
    return nullptr;
  }
  Pair* p = g_pairs[rdev - VFS_RDEV_PTS_BASE];
  return p != nullptr ? &p->fg_pgid : nullptr;
}

bool pty_tostop(uint32_t rdev) {
  if (rdev < VFS_RDEV_PTS_BASE || rdev - VFS_RDEV_PTS_BASE >= kPtyCount) {
    return false;
  }
  Pair* p = g_pairs[rdev - VFS_RDEV_PTS_BASE];
  if (p == nullptr) {
    return false;
  }
  IrqSave lock;
  return (p->term.c_lflag & kTostop) != 0;
}

KRefPtr<Vnode> pty_make_pts_root() {
  auto root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
  if (!root) {
    return {};
  }
  for (uint32_t i = 0; i < kPtyCount; i++) {
    char name[8];
    (void)snprintf(name, sizeof(name), "%u", static_cast<unsigned>(i));
    auto node = Vnode::create(VnodeKind::Console, name, nullptr, 0);
    if (!node) {
      return {};
    }
    node->set_rdev(VFS_RDEV_PTS_BASE + i);
    node->set_permissions(VFS_S_IFCHR | 0620);
    if (kfailed(root->add_child(name, std::move(node)))) {
      return {};
    }
  }
  return root;
}
