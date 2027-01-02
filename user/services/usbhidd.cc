// One USB boot keyboard and one relative mouse or QEMU absolute tablet.
// usbd owns both claims; we own report history and software repeat.
#include "hid_text.h"
#include "input_abi.h"
#include "service.h"
#include "usb_peer.h"

#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {

using daveos::service::kEndpointFd;
usb::Message msg;

void begin(usb::Op op) {
  // No outgoing data. Avoid clearing the entire bulk buffer per poll.
  memset(static_cast<void*>(&msg), 0, offsetof(usb::Message, data));
  msg.version = usb::kVersion;
  msg.op = op;
}

bool emit(uint16_t type, uint16_t code, int32_t value, uint8_t mods = 0) {
  DaveosServiceInput event{};
  event.type = type;
  event.code = code;
  event.value = value;
  if (type == DAVEOS_EV_KEY && DAVEOS_KEY_IS_HID(code) && value) {
    event.text_len = HidText::translate(DAVEOS_KEY_HID_USAGE(code), mods, event.text);
  }
  return syscall(SYS_ioctl, kEndpointFd,
                 static_cast<long>(DAVEOS_SERVICE_IOC_INPUT_EVENT), &event) == 0;
}

struct Interface {
  uint64_t token = 0;
  uint64_t retry_at = 0;
  uint8_t kind = 0;
};

struct Keyboard : Interface {
  static constexpr uint8_t request = usb::kKeyboard;
  uint8_t mods = 0, keys[6]{}, repeating = 0;
  uint64_t repeat_at = 0;

  static bool contains(const uint8_t* usages, uint8_t key) {
    for (unsigned i = 0; i < 6; ++i)
      if (usages[i] == key) return true;
    return false;
  }

  bool report(const uint8_t* data, uint32_t size) {
    // Boot format: modifiers, reserved, six unordered usages. Error
    // usages (rollover/POST/undefined) must not leave a repeating key.
    uint8_t next[6]{};
    const uint8_t modifiers = size == 8 ? data[0] : 0;
    if (size == 8) {
      for (unsigned i = 0; i < 6; ++i) {
        const uint8_t key = data[i + 2];
        if (key >= 4 && key < 0xe0 && !contains(next, key)) next[i] = key;
      }
    }
    for (unsigned i = 0; i < 8; ++i) {
      const unsigned bit = 1u << i;
      if (((mods ^ modifiers) & bit) &&
          !emit(DAVEOS_EV_KEY, DAVEOS_KEY_HID(0xe0 + i), (modifiers & bit) != 0))
        return false;
    }
    mods = modifiers;
    for (uint8_t key : keys) {
      if (!key || contains(next, key)) continue;
      if (!emit(DAVEOS_EV_KEY, DAVEOS_KEY_HID(key), 0)) return false;
      if (repeating == key) repeating = 0;
    }
    for (uint8_t key : next) {
      if (!key || contains(keys, key)) continue;
      if (!emit(DAVEOS_EV_KEY, DAVEOS_KEY_HID(key), 1, mods)) return false;
      repeating = key;
      repeat_at = usb::now_ms() + 400;
    }
    memcpy(keys, next, sizeof(keys));
    return true;
  }

  bool release() { return report(nullptr, 0); }

  // Only repeat after draining all queued reports, including any key-up.
  bool idle() {
    const auto now = usb::now_ms();
    if (!repeating || now < repeat_at) return true;
    repeat_at = now + 40;
    return emit(DAVEOS_EV_KEY, DAVEOS_KEY_HID(repeating), 2, mods);
  }
};

struct Pointer : Interface {
  static constexpr uint8_t request = usb::kMouse;
  uint8_t buttons = 0;
  int x = -1, y = -1;

  bool set_buttons(uint8_t next) {
    for (unsigned i = 0; i < 3; ++i) {
      const unsigned bit = 1u << i;
      if (((buttons ^ next) & bit) &&
          !emit(DAVEOS_EV_KEY, DAVEOS_BTN_LEFT + i, (next & bit) != 0))
        return false;
    }
    buttons = next;
    return true;
  }

  bool release() {
    x = y = -1;
    return set_buttons(0);
  }

  bool idle() const { return true; }

