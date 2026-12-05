// SPDX-License-Identifier: Apache-2.0
// /bin/davewm: rudimentary framebuffer compositor for DaveOS.
#include "fb_abi.h"
#include "font8x8_basic.h"
#include "input_abi.h"
#include "proto/davewm.phaser.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr uint32_t kProtoVersion = 1;
constexpr int kTitleH = 24;
constexpr int kMenuH = 36;
constexpr int kCloseSize = 16;
constexpr int kCursorW = 12;
constexpr int kCursorH = 12;
/* Relative HID deltas are tiny; scale so a 2560-wide desktop is traversable. */
constexpr int kPtrScale = 4;
constexpr size_t kMaxMsg = 65536;
constexpr const char* kSockPath = "/run/davewm.sock";

bool write_all(int fd, const char* p, size_t n) {
  while (n > 0) {
    ssize_t w = write(fd, p, n);
    if (w < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (w == 0) return false;
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

bool read_all(int fd, char* p, size_t n) {
  while (n > 0) {
    ssize_t r = read(fd, p, n);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (r == 0) return false;
    p += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

template <typename Msg>
bool send_frame(int fd, const Msg& msg) {
  /* SerializeToArray = protobuf wire; length must be SerializedSize(), not
   * ByteSizeLong() (native Phaser ZeroCopySize). Wrong length → silent parse
   * failure and clients hang forever in Hello. */
  size_t n = msg.SerializedSize();
  if (n == 0 || n > kMaxMsg) return false;
  std::vector<char> buf(n);
  if (!msg.SerializeToArray(buf.data(), buf.size())) return false;
  uint32_t len = static_cast<uint32_t>(n);
  char hdr[4] = {static_cast<char>(len & 0xff),
                 static_cast<char>((len >> 8) & 0xff),
                 static_cast<char>((len >> 16) & 0xff),
                 static_cast<char>((len >> 24) & 0xff)};
  return write_all(fd, hdr, 4) && write_all(fd, buf.data(), buf.size());
}

bool recv_frame(int fd, std::string* out) {
  char hdr[4];
  if (!read_all(fd, hdr, 4)) return false;
  uint32_t len = static_cast<uint8_t>(hdr[0]) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(hdr[1])) << 8) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(hdr[2])) << 16) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(hdr[3])) << 24);
  if (len == 0 || len > kMaxMsg) return false;
  out->assign(len, '\0');
  return read_all(fd, out->data(), len);
}

void put_glyph(uint8_t* pix, uint32_t stride, int x, int y, char ch,
               uint32_t fg) {
  if (ch < 0 || ch >= 128) ch = '?';
  for (int py = 0; py < 8; py++) {
    uint8_t row = font8x8_basic[static_cast<unsigned char>(ch)][py];
    for (int px = 0; px < 8; px++) {
      if (((row >> px) & 1) == 0) continue;
      int xx = x + px;
      int yy = y + py;
      if (xx < 0 || yy < 0) continue;
      std::memcpy(pix + static_cast<size_t>(yy) * stride +
                      static_cast<size_t>(xx) * 4,
                  &fg, 4);
    }
  }
}

void draw_text(uint8_t* pix, uint32_t stride, int x, int y, const char* s,
               uint32_t fg) {
  for (int i = 0; s[i]; i++) {
    put_glyph(pix, stride, x + i * 8, y, s[i], fg);
  }
}

void put_glyph_scaled(uint8_t* pix, uint32_t stride, int x, int y, char ch,
                      uint32_t fg, int scale) {
  if (ch < 0 || ch >= 128) ch = '?';
  for (int py = 0; py < 8; py++) {
    uint8_t row = font8x8_basic[static_cast<unsigned char>(ch)][py];
    for (int px = 0; px < 8; px++) {
      if (((row >> px) & 1) == 0) continue;
      for (int sy = 0; sy < scale; sy++) {
        for (int sx = 0; sx < scale; sx++) {
          int xx = x + px * scale + sx;
          int yy = y + py * scale + sy;
          if (xx < 0 || yy < 0) continue;
          std::memcpy(pix + static_cast<size_t>(yy) * stride +
                          static_cast<size_t>(xx) * 4,
                      &fg, 4);
        }
      }
    }
  }
}

