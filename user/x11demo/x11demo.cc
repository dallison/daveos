// SPDX-License-Identifier: Apache-2.0
// Minimal X11 protocol client: map a window, draw, print input.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <vector>

namespace {

int g_fd = -1;
uint16_t g_seq = 0;
uint32_t g_base = 0;
uint32_t g_root = 0;
uint32_t g_win = 0;
uint32_t g_gc = 0;

bool write_all(const void* p, size_t n) {
  const auto* b = static_cast<const uint8_t*>(p);
  size_t off = 0;
  while (off < n) {
    ssize_t w = write(g_fd, b + off, n - off);
    if (w <= 0) {
      return false;
    }
    off += static_cast<size_t>(w);
  }
  return true;
}

bool read_all(void* p, size_t n) {
  auto* b = static_cast<uint8_t*>(p);
  size_t off = 0;
  while (off < n) {
    ssize_t r = read(g_fd, b + off, n - off);
    if (r <= 0) {
      return false;
    }
    off += static_cast<size_t>(r);
  }
  return true;
}

bool read_event_timeout(uint8_t ev[32], int timeout_ms) {
  pollfd pfd{g_fd, POLLIN, 0};
  const int pr = poll(&pfd, 1, timeout_ms);
  if (pr <= 0) {
    return false;
  }
  return read_all(ev, 32);
}

void put16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
}

void put32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

uint16_t get16(const uint8_t* p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t get32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24));
}

bool send_req(uint8_t* req, uint16_t units) {
  put16(req + 2, units);
  g_seq++;
  return write_all(req, static_cast<size_t>(units) * 4u);
}

}  // namespace

int main() {
  const char* path = "/tmp/.X11-unix/X0";
  g_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (g_fd < 0) {
    perror("socket");
    return 1;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
  if (connect(g_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    perror("connect");
    return 1;
  }

  uint8_t setup[12] = {};
  setup[0] = 'l';
  put16(setup + 2, 11);
  put16(setup + 4, 0);
  if (!write_all(setup, 12)) {
    return 1;
  }
  uint8_t hdr[8];
  if (!read_all(hdr, 8) || hdr[0] != 1) {
    fprintf(stderr, "x11demo: setup failed\n");
    return 1;
  }
  const uint16_t extra = get16(hdr + 6);
  std::vector<uint8_t> rest(static_cast<size_t>(extra) * 4u);
  if (!read_all(rest.data(), rest.size())) {
    return 1;
  }
  g_base = get32(rest.data() + 4);
  // After resource-id-base/mask/motion, vendor length at offset 16 of rest?
  // rest starts at release-number (setup byte 8). 
  // setup: 0 success, 2 major, 4 minor, 6 extra, 8 release, 12 base
  // rest[0] is release, rest[4] is base. Good.
  // Screen info starts after vendor pad. Parse root from a known layout:
  // vendor length at rest offset 16 (setup byte 24).
  const uint16_t vlen = get16(rest.data() + 16);
  const uint16_t vpad = static_cast<uint16_t>((vlen + 3u) & ~3u);
  const size_t formats = rest[21];  // setup byte 29 -> rest 21
  size_t off = 32 + vpad + formats * 8u;
  if (off + 4 > rest.size()) {
    fprintf(stderr, "x11demo: short setup\n");
    return 1;
  }
  g_root = get32(rest.data() + off);
  g_win = g_base + 1;
  g_gc = g_base + 2;

  uint8_t cw[32] = {};
  cw[0] = 1;  // CreateWindow
  cw[1] = 24;
  put32(cw + 4, g_win);
  put32(cw + 8, g_root);
  put16(cw + 12, 40);
  put16(cw + 14, 40);
  put16(cw + 16, 320);
  put16(cw + 18, 200);
  put16(cw + 22, 1);  // InputOutput
  put32(cw + 24, 0);  // visual copy from parent
  put32(cw + 28, (1u << 1) | (1u << 11));  // BackPixel | EventMask
  put16(cw + 2, 10);
  uint8_t extra_cw[8];
  put32(extra_cw, 0x00204080);
  put32(extra_cw + 4, 0x8000 | 0x1 | 0x4 | 0x8 | 0x40);  // expose, key, button, motion
  if (!write_all(cw, 32) || !write_all(extra_cw, 8)) {
    return 1;
  }
  g_seq++;

  uint8_t gc[20] = {};
  gc[0] = 55;  // CreateGC
  put32(gc + 4, g_gc);
  put32(gc + 8, g_win);
  put32(gc + 12, (1u << 2) | (1u << 3));
  put32(gc + 16, 0x00ffffff);
  // Need 24 bytes: header 16 + fg, then bg
  uint8_t gcfull[24] = {};
  memcpy(gcfull, gc, 16);
  put32(gcfull + 12, (1u << 2) | (1u << 3));
  put32(gcfull + 16, 0x00f0f0f0);
  put32(gcfull + 20, 0x00204080);
  if (!send_req(gcfull, 6)) {
    return 1;
  }

  uint8_t map[8] = {};
  map[0] = 8;
  put32(map + 4, g_win);
  if (!send_req(map, 2)) {
    return 1;
  }

  uint8_t fill[20] = {};
  fill[0] = 70;
  put32(fill + 4, g_win);
  put32(fill + 8, g_gc);
  put16(fill + 12, 20);
  put16(fill + 14, 20);
  put16(fill + 16, 120);
  put16(fill + 18, 60);
  if (!send_req(fill, 5)) {
    return 1;
  }

  const char* text = "DaveOS X11";
  const uint8_t n = static_cast<uint8_t>(strlen(text));
  uint8_t img[32] = {};
  img[0] = 76;
  img[1] = n;
  put32(img + 4, g_win);
  put32(img + 8, g_gc);
  put16(img + 12, 24);
  put16(img + 14, 120);
  memcpy(img + 16, text, n);
  const uint16_t units = static_cast<uint16_t>((16 + n + 3) / 4);
  if (!send_req(img, units)) {
    return 1;
  }

  printf("x11demo: mapped window 0x%x\n", g_win);
  fflush(stdout);

  // Drain events briefly so a test can finish without hanging on input.
  bool saw_expose = false;
  for (int i = 0; i < 8; i++) {
    uint8_t ev[32];
    if (!read_event_timeout(ev, 1500)) {
      break;
    }
    if (ev[0] == 12) {
      printf("x11demo: expose\n");
      saw_expose = true;
    } else if (ev[0] == 2) {
      printf("x11demo: key %u\n", ev[1]);
      break;
    } else if (ev[0] == 4) {
      printf("x11demo: button %u at %d,%d\n", ev[1],
             static_cast<int16_t>(get16(ev + 24)),
             static_cast<int16_t>(get16(ev + 26)));
    }
    fflush(stdout);
  }
  printf("x11demo: done%s\n", saw_expose ? " expose" : "");
  return saw_expose ? 0 : 1;
}