  bool report(const uint8_t* data, uint32_t size) {
    int wheel = 0;
    if (kind == usb::kTablet) {
      if (size < 5) return release();
      const int ax = data[1] | (data[2] << 8);
      const int ay = data[3] | (data[4] << 8);
      if (ax > 32767 || ay > 32767) return release();
      if (!set_buttons(data[0])) return false;
      if (ax != x && !emit(DAVEOS_EV_ABS, DAVEOS_ABS_X, ax)) return false;
      if (ay != y && !emit(DAVEOS_EV_ABS, DAVEOS_ABS_Y, ay)) return false;
      x = ax;
      y = ay;
      if (size >= 6) wheel = static_cast<int8_t>(data[5]);
    } else {
      if (size < 3) return release();
      // Some wheel mice prefix report ID 1. Do not mistake a left
      // click in a three- or four-byte boot-shaped report for an ID.
      if (size >= 5 && data[0] == 1 && !(data[1] & 0xf8)) {
        ++data;
        --size;
      }
      if (!set_buttons(data[0])) return false;
      const int dx = static_cast<int8_t>(data[1]);
      const int dy = static_cast<int8_t>(data[2]);
      if (dx && !emit(DAVEOS_EV_REL, DAVEOS_REL_X, dx)) return false;
      if (dy && !emit(DAVEOS_EV_REL, DAVEOS_REL_Y, dy)) return false;
      if (size >= 4) wheel = static_cast<int8_t>(data[3]);
    }
    return !wheel || emit(DAVEOS_EV_REL, DAVEOS_REL_WHEEL, wheel);
  }
};

class Hid {
 public:
  explicit Hid(int fd) : bus_(fd, DAVEOS_SERVICE_CLASS_USB_BUS) {}

  bool tick() {
    const auto generation = bus_.refresh() ? bus_.generation() : 0;
    if (generation != generation_) {
      if (!keyboard_.release() || !pointer_.release()) return false;
      keyboard_.token = pointer_.token = 0;
      keyboard_.retry_at = pointer_.retry_at = 0;
      generation_ = generation;
    }
    return !generation_ || (pump(keyboard_) && pump(pointer_));
  }

  int interval() const { return keyboard_.token || pointer_.token ? 8 : 100; }

 private:
  bool current() {
    return bus_.refresh() && generation_ == bus_.generation();
  }

  template <class Device>
  bool pump(Device& device) {
    if (!device.token) {
      if (usb::now_ms() < device.retry_at || !current()) return true;
      device.retry_at = usb::now_ms() + 250;
      begin(usb::Op::Claim);
      msg.kind = Device::request;
      if (bus_.call(msg) || !current() || !msg.token) return true;
      if (msg.kind != Device::request &&
          !(Device::request == usb::kMouse && msg.kind == usb::kTablet)) return true;
      device.kind = msg.kind;
      device.token = msg.token;
      // StageZero forwards individual pipe reads as separate log records.
      const char* ready = msg.kind == usb::kKeyboard ? "usbhidd: keyboard ready\n" :
                          msg.kind == usb::kTablet ? "usbhidd: tablet ready\n" :
                                                     "usbhidd: mouse ready\n";
      (void)!write(STDERR_FILENO, ready, strlen(ready));
    }
    // Bound the drain so continuous motion cannot starve keyboard input.
    for (unsigned i = 0; i < 8; ++i) {
      if (!current()) return disconnect(device);
      begin(usb::Op::Report);
      msg.token = device.token;
      const int rc = bus_.call(msg);
      if (!current() || (rc && rc != -EAGAIN)) return disconnect(device);
      if (rc == -EAGAIN) return device.idle();
      if (!device.report(msg.data, msg.size)) return false;
    }
    return true;
  }

  template <class Device>
  bool disconnect(Device& device) {
    device.token = 0;
    device.retry_at = usb::now_ms() + 100;
    return device.release();
  }

  usb::Peer bus_;
  uint64_t generation_ = 0;
  Keyboard keyboard_;
  Pointer pointer_;
};

}  // namespace

int main() {
  daveos::service::Endpoint ep(kEndpointFd);
  if (!ep.ok() || ep.is_pipe()) return 1;
  Hid hid(ep.fd());
  daveos::service::notify_ready();
  pollfd endpoint{ep.fd(), 0, 0};
  while (hid.tick()) {
    const int rc = poll(&endpoint, 1, hid.interval());
    if (rc > 0) return 0;
    if (rc < 0 && errno != EINTR) return 1;
  }
  return 1;  // Closing the endpoint releases even partially emitted reports.
}