void draw_text_scaled(uint8_t* pix, uint32_t stride, int x, int y, const char* s,
                      uint32_t fg, int scale) {
  for (int i = 0; s[i]; i++) {
    put_glyph_scaled(pix, stride, x + i * 8 * scale, y, s[i], fg, scale);
  }
}

void fill_rect(uint8_t* pix, uint32_t stride, int x, int y, int w, int h,
               uint32_t color, int scr_w, int scr_h) {
  if (w <= 0 || h <= 0) return;
  if (x < 0) {
    w += x;
    x = 0;
  }
  if (y < 0) {
    h += y;
    y = 0;
  }
  if (x + w > scr_w) w = scr_w - x;
  if (y + h > scr_h) h = scr_h - y;
  if (w <= 0 || h <= 0) return;
  /* Fill first row, then memcpy it down. */
  uint8_t* row0 = pix + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
  uint32_t* p = reinterpret_cast<uint32_t*>(row0);
  for (int xx = 0; xx < w; xx++) p[xx] = color;
  const size_t row_bytes = static_cast<size_t>(w) * 4;
  for (int yy = 1; yy < h; yy++) {
    std::memcpy(pix + static_cast<size_t>(y + yy) * stride +
                    static_cast<size_t>(x) * 4,
                row0, row_bytes);
  }
}

bool fb_write(int fd, uint64_t off, const uint8_t* buf, size_t n) {
  if (lseek(fd, static_cast<off_t>(off), SEEK_SET) < 0) return false;
  return write_all(fd, reinterpret_cast<const char*>(buf), n);
}

/* Blit a rectangle of |src| (screen-sized, |stride| bytes/row) to the fb. */
void fb_blit_rect(int fd, const uint8_t* src, uint32_t stride, int scr_w,
                  int scr_h, int x, int y, int w, int h) {
  if (w <= 0 || h <= 0) return;
  if (x < 0) {
    w += x;
    x = 0;
  }
  if (y < 0) {
    h += y;
    y = 0;
  }
  if (x + w > scr_w) w = scr_w - x;
  if (y + h > scr_h) h = scr_h - y;
  if (w <= 0 || h <= 0) return;
  const size_t row_bytes = static_cast<size_t>(w) * 4;
  for (int row = 0; row < h; row++) {
    uint64_t off = static_cast<uint64_t>(y + row) * stride +
                   static_cast<uint64_t>(x) * 4;
    (void)fb_write(fd, off, src + off, row_bytes);
  }
}

struct Window {
  uint32_t id = 0;
  int client_fd = -1;
  std::string title;
  int32_t x = 40;
  int32_t y = 40;
  uint32_t w = 640;
  uint32_t h = 400;
  int shm_fd = -1;
  uint8_t* pixels = nullptr;
  size_t bytes = 0;
  uint32_t stride = 0;
  uint32_t buf_w = 0;
  uint32_t buf_h = 0;
};

struct ClientConn {
  int fd = -1;
  bool helloed = false;
};

struct State {
  int fb = -1;
  int listen_fd = -1;
  int input_fd = -1;
  int kbd_fd = -1;
  termios kbd_saved{};
  bool kbd_raw = false;
  DaveosFbInfo info{};
  /* Scene without the pointer. Pointer is overlayed with small dirty blits. */
  std::vector<uint8_t> scene;
  std::vector<uint8_t> cursor_patch;  // kCursorH rows × stride
  std::vector<Window> windows;
  std::vector<ClientConn> clients;
  uint32_t next_id = 1;
  int focus = -1;
  int ptr_x = 100;
  int ptr_y = 100;
  int cursor_x = -1;  // last drawn pointer
  int cursor_y = -1;
  bool dragging = false;
  int drag_off_x = 0;
  int drag_off_y = 0;
  bool btn_left = false;
  bool need_full_paint = false;
  bool ptr_moved = false;
  std::vector<uint32_t> damage_ids;  /* window ids to blit (not full scene) */
};

volatile sig_atomic_t g_spawn_req = 0;
volatile sig_atomic_t g_inject_keys = 0;

void on_sigusr1(int) { g_spawn_req = 1; }
void on_sigusr2(int) { g_inject_keys = 1; }

