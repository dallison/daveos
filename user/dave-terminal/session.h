// SPDX-License-Identifier: Apache-2.0
// Pty master + pre-authed login session (/sbin/login -f).

#pragma once

#include "result.h"
#include "unique_fd.h"

#include <sys/types.h>

#include <cstddef>
#include <string_view>

namespace dave_terminal {

[[nodiscard]] bool write_all(int fd, const char* buf, size_t n);
[[nodiscard]] bool write_all(int fd, std::string_view s);

class Session {
 public:
  // Start /sbin/login -f |user| on a new pty (already authenticated by davewm).
  [[nodiscard]] static Result<Session> start_login_session(int cols, int rows,
                                                           std::string_view user);

  Session(Session&& other) noexcept;
  Session& operator=(Session&& other) noexcept;
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  ~Session();

  [[nodiscard]] int master_fd() const { return master_.get(); }
  [[nodiscard]] pid_t child() const { return child_; }

  // Update pty winsize (sends SIGWINCH to the foreground group).
  [[nodiscard]] bool set_winsize(int cols, int rows);
  // Claim or release keyboard job-control for this pty. Ctrl+C then signals
  // the foreground group from the keyboard interrupt.
  [[nodiscard]] bool set_keyboard_focus(bool focused);

 private:
  Session() = default;

  UniqueFd master_;
  pid_t child_ = -1;
};

}  // namespace dave_terminal
