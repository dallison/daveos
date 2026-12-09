// SPDX-License-Identifier: Apache-2.0

#include "app.h"

#include "log.h"
#include "terminal.h"

#include <errno.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <span>
#include <utility>

namespace dave_terminal {
namespace {

constexpr int kScale = 2;
constexpr int kCellPx = kCell * kScale;
constexpr uint32_t kWinW = 80 * kCellPx + kScrollBarPx;
constexpr uint32_t kWinH = 40 * kCellPx;
constexpr int kMinCols = 20;
constexpr int kMinRows = 5;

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
  const uint32_t stride = kWinW * 4;
  size_t bytes = static_cast<size_t>(stride) * kWinH;
  if (!davewm::make_shm_buffer(shm_name, bytes, &shm_fd, &pixels)) {
    return fail("shm failed");
  }
  // Client owns the lasting map; drop the temporary one from make_shm_buffer.
  ::munmap(pixels, bytes);
  ::close(shm_fd);
  if (!wm_.set_buffer(wid_, shm_name, kWinW, kWinH, stride)) {
    return fail("set_buffer failed");
  }

  const int cols = (static_cast<int>(kWinW) - kScrollBarPx) / kCellPx;
  const int rows = static_cast<int>(kWinH) / kCellPx;
  auto session = Session::start_login_session(cols, rows, user);
  if (!session) {
    return std::unexpected(session.error());
  }
  session_ = std::move(*session);
  log_fmt("dave-terminal: login -f {} started, entering loop", user);

