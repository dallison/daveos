// SPDX-License-Identifier: Apache-2.0
// /dev/input/event0 reader and pointer/key translation.

#pragma once

#include "unique_fd.h"

#include "draw.h"
#include "input_abi.h"

#include <cstdint>
#include <optional>

namespace davewm {

constexpr int kPtrScale = 4;

struct PointerState {
  int x = 100;
  int y = 100;
  int cursor_x = -1;
  int cursor_y = -1;
  int cursor_w = 0;
  int cursor_h = 0;
  int painted_x = -1;
  int painted_y = -1;
  CursorKind cursor_kind = CursorKind::Arrow;
  bool moved = false;
  bool btn_left = false;
  bool dragging = false;
  int drag_off_x = 0;
  int drag_off_y = 0;
  bool resizing = false;
  int resize_origin_x = 0;
  int resize_origin_y = 0;
  uint32_t resize_start_w = 0;
  uint32_t resize_start_h = 0;
  // Left press target, stable across focus changes and stack reordering.
  uint32_t capture_id = 0;
};

// Avoid std::function here: DaveCC currently mis-orders two distinct
// std::function& parameters at the call site (invoke pointer ends up null).
class InputHandler {
 public:
  virtual ~InputHandler() = default;
  // |button| is 1 left, 2 middle, 3 right.
  virtual void on_button(int button, bool pressed) = 0;
  virtual void on_key(char c) = 0;
  // USB HID usage. |pressed| is false on release. Text clients ignore these.
  virtual void on_hid_key(uint16_t usage, bool pressed) {
    (void)usage;
    (void)pressed;
  }
  // |delta| is the REL_WHEEL notches. Positive is away from the user.
  virtual void on_wheel(int delta) = 0;
};

class InputDevice {
 public:
  [[nodiscard]] static std::optional<InputDevice> open();

  [[nodiscard]] int fd() const { return fd_.get(); }

  void drain(int screen_w, int screen_h, PointerState& ptr, InputHandler& handler);

 private:
  UniqueFd fd_;
};

enum class ChordAction { None, Spawn, Cycle, Close, Forward };

struct ChordResult {
  ChordAction action = ChordAction::None;
  char forward = 0;
  bool prefix_esc = false;  // send ESC before |forward|
};

class KeyChord {
 public:
  // Interpret compositor hotkeys; Forward carries the byte to send to the
  // focused client (and may emit a prior ESC when leaving an escape sequence).
  [[nodiscard]] ChordResult feed(char c);

 private:
  bool saw_esc_ = false;
};

}  // namespace davewm
