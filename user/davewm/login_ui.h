// SPDX-License-Identifier: Apache-2.0
// Graphical username/password panel for davewm session start.

#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace davewm {

enum class LoginField { User, Password };

class LoginUi {
 public:
  // Paint a centered login panel onto the scene buffer. |caret_on| draws a
  // vertical text caret in the focused field.
  void paint(std::span<uint8_t> pix, uint32_t stride, int sw, int sh,
             bool caret_on) const;

  // Click at screen coords; returns true if the UI should repaint.
  bool on_click(int x, int y, int sw, int sh);

  // True when the pointer is over the username or password field.
  [[nodiscard]] bool over_text_field(int x, int y, int sw, int sh) const;

  // Key input. Sets *authenticated and fills *user_out on success.
  // Returns true if the UI should repaint.
  bool on_key(char c, bool* authenticated, std::string* user_out);

  // Debug helper: set user=root, empty password, attempt submit.
  bool try_root_empty(bool* authenticated, std::string* user_out);

  [[nodiscard]] LoginField focus() const { return focus_; }
  [[nodiscard]] std::string_view error() const { return error_; }

  // Screen rectangle of the insertion caret in the focused field.
  void caret_rect(int sw, int sh, int* x, int* y, int* w, int* h) const;

 private:
  [[nodiscard]] bool submit(bool* authenticated, std::string* user_out);
  void layout(int sw, int sh, int* panel_x, int* panel_y, int* panel_w,
              int* panel_h, int* user_y, int* pass_y) const;

  LoginField focus_ = LoginField::User;
  std::string user_;
  std::string password_;
  std::string error_;
};

[[nodiscard]] bool password_ok(std::string_view user, std::string_view pass);

}  // namespace davewm
