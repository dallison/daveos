// SPDX-License-Identifier: Apache-2.0

#include "app.h"

#include "log.h"
#include "terminal.h"

#include <errno.h>
#include <poll.h>
#include <unistd.h>

#include <cstdio>
#include <span>

namespace dave_terminal {
namespace {

constexpr int kScale = 2;
constexpr int kCellPx = kCell * kScale;
constexpr uint32_t kWinW = 80 * kCellPx;
constexpr uint32_t kWinH = 40 * kCellPx;
constexpr uint32_t kStride = kWinW * 4;

}  // namespace

Status App::init() {
  log_line("dave-terminal: starting");
  const char* user = ::getenv("DAVEWM_USER");
  if (user == nullptr || user[0] == '\0') {
    return fail("DAVEWM_USER not set (launch from davewm after login)");
  }

  if (!wm_.connect("dave-terminal")) {
    return fail("cannot connect to davewm");
  }
  log_line("dave-terminal: connected");

  char title[80];
  std::snprintf(title, sizeof(title), "Terminal - %s", user);
  wid_ = wm_.create_window(title, kWinW, kWinH);
  if (wid_ == 0) {
    return fail("create_window failed");
  }
  log_fmt("dave-terminal: window id={} user={}", wid_, user);

  char shm_name[64];
  std::snprintf(shm_name, sizeof(shm_name), "/davewm-term-%u", wid_);
  int shm_fd = -1;
  uint8_t* pixels = nullptr;
  size_t bytes = static_cast<size_t>(kStride) * kWinH;
  if (!davewm::make_shm_buffer(shm_name, bytes, &shm_fd, &pixels)) {
    return fail("shm failed");
  }
  if (!wm_.set_buffer(wid_, shm_name, kWinW, kWinH, kStride)) {
    return fail("set_buffer failed");
  }

  const int cols = static_cast<int>(kWinW) / kCellPx;
  const int rows = static_cast<int>(kWinH) / kCellPx;
  auto session = Session::start_login_session(cols, rows, user);
  if (!session) {
    return std::unexpected(session.error());
  }
  session_ = std::move(*session);
  log_fmt("dave-terminal: login -f {} started, entering loop", user);

  term_.emplace(cols, rows, kScale, kStride, false);
  term_->mark_all();
  if (term_->draw(std::span<uint8_t>(pixels, bytes))) {
    (void)wm_.damage_all(wid_);
  }
  return {};
}

int App::run() {
  uint8_t* pixels = wm_.buffer();
  const size_t bytes =
      static_cast<size_t>(wm_.buffer_stride()) * wm_.buffer_height();
  uint8_t buf[1024];
  for (;;) {
    pollfd fds[2] = {
        {wm_.fd(), POLLIN, 0},
        {session_->master_fd(), POLLIN, 0},
    };
    // Short timeout: also poll-drain the compositor socket even if POLLIN
    // wake is missed (unix-stream poll wake has been unreliable here).
    if (::poll(fds, 2, 50) < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    // Always drain compositor events — unix-stream POLLIN wake is flaky.
    {
      davewm::Event ev;
      bool done = false;
      while (wm_.next_event(&ev, false)) {
        if (ev.kind == davewm::Event::Kind::Close) {
          done = true;
          break;
        }
        if (ev.kind == davewm::Event::Kind::Key && !ev.utf8.empty()) {
          if (!write_all(session_->master_fd(), ev.utf8)) {
            done = true;
            break;
          }
        }
      }
      if (done) {
        break;
      }
    }
    if (fds[1].revents != 0) {
      ssize_t n = ::read(session_->master_fd(), buf, sizeof(buf));
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN) {
          continue;
        }
        break;
      }
      if (n == 0) {
        break;
      }
      term_->feed(std::span<const uint8_t>(buf, static_cast<size_t>(n)));
      std::string reply = term_->take_reply();
      if (!reply.empty() && !write_all(session_->master_fd(), reply)) {
        break;
      }
      if (term_->draw(std::span<uint8_t>(pixels, bytes))) {
        (void)wm_.damage_all(wid_);
      }
    }
  }
  (void)wm_.destroy_window(wid_);
  return 0;
}

}  // namespace dave_terminal