void log_line(const char* s) {
  int fd = open("/tmp/davewm.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (fd < 0) return;
  (void)write(fd, s, strlen(s));
  (void)write(fd, "\n", 1);
  close(fd);
  (void)write(STDERR_FILENO, s, strlen(s));
  (void)write(STDERR_FILENO, "\n", 1);
}

void spawn_terminal() {
  log_line("davewm: spawning /bin/dave-terminal");
  pid_t p = fork();
  if (p < 0) {
    log_line("davewm: fork failed for dave-terminal");
    return;
  }
  if (p == 0) {
    /* Drop inherited compositor fds so we do not hold the listen socket. */
    for (int fd = 3; fd < 64; fd++) {
      close(fd);
    }
    char* argv[] = {const_cast<char*>("/bin/dave-terminal"), nullptr};
    execv(argv[0], argv);
    int lfd = open("/tmp/dave-terminal.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (lfd >= 0) {
      const char msg[] = "exec /bin/dave-terminal failed\n";
      (void)write(lfd, msg, sizeof(msg) - 1);
      close(lfd);
    }
    _exit(127);
  }
  char buf[64];
  snprintf(buf, sizeof(buf), "davewm: forked dave-terminal pid %d", (int)p);
  log_line(buf);
}

int find_window_at(State& st, int x, int y) {
  for (int i = static_cast<int>(st.windows.size()) - 1; i >= 0; i--) {
    const Window& w = st.windows[static_cast<size_t>(i)];
    if (x >= w.x && x < w.x + static_cast<int>(w.w) && y >= w.y &&
        y < w.y + kTitleH + static_cast<int>(w.h)) {
      return i;
    }
  }
  return -1;
}

void raise_focus(State& st, int idx) {
  if (idx < 0 || idx >= static_cast<int>(st.windows.size())) return;
  if (st.focus >= 0 && st.focus < static_cast<int>(st.windows.size())) {
    davewm::phaser::ServerMessage msg;
    auto* f = msg.mutable_focus();
    f->set_window_id(st.windows[static_cast<size_t>(st.focus)].id);
    f->set_focused(false);
    (void)send_frame(st.windows[static_cast<size_t>(st.focus)].client_fd, msg);
  }
  Window w = st.windows[static_cast<size_t>(idx)];
  st.windows.erase(st.windows.begin() + idx);
  st.windows.push_back(w);
  st.focus = static_cast<int>(st.windows.size()) - 1;
  davewm::phaser::ServerMessage msg;
  auto* f = msg.mutable_focus();
  f->set_window_id(w.id);
  f->set_focused(true);
  (void)send_frame(w.client_fd, msg);
  st.need_full_paint = true;
}

void destroy_window(State& st, int idx) {
  if (idx < 0 || idx >= static_cast<int>(st.windows.size())) return;
  Window& w = st.windows[static_cast<size_t>(idx)];
  davewm::phaser::ServerMessage msg;
  msg.mutable_close()->set_window_id(w.id);
  (void)send_frame(w.client_fd, msg);
  if (w.pixels) munmap(w.pixels, w.bytes);
  if (w.shm_fd >= 0) close(w.shm_fd);
  st.windows.erase(st.windows.begin() + idx);
  if (st.focus == idx) st.focus = static_cast<int>(st.windows.size()) - 1;
  else if (st.focus > idx) st.focus--;
}

void paint_cursor(State& st) {
  const int sw = static_cast<int>(st.info.width);
  const int sh = static_cast<int>(st.info.height);
  const uint32_t stride = st.info.stride;
  const int x0 = st.ptr_x;
  const int y0 = st.ptr_y;
  const int w = std::min(kCursorW, sw - x0);
  const int h = std::min(kCursorH, sh - y0);
  if (w <= 0 || h <= 0 || x0 < 0 || y0 < 0) {
    st.cursor_x = -1;
    st.cursor_y = -1;
    return;
  }
  /* Build a patch from the scene, stamp the crosshair, blit only that rect. */
  for (int row = 0; row < h; row++) {
    const uint8_t* src = st.scene.data() +
                         static_cast<size_t>(y0 + row) * stride +
                         static_cast<size_t>(x0) * 4;
    uint8_t* dst = st.cursor_patch.data() + static_cast<size_t>(row) * stride;
    std::memcpy(dst, src, static_cast<size_t>(w) * 4);
  }
  auto stamp = [&](int lx, int ly) {
    if (lx < 0 || ly < 0 || lx >= w || ly >= h) return;
    uint32_t white = 0x00ffffff;
    std::memcpy(st.cursor_patch.data() + static_cast<size_t>(ly) * stride +
                    static_cast<size_t>(lx) * 4,
                &white, 4);
  };
  for (int i = 0; i < w; i++) stamp(i, 0);
  for (int i = 0; i < w; i++) stamp(i, 1);
  for (int i = 0; i < h; i++) stamp(0, i);
  for (int i = 0; i < h; i++) stamp(1, i);
  for (int row = 0; row < h; row++) {
    uint64_t off = static_cast<uint64_t>(y0 + row) * stride +
                   static_cast<uint64_t>(x0) * 4;
    (void)fb_write(st.fb, off,
                   st.cursor_patch.data() + static_cast<size_t>(row) * stride,
                   static_cast<size_t>(w) * 4);
  }
  st.cursor_x = x0;
  st.cursor_y = y0;
}

void erase_cursor(State& st) {
  if (st.cursor_x < 0) return;
  fb_blit_rect(st.fb, st.scene.data(), st.info.stride,
               static_cast<int>(st.info.width), static_cast<int>(st.info.height),
               st.cursor_x, st.cursor_y, kCursorW, kCursorH);
  st.cursor_x = -1;
  st.cursor_y = -1;
}

void update_pointer(State& st) {
  if (st.ptr_x == st.cursor_x && st.ptr_y == st.cursor_y) return;
  erase_cursor(st);
  paint_cursor(st);
}

void draw_window_into_scene(State& st, const Window& w) {
  const int sw = static_cast<int>(st.info.width);
  const int sh = static_cast<int>(st.info.height);
  const uint32_t stride = st.info.stride;
  uint8_t* pix = st.scene.data();
  fill_rect(pix, stride, w.x, w.y, static_cast<int>(w.w), kTitleH, 0x00304868,
            sw, sh);
  draw_text(pix, stride, w.x + 6, w.y + 8, w.title.c_str(), 0x00ffffff);
  fill_rect(pix, stride, w.x + static_cast<int>(w.w) - kCloseSize - 4, w.y + 4,
            kCloseSize, kCloseSize, 0x00c04040, sw, sh);
  if (w.pixels && w.buf_w && w.buf_h) {
    uint32_t copy_w = std::min(w.buf_w, w.w);
    int dst_x = w.x;
    uint32_t src_x0 = 0;
    if (dst_x < 0) {
      src_x0 = static_cast<uint32_t>(-dst_x);
      if (src_x0 >= copy_w) return;
      copy_w -= src_x0;
      dst_x = 0;
    }
    if (dst_x + static_cast<int>(copy_w) > sw) {
      copy_w = static_cast<uint32_t>(sw - dst_x);
    }
    for (uint32_t row = 0; row < w.buf_h && row < w.h; row++) {
      int yy = w.y + kTitleH + static_cast<int>(row);
      if (yy < 0 || yy >= sh) continue;
      const uint8_t* src = w.pixels + static_cast<size_t>(row) * w.stride +
                           static_cast<size_t>(src_x0) * 4;
      std::memcpy(pix + static_cast<size_t>(yy) * stride +
                      static_cast<size_t>(dst_x) * 4,
                  src, static_cast<size_t>(copy_w) * 4);
    }
  } else {
    fill_rect(pix, stride, w.x, w.y + kTitleH, static_cast<int>(w.w),
              static_cast<int>(w.h), 0x00000000, sw, sh);
  }
}

/* Fast path: redraw one window into the scene and blit only that rect. */
void paint_window(State& st, uint32_t id) {
  erase_cursor(st);
  for (const Window& w : st.windows) {
    if (w.id != id) continue;
    draw_window_into_scene(st, w);
    fb_blit_rect(st.fb, st.scene.data(), st.info.stride,
                 static_cast<int>(st.info.width),
                 static_cast<int>(st.info.height), w.x, w.y,
                 static_cast<int>(w.w), kTitleH + static_cast<int>(w.h));
    paint_cursor(st);
    return;
  }
}

void paint_scene(State& st) {
  const int sw = static_cast<int>(st.info.width);
  const int sh = static_cast<int>(st.info.height);
  const uint32_t stride = st.info.stride;
  uint8_t* pix = st.scene.data();
  fill_rect(pix, stride, 0, 0, sw, sh, 0x00101828, sw, sh);
  fill_rect(pix, stride, 0, 0, sw, kMenuH, 0x00202838, sw, sh);
  draw_text_scaled(pix, stride, 8, 8, "DaveOS", 0x00e0e0e0, 2);
  fill_rect(pix, stride, 140, 4, 280, kMenuH - 8, 0x00384858, sw, sh);
  draw_text_scaled(pix, stride, 148, 8, "New Terminal", 0x00ffffff, 2);
  draw_text_scaled(pix, stride, 440, 8, "F2 or Ctrl+N", 0x00a0a8b0, 2);

  for (const Window& w : st.windows) {
    draw_window_into_scene(st, w);
  }
  (void)fb_write(st.fb, 0, pix, st.scene.size());
  st.cursor_x = -1;
  st.cursor_y = -1;
  paint_cursor(st);
  st.need_full_paint = false;
  st.ptr_moved = false;
  st.damage_ids.clear();
}

void composite(State& st) { paint_scene(st); }

void handle_client_msg(State& st, ClientConn& c, const davewm::phaser::ClientMessage& msg) {
  if (msg.has_hello()) {
    davewm::phaser::ServerMessage reply;
    auto* hr = reply.mutable_hello_reply();
    hr->set_version(kProtoVersion);
    hr->set_screen_width(st.info.width);
    hr->set_screen_height(st.info.height);
    (void)send_frame(c.fd, reply);
    c.helloed = true;
    return;
  }
  if (!c.helloed) return;

  if (msg.has_create_window()) {
    const auto& cw = msg.create_window();
    Window w;
    w.id = st.next_id++;
    w.client_fd = c.fd;
    w.title = std::string(cw.title());
    w.w = cw.width() ? cw.width() : 640;
    w.h = cw.height() ? cw.height() : 400;
    w.x = cw.x() >= 0 ? cw.x() : 40 + static_cast<int>(w.id % 8) * 24;
    w.y = cw.y() >= 0 ? cw.y() : kMenuH + 20 + static_cast<int>(w.id % 8) * 24;
    st.windows.push_back(w);
    st.focus = static_cast<int>(st.windows.size()) - 1;
    davewm::phaser::ServerMessage reply;
    reply.mutable_window_id()->set_id(w.id);
    (void)send_frame(c.fd, reply);
    st.need_full_paint = true;
    return;
  }
  if (msg.has_destroy_window()) {
    uint32_t id = msg.destroy_window().id();
    for (size_t i = 0; i < st.windows.size(); i++) {
      if (st.windows[i].id == id) {
        destroy_window(st, static_cast<int>(i));
        st.need_full_paint = true;
        break;
      }
    }
    return;
  }
  if (msg.has_set_buffer()) {
    const auto& sb = msg.set_buffer();
    for (Window& w : st.windows) {
      if (w.id != sb.id()) continue;
      if (w.pixels) {
        munmap(w.pixels, w.bytes);
        w.pixels = nullptr;
      }
      if (w.shm_fd >= 0) {
        close(w.shm_fd);
        w.shm_fd = -1;
      }
      int fd = shm_open(std::string(sb.shm_path()).c_str(), O_RDONLY, 0);
      if (fd < 0) break;
      size_t bytes = static_cast<size_t>(sb.stride()) * sb.height();
      void* p = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
      if (p == MAP_FAILED) {
        close(fd);
        break;
      }
      w.shm_fd = fd;
      w.pixels = static_cast<uint8_t*>(p);
      w.bytes = bytes;
      w.stride = sb.stride();
      w.buf_w = sb.width();
      w.buf_h = sb.height();
      break;
    }
    return;
  }
  if (msg.has_damage()) {
    st.damage_ids.push_back(msg.damage().id());
    return;
  }
}

void drop_client(State& st, int fd) {
  for (int i = static_cast<int>(st.windows.size()) - 1; i >= 0; i--) {
    if (st.windows[static_cast<size_t>(i)].client_fd == fd) {
      destroy_window(st, i);
    }
  }
  for (size_t i = 0; i < st.clients.size(); i++) {
    if (st.clients[i].fd == fd) {
      close(fd);
      st.clients.erase(st.clients.begin() + static_cast<long>(i));
      break;
    }
  }
  st.need_full_paint = true;
}

void on_key(State& st, char c);

void handle_pointer_button(State& st, bool pressed) {
  st.btn_left = pressed;
  if (!pressed) {
    if (st.dragging) st.need_full_paint = true;
    st.dragging = false;
    if (st.focus >= 0) {
      Window& w = st.windows[static_cast<size_t>(st.focus)];
      davewm::phaser::ServerMessage msg;
      auto* b = msg.mutable_button();
      b->set_window_id(w.id);
      b->set_x(st.ptr_x - w.x);
      b->set_y(st.ptr_y - w.y - kTitleH);
      b->set_button(1);
      b->set_pressed(false);
      (void)send_frame(w.client_fd, msg);
    }
    return;
  }
  /* Any click on the menu bar opens a terminal. */
  if (st.ptr_y >= 0 && st.ptr_y < kMenuH) {
    char buf[64];
    snprintf(buf, sizeof(buf), "davewm: menu click at %d,%d", st.ptr_x,
             st.ptr_y);
    log_line(buf);
    spawn_terminal();
    return;
  }
  int idx = find_window_at(st, st.ptr_x, st.ptr_y);
  if (idx < 0) return;
  raise_focus(st, idx);
  idx = st.focus;
  Window& w = st.windows[static_cast<size_t>(idx)];
  if (st.ptr_x >= w.x + static_cast<int>(w.w) - kCloseSize - 4 &&
      st.ptr_x < w.x + static_cast<int>(w.w) - 4 && st.ptr_y >= w.y + 4 &&
      st.ptr_y < w.y + 4 + kCloseSize) {
    destroy_window(st, idx);
    st.need_full_paint = true;
  } else if (st.ptr_y < w.y + kTitleH) {
    st.dragging = true;
    st.drag_off_x = st.ptr_x - w.x;
    st.drag_off_y = st.ptr_y - w.y;
  } else {
    davewm::phaser::ServerMessage msg;
    auto* b = msg.mutable_button();
    b->set_window_id(w.id);
    b->set_x(st.ptr_x - w.x);
    b->set_y(st.ptr_y - w.y - kTitleH);
    b->set_button(1);
    b->set_pressed(true);
    (void)send_frame(w.client_fd, msg);
  }
}

void on_input_event(State& st, const DaveosInputEvent& ev) {
  if (ev.type == DAVEOS_EV_REL && ev.code == DAVEOS_REL_X) {
    st.ptr_x = std::clamp(st.ptr_x + ev.value * kPtrScale, 0,
                          static_cast<int>(st.info.width) - 1);
    st.ptr_moved = true;
  } else if (ev.type == DAVEOS_EV_REL && ev.code == DAVEOS_REL_Y) {
    st.ptr_y = std::clamp(st.ptr_y + ev.value * kPtrScale, 0,
                          static_cast<int>(st.info.height) - 1);
    st.ptr_moved = true;
  } else if (ev.type == DAVEOS_EV_ABS && ev.code == DAVEOS_ABS_X) {
    /* QEMU tablet: 0..32767 → screen pixels (host cursor tracks guest). */
    int sw = static_cast<int>(st.info.width);
    st.ptr_x = std::clamp(ev.value * (sw - 1) / 32767, 0, sw - 1);
    st.ptr_moved = true;
  } else if (ev.type == DAVEOS_EV_ABS && ev.code == DAVEOS_ABS_Y) {
    int sh = static_cast<int>(st.info.height);
    st.ptr_y = std::clamp(ev.value * (sh - 1) / 32767, 0, sh - 1);
    st.ptr_moved = true;
  } else if (ev.type == DAVEOS_EV_KEY && ev.code == DAVEOS_BTN_LEFT) {
    char buf[80];
    snprintf(buf, sizeof(buf), "davewm: BTN_LEFT val=%d at %d,%d",
             ev.value, st.ptr_x, st.ptr_y);
    log_line(buf);
    handle_pointer_button(st, ev.value != 0);
  } else if (ev.type == DAVEOS_EV_KEY && ev.code < 256 && ev.value != 0) {
    on_key(st, static_cast<char>(ev.code));
  }
  if (st.dragging && st.focus >= 0 && st.ptr_moved) {
    Window& w = st.windows[static_cast<size_t>(st.focus)];
    w.x = st.ptr_x - st.drag_off_x;
    w.y = st.ptr_y - st.drag_off_y;
    st.need_full_paint = true;
  }
}

void flush_pointer_work(State& st) {
  if (st.need_full_paint || st.dragging) {
    paint_scene(st);
    return;
  }
  if (!st.damage_ids.empty()) {
    /* Deduplicate and blit only damaged windows — not the whole 2560x1920. */
    for (size_t i = 0; i < st.damage_ids.size(); i++) {
      uint32_t id = st.damage_ids[i];
      bool seen = false;
      for (size_t j = 0; j < i; j++) {
        if (st.damage_ids[j] == id) {
          seen = true;
          break;
        }
      }
      if (!seen) paint_window(st, id);
    }
    st.damage_ids.clear();
  }
  if (st.ptr_moved) {
    update_pointer(st);
    st.ptr_moved = false;
  }
}

bool send_key_byte(State& st, char c) {
  if (st.focus < 0) return false;
  Window& w = st.windows[static_cast<size_t>(st.focus)];
  davewm::phaser::ServerMessage msg;
  auto* k = msg.mutable_key();
  k->set_window_id(w.id);
  /* Deliver via uint32 |code| — nested string/bytes on ServerMessage arrive
   * empty after ParseFromArray on this Phaser path. */
  k->set_code(static_cast<uint32_t>(static_cast<unsigned char>(c)));
  return send_frame(w.client_fd, msg);
}

void on_key(State& st, char c) {
  /* Hotkeys arrive as ESC-prefixed chords from xhci (Option/Ctrl+N, F2, …). */
  static bool saw_esc = false;
  if (c == 0x1b) {
    saw_esc = true;
    return;
  }
  if (saw_esc) {
    saw_esc = false;
    if (c == 'n' || c == 'N' || c == 't' || c == 'T' || c == '2') {
      spawn_terminal();
      return;
    }
    if (c == '\t') {
      if (!st.windows.empty()) {
        int next = (st.focus + 1) % static_cast<int>(st.windows.size());
        raise_focus(st, next);
        st.need_full_paint = true;
      }
      return;
    }
    if (c == 0x04) {  // Alt+F4
      if (st.focus >= 0) {
        destroy_window(st, st.focus);
        st.need_full_paint = true;
      }
      return;
    }
    /* CSI / unknown ESC sequence: forward ESC then |c|. */
    (void)send_key_byte(st, 0x1b);
    /* Fall through to send |c| as well. */
  }
  if (c == 0x0e) {  // bare Ctrl+N (legacy)
    spawn_terminal();
    return;
  }
  (void)send_key_byte(st, c);
}

}  // namespace