  term_.emplace(cols, rows, kScale, stride, false);
  term_->mark_all();
  pixels = wm_.buffer();
  bytes = static_cast<size_t>(wm_.buffer_stride()) * wm_.buffer_height();
  if (term_->draw(std::span<uint8_t>(pixels, bytes))) {
    (void)wm_.damage_all(wid_);
  }
  return {};
}

bool App::resize_to(uint32_t pixel_w, uint32_t pixel_h) {
  const int cols = std::max(
      kMinCols, (static_cast<int>(pixel_w) - kScrollBarPx) / kCellPx);
  const int rows =
      std::max(kMinRows, static_cast<int>(pixel_h) / kCellPx);
  const uint32_t win_w = static_cast<uint32_t>(cols * kCellPx + kScrollBarPx);
  const uint32_t win_h = static_cast<uint32_t>(rows * kCellPx);
  const uint32_t stride = win_w * 4;
  const size_t bytes = static_cast<size_t>(stride) * win_h;

  // Remap locally first, draw, then notify the compositor so the first paint
  // after resize sees real pixels (not a zeroed buffer).
  if (!wm_.resize_buffer(win_w, win_h, stride)) {
    log_line("dave-terminal: resize_buffer failed");
    return false;
  }
  if (session_ && !session_->set_winsize(cols, rows)) {
    log_line("dave-terminal: TIOCSWINSZ failed");
  }
  if (!term_) {
    term_.emplace(cols, rows, kScale, stride, false);
  } else if (term_->cols() != cols || term_->rows() != rows) {
    term_->resize(cols, rows, stride);
  } else {
    term_->mark_all();
  }
  uint8_t* pixels = wm_.buffer();
  if (pixels == nullptr) {
    return false;
  }
  (void)term_->draw(std::span<uint8_t>(pixels, bytes));
  if (!wm_.attach_buffer(wid_)) {
    log_line("dave-terminal: attach_buffer failed");
    return false;
  }
  (void)wm_.damage_all(wid_);
  log_fmt("dave-terminal: resized to {}x{} ({}x{} cells)", win_w, win_h, cols,
          rows);
  return true;
}

int App::run() {
  uint8_t buf[1024];
  // Frames the compositor has not copied out of the shared buffer yet.
  // Drawing the next one early overwrites the one still on screen, so a
  // flood shows up as a single jump and this window stops updating.
  int acks_owed = 0;
  bool retry = false;
  Terminal::UpdateRect held{};
  for (;;) {
    uint8_t* pixels = wm_.buffer();
    const bool accept_output = acks_owed == 0 && !retry;
    pollfd fds[2] = {
        {wm_.fd(), POLLIN, 0},
        {session_->master_fd(), POLLIN, 0},
    };
    const nfds_t nfds = accept_output ? 2 : 1;
    // Short timeout: also poll-drain the compositor socket even if POLLIN
    // wake is missed (unix-stream poll wake has been unreliable here).
    if (::poll(fds, nfds, 50) < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    // Always drain compositor events — unix-stream POLLIN wake is flaky.
    bool need_draw = false;
    bool saw_key = false;
    {
      davewm::Event ev;
      bool done = false;
      while (wm_.next_event(&ev, false)) {
        if (ev.kind == davewm::Event::Kind::Close) {
          done = true;
          break;
        }
        if (ev.kind == davewm::Event::Kind::DamageDone) {
          if (acks_owed > 0) {
            acks_owed--;
          }
          continue;
        }
        if (ev.kind == davewm::Event::Kind::Resized) {
          if (resize_to(ev.width, ev.height)) {
            acks_owed++;
            retry = false;
          }
          pixels = wm_.buffer();
          continue;
        }
        if (ev.kind == davewm::Event::Kind::Clipboard) {
          if (term_) {
            term_->adopt_clipboard(std::move(ev.message));
          }
          continue;
        }
        if (ev.kind == davewm::Event::Kind::Key && !ev.utf8.empty()) {
          saw_key = true;
          if (!term_) {
            if (!write_all(session_->master_fd(), ev.utf8)) {
              done = true;
              break;
            }
          } else {
            for (unsigned char b : ev.utf8) {
              KeyResult kr = term_->on_key(b);
              if (kr.redraw) {
                need_draw = true;
              }
              if (!kr.forward.empty() &&
                  !write_all(session_->master_fd(), kr.forward)) {
                done = true;
                break;
              }
            }
            if (done) {
              break;
            }
            std::string paste = term_->take_paste();
            if (!paste.empty() &&
                !write_all(session_->master_fd(), paste)) {
              done = true;
              break;
            }
            std::string copied = term_->take_publish();
            if (!copied.empty()) {
              (void)wm_.set_clipboard(copied);
            }
          }
        }
        if (!term_) {
          continue;
        }
        if (ev.kind == davewm::Event::Kind::Button) {
          if (term_->on_pointer(ev.x, ev.y, static_cast<int>(ev.button),
                                ev.pressed)) {
            need_draw = true;
          }
          std::string paste = term_->take_paste();
          if (!paste.empty() &&
              !write_all(session_->master_fd(), paste)) {
            done = true;
            break;
          }
          std::string copied = term_->take_publish();
          if (!copied.empty()) {
            (void)wm_.set_clipboard(copied);
          }
        } else if (ev.kind == davewm::Event::Kind::Motion) {
          if (term_->on_motion(ev.x, ev.y)) {
            need_draw = true;
          }
        }
      }
      if (done) {
        break;
      }
      if (!saw_key && term_) {
        std::string held = term_->flush_key();
        if (!held.empty() && !write_all(session_->master_fd(), held)) {
          break;
        }
      }
    }
    // One chunk, then wait until davewm has copied it. Reading further
    // would replace the pixels the copy is still using.
    if (acks_owed == 0 && !retry && nfds == 2 &&
        (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0 && term_) {
      ssize_t n = ::read(session_->master_fd(), buf, sizeof(buf));
      if (n < 0) {
        if (errno != EINTR && errno != EAGAIN) {
          break;
        }
      } else if (n == 0) {
        break;
      } else {
        term_->feed(std::span<const uint8_t>(buf, static_cast<size_t>(n)));
        std::string reply = term_->take_reply();
        if (!reply.empty() && !write_all(session_->master_fd(), reply)) {
          break;
        }
        need_draw = true;
      }
    }
    if (retry && acks_owed == 0) {
      if (wm_.damage(wid_, held.x, held.y, held.w, held.h)) {
        retry = false;
        acks_owed++;
      }
    } else if (need_draw && acks_owed == 0 && pixels != nullptr && term_) {
      const size_t draw_bytes =
          static_cast<size_t>(wm_.buffer_stride()) * wm_.buffer_height();
      if (term_->draw(std::span<uint8_t>(pixels, draw_bytes))) {
        Terminal::UpdateRect rects[2];
        const int n = term_->take_updates(rects);
        if (n > 0) {
          Terminal::UpdateRect u = rects[0];
          for (int i = 1; i < n; i++) {
            const int x2 = std::max(u.x + u.w, rects[i].x + rects[i].w);
            const int y2 = std::max(u.y + u.h, rects[i].y + rects[i].h);
            u.x = std::min(u.x, rects[i].x);
            u.y = std::min(u.y, rects[i].y);
            u.w = x2 - u.x;
            u.h = y2 - u.y;
          }
          if (wm_.damage(wid_, u.x, u.y, u.w, u.h)) {
            acks_owed++;
          } else {
            held = u;
            retry = true;
          }
        }
      }
    }
  }
  (void)wm_.destroy_window(wid_);
  return 0;
}

}  // namespace dave_terminal
