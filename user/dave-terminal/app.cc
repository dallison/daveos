// SPDX-License-Identifier: Apache-2.0

#include "app.h"

#include "log.h"
#include "terminal.h"

#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <span>
#include <utility>
#include <vector>

namespace dave_terminal {
namespace {

constexpr int kCols = 80;
constexpr int kRows = 40;
constexpr int kMinCols = 20;
constexpr int kMinRows = 5;
constexpr int kMaxScale = 4;
// Title bar plus the dock, so a larger font does not run off the screen.
constexpr int kChrome = 24 + 72;

bool scale_fits(int scale, uint32_t screen_w, uint32_t screen_h, int cols,
                int rows) {
  const uint32_t w =
      static_cast<uint32_t>(cols * kFontW * scale + kScrollBarPx);
  const uint32_t h =
      static_cast<uint32_t>(rows * kFontH * scale + kChrome);
  if (screen_w != 0 && w > screen_w) {
    return false;
  }
  if (screen_h != 0 && h > screen_h) {
    return false;
  }
  return true;
}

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

  // Prefer the doubled bitmap so the glyphs stay easy to read. Drop a
  // few rows when 80x40 at that size would pass the dock.
  scale_ = 2;
  int rows_pref = kRows;
  const uint32_t sw = wm_.screen_width();
  const uint32_t sh = wm_.screen_height();
  if (!scale_fits(scale_, sw, sh, kCols, rows_pref)) {
    while (rows_pref > kMinRows &&
           !scale_fits(scale_, sw, sh, kCols, rows_pref)) {
      rows_pref--;
    }
    if (!scale_fits(scale_, sw, sh, kCols, rows_pref)) {
      scale_ = 1;
      rows_pref = kRows;
    }
  }
  const uint32_t win_w =
      static_cast<uint32_t>(kCols * kFontW * scale_ + kScrollBarPx);
  const uint32_t win_h = static_cast<uint32_t>(rows_pref * kFontH * scale_);
  char title[80];
  std::snprintf(title, sizeof(title), "Terminal - %s", user);
  wid_ = wm_.create_window(title, win_w, win_h);
  if (wid_ == 0) {
    return fail("create_window failed");
  }
  log_fmt("dave-terminal: window id={} user={}", wid_, user);

  char shm_name[64];
  std::snprintf(shm_name, sizeof(shm_name), "/davewm-term-%u", wid_);
  int shm_fd = -1;
  uint8_t* pixels = nullptr;
  const uint32_t stride = win_w * 4;
  size_t bytes = static_cast<size_t>(stride) * win_h;
  if (!davewm::make_shm_buffer(shm_name, bytes, &shm_fd, &pixels)) {
    return fail("shm failed");
  }
  // Client owns the lasting map; drop the temporary one from make_shm_buffer.
  ::munmap(pixels, bytes);
  ::close(shm_fd);
  if (!wm_.set_buffer(wid_, shm_name, win_w, win_h, stride)) {
    return fail("set_buffer failed");
  }

  const int cols = (static_cast<int>(win_w) - kScrollBarPx) / (kFontW * scale_);
  const int rows = static_cast<int>(win_h) / (kFontH * scale_);
  auto session = Session::start_login_session(cols, rows, user);
  if (!session) {
    return std::unexpected(session.error());
  }
  session_ = std::move(*session);
  (void)session_->set_keyboard_focus(true);
  log_fmt("dave-terminal: login -f {} started, entering loop", user);

