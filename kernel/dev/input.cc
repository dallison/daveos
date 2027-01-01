/*
 * /dev/input/event0 — a ring of DaveosInputEvent for HID mouse/tablet and
 * translated keyboard bytes from USB and VirtIO input.
 */
#include "input.h"

#include "daveos_syscalls.h"
#include "dev_registry.h"
#include "irqsave.h"
#include "loaded_device.h"
#include "poll.h"
#include "poll_wait.h"
#include "process.h"
#include "pty.h"
#include "sched.h"
#include "service_protocol.h"
#if DAVEOS_CONFIG_SERVICES
#include "subspace/service_endpoint.h"
#endif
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
  PollWaitQueue pollers;
};

Ring g_ring;
bool g_registered = false;
// A physical transition is the first down or last up across producers.
// Text and repeat are independent of this merged physical state.
constexpr uint8_t kBuiltin = 1;
uint8_t g_keys[256]{};
uint8_t g_buttons[3]{};

#if DAVEOS_CONFIG_SERVICES
struct Producer {
  uint8_t bit;
  uint64_t generation;
};
Producer g_virtio{2, 0}, g_usb{4, 0};

Producer* producer(const ServiceEndpoint& ep) {
  switch (ep.service_class()) {
    case DAVEOS_SERVICE_CLASS_VIRTIO_INPUT: return &g_virtio;
    case DAVEOS_SERVICE_CLASS_USB_HID: return &g_usb;
    default: return nullptr;
  }
}
#endif

uint64_t now_ns() { return timer.monotonic_ns(); }

bool cancel_read(Thread* thread, void*, int64_t*) {
  IrqSave lock;
  if (g_ring.waiter != thread) return false;
  g_ring.waiter = nullptr;
  return true;
}

void wake_waiter_locked() {
  if (g_ring.waiter == nullptr) {
    return;
  }
  Thread* t = g_ring.waiter;
  g_ring.waiter = nullptr;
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
        const int64_t sum = int64_t{g_ring.buf[last].value} + value;
        g_ring.buf[last].value = sum < INT32_MIN ? INT32_MIN :
                                 sum > INT32_MAX ? INT32_MAX : static_cast<int32_t>(sum);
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

uint8_t* held(uint16_t code) {
  if (DAVEOS_KEY_IS_HID(code)) return &g_keys[DAVEOS_KEY_HID_USAGE(code)];
  if (code >= DAVEOS_BTN_LEFT && code <= DAVEOS_BTN_MIDDLE)
    return &g_buttons[code - DAVEOS_BTN_LEFT];
  return nullptr;
}

void deliver(uint8_t source, uint16_t type, uint16_t code, int32_t value) {
  if (type == DAVEOS_EV_KEY) {
    if (auto* state = held(code)) {
      const bool was_down = *state != 0;
      if (value) *state |= source;
      else *state &= ~source;
      if (was_down == (*state != 0)) return;
    }
  }
  push_locked(type, code, value);
  wake_waiter_locked();
  g_ring.pollers.wake_all();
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
    PollWaitScope unwind;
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
          thread_arm_io_cancel(*scheduler.current, cancel_read, nullptr, 0, true);
          scheduler.current->state = THREAD_WAITING;
        }
      }
      // An IRQ or a different process queued the event. Resume in the
      // reader's address space and consume it instead of reporting EOF.
      if (n == 0) {
        if (thread_wait_io() < 0) return kerr_t<int64_t>(KError::Intr);
        continue;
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
  deliver(kBuiltin, type, code, value);
}

#if DAVEOS_CONFIG_SERVICES
KStatus submit(ServiceEndpoint& source, const DaveosServiceInput& e) {
  IrqSave lock;
  auto* p = producer(source);
  if (!p) return kerr(KError::Perm);
  if (source.dead()) return kerr(KError::Io);
  if (p->generation && p->generation != source.generation()) return kerr(KError::Busy);
  const bool hid = e.type == DAVEOS_EV_KEY && DAVEOS_KEY_IS_HID(e.code);
  if (e.text_len > sizeof(e.text) || (e.text_len && (!hid || !e.value)))
    return kerr(KError::Inval);
  if (e.type == DAVEOS_EV_KEY) {
    auto* state = held(e.code);
    if (!state || e.value < 0 || e.value > (hid ? 2 : 1))
      return kerr(KError::Inval);
    if (e.value == 2 && !(*state & p->bit)) return kerr(KError::Inval);
  } else if (e.type == DAVEOS_EV_ABS) {
    if (e.code > DAVEOS_ABS_Y || e.value < 0 || e.value > 32767)
      return kerr(KError::Inval);
  } else if (e.type == DAVEOS_EV_REL) {
    if (e.code > DAVEOS_REL_Y && e.code != DAVEOS_REL_WHEEL)
      return kerr(KError::Inval);
  } else {
    return kerr(KError::Inval);
  }
  p->generation = source.generation();
  if (!hid || e.value != 2) deliver(p->bit, e.type, e.code, e.value);
  for (unsigned i = 0; i < e.text_len; ++i) {
    const uint8_t byte = e.text[i];
    if (!pty_keyboard_signal(byte)) deliver(p->bit, DAVEOS_EV_KEY, byte, 1);
  }
  return kok();
}

void release(ServiceEndpoint* source) {
  IrqSave lock;
  auto* p = producer(*source);
  if (!p || p->generation != source->generation()) return;
  for (unsigned i = 0; i < 256; ++i)
    if (g_keys[i] & p->bit) deliver(p->bit, DAVEOS_EV_KEY, DAVEOS_KEY_HID(i), 0);
  for (unsigned i = 0; i < 3; ++i)
    if (g_buttons[i] & p->bit) deliver(p->bit, DAVEOS_EV_KEY, DAVEOS_BTN_LEFT + i, 0);
  p->generation = 0;
}
#endif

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
