// SPDX-License-Identifier: Apache-2.0

#include "input.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>

namespace davewm {

std::optional<InputDevice> InputDevice::open() {
  UniqueFd fd(::open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC));
  if (!fd) {
    return std::nullopt;
  }
  InputDevice d;
  d.fd_ = std::move(fd);
  return d;
}

void InputDevice::drain(int screen_w, int screen_h, PointerState& ptr,
                        InputHandler& handler) {
  DaveosInputEvent evs[64];
  for (;;) {
    ssize_t r = ::read(fd_.get(), evs, sizeof(evs));
    if (r <= 0) {
      break;
    }
    // Keep the arrow tip's white interior visible at the right and bottom
    // edges (like macOS) instead of clipping everything except the 1px black
    // outline off-screen.
    const int max_x = std::max(0, screen_w - 6);
    const int max_y = std::max(0, screen_h - 8);
    const int ptr_scale = screen_w > 2000 ? 2 : 1;
    const size_t count = static_cast<size_t>(r) / sizeof(DaveosInputEvent);
    for (size_t i = 0; i < count; i++) {
      const DaveosInputEvent& ev = evs[i];
      if (ev.type == DAVEOS_EV_REL && ev.code == DAVEOS_REL_X) {
        ptr.x = std::clamp(ptr.x + ev.value * ptr_scale, 0, max_x);
        ptr.moved = true;
      } else if (ev.type == DAVEOS_EV_REL && ev.code == DAVEOS_REL_Y) {
        ptr.y = std::clamp(ptr.y + ev.value * ptr_scale, 0, max_y);
        ptr.moved = true;
      } else if (ev.type == DAVEOS_EV_ABS && ev.code == DAVEOS_ABS_X) {
        ptr.x = std::clamp(ev.value * max_x / 32767, 0, max_x);
        ptr.moved = true;
      } else if (ev.type == DAVEOS_EV_ABS && ev.code == DAVEOS_ABS_Y) {
        ptr.y = std::clamp(ev.value * max_y / 32767, 0, max_y);
        ptr.moved = true;
      } else if (ev.type == DAVEOS_EV_REL && ev.code == DAVEOS_REL_WHEEL) {
        if (ev.value != 0) {
          handler.on_wheel(ev.value);
        }
      } else if (ev.type == DAVEOS_EV_KEY &&
                 (ev.code == DAVEOS_BTN_LEFT || ev.code == DAVEOS_BTN_MIDDLE ||
                  ev.code == DAVEOS_BTN_RIGHT)) {
        int button = 1;
        if (ev.code == DAVEOS_BTN_MIDDLE) {
          button = 2;
        } else if (ev.code == DAVEOS_BTN_RIGHT) {
          button = 3;
        }
        handler.on_button(button, ev.value != 0);
      } else if (ev.type == DAVEOS_EV_KEY && DAVEOS_KEY_IS_HID(ev.code)) {
        handler.on_hid_key(DAVEOS_KEY_HID_USAGE(ev.code), ev.value != 0);
      } else if (ev.type == DAVEOS_EV_KEY && ev.code < 256 && ev.value != 0) {
        handler.on_key(static_cast<char>(ev.code));
      }
    }
  }
}

ChordResult KeyChord::feed(char c) {
  if (c == 0x1b) {
    saw_esc_ = true;
    return {};
  }
  if (saw_esc_) {
    saw_esc_ = false;
    if (c == 'n' || c == 'N' || c == 't' || c == 'T') {
      return {ChordAction::Spawn, 0, false};
    }
    if (c == '\t') {
      return {ChordAction::Cycle, 0, false};
    }
    if (c == 0x04) {
      return {ChordAction::Close, 0, false};
    }
    return {ChordAction::Forward, c, true};
  }
  if (c == 0x0e) {
    return {ChordAction::Spawn, 0, false};
  }
  return {ChordAction::Forward, c, false};
}

}  // namespace davewm
