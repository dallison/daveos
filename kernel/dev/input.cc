/*
 * /dev/input/event0 — a ring of DaveosInputEvent for HID mouse/tablet and
 * mirrored keyboard bytes. xhci pushes; userspace reads and polls.
 */
#include "input.h"

#include "daveos_syscalls.h"
#include "dev_registry.h"
#include "irqsave.h"
#include "loaded_device.h"
#include "poll.h"
#include "poll_wait.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "vfs.h"

#include <new>
#include <string.h>

namespace Input {
namespace {

constexpr size_t kCap = 1024;

struct Ring {
  DaveosInputEvent buf[kCap]{};
  size_t head = 0;
  size_t used = 0;
  Thread* waiter = nullptr;
  Process* waiter_proc = nullptr;
  uintptr_t waiter_buf = 0;
  size_t waiter_len = 0;
  PollWaitQueue pollers;
};

Ring g_ring;
bool g_registered = false;

uint64_t now_ns() { return timer.monotonic_ns(); }

void wake_waiter_locked() {
  if (g_ring.waiter == nullptr) {
    return;
  }
  Thread* t = g_ring.waiter;
  g_ring.waiter = nullptr;
  g_ring.waiter_proc = nullptr;
  g_ring.waiter_buf = 0;
  g_ring.waiter_len = 0;
  thread_complete_io(*t, 0);
  scheduler.wake(*t);
}

bool is_motion(uint16_t type) {
  return type == DAVEOS_EV_ABS || type == DAVEOS_EV_REL || type == DAVEOS_EV_SYN;
}

void push_locked(uint16_t type, uint16_t code, int32_t value) {
  /* Coalesce motion: keep latest absolute sample, accumulate relative deltas. */
  if ((type == DAVEOS_EV_ABS || type == DAVEOS_EV_REL) && g_ring.used > 0) {
    size_t last = (g_ring.head + g_ring.used - 1) % kCap;
    if (g_ring.buf[last].type == type && g_ring.buf[last].code == code) {
      g_ring.buf[last].time_ns = now_ns();
      if (type == DAVEOS_EV_REL) {
        g_ring.buf[last].value += value;
      } else {
        g_ring.buf[last].value = value;
      }
      return;
    }
  }
  if (g_ring.used == kCap) {
    if (is_motion(type)) {
      return; /* ring full — drop motion, keep KEY/BTN */
    }
    /* KEY/BTN: drop oldest to make room. */
    g_ring.head = (g_ring.head + 1) % kCap;
    g_ring.used--;
  }
  size_t i = (g_ring.head + g_ring.used) % kCap;
  g_ring.buf[i].time_ns = now_ns();
  g_ring.buf[i].type = type;
  g_ring.buf[i].code = code;
  g_ring.buf[i].value = value;
  g_ring.used++;
}

class InputDevice final : public LoadedDevice {
 public:
  explicit InputDevice(int flags = 0)
      : LoadedDevice(DAVEOS_INPUT_EVENT0_RDEV, "event0", flags) {}

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override {
    auto* inst = new (std::nothrow) InputDevice(flags);
    if (inst == nullptr) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
    }
    return std::unique_ptr<LoadedDevice>(inst);
  }

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override {
    if (len < sizeof(DaveosInputEvent)) {
      return kerr_t<int64_t>(KError::Inval);
    }
    const size_t max_n = len / sizeof(DaveosInputEvent);
    for (;;) {
      DaveosInputEvent tmp[32];
      size_t n = 0;
      {
        IrqSave lock;
        while (n < max_n && n < 32 && g_ring.used > 0) {
          tmp[n++] = g_ring.buf[g_ring.head];
          g_ring.head = (g_ring.head + 1) % kCap;
          g_ring.used--;
        }
        if (n == 0) {
          if ((flags_ & VFS_O_NONBLOCK) != 0) {
            return kerr_t<int64_t>(KError::Again);
          }
          if (g_ring.waiter != nullptr || scheduler.current == nullptr ||
              Process::current == nullptr) {
            return kerr_t<int64_t>(KError::Again);
          }
          g_ring.waiter = scheduler.current;
          g_ring.waiter_proc = Process::current;
          g_ring.waiter_buf = user_buf;
          g_ring.waiter_len = len;
          thread_arm_io_cancel(*scheduler.current, nullptr, nullptr, 0, false);
          scheduler.current->state = THREAD_WAITING;
          return kerr_t<int64_t>(KError::IoBlock);
        }
      }
      if (kfailed(UAccess::copyout(user_buf, tmp, n * sizeof(DaveosInputEvent)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return static_cast<int64_t>(n * sizeof(DaveosInputEvent));
    }
  }

  [[nodiscard]] uint16_t poll(uint16_t events) const override {
    IrqSave lock;
    uint16_t rev = 0;
    if ((events & DAVEOS_POLLIN) != 0 && g_ring.used > 0) {
      rev |= DAVEOS_POLLIN;
    }
    return rev;
  }

  void poll_subscribe(PollWaiter& w) override {
    IrqSave lock;
    g_ring.pollers.add(&w);
  }

  void poll_unsubscribe(PollWaiter& w) override {
    IrqSave lock;
    g_ring.pollers.remove(&w);
  }
};

}  // namespace

void push(uint16_t type, uint16_t code, int32_t value) {
  IrqSave lock;
  push_locked(type, code, value);
  wake_waiter_locked();
  g_ring.pollers.wake_all();
}

void push_syn() {
  /* SYN is unused by davewm; skipping it cuts tablet IRQ traffic a lot. */
}

bool register_devices() {
  if (g_registered) {
    return true;
  }
  auto* proto = new (std::nothrow) InputDevice();
  if (proto == nullptr) {
    return false;
  }
  if (!DevRegistry::add(std::unique_ptr<LoadedDevice>(proto))) {
    return false;
  }
  g_registered = true;
  return true;
}

void unregister_devices() {
  if (!g_registered) {
    return;
  }
  DevRegistry::remove(DAVEOS_INPUT_EVENT0_RDEV);
  g_registered = false;
}

}  // namespace Input