int main() {
  State st;
  st.fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
  if (st.fb < 0) {
    static const char msg[] = "davewm: no /dev/fb0\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    return 1;
  }
  if (ioctl(st.fb, DAVEOS_FBIOGET_INFO, &st.info) != 0) return 1;
  if (st.info.width < 2560 || st.info.height < 1920) {
    DaveosFbMode want{};
    want.width = 2560;
    want.height = 1920;
    want.format = DAVEOS_FB_XRGB8888;
    want.port = st.info.port;
    if (ioctl(st.fb, DAVEOS_FBIOSET_MODE, &want) == 0) {
      (void)ioctl(st.fb, DAVEOS_FBIOGET_INFO, &st.info);
    }
  }
  st.scene.assign(static_cast<size_t>(st.info.stride) * st.info.height, 0);
  st.cursor_patch.assign(static_cast<size_t>(st.info.stride) * kCursorH, 0);

  (void)mkdir("/run", 0755);
  (void)unlink(kSockPath);
  st.listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (st.listen_fd < 0) return 1;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, kSockPath, sizeof(addr.sun_path) - 1);
  if (bind(st.listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) !=
          0 ||
      listen(st.listen_fd, 32) != 0) {
    return 1;
  }
  (void)fcntl(st.listen_fd, F_SETFL, O_NONBLOCK);
  (void)fcntl(st.listen_fd, F_SETFD, FD_CLOEXEC);

  /* Keys and pointer both arrive on event0 (xhci mirrors keyboard there). */
  st.input_fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (st.input_fd < 0) {
    log_line("davewm: open /dev/input/event0 failed");
  }

  signal(SIGUSR1, on_sigusr1);
  signal(SIGUSR2, on_sigusr2);

  /* Self-check: Key with |code| must survive protobuf round-trip. */
  {
    davewm::phaser::ServerMessage tmsg;
    tmsg.mutable_key()->set_window_id(1);
    tmsg.mutable_key()->set_code(0x61);
    size_t tn = tmsg.SerializedSize();
    std::vector<char> tbuf(tn);
    bool ser = tn > 0 && tmsg.SerializeToArray(tbuf.data(), tbuf.size());
    davewm::phaser::ServerMessage t2;
    bool ok = ser && t2.ParseFromArray(tbuf.data(), tbuf.size()) &&
              t2.has_key() && t2.key().code() == 0x61;
    log_line(ok ? "davewm: Key(code) roundtrip ok"
                : "davewm: Key(code) roundtrip FAIL");
  }

  composite(st);
  spawn_terminal();

  for (;;) {
    pollfd pfds[64];
    nfds_t n = 0;
    pfds[n++] = {st.listen_fd, POLLIN, 0};
    if (st.input_fd >= 0) pfds[n++] = {st.input_fd, POLLIN, 0};
    size_t client_base = n;
    for (auto& c : st.clients) {
      if (n < 64) pfds[n++] = {c.fd, POLLIN, 0};
    }
    /* Short timeout so SIGUSR1 / deferred paint still run. */
    if (poll(pfds, n, 50) < 0) {
      if (errno == EINTR) {
        if (g_spawn_req) {
          g_spawn_req = 0;
          spawn_terminal();
        }
        continue;
      }
      break;
    }
    if (g_spawn_req) {
      g_spawn_req = 0;
      spawn_terminal();
    }
    if (g_inject_keys) {
      g_inject_keys = 0;
      log_line("davewm: SIGUSR2 inject root\\n");
      const char* inj = "root\n";
      for (const char* p = inj; *p; p++) (void)send_key_byte(st, *p);
    }
    /* Accept every pending connection before talking to clients / painting. */
    for (;;) {
      int cfd = accept(st.listen_fd, nullptr, nullptr);
      if (cfd < 0) break;
      (void)fcntl(cfd, F_SETFD, FD_CLOEXEC);
      st.clients.push_back(ClientConn{cfd, false});
      char abuf[48];
      snprintf(abuf, sizeof(abuf), "davewm: accept client fd=%d", cfd);
      log_line(abuf);
    }
    /* Always drain input (nonblocking) before client work / paint. */
    if (st.input_fd >= 0) {
      DaveosInputEvent evs[64];
      for (;;) {
        ssize_t r = read(st.input_fd, evs, sizeof(evs));
        if (r <= 0) break;
        size_t count = static_cast<size_t>(r) / sizeof(DaveosInputEvent);
        for (size_t i = 0; i < count; i++) on_input_event(st, evs[i]);
      }
    }
    /* Drain every pending client message (Hello → CreateWindow → …) before
     * any framebuffer blit so new terminals are not starved by paint. */
    for (size_t i = 0; i < st.clients.size();) {
      size_t pidx = client_base + i;
      short revents = (pidx < n) ? pfds[pidx].revents : POLLIN;
      /* Newly accepted clients were not in pfds — still try to read. */
      if (revents & (POLLERR | POLLHUP)) {
        drop_client(st, st.clients[i].fd);
        continue;
      }
      for (;;) {
        pollfd one{st.clients[i].fd, POLLIN, 0};
        if (poll(&one, 1, 0) <= 0) break;
        if (one.revents & (POLLERR | POLLHUP)) {
          drop_client(st, st.clients[i].fd);
          goto next_client;
        }
        if (!(one.revents & POLLIN)) break;
        std::string raw;
        if (!recv_frame(st.clients[i].fd, &raw)) {
          drop_client(st, st.clients[i].fd);
          goto next_client;
        }
        davewm::phaser::ClientMessage msg;
        if (msg.ParseFromArray(raw.data(), raw.size())) {
          handle_client_msg(st, st.clients[i], msg);
        } else {
          char ebuf[64];
          snprintf(ebuf, sizeof(ebuf), "davewm: parse fail len=%zu",
                   raw.size());
          log_line(ebuf);
        }
      }
      i++;
    next_client:
      continue;
    }
    flush_pointer_work(st);
    int stt = 0;
    pid_t dead = 0;
    while ((dead = waitpid(-1, &stt, WNOHANG)) > 0) {
      char wbuf[80];
      snprintf(wbuf, sizeof(wbuf), "davewm: child %d exited status=0x%x",
               (int)dead, stt);
      log_line(wbuf);
    }
  }

  return 0;
}