  term_.emplace(cols, rows, scale_, stride, false);
  term_->mark_all();
  pixels = wm_.buffer();
  bytes = static_cast<size_t>(wm_.buffer_stride()) * wm_.buffer_height();
  if (term_->draw(std::span<uint8_t>(pixels, bytes))) {
    (void)wm_.damage_all(wid_);
  }
  return {};
}

bool App::change_scale(int delta) {
  if (!term_ || delta == 0) {
    return false;
  }
  int next = scale_ + delta;
  if (next < 1) {
    next = 1;
  }
  if (next > kMaxScale) {
    next = kMaxScale;
  }
  if (next == scale_) {
    return false;
  }
  const int cols = term_->cols();
  const int rows = term_->rows();
  if (!scale_fits(next, wm_.screen_width(), wm_.screen_height(), cols, rows)) {
    return false;
  }
  const uint32_t win_w =
      static_cast<uint32_t>(cols * kFontW * next + kScrollBarPx);
  const uint32_t win_h = static_cast<uint32_t>(rows * kFontH * next);
  const uint32_t stride = win_w * 4;
  if (!wm_.resize_buffer(win_w, win_h, stride)) {
    log_line("dave-terminal: font resize failed");
    return false;
  }
  scale_ = next;
  term_->set_scale(next);
  term_->resize(cols, rows, stride);
  uint8_t* pixels = wm_.buffer();
  if (pixels == nullptr) {
    return false;
  }
  const size_t bytes = static_cast<size_t>(stride) * win_h;
  (void)term_->draw(std::span<uint8_t>(pixels, bytes));
  if (!wm_.attach_buffer(wid_)) {
    log_line("dave-terminal: attach_buffer failed");
    return false;
  }
  (void)wm_.damage_all(wid_);
  log_fmt("dave-terminal: font scale {}", next);
  return true;
}

bool App::resize_to(uint32_t pixel_w, uint32_t pixel_h) {
  const int cw = kFontW * scale_;
  const int ch = kFontH * scale_;
  const int cols = std::max(kMinCols, (static_cast<int>(pixel_w) - kScrollBarPx) / cw);
  const int rows = std::max(kMinRows, static_cast<int>(pixel_h) / ch);
  const uint32_t win_w = static_cast<uint32_t>(cols * cw + kScrollBarPx);
  const uint32_t win_h = static_cast<uint32_t>(rows * ch);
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
    term_.emplace(cols, rows, scale_, stride, false);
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
  // Pty bytes past this frame's scroll budget wait here so the shell is
  // not stuck behind a full-grid repaint.
  std::vector<uint8_t> unread;
  int acks_owed = 0;
  bool retry = false;
  int wait_polls = 0;
  int fail_polls = 0;
  Terminal::UpdateRect held{};
  for (;;) {
    uint8_t* pixels = wm_.buffer();
    // A publish that did not land is retried before the next draw. An ack
    // that never arrives used to leave this window waiting forever.
    if (acks_owed > 0) {
      wait_polls++;
      if (wait_polls >= 30) {
        acks_owed = 0;
        retry = true;
        wait_polls = 0;
      }
    } else {
      wait_polls = 0;
    }
    const bool accept_output = acks_owed == 0 && !retry;
    pollfd fds[2] = {
        {wm_.fd(), POLLIN, 0},
        {session_->master_fd(), POLLIN, 0},
    };
    const nfds_t nfds = accept_output && unread.empty() ? 2 : 1;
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
        if (ev.kind == davewm::Event::Kind::Focus) {
          if (session_) {
            (void)session_->set_keyboard_focus(ev.focused);
          }
          continue;
        }
        if (ev.kind == davewm::Event::Kind::Close) {
          done = true;
          break;
        }
        if (ev.kind == davewm::Event::Kind::DamageDone) {
          if (acks_owed > 0) {
            acks_owed--;
          }
          if (acks_owed == 0) {
            wait_polls = 0;
          }
          continue;
        }
        if (ev.kind == davewm::Event::Kind::Resized) {
          if (resize_to(ev.width, ev.height)) {
            acks_owed++;
            retry = false;
            wait_polls = 0;
            held = {0, 0, static_cast<int>(wm_.buffer_width()),
                    static_cast<int>(wm_.buffer_height())};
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
              if (kr.font_delta != 0 && acks_owed == 0) {
                if (change_scale(kr.font_delta)) {
                  acks_owed++;
                  retry = false;
                  wait_polls = 0;
                  pixels = wm_.buffer();
                  held = {0, 0, static_cast<int>(wm_.buffer_width()),
                          static_cast<int>(wm_.buffer_height())};
                }
              }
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
    // One scroll budget, then wait until davewm has copied it. Reading
    // further would replace the pixels the copy is still using. Bytes past
    // the budget stay in |unread| so a screenful of short lines does not
    // force a full-grid repaint.
    if (acks_owed == 0 && !retry && nfds == 2 &&
        (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0 && term_) {
      ssize_t n = ::read(session_->master_fd(), buf, sizeof(buf));
      if (n < 0) {
        if (errno != EINTR && errno != EAGAIN) {
          break;
        }
      } else if (n == 0 && unread.empty()) {
        break;
      } else if (n > 0) {
        unread.insert(unread.end(), buf, buf + n);
      }
    }
    if (acks_owed == 0 && !retry && !unread.empty() && term_) {
      int pending = term_->pending_scroll();
      int room = term_->rows() - 1 - (pending > 0 ? pending : 0);
      if (room < 1) {
        room = 1;
      }
      const size_t took = term_->feed(std::span<const uint8_t>(unread), room);
      if (took > 0) {
        unread.erase(unread.begin(),
                     unread.begin() + static_cast<std::ptrdiff_t>(took));
        std::string reply = term_->take_reply();
        if (!reply.empty() && !write_all(session_->master_fd(), reply)) {
          break;
        }
        need_draw = true;
      }
    }
    if (need_draw && acks_owed == 0 && pixels != nullptr && term_) {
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
          held = u;
          if (wm_.damage(wid_, u.x, u.y, u.w, u.h)) {
            acks_owed++;
            retry = false;
            wait_polls = 0;
            fail_polls = 0;
          } else {
            retry = true;
          }
        }
      }
    } else if (retry && acks_owed == 0) {
      if (wm_.damage(wid_, held.x, held.y, held.w, held.h)) {
        retry = false;
        fail_polls = 0;
        acks_owed++;
        wait_polls = 0;
      } else if (++fail_polls >= 10) {
        // This window's publish is not landing. Keep reading the pty so
        // the shell can finish; the next successful damage catches up.
        retry = false;
        fail_polls = 0;
      }
    }
  }
  (void)wm_.destroy_window(wid_);
  return 0;
}

}  // namespace dave_terminal
