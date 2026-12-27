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
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace davewm {
namespace {

constexpr uint32_t kDesktopBg = 0x00101828;
constexpr uint64_t kLoginCaretMs = 530;

uint64_t mono_ms() {
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return static_cast<uint64_t>(ts.tv_sec) * 1000u +
         static_cast<uint64_t>(ts.tv_nsec) / 1000000u;
}

int32_t chime_sine_q15(uint32_t phase) {
  static constexpr int16_t kQuarterSine[65] = {
      0,     804,   1608,  2410,  3212,  4011,  4808,  5602,  6393,  7179,
      7962,  8739,  9512,  10278, 11039, 11793, 12539, 13279, 14010, 14732,
      15446, 16151, 16846, 17530, 18204, 18868, 19519, 20159, 20787, 21403,
      22005, 22594, 23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
      27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956, 30273, 30571,
      30852, 31113, 31356, 31580, 31785, 31971, 32137, 32285, 32412, 32521,
      32609, 32678, 32728, 32757, 32767,
  };
  const uint32_t q = phase >> 30;
  uint32_t x = (phase >> 14) & 0xffffu;
  if ((q & 1u) != 0) {
    x = 65535u - x;
  }
  const uint32_t idx = x >> 10;
  const uint32_t frac = x & 0x3ffu;
  const int32_t a = kQuarterSine[idx];
  const int32_t b = kQuarterSine[idx + 1u];
  const int32_t v = a + (((b - a) * static_cast<int32_t>(frac)) >> 10);
  return q >= 2u ? -v : v;
}

int16_t chime_sample(uint32_t frame, uint32_t total_frames, uint32_t phase,
                     uint32_t fade_in, uint32_t fade_out) {
  const int32_t wave =
      (chime_sine_q15(phase) * 10 + chime_sine_q15(phase * 2u) * 3 +
       chime_sine_q15(phase * 3u) * 2) /
      15;
  int32_t amp = 22000;
  if (frame < fade_in) {
    amp = static_cast<int32_t>(
        (static_cast<uint64_t>(amp) * frame) / fade_in);
  } else if (frame + fade_out > total_frames) {
    const uint32_t rem = total_frames - frame;
    amp = static_cast<int32_t>(
        (static_cast<uint64_t>(amp) * rem) / fade_out);
  }
  return static_cast<int16_t>((wave * amp) >> 15);
}

void play_startup_chime() {
  /* BBC Micro-style two-tone startup chime:
   * B2 (123.47 Hz) for 0.20 s, 16 ms gap, C5 (523.25 Hz) for 0.35 s.
   * Played in a short-lived child so davewm enters its event loop immediately
   * once the login screen is painted (and after the monitor has finished
   * re-syncing to the desktop video mode). */
  const pid_t p = fork();
  if (p != 0) {
    return;
  }
  const int fd = open("/dev/pcm0", O_WRONLY);
  if (fd < 0) {
    _exit(0);
  }
  struct Note {
    uint32_t freq_chz;
    uint32_t frames;
    uint32_t fade_in;
    uint32_t fade_out;
  };
  static constexpr uint32_t kRate = 48000u;
  static constexpr Note kNotes[] = {
      {12347u, 9600u, 384u, 768u},   /* B2: 0.20 s */
      {0u, 768u, 0u, 0u},            /* 16 ms separation */
      {52325u, 16800u, 288u, 1152u}, /* C5: 0.35 s */
  };
  std::vector<int16_t> pcm;
  pcm.reserve((9600u + 768u + 16800u) * 2u);
  for (const Note& note : kNotes) {
    const uint32_t phase_inc =
        note.freq_chz != 0
            ? static_cast<uint32_t>(
                  (static_cast<uint64_t>(note.freq_chz) << 32) /
                  (static_cast<uint64_t>(kRate) * 100u))
            : 0u;
    uint32_t phase = 0;
    for (uint32_t f = 0; f < note.frames; f++) {
      const int16_t s =
          note.freq_chz != 0
              ? chime_sample(f, note.frames, phase, note.fade_in, note.fade_out)
              : static_cast<int16_t>(0);
      phase += phase_inc;
      pcm.push_back(s);
      pcm.push_back(s);
    }
  }
  const uint8_t* ptr = reinterpret_cast<const uint8_t*>(pcm.data());
  size_t left = pcm.size() * sizeof(int16_t);
  while (left > 0) {
    const ssize_t n = write(fd, ptr, left);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (n == 0) {
      break;
    }
    ptr += n;
    left -= static_cast<size_t>(n);
  }
  close(fd);
  _exit(0);
}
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
  auto server = Server::open();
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
    (void)publish(msg);
  }
  const uint32_t raised_id = windows_[idx].id;
  Window w = std::move(windows_[idx]);
  windows_.erase(windows_.begin() + static_cast<long>(idx));
  windows_.push_back(std::move(w));
  if (!windows_.back().popup) {
    size_t i = windows_.size() - 1;
    while (i > 0 && windows_[i - 1].popup) {
      std::swap(windows_[i], windows_[i - 1]);
      --i;
    }
  }
  focus_ = std::nullopt;
  for (size_t i = 0; i < windows_.size(); i++) {
    if (windows_[i].id == raised_id) {
      focus_ = i;
      break;
    }
  }
  davewm::phaser::ServerMessage msg;
  auto* f = msg.mutable_focus();
  f->set_window_id(raised_id);
  f->set_focused(true);
  (void)publish(msg);
  need_full_paint_ = true;
}

