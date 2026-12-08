// SPDX-License-Identifier: Apache-2.0

#include "compositor.h"

#include "draw.h"
#include "log.h"
#include "protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

namespace davewm {
namespace {

constexpr uint32_t kDesktopBg = 0x00101828;
constexpr uint32_t kMenuBg = 0x00202838;
constexpr uint32_t kMenuBtn = 0x00384858;
constexpr uint32_t kTitleBg = 0x00304868;
constexpr uint32_t kCloseBg = 0x00c04040;
constexpr uint32_t kMinimizeBg = 0x00c0a040;
constexpr uint32_t kWhite = 0x00ffffff;
constexpr uint32_t kGrey = 0x00e0e0e0;
constexpr uint32_t kHint = 0x00a0a8b0;
constexpr uint32_t kTaskFocus = 0x00a0e080;

}  // namespace

Result<Compositor> Compositor::create() {
  auto fb = Framebuffer::open();
  if (!fb) {
    return std::unexpected(fb.error());
  }
  auto server = Server::listen_at();
  if (!server) {
    return std::unexpected(server.error());
  }
  auto input = InputDevice::open();
  if (!input) {
    log_line("davewm: open /dev/input/event0 failed");
  }
  return Compositor(std::move(*fb), std::move(*server), std::move(input));
}

Compositor::Compositor(Framebuffer fb, Server server,
                       std::optional<InputDevice> input)
    : fb_(std::move(fb)),
      server_(std::move(server)),
      input_(std::move(input)) {}

void Compositor::complete_login(std::string user) {
  session_user_ = std::move(user);
  log_fmt("davewm: session user={}", session_user_);
  need_full_paint_ = true;
  spawn_terminal();
}

void Compositor::dock_icon_rect(int index, int /*sw*/, int sh, int* x,
                                int* y) const {
  const int dock_y = sh - kDockH;
  *x = kDockPad + index * (kDockIcon + kDockPad);
  *y = dock_y + (kDockH - kDockIcon) / 2;
}

void Compositor::start_menu_rect(int /*sw*/, int sh, int* x, int* y, int* w,
                                 int* h) const {
  *w = kStartMenuW;
  *h = kStartMenuRowH * kStartMenuRows + 8;
  *x = kDockPad;
  *y = sh - kDockH - *h - 4;
}

bool Compositor::hit_dock_icon(int index, int px, int py, int sw,
                               int sh) const {
  int ix = 0, iy = 0;
  dock_icon_rect(index, sw, sh, &ix, &iy);
  return px >= ix && px < ix + kDockIcon && py >= iy && py < iy + kDockIcon;
}

void Compositor::task_icon_rect(size_t win_idx, int sw, int sh, int* x,
                                int* y) const {
  const int n = static_cast<int>(windows_.size());
  const int i = static_cast<int>(win_idx);
  const int user_w =
      8 + static_cast<int>(session_user_.size()) * 16 + kDockPad;
  const int dock_y = sh - kDockH;
  *y = dock_y + (kDockH - kDockIcon) / 2;
  // Left-to-right in stacking order; newest (top) sits next to the username.
  *x = sw - user_w - (n - i) * (kDockIcon + kDockPad);
}

std::optional<size_t> Compositor::hit_task_icon(int px, int py, int sw,
                                                int sh) const {
  for (size_t i = 0; i < windows_.size(); i++) {
    int ix = 0, iy = 0;
    task_icon_rect(i, sw, sh, &ix, &iy);
    if (px >= ix && px < ix + kDockIcon && py >= iy && py < iy + kDockIcon) {
      return i;
    }
  }
  return std::nullopt;
}

void Compositor::run_power_command(const char* path) {
  log_fmt("davewm: exec {}", path);
  const pid_t p = fork();
  if (p < 0) {
    log_line("davewm: fork failed for power command");
    return;
  }
  if (p == 0) {
    for (int fd = 3; fd < 64; fd++) {
      close(fd);
    }
    char* argv[] = {const_cast<char*>(path), nullptr};
    execv(path, argv);
    _exit(127);
  }
}

void Compositor::spawn_terminal() {
  if (!logged_in()) {
    return;
  }
  start_menu_open_ = false;
  log_fmt("davewm: spawning /bin/dave-terminal as {}", session_user_);
  const pid_t p = fork();
  if (p < 0) {
    log_line("davewm: fork failed for dave-terminal");
    return;
  }
  if (p == 0) {
    for (int fd = 3; fd < 64; fd++) {
      close(fd);
    }
    setenv("DAVEWM_USER", session_user_.c_str(), 1);
    char* argv[] = {const_cast<char*>("/bin/dave-terminal"), nullptr};
    execv(argv[0], argv);
    int lfd =
        open("/tmp/dave-terminal.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (lfd >= 0) {
      const char msg[] = "exec /bin/dave-terminal failed\n";
      (void)write(lfd, msg, sizeof(msg) - 1);
      close(lfd);
    }
    _exit(127);
  }
  log_fmt("davewm: forked dave-terminal pid {}", static_cast<int>(p));
}

std::optional<size_t> Compositor::find_window_at(int x, int y) const {
  for (int i = static_cast<int>(windows_.size()) - 1; i >= 0; i--) {
    const Window& w = windows_[static_cast<size_t>(i)];
    if (!w.minimized && w.contains(x, y)) {
      return static_cast<size_t>(i);
    }
  }
  return std::nullopt;
}

std::optional<size_t> Compositor::find_visible_focus() const {
  for (int i = static_cast<int>(windows_.size()) - 1; i >= 0; i--) {
    if (!windows_[static_cast<size_t>(i)].minimized) {
      return static_cast<size_t>(i);
    }
  }
  return std::nullopt;
}

void Compositor::raise_focus(size_t idx) {
  if (idx >= windows_.size()) {
    return;
  }
  if (focus_ && *focus_ < windows_.size()) {
    davewm::phaser::ServerMessage msg;
    auto* f = msg.mutable_focus();
    f->set_window_id(windows_[*focus_].id);
    f->set_focused(false);
    (void)send_frame(windows_[*focus_].client_fd, msg);
  }
  Window w = std::move(windows_[idx]);
  windows_.erase(windows_.begin() + static_cast<long>(idx));
  windows_.push_back(std::move(w));
  focus_ = windows_.size() - 1;
  davewm::phaser::ServerMessage msg;
  auto* f = msg.mutable_focus();
  f->set_window_id(windows_.back().id);
  f->set_focused(true);
  (void)send_frame(windows_.back().client_fd, msg);
  need_full_paint_ = true;
}

void Compositor::destroy_at(size_t idx) {
  if (idx >= windows_.size()) {
    return;
  }
  Window& w = windows_[idx];
  davewm::phaser::ServerMessage msg;
  msg.mutable_close()->set_window_id(w.id);
  (void)send_frame(w.client_fd, msg);
  windows_.erase(windows_.begin() + static_cast<long>(idx));
  if (focus_ && *focus_ == idx) {
    focus_ = find_visible_focus();
  } else if (focus_ && *focus_ > idx) {
    --*focus_;
  }
}

void Compositor::minimize_at(size_t idx) {
  if (idx >= windows_.size()) {
    return;
  }
  Window& w = windows_[idx];
  if (w.minimized) {
    return;
  }
  w.minimized = true;
  log_fmt("davewm: minimize id={} at {},{}", w.id, w.x, w.y);
  if (focus_ && *focus_ == idx) {
    davewm::phaser::ServerMessage msg;
    auto* f = msg.mutable_focus();
    f->set_window_id(w.id);
    f->set_focused(false);
    (void)send_frame(w.client_fd, msg);
    focus_ = find_visible_focus();
    if (focus_) {
      davewm::phaser::ServerMessage on;
      auto* fo = on.mutable_focus();
      fo->set_window_id(windows_[*focus_].id);
      fo->set_focused(true);
      (void)send_frame(windows_[*focus_].client_fd, on);
    }
  }
  need_full_paint_ = true;
}

void Compositor::restore_at(size_t idx) {
  if (idx >= windows_.size()) {
    return;
  }
  Window& w = windows_[idx];
  if (w.minimized) {
    log_fmt("davewm: restore id={} at {},{}", w.id, w.x, w.y);
    w.minimized = false;
  }
  raise_focus(idx);
  need_full_paint_ = true;
}

bool Compositor::send_key_byte(char c) {
  if (!focus_ || *focus_ >= windows_.size()) {
    return false;
  }
  Window& w = windows_[*focus_];
  if (w.minimized) {
    return false;
  }
  davewm::phaser::ServerMessage msg;
  auto* k = msg.mutable_key();
  k->set_window_id(w.id);
  k->set_code(static_cast<uint32_t>(static_cast<unsigned char>(c)));
  return send_frame(w.client_fd, msg);
}

void Compositor::on_key(char c) {
  if (!logged_in()) {
    bool ok = false;
    std::string user;
    if (login_.on_key(c, &ok, &user)) {
      need_full_paint_ = true;
    }
    if (ok) {
      complete_login(std::move(user));
    }
    return;
  }
  if (start_menu_open_ && c == 0x1b) {
    start_menu_open_ = false;
    need_full_paint_ = true;
    return;
  }
  const ChordResult r = chords_.feed(c);
  switch (r.action) {
    case ChordAction::Spawn:
      spawn_terminal();
      break;
    case ChordAction::Cycle:
      if (!windows_.empty()) {
        size_t cur = focus_.value_or(windows_.size() - 1);
        for (size_t n = 0; n < windows_.size(); n++) {
          cur = (cur + 1) % windows_.size();
          if (!windows_[cur].minimized) {
            raise_focus(cur);
            need_full_paint_ = true;
            break;
          }
        }
      }
      break;
    case ChordAction::Close:
      if (focus_ && *focus_ < windows_.size() &&
          !windows_[*focus_].minimized) {
        destroy_at(*focus_);
        need_full_paint_ = true;
      }
      break;
    case ChordAction::Forward:
      if (r.prefix_esc) {
        (void)send_key_byte(0x1b);
      }
      (void)send_key_byte(r.forward);
      break;
    case ChordAction::None:
      break;
  }
}

void Compositor::send_clipboard_to(int fd) {
  davewm::phaser::ServerMessage msg;
  msg.mutable_clipboard()->set_text(clipboard_);
  (void)send_frame(fd, msg);
}

void Compositor::publish_clipboard(std::string text) {
  constexpr size_t kMaxClipboard = 32 * 1024;
  if (text.size() > kMaxClipboard) {
    text.resize(kMaxClipboard);
  }
  clipboard_ = std::move(text);
  // Only windows that already exist. A client blocked in create_window is
  // not listed until WindowId has been written, so this frame cannot
  // overtake that reply. The new window is handed the clipboard afterwards.
  for (const Window& w : windows_) {
    send_clipboard_to(w.client_fd);
  }
}

void Compositor::send_client_button(Window& w, uint32_t button, bool pressed) {
  davewm::phaser::ServerMessage msg;
  auto* b = msg.mutable_button();
  b->set_window_id(w.id);
  b->set_x(ptr_.x - w.x);
  b->set_y(ptr_.y - w.y - kTitleH);
  b->set_button(button);
  b->set_pressed(pressed);
  (void)send_frame(w.client_fd, msg);
}

void Compositor::send_client_motion(Window& w) {
  davewm::phaser::ServerMessage msg;
  auto* m = msg.mutable_motion();
  m->set_window_id(w.id);
  m->set_x(ptr_.x - w.x);
  m->set_y(ptr_.y - w.y - kTitleH);
  (void)send_frame(w.client_fd, msg);
}

void Compositor::send_content_motion() {
  if (ptr_.content_id == 0 || !ptr_.btn_left || ptr_.dragging || ptr_.resizing) {
    return;
  }
  Window* target = nullptr;
  for (Window& w : windows_) {
    if (w.id == ptr_.content_id) {
      target = &w;
      break;
    }
  }
  if (target == nullptr || target->minimized) {
    ptr_.content_id = 0;
    return;
  }
  send_client_motion(*target);
}

void Compositor::on_wheel(int delta) {
  if (!logged_in() || delta == 0) {
    return;
  }
  auto idx = find_window_at(ptr_.x, ptr_.y);
  if (!idx) {
    return;
  }
  Window& under = windows_[*idx];
  if (under.minimized || under.hit_test(ptr_.x, ptr_.y) != HitRegion::Content) {
    return;
  }
  if (!focus_ || *focus_ != *idx) {
    raise_focus(*idx);
  }
  if (!focus_ || *focus_ >= windows_.size()) {
    return;
  }
  Window& w = windows_[*focus_];
  const uint32_t button = delta > 0 ? 4u : 5u;
  int n = delta < 0 ? -delta : delta;
  if (n > 8) {
    n = 8;
  }
  for (int i = 0; i < n; i++) {
    send_client_button(w, button, true);
  }
}

void Compositor::on_button(int button, bool pressed) {
  if (button != 1) {
    if (!logged_in()) {
      return;
    }
    auto idx = find_window_at(ptr_.x, ptr_.y);
    if (!idx) {
      return;
    }
    Window& w = windows_[*idx];
    if (w.minimized || w.hit_test(ptr_.x, ptr_.y) != HitRegion::Content) {
      return;
    }
    if (pressed && (!focus_ || *focus_ != *idx)) {
      raise_focus(*idx);
    }
    send_client_button(w, static_cast<uint32_t>(button), pressed);
    return;
  }
  log_fmt("davewm: BTN_LEFT val={} at {},{}", pressed ? 1 : 0, ptr_.x, ptr_.y);
  ptr_.btn_left = pressed;
  if (!logged_in()) {
    if (pressed &&
        login_.on_click(ptr_.x, ptr_.y, fb_.width(), fb_.height())) {
      need_full_paint_ = true;
    }
    return;
  }
  if (!pressed) {
    const bool was_dragging = ptr_.dragging;
    const bool was_resizing = ptr_.resizing;
    if (was_dragging || was_resizing) {
      need_full_paint_ = true;
    }
    if (was_resizing && focus_ && *focus_ < windows_.size()) {
      Window& w = windows_[*focus_];
      davewm::phaser::ServerMessage msg;
      auto* r = msg.mutable_resized();
      r->set_window_id(w.id);
      r->set_width(w.w);
      r->set_height(w.h);
      (void)send_frame(w.client_fd, msg);
      log_fmt("davewm: resized id={} to {}x{}", w.id, w.w, w.h);
    }
    ptr_.dragging = false;
    ptr_.resizing = false;
    // Title-drag / resize release is not a client content click.
    if (!was_dragging && !was_resizing && focus_ &&
        *focus_ < windows_.size()) {
      send_client_button(windows_[*focus_], 1, false);
    }
    ptr_.content_id = 0;
    return;
  }
  {
    const int sw = fb_.width();
    const int sh = fb_.height();
    if (start_menu_open_) {
      int mx = 0, my = 0, mw = 0, mh = 0;
      start_menu_rect(sw, sh, &mx, &my, &mw, &mh);
      if (ptr_.x >= mx && ptr_.x < mx + mw && ptr_.y >= my &&
          ptr_.y < my + mh) {
        const int row = (ptr_.y - my - 4) / kStartMenuRowH;
        start_menu_open_ = false;
        need_full_paint_ = true;
        if (row == 0) {
          run_power_command("/sbin/poweroff");
        } else if (row == 1) {
          run_power_command("/sbin/reboot");
        }
        return;
      }
      // Toggle-close via the start icon, or dismiss on any other click.
      start_menu_open_ = false;
      need_full_paint_ = true;
      if (hit_dock_icon(0, ptr_.x, ptr_.y, sw, sh)) {
        return;
      }
    } else if (hit_dock_icon(0, ptr_.x, ptr_.y, sw, sh)) {
      start_menu_open_ = true;
      need_full_paint_ = true;
      log_line("davewm: start menu open");
      return;
    }
    if (hit_dock_icon(1, ptr_.x, ptr_.y, sw, sh)) {
      log_fmt("davewm: dock terminal icon at {},{}", ptr_.x, ptr_.y);
      spawn_terminal();
      return;
    }
    if (auto task = hit_task_icon(ptr_.x, ptr_.y, sw, sh)) {
      restore_at(*task);
      return;
    }
  }
  auto idx = find_window_at(ptr_.x, ptr_.y);
  if (!idx) {
    return;
  }
  raise_focus(*idx);
  idx = focus_;
  Window& w = windows_[*idx];
  switch (w.hit_test(ptr_.x, ptr_.y)) {
    case HitRegion::Close:
      destroy_at(*idx);
      need_full_paint_ = true;
      break;
    case HitRegion::Minimize:
      minimize_at(*idx);
      break;
    case HitRegion::Title:
      ptr_.content_id = 0;
      ptr_.dragging = true;
      ptr_.drag_off_x = ptr_.x - w.x;
      ptr_.drag_off_y = ptr_.y - w.y;
      break;
    case HitRegion::Resize:
      ptr_.content_id = 0;
      ptr_.resizing = true;
      ptr_.resize_origin_x = ptr_.x;
      ptr_.resize_origin_y = ptr_.y;
      ptr_.resize_start_w = w.w;
      ptr_.resize_start_h = w.h;
      break;
    case HitRegion::Content:
      ptr_.content_id = w.id;
      send_client_button(w, 1, true);
      break;
    default:
      break;
  }
}

void Compositor::paint_cursor() {
  const int sw = fb_.width();
  const int sh = fb_.height();
  const uint32_t stride = fb_.stride();
  const int x0 = ptr_.x;
  const int y0 = ptr_.y;
  const int w = std::min(kCursorW, sw - x0);
  const int h = std::min(kCursorH, sh - y0);
  if (w <= 0 || h <= 0 || x0 < 0 || y0 < 0) {
    ptr_.cursor_x = -1;
    ptr_.cursor_y = -1;
    return;
  }
  auto scene = fb_.scene();
  auto patch = fb_.cursor_patch();
  for (int row = 0; row < h; row++) {
    const uint8_t* src = scene.data() + static_cast<size_t>(y0 + row) * stride +
                         static_cast<size_t>(x0) * 4;
    uint8_t* dst = patch.data() + static_cast<size_t>(row) * stride;
    std::memcpy(dst, src, static_cast<size_t>(w) * 4);
  }
  blit_cursor_arrow(patch, stride, w, h);
  for (int row = 0; row < h; row++) {
    const uint64_t off =
        static_cast<uint64_t>(y0 + row) * stride + static_cast<uint64_t>(x0) * 4;
    (void)fb_.write_at(off, patch.data() + static_cast<size_t>(row) * stride,
                       static_cast<size_t>(w) * 4);
  }
  ptr_.cursor_x = x0;
  ptr_.cursor_y = y0;
}

void Compositor::erase_cursor() {
  if (ptr_.cursor_x < 0) {
    return;
  }
  fb_.blit_rect(ptr_.cursor_x, ptr_.cursor_y, kCursorW, kCursorH);
  ptr_.cursor_x = -1;
  ptr_.cursor_y = -1;
}

void Compositor::update_pointer() {
  if (ptr_.x == ptr_.cursor_x && ptr_.y == ptr_.cursor_y) {
    return;
  }
  erase_cursor();
  paint_cursor();
  send_content_motion();
}

void Compositor::draw_window_into_scene(const Window& w) {
  if (w.minimized) {
    return;
  }
  const int sw = fb_.width();
  const int sh = fb_.height();
  const uint32_t stride = fb_.stride();
  auto pix = fb_.scene();
  fill_rect(pix, stride, w.x, w.y, static_cast<int>(w.w), kTitleH, kTitleBg, sw,
            sh);
  draw_text(pix, stride, w.x + 6, w.y + 8, w.title, kWhite);
  const int close_x =
      w.x + static_cast<int>(w.w) - kCloseSize - kTitleBtnGap;
  const int min_x = close_x - kTitleBtnGap - kCloseSize;
  fill_rect(pix, stride, min_x, w.y + 4, kCloseSize, kCloseSize, kMinimizeBg, sw,
            sh);
  // Minimize glyph: short bar near the bottom of the button.
  fill_rect(pix, stride, min_x + 3, w.y + 4 + kCloseSize - 5, kCloseSize - 6, 2,
            kWhite, sw, sh);
  fill_rect(pix, stride, close_x, w.y + 4, kCloseSize, kCloseSize, kCloseBg, sw,
            sh);
  // Content backdrop (covers gaps while the client buffer is smaller).
  fill_rect(pix, stride, w.x, w.y + kTitleH, static_cast<int>(w.w),
            static_cast<int>(w.h), 0x00000000, sw, sh);
  if (w.pixels && w.buf_w && w.buf_h) {
    uint32_t copy_w = std::min(w.buf_w, w.w);
    int dst_x = w.x;
    uint32_t src_x0 = 0;
    if (dst_x < 0) {
      src_x0 = static_cast<uint32_t>(-dst_x);
      if (src_x0 >= copy_w) {
        return;
      }
      copy_w -= src_x0;
      dst_x = 0;
    }
    if (dst_x + static_cast<int>(copy_w) > sw) {
      copy_w = static_cast<uint32_t>(sw - dst_x);
    }
    for (uint32_t row = 0; row < w.buf_h && row < w.h; row++) {
      const int yy = w.y + kTitleH + static_cast<int>(row);
      if (yy < 0 || yy >= sh) {
        continue;
      }
      const uint8_t* src = w.pixels + static_cast<size_t>(row) * w.stride +
                           static_cast<size_t>(src_x0) * 4;
      std::memcpy(pix.data() + static_cast<size_t>(yy) * stride +
                      static_cast<size_t>(dst_x) * 4,
                  src, static_cast<size_t>(copy_w) * 4);
    }
  }
  // Bottom-right resize grip.
  const int gx = w.x + static_cast<int>(w.w);
  const int gy = w.y + kTitleH + static_cast<int>(w.h);
  for (int i = 0; i < 3; i++) {
    const int len = 2 + i * 3;
    fill_rect(pix, stride, gx - len - 2, gy - 3 - i * 3, len, 2, kGrey, sw, sh);
  }
}

void Compositor::paint_window(uint32_t id) {
  erase_cursor();
  for (const Window& w : windows_) {
    if (w.id != id || w.minimized) {
      continue;
    }
    draw_window_into_scene(w);
    fb_.blit_rect(w.x, w.y, static_cast<int>(w.w),
                  kTitleH + static_cast<int>(w.h));
    paint_cursor();
    return;
  }
}

void Compositor::paint_scene() {
  const int sw = fb_.width();
  const int sh = fb_.height();
  const uint32_t stride = fb_.stride();
  auto pix = fb_.scene();
  fill_rect(pix, stride, 0, 0, sw, sh, kDesktopBg, sw, sh);
  if (!logged_in()) {
    login_.paint(pix, stride, sw, sh);
  } else {
    for (const Window& w : windows_) {
      if (!w.minimized) {
        draw_window_into_scene(w);
      }
    }
    // Bottom icon bar (drawn above windows so it stays visible).
    const int dock_y = sh - kDockH;
    fill_rect(pix, stride, 0, dock_y, sw, kDockH, kMenuBg, sw, sh);
    int start_x = 0, start_y = 0, term_x = 0, term_y = 0;
    dock_icon_rect(0, sw, sh, &start_x, &start_y);
    dock_icon_rect(1, sw, sh, &term_x, &term_y);
    draw_start_icon(pix, stride, start_x, start_y, kDockIcon, sw, sh);
    draw_terminal_icon(pix, stride, term_x, term_y, kDockIcon, sw, sh);
    for (size_t i = 0; i < windows_.size(); i++) {
      int tx = 0, ty = 0;
      task_icon_rect(i, sw, sh, &tx, &ty);
      const Window& tw = windows_[i];
      draw_terminal_icon(pix, stride, tx, ty, kDockIcon, sw, sh);
      if (tw.minimized) {
        // Muted underline: task is running but the window is hidden.
        fill_rect(pix, stride, tx, ty + kDockIcon - 3, kDockIcon, 3, kHint, sw,
                  sh);
      } else if (focus_ && *focus_ == i) {
        fill_rect(pix, stride, tx, ty + kDockIcon - 3, kDockIcon, 3, kTaskFocus,
                  sw, sh);
      }
    }
    draw_text_scaled(pix, stride,
                     sw - 8 - static_cast<int>(session_user_.size()) * 16,
                     dock_y + (kDockH - 16) / 2, session_user_, kHint, 2);
    if (start_menu_open_) {
      int mx = 0, my = 0, mw = 0, mh = 0;
      start_menu_rect(sw, sh, &mx, &my, &mw, &mh);
      fill_rect(pix, stride, mx, my, mw, mh, kMenuBtn, sw, sh);
      draw_text_scaled(pix, stride, mx + 12, my + 8, "Shut Down", kWhite, 2);
      draw_text_scaled(pix, stride, mx + 12, my + 8 + kStartMenuRowH, "Restart",
                       kWhite, 2);
    }
  }
  (void)fb_.write_full();
  ptr_.cursor_x = -1;
  ptr_.cursor_y = -1;
  paint_cursor();
  need_full_paint_ = false;
  ptr_.moved = false;
  damage_ids_.clear();
}

void Compositor::flush_pointer_work() {
  if (need_full_paint_ || ptr_.dragging || ptr_.resizing) {
    paint_scene();
    return;
  }
  if (!damage_ids_.empty()) {
    for (size_t i = 0; i < damage_ids_.size(); i++) {
      const uint32_t id = damage_ids_[i];
      bool seen = false;
      for (size_t j = 0; j < i; j++) {
        if (damage_ids_[j] == id) {
          seen = true;
          break;
        }
      }
      if (!seen) {
        paint_window(id);
      }
    }
    damage_ids_.clear();
  }
  if (ptr_.moved) {
    update_pointer();
    ptr_.moved = false;
  }
}

void Compositor::run(std::atomic<bool>& spawn_req,
                     std::atomic<bool>& inject_keys) {
  {
    davewm::phaser::ServerMessage tmsg;
    tmsg.mutable_key()->set_window_id(1);
    tmsg.mutable_key()->set_code(0x61);
    const size_t tn = tmsg.SerializedSize();
    std::string tbuf(tn, '\0');
    const bool ser =
        tn > 0 && tmsg.SerializeToArray(tbuf.data(), tbuf.size());
    davewm::phaser::ServerMessage t2;
    const bool ok = ser && t2.ParseFromArray(tbuf.data(), tbuf.size()) &&
                    t2.has_key() && t2.key().code() == 0x61;
    log_line(ok ? "davewm: Key(code) roundtrip ok"
                : "davewm: Key(code) roundtrip FAIL");
  }

  paint_scene();

  for (;;) {
    pollfd pfds[64];
    nfds_t n = 0;
    pfds[n++] = {server_.listen_fd(), POLLIN, 0};
    if (input_ && input_->fd() >= 0) {
      pfds[n++] = {input_->fd(), POLLIN, 0};
    }
    const size_t client_base = n;
    for (auto& c : server_.clients()) {
      if (n < 64) {
        pfds[n++] = {c.raw_fd(), POLLIN, 0};
      }
    }
    if (poll(pfds, n, 50) < 0) {
      if (errno == EINTR) {
        if (spawn_req.exchange(false)) {
          spawn_terminal();
        }
        continue;
      }
      break;
    }
    if (spawn_req.exchange(false)) {
      spawn_terminal();
    }
    if (inject_keys.exchange(false)) {
      if (!logged_in()) {
        log_line("davewm: SIGUSR2 login root (empty password)");
        bool ok = false;
        std::string user;
        if (login_.try_root_empty(&ok, &user)) {
          need_full_paint_ = true;
        }
        if (ok) {
          complete_login(std::move(user));
        }
      } else {
        log_line("davewm: SIGUSR2 inject root\\n");
        for (const char* p = "root\n"; *p; p++) {
          (void)send_key_byte(*p);
        }
      }
    }

    server_.accept_pending();

    if (input_) {
      input_->drain(fb_.width(), fb_.height(), ptr_, *this);
      if (ptr_.moved && focus_ && *focus_ < windows_.size()) {
        Window& w = windows_[*focus_];
        if (ptr_.dragging) {
          w.x = ptr_.x - ptr_.drag_off_x;
          w.y = ptr_.y - ptr_.drag_off_y;
          need_full_paint_ = true;
        } else if (ptr_.resizing) {
          const int max_w = fb_.width() - w.x;
          const int max_h =
              fb_.height() - kDockH - (w.y + kTitleH);
          int nw = static_cast<int>(ptr_.resize_start_w) +
                   (ptr_.x - ptr_.resize_origin_x);
          int nh = static_cast<int>(ptr_.resize_start_h) +
                   (ptr_.y - ptr_.resize_origin_y);
          nw = std::max(static_cast<int>(kMinWinW),
                        std::min(nw, std::max(static_cast<int>(kMinWinW), max_w)));
          nh = std::max(static_cast<int>(kMinWinH),
                        std::min(nh, std::max(static_cast<int>(kMinWinH), max_h)));
          w.w = static_cast<uint32_t>(nw);
          w.h = static_cast<uint32_t>(nh);
          need_full_paint_ = true;
        }
      }
    }

    for (size_t i = 0; i < server_.clients().size();) {
      // Match revents by fd, not by index: drop_client shifts clients_ while
      // pfds[] still reflects the pre-drop snapshot (a HUP on client i would
      // otherwise be applied to whoever slides into slot i next).
      const int cfd = server_.clients()[i].raw_fd();
      short revents = 0;
      bool saw_fd = false;
      for (nfds_t pi = client_base; pi < n; pi++) {
        if (pfds[pi].fd == cfd) {
          revents = pfds[pi].revents;
          saw_fd = true;
          break;
        }
      }
      if (saw_fd && (revents & (POLLERR | POLLHUP))) {
        server_.drop_client(cfd, windows_, focus_);
        need_full_paint_ = true;
        continue;
      }
      bool dropped = false;
      for (;;) {
        pollfd one{cfd, POLLIN, 0};
        if (poll(&one, 1, 0) <= 0) {
          break;
        }
        if (one.revents & (POLLERR | POLLHUP)) {
          server_.drop_client(cfd, windows_, focus_);
          need_full_paint_ = true;
          dropped = true;
          break;
        }
        if (!(one.revents & POLLIN)) {
          break;
        }
        std::string raw;
        if (!recv_frame(cfd, &raw)) {
          server_.drop_client(cfd, windows_, focus_);
          need_full_paint_ = true;
          dropped = true;
          break;
        }
        davewm::phaser::ClientMessage msg;
        if (msg.ParseFromArray(raw.data(), raw.size())) {
          if (msg.has_set_clipboard()) {
            const auto text = msg.set_clipboard().text();
            publish_clipboard(std::string(text.data(), text.size()));
          } else {
            const bool created = msg.has_create_window();
            handle_client_message(server_.clients()[i], msg, windows_, next_id_,
                                  focus_, fb_.info().width, fb_.info().height,
                                  need_full_paint_, damage_ids_);
            // WindowId is already on the socket. The clipboard frame follows
            // it, so create_window still reads the id it is waiting for.
            if (created && !clipboard_.empty()) {
              send_clipboard_to(cfd);
            }
          }
        } else {
          log_fmt("davewm: parse fail len={}", raw.size());
        }
      }
      if (!dropped) {
        i++;
      }
    }

    flush_pointer_work();

    int stt = 0;
    pid_t dead = 0;
    while ((dead = waitpid(-1, &stt, WNOHANG)) > 0) {
      log_fmt("davewm: child {} exited status=0x{:x}", static_cast<int>(dead),
              stt);
    }
  }
}

}  // namespace davewm