void Compositor::destroy_at(size_t idx) {
  if (idx >= windows_.size()) {
    return;
  }
  Window& w = windows_[idx];
  davewm::phaser::ServerMessage msg;
  msg.mutable_close()->set_window_id(w.id);
  (void)publish(msg);
  windows_.erase(windows_.begin() + static_cast<long>(idx));
  if (focus_ && *focus_ == idx) {
    focus_ = find_visible_focus();
  } else if (focus_ && *focus_ > idx) {
    --*focus_;
  }
}

void Compositor::reap_dead_clients() {
  bool any = false;
  for (size_t i = windows_.size(); i > 0;) {
    --i;
    const uint32_t cid = windows_[i].client_id;
    if (cid == 0) {
      continue;
    }
    if (::kill(static_cast<pid_t>(cid), 0) == 0) {
      continue;
    }
    log_fmt("davewm: client {} gone; closing window {}", cid, windows_[i].id);
    destroy_at(i);
    any = true;
  }
  if (any) {
    need_full_paint_ = true;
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
    (void)publish(msg);
    focus_ = find_visible_focus();
    if (focus_) {
      davewm::phaser::ServerMessage on;
      auto* fo = on.mutable_focus();
      fo->set_window_id(windows_[*focus_].id);
      fo->set_focused(true);
      (void)publish(on);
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
  k->set_pressed(true);
  return publish(msg);
}

bool Compositor::send_hid_key(uint16_t usage, bool pressed) {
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
  k->set_hid(usage);
  k->set_pressed(pressed);
  return publish(msg);
}

void Compositor::on_key(char c) {
  if (!logged_in()) {
    bool ok = false;
    std::string user;
    if (login_.on_key(c, &ok, &user)) {
      login_caret_epoch_ms_ = mono_ms();
      login_caret_on_ = true;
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

void Compositor::on_hid_key(uint16_t usage, bool pressed) {
  if (!logged_in()) {
    return;
  }
  (void)send_hid_key(usage, pressed);
}

bool Compositor::publish(const davewm::phaser::ServerMessage& msg) {
  if (server_.publish(msg)) {
    return true;
  }
  static int logged = 0;
  if (logged < 4) {
    logged++;
    log_line("davewm: publish failed");
  }
  return false;
}

void Compositor::send_clipboard() {
  if (clipboard_.empty()) {
    return;
  }
  davewm::phaser::ServerMessage msg;
  msg.mutable_clipboard()->set_text(clipboard_);
  (void)publish(msg);
}

void Compositor::publish_clipboard(std::string text) {
  constexpr size_t kMaxClipboard = 32 * 1024;
  if (text.size() > kMaxClipboard) {
    text.resize(kMaxClipboard);
  }
  clipboard_ = std::move(text);
  // One publish. Every subscribed window sees it.
  send_clipboard();
}

bool Compositor::fullscreen_covers() const {
  for (const Window& w : windows_) {
    if (w.fullscreen && !w.minimized) {
      return true;
    }
  }
  return false;
}

void Compositor::send_client_button(Window& w, uint32_t button, bool pressed) {
  davewm::phaser::ServerMessage msg;
  auto* b = msg.mutable_button();
  b->set_window_id(w.id);
  b->set_x(ptr_.x - w.x);
  b->set_y(ptr_.y - w.y - w.title_h());
  b->set_button(button);
  b->set_pressed(pressed);
  (void)publish(msg);
}

void Compositor::send_client_motion(Window& w) {
  davewm::phaser::ServerMessage msg;
  auto* m = msg.mutable_motion();
  m->set_window_id(w.id);
  m->set_x(ptr_.x - w.x);
  m->set_y(ptr_.y - w.y - w.title_h());
  (void)publish(msg);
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
    send_client_button(w, button, false);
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
      login_caret_epoch_ms_ = mono_ms();
      login_caret_on_ = true;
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
      (void)publish(msg);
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
    if (start_menu_open_ && !fullscreen_covers()) {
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
    } else if (!fullscreen_covers() &&
               hit_dock_icon(0, ptr_.x, ptr_.y, sw, sh)) {
      start_menu_open_ = true;
      need_full_paint_ = true;
      log_line("davewm: start menu open");
      return;
    }
    if (!fullscreen_covers() && hit_dock_icon(1, ptr_.x, ptr_.y, sw, sh)) {
      log_fmt("davewm: dock terminal icon at {},{}", ptr_.x, ptr_.y);
      spawn_terminal();
      return;
    }
    if (!fullscreen_covers()) {
      if (auto task = hit_task_icon(ptr_.x, ptr_.y, sw, sh)) {
        restore_at(*task);
        return;
      }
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

CursorKind Compositor::cursor_for_pointer() const {
  const int x = ptr_.x;
  const int y = ptr_.y;
  if (ptr_.resizing) {
    return CursorKind::Resize;
  }
  const int sw = fb_.width();
  const int sh = fb_.height();
  if (!logged_in()) {
    if (login_.over_text_field(x, y, sw, sh)) {
      return CursorKind::Beam;
    }
    return CursorKind::Arrow;
  }
  if (start_menu_open_ && !fullscreen_covers()) {
    int mx = 0, my = 0, mw = 0, mh = 0;
    start_menu_rect(sw, sh, &mx, &my, &mw, &mh);
    if (x >= mx && x < mx + mw && y >= my && y < my + mh) {
      return CursorKind::Hand;
    }
  }
  if (!fullscreen_covers() && y >= sh - kDockH) {
    if (hit_dock_icon(0, x, y, sw, sh) || hit_dock_icon(1, x, y, sw, sh) ||
        hit_task_icon(x, y, sw, sh)) {
      return CursorKind::Hand;
    }
    return CursorKind::Arrow;
  }
  auto idx = find_window_at(x, y);
  if (!idx) {
    return CursorKind::Arrow;
  }
  const Window& w = windows_[*idx];
  switch (w.hit_test(x, y)) {
    case HitRegion::Resize:
      return CursorKind::Resize;
    case HitRegion::Close:
    case HitRegion::Minimize:
      return CursorKind::Hand;
    case HitRegion::Content:
      if (w.title.starts_with("Terminal")) {
        return CursorKind::Beam;
      }
      return CursorKind::Arrow;
    default:
      return CursorKind::Arrow;
  }
}

void Compositor::paint_cursor() {
  const int sw = fb_.width();
  const int sh = fb_.height();
  const uint32_t stride = fb_.stride();
  const CursorKind kind = cursor_for_pointer();
  const CursorMetrics m = cursor_metrics(kind);
  const int origin_x = ptr_.x - m.hot_x;
  const int origin_y = ptr_.y - m.hot_y;
  int x0 = origin_x;
  int y0 = origin_y;
  int x1 = origin_x + m.width;
  int y1 = origin_y + m.height;
  if (x0 < 0) {
    x0 = 0;
  }
  if (y0 < 0) {
    y0 = 0;
  }
  if (x1 > sw) {
    x1 = sw;
  }
  if (y1 > sh) {
    y1 = sh;
  }
  const int w = x1 - x0;
  const int h = y1 - y0;
  if (w <= 0 || h <= 0 || h > kCursorPatchH) {
    ptr_.cursor_x = -1;
    ptr_.cursor_y = -1;
    ptr_.cursor_w = 0;
    ptr_.cursor_h = 0;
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
  blit_cursor(kind, patch, stride, w, h, origin_x - x0, origin_y - y0);
  (void)fb_.blit_buffer(x0, y0, w, h, patch.data(), stride);
  ptr_.cursor_x = x0;
  ptr_.cursor_y = y0;
  ptr_.cursor_w = w;
  ptr_.cursor_h = h;
  ptr_.cursor_kind = kind;
  ptr_.painted_x = ptr_.x;
  ptr_.painted_y = ptr_.y;
}

bool Compositor::cursor_overlaps(int x, int y, int w, int h) const {
  if (ptr_.cursor_x < 0 || ptr_.cursor_w <= 0 || ptr_.cursor_h <= 0) {
    return false;
  }
  return x < ptr_.cursor_x + ptr_.cursor_w && x + w > ptr_.cursor_x &&
         y < ptr_.cursor_y + ptr_.cursor_h && y + h > ptr_.cursor_y;
}

void Compositor::erase_cursor() {
  if (ptr_.cursor_x < 0 || ptr_.cursor_w <= 0 || ptr_.cursor_h <= 0) {
    return;
  }
  fb_.blit_rect(ptr_.cursor_x, ptr_.cursor_y, ptr_.cursor_w, ptr_.cursor_h);
  ptr_.cursor_x = -1;
  ptr_.cursor_y = -1;
  ptr_.cursor_w = 0;
  ptr_.cursor_h = 0;
}

void Compositor::update_pointer() {
  const CursorKind kind = cursor_for_pointer();
  if (ptr_.cursor_x >= 0 && ptr_.x == ptr_.painted_x &&
      ptr_.y == ptr_.painted_y && kind == ptr_.cursor_kind) {
    return;
  }
  erase_cursor();
  paint_cursor();
  send_content_motion();
}

void Compositor::draw_window_into_scene(const Window& w, int clip_x, int clip_y,
                                        int clip_w, int clip_h) {
  if (w.minimized || clip_w <= 0 || clip_h <= 0) {
    return;
  }
  const int sw = fb_.width();
  const int sh = fb_.height();
  const int cx0 = std::max(0, clip_x);
  const int cy0 = std::max(0, clip_y);
  const int cx1 = std::min(sw, clip_x + clip_w);
  const int cy1 = std::min(sh, clip_y + clip_h);
  if (cx0 >= cx1 || cy0 >= cy1) {
    return;
  }
  const int title_h = w.title_h();
  const int wx0 = w.x;
  const int wy0 = w.y;
  const int wx1 = w.x + static_cast<int>(w.w);
  const int wy1 = w.y + w.outer_h();
  if (wx1 <= cx0 || wx0 >= cx1 || wy1 <= cy0 || wy0 >= cy1) {
    return;
  }
  const uint32_t stride = fb_.stride();
  auto pix = fb_.scene();
  if (title_h > 0 && wy0 < cy1 && wy0 + title_h > cy0) {
    const int tx0 = std::max(wx0, cx0);
    const int ty0 = std::max(wy0, cy0);
    const int tx1 = std::min(wx1, cx1);
    const int ty1 = std::min(wy0 + title_h, cy1);
    if (tx0 < tx1 && ty0 < ty1) {
      fill_rect(pix, stride, tx0, ty0, tx1 - tx0, ty1 - ty0, kTitleBg, sw, sh);
    }
    if (w.x + 10 < cx1 &&
        w.x + 10 + static_cast<int>(w.title.size()) * 10 > cx0) {
      for (size_t i = 0; i < w.title.size(); i++) {
        const int gx = w.x + 10 + static_cast<int>(i) * 10;
        if (gx + 10 <= cx0 || gx >= cx1) {
          continue;
        }
        put_glyph(pix, stride, gx, w.y + 6, w.title[i], kWhite);
      }
    }
    const int close_x =
        w.x + static_cast<int>(w.w) - kCloseSize - kTitleBtnGap;
    const int min_x = close_x - kTitleBtnGap - kCloseSize;
    const int btn_y = w.y + (kTitleH - kCloseSize) / 2;
    auto clipped_fill = [&](int rx, int ry, int rw, int rh, uint32_t col) {
      const int fx0 = std::max(rx, cx0);
      const int fy0 = std::max(ry, cy0);
      const int fx1 = std::min(rx + rw, cx1);
      const int fy1 = std::min(ry + rh, cy1);
      if (fx0 < fx1 && fy0 < fy1) {
        fill_rect(pix, stride, fx0, fy0, fx1 - fx0, fy1 - fy0, col, sw, sh);
      }
    };
    clipped_fill(min_x, btn_y, kCloseSize, kCloseSize, kMinimizeBg);
    // Minimize glyph: short bar near the bottom of the button.
    clipped_fill(min_x + 4, btn_y + kCloseSize - 6, kCloseSize - 8, 2, kWhite);
    clipped_fill(close_x, btn_y, kCloseSize, kCloseSize, kCloseBg);
  }
  // Only paint the black fallback backdrop when the client buffer does not
  // cover the full window interior.
  const bool full_buf =
      w.pixels != nullptr && w.buf_w >= w.w && w.buf_h >= w.h;
  if (!full_buf) {
    const int bx0 = std::max(wx0, cx0);
    const int by0 = std::max(wy0 + title_h, cy0);
    const int bx1 = std::min(wx1, cx1);
    const int by1 = std::min(wy1, cy1);
    if (bx0 < bx1 && by0 < by1) {
      fill_rect(pix, stride, bx0, by0, bx1 - bx0, by1 - by0, 0x00000000, sw,
                sh);
    }
  }
  if (w.pixels && w.buf_w && w.buf_h) {
    const int buf_w = static_cast<int>(std::min(w.buf_w, w.w));
    const int buf_h = static_cast<int>(std::min(w.buf_h, w.h));
    const int ix0 = std::max(wx0, cx0);
    const int iy0 = std::max(wy0 + title_h, cy0);
    const int ix1 = std::min(wx0 + buf_w, cx1);
    const int iy1 = std::min(wy0 + title_h + buf_h, cy1);
    if (ix0 < ix1 && iy0 < iy1) {
      const size_t src_x0 = static_cast<size_t>(ix0 - wx0);
      const size_t copy_bytes = static_cast<size_t>(ix1 - ix0) * 4;
      for (int yy = iy0; yy < iy1; yy++) {
        const size_t row = static_cast<size_t>(yy - (wy0 + title_h));
        const uint8_t* src =
            w.pixels + row * w.stride + src_x0 * 4;
        std::memcpy(pix.data() + static_cast<size_t>(yy) * stride +
                        static_cast<size_t>(ix0) * 4,
                    src, copy_bytes);
      }
    }
  }
  // Bottom-right resize grip.
  if (!w.fullscreen) {
    const int gx = w.x + static_cast<int>(w.w);
    const int gy = w.y + title_h + static_cast<int>(w.h);
    if (gx - 12 < cx1 && gx > cx0 && gy - 12 < cy1 && gy > cy0) {
      for (int i = 0; i < 3; i++) {
        const int len = 2 + i * 3;
        fill_rect(pix, stride, gx - len - 2, gy - 3 - i * 3, len, 2, kGrey, sw,
                  sh);
      }
    }
  }
}

void Compositor::draw_dock_into_scene() {
  const int sw = fb_.width();
  const int sh = fb_.height();
  const uint32_t stride = fb_.stride();
  auto pix = fb_.scene();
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
    if (!tw.icon_pixels.empty()) {
      draw_custom_icon(pix, stride, tx, ty, kDockIcon, sw, sh,
                       tw.icon_pixels.data(), tw.icon_w, tw.icon_h);
    } else if (tw.icon_kind == kIconTerminal) {
      draw_terminal_icon(pix, stride, tx, ty, kDockIcon, sw, sh);
    } else {
      draw_window_icon(pix, stride, tx, ty, kDockIcon, sw, sh);
    }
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
                   sw - 12 - static_cast<int>(session_user_.size()) * 10,
                   dock_y + (kDockH - 20) / 2, session_user_, kHint, 2);
  if (start_menu_open_) {
    int mx = 0, my = 0, mw = 0, mh = 0;
    start_menu_rect(sw, sh, &mx, &my, &mw, &mh);
    fill_rect(pix, stride, mx, my, mw, mh, kMenuBtn, sw, sh);
    draw_text_scaled(pix, stride, mx + 12, my + 8, "Shut Down", kWhite, 2);
    draw_text_scaled(pix, stride, mx + 12, my + 8 + kStartMenuRowH, "Restart",
                     kWhite, 2);
  }
}

void Compositor::paint_window(uint32_t id) {
  erase_cursor();
  for (const Window& w : windows_) {
    if (w.id != id || w.minimized) {
      continue;
    }
    draw_window_into_scene(w, w.x, w.y, static_cast<int>(w.w), w.outer_h());
    fb_.blit_rect(w.x, w.y, static_cast<int>(w.w), w.outer_h());
    paint_cursor();
    return;
  }
}

void Compositor::paint_client_rect(const Window& win, int rx, int ry, int rw,
                                   int rh) {
  if (win.minimized || win.pixels == nullptr || win.buf_w == 0 ||
      win.buf_h == 0) {
    return;
  }
  if (rw <= 0 || rh <= 0) {
    rx = 0;
    ry = 0;
    rw = static_cast<int>(win.buf_w);
    rh = static_cast<int>(win.buf_h);
  }
  if (rx < 0) {
    rw += rx;
    rx = 0;
  }
  if (ry < 0) {
    rh += ry;
    ry = 0;
  }
  if (rx >= static_cast<int>(win.buf_w) || ry >= static_cast<int>(win.buf_h)) {
    return;
  }
  if (rx + rw > static_cast<int>(win.buf_w)) {
    rw = static_cast<int>(win.buf_w) - rx;
  }
  if (ry + rh > static_cast<int>(win.buf_h)) {
    rh = static_cast<int>(win.buf_h) - ry;
  }
  if (rw <= 0 || rh <= 0) {
    return;
  }
  const int sw = fb_.width();
  const int sh = fb_.height();
  const uint32_t stride = fb_.stride();
  auto pix = fb_.scene();
  int dst_x = win.x + rx;
  int src_x = rx;
  int copy_w = rw;
  if (dst_x < 0) {
    src_x += -dst_x;
    copy_w += dst_x;
    dst_x = 0;
  }
  if (dst_x >= sw || copy_w <= 0) {
    return;
  }
  if (dst_x + copy_w > sw) {
    copy_w = sw - dst_x;
  }
  int blit_y = -1;
  int blit_h = 0;
  for (int row = 0; row < rh; row++) {
    const int yy = win.y + win.title_h() + ry + row;
    if (yy < 0 || yy >= sh) {
      continue;
    }
    const uint8_t* src = win.pixels +
                         static_cast<size_t>(ry + row) * win.stride +
                         static_cast<size_t>(src_x) * 4;
    std::memcpy(pix.data() + static_cast<size_t>(yy) * stride +
                    static_cast<size_t>(dst_x) * 4,
                src, static_cast<size_t>(copy_w) * 4);
    if (blit_y < 0) {
      blit_y = yy;
    }
    blit_h = yy - blit_y + 1;
  }
  if (blit_y >= 0 && blit_h > 0) {
    fb_.blit_rect(dst_x, blit_y, copy_w, blit_h);
  }
}

void Compositor::apply_damage(const WindowDamage& d) {
  for (const Window& w : windows_) {
    if (w.id != d.id || w.minimized) {
      continue;
    }
    const int rx = d.w > 0 ? d.x : 0;
    const int ry = d.h > 0 ? d.y : 0;
    const int rw = d.w > 0 ? d.w : static_cast<int>(w.buf_w);
    const int rh = d.h > 0 ? d.h : static_cast<int>(w.buf_h);
    const bool overlap =
        cursor_overlaps(w.x + rx, w.y + w.title_h() + ry, rw, rh);
    if (overlap) {
      erase_cursor();
    }
    paint_client_rect(w, d.x, d.y, d.w, d.h);
    if (overlap) {
      paint_cursor();
    }
    break;
  }
  davewm::phaser::ServerMessage done;
  done.mutable_damage_done()->set_window_id(d.id);
  (void)publish(done);
}

void Compositor::add_dirty(int x, int y, int w, int h) {
  if (w <= 0 || h <= 0) {
    return;
  }
  const int sw = fb_.width();
  const int sh = fb_.height();
  const int x0 = std::max(0, x);
  const int y0 = std::max(0, y);
  const int x1 = std::min(sw, x + w);
  const int y1 = std::min(sh, y + h);
  if (x0 >= x1 || y0 >= y1) {
    return;
  }
  if (!has_dirty_) {
    has_dirty_ = true;
    dirty_x_ = x0;
    dirty_y_ = y0;
    dirty_w_ = x1 - x0;
    dirty_h_ = y1 - y0;
    return;
  }
  const int nx0 = std::min(dirty_x_, x0);
  const int ny0 = std::min(dirty_y_, y0);
  const int nx1 = std::max(dirty_x_ + dirty_w_, x1);
  const int ny1 = std::max(dirty_y_ + dirty_h_, y1);
  dirty_x_ = nx0;
  dirty_y_ = ny0;
  dirty_w_ = nx1 - nx0;
  dirty_h_ = ny1 - ny0;
}

void Compositor::paint_region(int rx, int ry, int rw, int rh) {
  const int sw = fb_.width();
  const int sh = fb_.height();
  const int x0 = std::max(0, rx);
  const int y0 = std::max(0, ry);
  const int x1 = std::min(sw, rx + rw);
  const int y1 = std::min(sh, ry + rh);
  if (x0 >= x1 || y0 >= y1) {
    return;
  }
  const int w = x1 - x0;
  const int h = y1 - y0;

  // If the previously painted cursor extends outside the dirty box, erase it
  // first; if it sits completely inside, the region blit below overwrites it.
  if (ptr_.cursor_x >= 0) {
    const bool fully_inside =
        ptr_.cursor_x >= x0 && ptr_.cursor_y >= y0 &&
        ptr_.cursor_x + ptr_.cursor_w <= x1 &&
        ptr_.cursor_y + ptr_.cursor_h <= y1;
    if (!fully_inside) {
      erase_cursor();
    } else {
      ptr_.cursor_x = -1;
      ptr_.cursor_y = -1;
      ptr_.cursor_w = 0;
      ptr_.cursor_h = 0;
    }
  }

  const uint32_t stride = fb_.stride();
  auto pix = fb_.scene();
  fill_rect(pix, stride, x0, y0, w, h, kDesktopBg, sw, sh);
  if (!logged_in()) {
    login_.paint(pix, stride, sw, sh, login_caret_on_);
  } else {
    for (const Window& win : windows_) {
      if (!win.minimized) {
        draw_window_into_scene(win, x0, y0, w, h);
      }
    }
    if (!fullscreen_covers() && (y1 > sh - kDockH || start_menu_open_)) {
      draw_dock_into_scene();
    }
  }
  fb_.blit_rect(x0, y0, w, h);
  paint_cursor();
  has_dirty_ = false;
  ptr_.moved = false;
}

void Compositor::paint_scene() {
  const int sw = fb_.width();
  const int sh = fb_.height();
  const uint32_t stride = fb_.stride();
  auto pix = fb_.scene();
  fill_rect(pix, stride, 0, 0, sw, sh, kDesktopBg, sw, sh);
  if (!logged_in()) {
    login_.paint(pix, stride, sw, sh, login_caret_on_);
  } else {
    for (const Window& w : windows_) {
      if (!w.minimized) {
        draw_window_into_scene(w, 0, 0, sw, sh);
      }
    }
    if (!fullscreen_covers()) {
      draw_dock_into_scene();
    }
  }
  (void)fb_.write_full();
  ptr_.cursor_x = -1;
  ptr_.cursor_y = -1;
  paint_cursor();
  need_full_paint_ = false;
  has_dirty_ = false;
  ptr_.moved = false;
  damage_.clear();
  for (uint32_t id : damage_acks_) {
    davewm::phaser::ServerMessage done;
    done.mutable_damage_done()->set_window_id(id);
    (void)publish(done);
  }
  damage_acks_.clear();
}

void Compositor::flush_pointer_work() {
  if (need_full_paint_) {
    paint_scene();
    return;
  }
  if (has_dirty_) {
    paint_region(dirty_x_, dirty_y_, dirty_w_, dirty_h_);
  }
  if (!damage_.empty()) {
    // One blit per window. A backlog of full-grid damages is the same
    // pixels, and painting each of them stalls the compositor.
    std::vector<WindowDamage> merged;
    for (const WindowDamage& d : damage_) {
      WindowDamage* slot = nullptr;
      for (WindowDamage& m : merged) {
        if (m.id == d.id) {
          slot = &m;
          break;
        }
      }
      if (slot == nullptr) {
        merged.push_back(d);
        continue;
      }
      if (slot->w <= 0 || slot->h <= 0 || d.w <= 0 || d.h <= 0) {
        slot->x = 0;
        slot->y = 0;
        slot->w = 0;
        slot->h = 0;
        continue;
      }
      const int x2 = std::max(slot->x + slot->w, d.x + d.w);
      const int y2 = std::max(slot->y + slot->h, d.y + d.h);
      slot->x = std::min(slot->x, d.x);
      slot->y = std::min(slot->y, d.y);
      slot->w = x2 - slot->x;
      slot->h = y2 - slot->y;
    }
    bool need_cursor = false;
    for (const WindowDamage& d : merged) {
      for (const Window& w : windows_) {
        if (w.id != d.id || w.minimized) {
          continue;
        }
        const int rx = d.w > 0 ? d.x : 0;
        const int ry = d.h > 0 ? d.y : 0;
        const int rw = d.w > 0 ? d.w : static_cast<int>(w.buf_w);
        const int rh = d.h > 0 ? d.h : static_cast<int>(w.buf_h);
        if (cursor_overlaps(w.x + rx, w.y + w.title_h() + ry, rw, rh)) {
          need_cursor = true;
        }
        break;
      }
    }
    if (need_cursor) {
      erase_cursor();
    }
    for (const WindowDamage& d : merged) {
      for (const Window& w : windows_) {
        if (w.id == d.id) {
          paint_client_rect(w, d.x, d.y, d.w, d.h);
          break;
        }
      }
    }
    damage_.clear();
    if (need_cursor) {
      paint_cursor();
    }
    for (uint32_t id : damage_acks_) {
      davewm::phaser::ServerMessage done;
      done.mutable_damage_done()->set_window_id(id);
      (void)publish(done);
    }
    damage_acks_.clear();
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
    const size_t n = tmsg.Size();
    std::vector<unsigned char> storage(n + 64);
    const uintptr_t raw = reinterpret_cast<uintptr_t>(storage.data());
    unsigned char* aligned = reinterpret_cast<unsigned char*>(
        (raw + 15u) & ~uintptr_t{15});
    std::memcpy(aligned, tmsg.Data(), n);
    auto t2 = davewm::phaser::ServerMessage::CreateReadonly(aligned, n);
    const bool ok = t2.has_key() && t2.key().code() == 0x61;
    log_line(ok ? "davewm: native Key roundtrip ok"
                : "davewm: native Key roundtrip FAIL");
  }

  paint_scene();
  play_startup_chime();

  for (;;) {
    pollfd pfds[64];
    nfds_t n = 0;
    pfds[n++] = {server_.request_fd(), POLLIN, 0};
    if (input_ && input_->fd() >= 0) {
      pfds[n++] = {input_->fd(), POLLIN, 0};
    }
    // Damage wakes this poll through the subspace eventfd. A short timeout
    // still drains requests if a wake is late, so animation is not capped
    // at 20 fps by the idle wait.
    if (poll(pfds, n, 8) < 0) {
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

    if (input_) {
      input_->drain(fb_.width(), fb_.height(), ptr_, *this);
      if (ptr_.moved && focus_ && *focus_ < windows_.size()) {
        Window& w = windows_[*focus_];
        if (ptr_.dragging && !w.fullscreen && !w.undecorated && !w.popup) {
          const int nx = ptr_.x - ptr_.drag_off_x;
          const int ny = ptr_.y - ptr_.drag_off_y;
          if (nx != w.x || ny != w.y) {
            const int old_x = w.x;
            const int old_y = w.y;
            const int ww = static_cast<int>(w.w);
            const int wh = w.outer_h();
            w.x = nx;
            w.y = ny;
            add_dirty(old_x, old_y, ww, wh);
            add_dirty(w.x, w.y, ww, wh);
          }
        } else if (ptr_.resizing && !w.fullscreen && !w.undecorated &&
                   !w.popup) {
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
          if (static_cast<uint32_t>(nw) != w.w ||
              static_cast<uint32_t>(nh) != w.h) {
            add_dirty(w.x, w.y, static_cast<int>(w.w),
                      w.outer_h());
            w.w = static_cast<uint32_t>(nw);
            w.h = static_cast<uint32_t>(nh);
            add_dirty(w.x, w.y, static_cast<int>(w.w), w.outer_h());
          }
        }
      }
    }

    auto drain = [&]() {
      server_.drain_requests([&](const davewm::phaser::ClientMessage& msg) {
        if (msg.has_set_clipboard()) {
          const auto text = msg.set_clipboard().text();
          publish_clipboard(std::string(text.data(), text.size()));
          return;
        }
        if (msg.has_damage()) {
          WindowDamage d;
          d.id = msg.damage().id();
          d.x = msg.damage().x();
          d.y = msg.damage().y();
          d.w = msg.damage().width();
          d.h = msg.damage().height();
          damage_.push_back(d);
          damage_acks_.push_back(d.id);
          return;
        }
        const bool created = msg.has_create_window();
        handle_client_message(msg, windows_, next_id_, focus_, fb_.info().width,
                              fb_.info().height, need_full_paint_, damage_,
                              server_);
        // WindowId is already published. The clipboard follows it, so the
        // new subscriber still has that frame waiting after it reads the id.
        if (created) {
          send_clipboard();
        }
      });
    };
    drain();
    reap_dead_clients();

    if (!logged_in()) {
      const uint64_t now = mono_ms();
      if (login_caret_epoch_ms_ == 0) {
        login_caret_epoch_ms_ = now;
      }
      const bool on =
          ((now - login_caret_epoch_ms_) / kLoginCaretMs) % 2 == 0;
      if (on != login_caret_on_) {
        login_caret_on_ = on;
        int cx = 0, cy = 0, cw = 0, ch = 0;
        login_.caret_rect(fb_.width(), fb_.height(), &cx, &cy, &cw, &ch);
        add_dirty(cx, cy, cw, ch);
      }
    }

    flush_pointer_work();
    // A client can publish the next frame while this one is being copied.
    drain();
    if (!damage_.empty() || has_dirty_ || need_full_paint_) {
      flush_pointer_work();
    }

    int stt = 0;
    pid_t dead = 0;
    while ((dead = waitpid(-1, &stt, WNOHANG)) > 0) {
      log_fmt("davewm: child {} exited status=0x{:x}", static_cast<int>(dead),
              stt);
    }
    reap_dead_clients();
  }
}

}  // namespace davewm
