// SPDX-License-Identifier: Apache-2.0

#include "server.h"

#include "adastra_notify.h"
#include "font6x13.h"
#include "keyboard.h"
#include "proto.h"
#include "wire.h"

#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <utility>

namespace xserver {
namespace {

std::atomic<bool> g_stop{false};

int64_t monotonic_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

uint16_t input_state(uint32_t mods, uint16_t buttons) {
  if (mods & 0x22) {
    buttons |= 1;  // Shift
  }
  if (mods & 0x11) {
    buttons |= 4;  // Control
  }
  if (mods & 0x44) {
    buttons |= 8;  // Mod1 (Alt)
  }
  return buttons;
}

/* Core keyboard and pointer events share the same wire layout. */
void input_event(uint8_t* ev, const Window& w, int x, int y, uint16_t state) {
  const uint32_t time = static_cast<uint32_t>(monotonic_ns() / 1000000);
  const int16_t rx = static_cast<int16_t>(w.x + x);
  const int16_t ry = static_cast<int16_t>(w.y + y);
  const int16_t ex = static_cast<int16_t>(x);
  const int16_t ey = static_cast<int16_t>(y);
  memcpy(ev + 4, &time, 4);
  memcpy(ev + 8, &kRoot, 4);
  memcpy(ev + 12, &w.id, 4);
  memcpy(ev + 20, &rx, 2);
  memcpy(ev + 22, &ry, 2);
  memcpy(ev + 24, &ex, 2);
  memcpy(ev + 26, &ey, 2);
  memcpy(ev + 28, &state, 2);
  ev[30] = 1;
}

}  // namespace

void request_stop() { g_stop.store(true); }

XServer::XServer(bool rootful) : rootful_(rootful) {}

Result<std::unique_ptr<XServer>> XServer::create(bool rootful) {
  auto server = std::unique_ptr<XServer>(new XServer(rootful));
  if (!server->init()) {
    return std::unexpected(Error{"xserver: failed to start"});
  }
  return server;
}

bool XServer::init() {
  /* On serial QEMU, waiting for a framebuffer is the ready state.
   * Keep polling for a late device without notifying Flight twice. */
  bool headless_notified = false;
  while (!g_stop.load() && access("/dev/fb0", F_OK) != 0) {
    if (errno != ENOENT) {
      perror("xserver: access /dev/fb0");
      return false;
    }
    if (!headless_notified) {
      adastra_notify_ready();
      headless_notified = true;
    }
    usleep(200000);
  }
  if (g_stop.load()) {
    return false;
  }
  bool connected = false;
  for (int i = 0; i < 50 && !g_stop.load(); i++) {
    if (wm_.connect("xserver")) {
      connected = true;
      break;
    }
    usleep(100000);
  }
  if (!connected) {
    fprintf(stderr, "xserver: cannot connect to davewm\n");
    return false;
  }
  screen_w_ = static_cast<int>(wm_.screen_width());
  screen_h_ = static_cast<int>(wm_.screen_height());
  if (screen_w_ < 320) {
    screen_w_ = 800;
  }
  if (screen_h_ < 200) {
    screen_h_ = 600;
  }

  seed_atoms();
  Window root;
  root.id = kRoot;
  root.w = screen_w_;
  root.h = screen_h_;
  root.mapped = true;
  root.bg = 0x00202020;
  root.bits.reset(root.w, root.h, root.bg);
  windows_[kRoot] = std::move(root);

  if (rootful_) {
    Window* r = window(kRoot);
    r->w = screen_w_ > 80 ? screen_w_ - 80 : screen_w_;
    r->h = screen_h_ > 120 ? screen_h_ - 120 : screen_h_;
    r->bits.reset(r->w, r->h, r->bg);
    if (!attach_davewm(r, "X11", false)) {
      fprintf(stderr, "xserver: cannot create davewm window\n");
      return false;
    }
    present_window(r);
  }

  constexpr const char* kPath = "/tmp/.X11-unix/X0";
  listen_fd_ = listen_x(kPath);
  if (!listen_fd_) {
    fprintf(stderr, "xserver: cannot listen on %s\n", kPath);
    return false;
  }
  abstract_fd_ = listen_abstract(kPath);
  if (!abstract_fd_) {
    fprintf(stderr, "xserver: cannot listen on abstract %s\n", kPath);
    return false;
  }
  setvbuf(stderr, nullptr, _IONBF, 0);
  fprintf(stderr, "xserver: listening on %s (%s)\n", kPath,
          rootful_ ? "rootful" : "rootless");
  if (!headless_notified && !g_stop.load()) {
    adastra_notify_ready();
  }
  return true;
}

void XServer::seed_atoms() {
  static constexpr const char* kPre[] = {
      "PRIMARY",        "SECONDARY",     "ARC",           "ATOM",
      "BITMAP",         "CARDINAL",      "COLORMAP",      "CURSOR",
      "CUT_BUFFER0",    "DRAWABLE",      "FONT",          "INTEGER",
      "PIXMAP",         "POINT",         "RECTANGLE",     "RESOURCE_MANAGER",
      "RGB_COLOR_MAP",  "RGB_BEST_MAP",  "RGB_BLUE_MAP",  "RGB_DEFAULT_MAP",
      "RGB_GRAY_MAP",   "RGB_GREEN_MAP", "RGB_RED_MAP",   "STRING",
      "VISUALID",       "WINDOW",        "WM_COMMAND",    "WM_HINTS",
      "WM_CLIENT_MACHINE", "WM_ICON_NAME", "WM_ICON_SIZE", "WM_NAME",
      "WM_NORMAL_HINTS", "WM_SIZE_HINTS", "WM_ZOOM_HINTS", "MIN_SPACE",
      "NORM_SPACE",     "MAX_SPACE",     "END_SPACE",     "SUPERSCRIPT_X",
      "SUPERSCRIPT_Y",  "SUBSCRIPT_X",   "SUBSCRIPT_Y",   "UNDERLINE_POSITION",
      "UNDERLINE_THICKNESS", "STRIKEOUT_ASCENT", "STRIKEOUT_DESCENT",
      "ITALIC_ANGLE",   "X_HEIGHT",      "QUAD_WIDTH",    "WEIGHT",
      "POINT_SIZE",     "RESOLUTION",    "COPYRIGHT",     "NOTICE",
      "FONT_NAME",      "FAMILY_NAME",   "FULL_NAME",     "CAP_HEIGHT",
      "WM_CLASS",       "WM_TRANSIENT_FOR",
  };
  for (const char* n : kPre) {
    (void)intern_atom(n, false);
  }
}

uint32_t XServer::intern_atom(const std::string& name, bool only_if_exists) {
  for (const auto& a : atoms_) {
    if (a.second == name) {
      return a.first;
    }
  }
  if (only_if_exists) {
    return 0;
  }
  const uint32_t atom = next_atom_++;
  atoms_.push_back({atom, name});
  return atom;
}

const char* XServer::atom_name(uint32_t atom) const {
  for (const auto& a : atoms_) {
    if (a.first == atom) {
      return a.second.c_str();
    }
  }
  return "";
}

Window* XServer::window(uint32_t id) {
  auto it = windows_.find(id);
  return it == windows_.end() ? nullptr : &it->second;
}

const Window* XServer::window(uint32_t id) const {
  auto it = windows_.find(id);
  return it == windows_.end() ? nullptr : &it->second;
}

Surface* XServer::drawable(uint32_t id) {
  if (Window* w = window(id)) {
    return &w->bits;
  }
  auto pit = pixmaps_.find(id);
  if (pit != pixmaps_.end()) {
    return &pit->second.bits;
  }
  return nullptr;
}

Window* XServer::top_level_of(uint32_t id) {
  Window* w = window(id);
  if (w == nullptr) {
    return nullptr;
  }
  while (w->parent != 0 && w->parent != kRoot) {
    Window* parent = window(w->parent);
    if (parent == nullptr) {
      break;
    }
    w = parent;
  }
  if (w->id == kRoot) {
    return window(kRoot);
  }
  return w;
}

Window* XServer::window_from_davewm(uint32_t id) {
  for (auto& kv : windows_) {
    if (kv.second.davewm_id == id) {
      return &kv.second;
    }
  }
  return nullptr;
}

Client* XServer::client_for_window(uint32_t wid) {
  const Window* w = window(wid);
  if (w == nullptr) {
    return nullptr;
  }
  for (auto& c : clients_) {
    if (c->alive() && c->id_base() == w->client) {
      return c.get();
    }
  }
  return nullptr;
}

Client* XServer::client_by_idbase(uint32_t id) {
  for (auto& c : clients_) {
    if (c->alive() && (id & ~c->id_mask()) == c->id_base()) {
      return c.get();
    }
  }
  return nullptr;
}

void XServer::send_event(Client* c, const uint8_t ev[32]) {
  if (c == nullptr || !c->alive()) {
    return;
  }
  uint8_t out[32];
  memcpy(out, ev, 32);
  out[2] = static_cast<uint8_t>(c->seq());
  out[3] = static_cast<uint8_t>(c->seq() >> 8);
  (void)write_all(c->fd(), std::span<const uint8_t>(out, 32));
}

void XServer::send_reply(Client* c, std::vector<uint8_t> body) {
  while (body.size() < 32) {
    body.push_back(0);
  }
  body[0] = 1;
  body[2] = static_cast<uint8_t>(c->seq());
  body[3] = static_cast<uint8_t>(c->seq() >> 8);
  const uint32_t extra = static_cast<uint32_t>((body.size() - 32) / 4);
  body[4] = static_cast<uint8_t>(extra);
  body[5] = static_cast<uint8_t>(extra >> 8);
  body[6] = static_cast<uint8_t>(extra >> 16);
  body[7] = static_cast<uint8_t>(extra >> 24);
  (void)write_all(c->fd(), body);
}

void XServer::send_error(Client* c, uint8_t code, uint32_t bad, uint8_t opcode) {
  uint8_t ev[32] = {};
  ev[0] = 0;
  ev[1] = code;
  ev[2] = static_cast<uint8_t>(c->seq());
  ev[3] = static_cast<uint8_t>(c->seq() >> 8);
  ev[4] = static_cast<uint8_t>(bad);
  ev[5] = static_cast<uint8_t>(bad >> 8);
  ev[6] = static_cast<uint8_t>(bad >> 16);
  ev[7] = static_cast<uint8_t>(bad >> 24);
  ev[10] = opcode;
  (void)write_all(c->fd(), std::span<const uint8_t>(ev, 32));
}

void XServer::send_expose(Window* w) {
  if (w == nullptr || (w->event_mask & kExposureMask) == 0) {
    return;
  }
  Client* c = client_for_window(w->id);
  if (c == nullptr) {
    return;
  }
  uint8_t ev[32] = {};
  ev[0] = 12;
  ev[4] = static_cast<uint8_t>(w->id);
  ev[5] = static_cast<uint8_t>(w->id >> 8);
  ev[6] = static_cast<uint8_t>(w->id >> 16);
  ev[7] = static_cast<uint8_t>(w->id >> 24);
  ev[12] = static_cast<uint8_t>(w->w);
  ev[13] = static_cast<uint8_t>(w->w >> 8);
  ev[14] = static_cast<uint8_t>(w->h);
  ev[15] = static_cast<uint8_t>(w->h >> 8);
  send_event(c, ev);
}

void XServer::send_map_notify(Window* w) {
  if (w == nullptr || (w->event_mask & kStructureNotifyMask) == 0) {
    return;
  }
  Client* c = client_for_window(w->id);
  if (c == nullptr) {
    return;
  }
  uint8_t ev[32] = {};
  ev[0] = 19;
  memcpy(ev + 4, &w->id, 4);
  memcpy(ev + 8, &w->id, 4);
  send_event(c, ev);
}

void XServer::send_configure_notify(Window* w) {
  if ((w->event_mask & kStructureNotifyMask) == 0) {
    return;
  }
  uint8_t ev[32] = {};
  ev[0] = 22;  // ConfigureNotify
  memcpy(ev + 4, &w->id, 4);
  memcpy(ev + 8, &w->id, 4);
  const int16_t xy[] = {static_cast<int16_t>(w->x), static_cast<int16_t>(w->y)};
  const uint16_t size[] = {static_cast<uint16_t>(w->w), static_cast<uint16_t>(w->h),
                           static_cast<uint16_t>(w->border)};
  memcpy(ev + 16, xy, sizeof(xy));
  memcpy(ev + 20, size, sizeof(size));
  ev[26] = w->override_redirect;
  send_event(client_for_window(w->id), ev);
}

void XServer::send_key(Window* w, uint32_t hid, uint32_t mods, bool pressed) {
  if (w == nullptr) {
    return;
  }
  const uint32_t mask = pressed ? kKeyPressMask : kKeyReleaseMask;
  Window* target = window(focus_);
  if (!target || !target->mapped || (!rootful_ && top_level_of(focus_) != w)) {
    target = w;
  }
  if ((target->event_mask & mask) == 0) {
    return;
  }
  Client* c = client_for_window(target->id);
  if (c == nullptr) {
    return;
  }
  const uint32_t keycode = hid + 8;
  if (keycode < kMinKeycode || keycode > kMaxKeycode) {
    return;
  }
  uint8_t ev[32] = {};
  ev[0] = pressed ? 2 : 3;
  ev[1] = static_cast<uint8_t>(keycode);
  input_event(ev, *target, pointer_x_ - target->x, pointer_y_ - target->y,
              input_state(mods, buttons_));
  send_event(c, ev);
}

void XServer::send_button(Window* w, int x, int y, uint32_t button,
                          bool pressed) {
  if (w == nullptr) {
    return;
  }
  const uint32_t mask = pressed ? kButtonPressMask : kButtonReleaseMask;
  if ((w->event_mask & mask) == 0) {
    return;
  }
  Client* c = client_for_window(w->id);
  if (c == nullptr) {
    return;
  }
  uint8_t ev[32] = {};
  ev[0] = pressed ? 4 : 5;
  ev[1] = static_cast<uint8_t>(button);
  input_event(ev, *w, x, y, input_state(hid_mods_, buttons_));
  send_event(c, ev);
}

void XServer::send_motion(Window* w, int x, int y) {
  // Button1..5MotionMask use the same bits as Button1..5Mask.
  const uint32_t mask = kPointerMotionMask | buttons_ |
                        (buttons_ ? (1u << 13) : 0);  // ButtonMotionMask
  if (w == nullptr || (w->event_mask & mask) == 0) {
    return;
  }
  Client* c = client_for_window(w->id);
  if (c == nullptr) {
    return;
  }
  uint8_t ev[32] = {};
  ev[0] = 6;
  input_event(ev, *w, x, y, input_state(hid_mods_, buttons_));
  send_event(c, ev);
}

bool XServer::send_setup(Client* c) {
  std::vector<uint8_t> o;
  o.push_back(1);
  o.push_back(0);
  write_u16(&o, 11, c->swap());
  write_u16(&o, 0, c->swap());
  write_u16(&o, 0, c->swap());
  write_u32(&o, 1, c->swap());
  write_u32(&o, c->id_base(), c->swap());
  write_u32(&o, c->id_mask(), c->swap());
  write_u32(&o, 256, c->swap());
  constexpr const char* kVendor = "DaveOS";
  const uint16_t vlen = static_cast<uint16_t>(strlen(kVendor));
  write_u16(&o, vlen, c->swap());
  write_u16(&o, 65535, c->swap());
  o.push_back(1);
  o.push_back(2);
  o.push_back(0);
  o.push_back(0);
  o.push_back(32);
  o.push_back(32);
  o.push_back(kMinKeycode);
  o.push_back(kMaxKeycode);
  write_u32(&o, 0, c->swap());
  for (uint16_t i = 0; i < vlen; i++) {
    o.push_back(static_cast<uint8_t>(kVendor[i]));
  }
  pad4(&o);
  o.push_back(1);
  o.push_back(1);
  o.push_back(32);
  o.push_back(0);
  o.push_back(0);
  o.push_back(0);
  o.push_back(0);
  o.push_back(0);
  o.push_back(24);
  o.push_back(32);
  o.push_back(32);
  o.push_back(0);
  o.push_back(0);
  o.push_back(0);
  o.push_back(0);
  o.push_back(0);
  write_u32(&o, kRoot, c->swap());
  write_u32(&o, kColormap, c->swap());
  write_u32(&o, 0x00ffffff, c->swap());
  write_u32(&o, 0x00000000, c->swap());
  write_u32(&o, 0, c->swap());
  write_u16(&o, static_cast<uint16_t>(screen_w_), c->swap());
  write_u16(&o, static_cast<uint16_t>(screen_h_), c->swap());
  write_u16(&o, static_cast<uint16_t>(screen_w_ * 254 / 960), c->swap());
  write_u16(&o, static_cast<uint16_t>(screen_h_ * 254 / 960), c->swap());
  write_u16(&o, 1, c->swap());
  write_u16(&o, 1, c->swap());
  write_u32(&o, kVisual, c->swap());
  o.push_back(0);
  o.push_back(0);
  o.push_back(24);
  o.push_back(2);
  o.push_back(1);
  o.push_back(0);
  write_u16(&o, 0, c->swap());
  write_u32(&o, 0, c->swap());
  o.push_back(24);
  o.push_back(0);
  write_u16(&o, 1, c->swap());
  write_u32(&o, 0, c->swap());
  write_u32(&o, kVisual, c->swap());
  o.push_back(4);
  o.push_back(8);
  write_u16(&o, 256, c->swap());
  write_u32(&o, 0xff0000, c->swap());
  write_u32(&o, 0x00ff00, c->swap());
  write_u32(&o, 0x0000ff, c->swap());
  write_u32(&o, 0, c->swap());

  const uint16_t extra = static_cast<uint16_t>((o.size() - 8) / 4);
  if (c->swap()) {
    o[6] = static_cast<uint8_t>(extra >> 8);
    o[7] = static_cast<uint8_t>(extra);
  } else {
    o[6] = static_cast<uint8_t>(extra);
    o[7] = static_cast<uint8_t>(extra >> 8);
  }
  return write_all(c->fd(), o);
}

void XServer::map_window(Window* w) {
  if (w == nullptr || w->mapped) {
    return;
  }
  w->mapped = true;
  if (w->input_only) {
    send_map_notify(w);
    return;
  }
  if (w->bits.empty()) {
    w->bits.reset(w->w, w->h, w->bg);
  }
  if (rootful_) {
    if (w->id != kRoot) {
      mark_dirty(window(kRoot));
    }
  } else if (w->parent == kRoot && w->id != kRoot) {
    std::string title = "X11";
    for (const char* name : {"_NET_WM_NAME", "WM_NAME", "WM_CLASS"}) {
      auto pit = w->props.find(intern_atom(name, true));
      if (pit != w->props.end() && !pit->second.data.empty() &&
          pit->second.data[0] != 0) {
        title.assign(reinterpret_cast<const char*>(pit->second.data.data()),
                     pit->second.data.size());
        break;
      }
    }
    if (w->davewm_id == 0) {
      (void)attach_davewm(w, title.c_str(), w->override_redirect);
    }
    mark_dirty(w);
  } else if (w->parent != 0) {
    mark_dirty(top_level_of(w->id));
  }
  send_map_notify(w);
  send_expose(w);
  if (w->id != kRoot && !w->override_redirect) {
    focus_ = w->id;
  }
}

void XServer::unmap_window(Window* w) {
  if (w == nullptr || !w->mapped) {
    return;
  }
  w->mapped = false;
  if (w->input_only) {
    return;
  }
  if (pointer_win_ == w->id) {
    pointer_win_ = kRoot;
    buttons_ = 0;
  }
  if (!rootful_ && w->davewm_id != 0) {
    (void)wm_.destroy_window(w->davewm_id);
    w->davewm_id = 0;
  } else if (rootful_) {
    mark_dirty(window(kRoot));
  } else {
    mark_dirty(top_level_of(w->parent));
  }
}

void XServer::destroy_window(uint32_t id) {
  Window* w = window(id);
  if (w == nullptr || id == kRoot) {
    return;
  }
  const auto children = w->children;
  const uint32_t parent = w->parent;
  for (uint32_t cid : children) {
    destroy_window(cid);
  }
  if (Window* live = window(id)) {
    unmap_window(live);
  }
  if (parent != 0) {
    if (Window* p = window(parent)) {
      auto& ch = p->children;
      for (size_t i = 0; i < ch.size(); i++) {
        if (ch[i] == id) {
          ch.erase(ch.begin() + static_cast<long>(i));
          break;
        }
      }
    }
  }
  windows_.erase(id);
  if (focus_ == id) {
    focus_ = kRoot;
  }
}

void XServer::close_client(Client* c) {
  if (c == nullptr) {
    return;
  }
  c->close();
  std::vector<uint32_t> ids;
  for (const auto& kv : windows_) {
    if (kv.first != kRoot && kv.second.client == c->id_base()) {
      ids.push_back(kv.first);
    }
  }
  for (uint32_t id : ids) {
    destroy_window(id);
  }
}

bool XServer::attach_davewm(Window* w, const char* title, bool popup) {
  if (w->w < 1) {
    w->w = 1;
  }
  if (w->h < 1) {
    w->h = 1;
  }
  // Rootless top-levels need a native frame. Only popups bypass DaveWM.
  w->davewm_id = wm_.create_window(title, static_cast<uint32_t>(w->w),
                                  static_cast<uint32_t>(w->h), w->x, w->y, false,
                                  popup, popup);
  if (w->davewm_id == 0) {
    return false;
  }
  char name[64];
  snprintf(name, sizeof(name), "/x11-%u", w->davewm_id);
  w->shm_name = name;
  const uint32_t stride = static_cast<uint32_t>(w->w) * 4u;
  const size_t bytes = static_cast<size_t>(stride) * static_cast<size_t>(w->h);
  int fd = -1;
  uint8_t* map = nullptr;
  if (!davewm::make_shm_buffer(name, bytes, &fd, &map)) {
    return false;
  }
  close(fd);
  (void)munmap(map, bytes);
  return wm_.set_buffer(w->davewm_id, name, static_cast<uint32_t>(w->w),
                        static_cast<uint32_t>(w->h), stride);
}

void XServer::mark_dirty(Window* top) {
  if (top == nullptr) {
    return;
  }
  dirty_.insert(rootful_ ? kRoot : top->id);
}

void XServer::composite_into(Window* dst, Window* src, int ox, int oy) {
  if (!src->mapped || src->input_only) {
    return;
  }
  for (int y = 0; y < src->h; y++) {
    for (int x = 0; x < src->w; x++) {
      dst->bits.put_pixel(ox + src->x + x, oy + src->y + y,
                          src->bits.get_pixel(x, y));
    }
  }
  for (uint32_t cid : src->children) {
    if (Window* child = window(cid)) {
      composite_into(dst, child, ox + src->x, oy + src->y);
    }
  }
}

void XServer::refresh_tree(Window* top) {
  if (top == nullptr) {
    return;
  }
  if (top->id == kRoot) {
    top->bits.reset(screen_w_, screen_h_, 0x00202020);
    for (uint32_t cid : top->children) {
      if (Window* child = window(cid)) {
        composite_into(top, child, 0, 0);
      }
    }
  } else if (!top->children.empty()) {
    Surface saved = top->bits;
    top->bits.reset(top->w, top->h, top->bg);
    if (!saved.empty() && saved.width() == top->w && saved.height() == top->h) {
      top->bits.pixels().swap(saved.pixels());
    }
    for (uint32_t cid : top->children) {
      if (Window* child = window(cid)) {
        composite_into(top, child, 0, 0);
      }
    }
  }
  present_window(top);
}

void XServer::present_window(Window* w) {
  if (w == nullptr || w->davewm_id == 0) {
    return;
  }
  uint8_t* buf = wm_.buffer(w->davewm_id);
  const uint32_t stride = wm_.buffer_stride(w->davewm_id);
  if (buf == nullptr || stride == 0) {
    return;
  }
  const int bw = static_cast<int>(wm_.buffer_width(w->davewm_id));
  const int bh = static_cast<int>(wm_.buffer_height(w->davewm_id));
  const int copy_w = bw < w->bits.width() ? bw : w->bits.width();
  const int copy_h = bh < w->bits.height() ? bh : w->bits.height();
  for (int y = 0; y < copy_h; y++) {
    auto* row = reinterpret_cast<uint32_t*>(buf + static_cast<size_t>(y) * stride);
    const uint32_t* src =
        w->bits.pixels().data() +
        static_cast<size_t>(y) * static_cast<size_t>(w->bits.width());
    if (copy_w > 0) {
      memcpy(row, src, static_cast<size_t>(copy_w) * sizeof(uint32_t));
      for (int x = 0; x < copy_w; x++) {
        row[x] &= 0x00ffffffu;
      }
    }
  }
  (void)wm_.damage_all(w->davewm_id);
}

void XServer::flush_presents() {
  if (dirty_.empty()) {
    return;
  }
  for (uint32_t id : dirty_) {
    if (Window* w = window(id)) {
      refresh_tree(w);
    }
  }
  dirty_.clear();
}

void XServer::handle_wm_event(const davewm::Event& ev) {
  Window* w = window_from_davewm(ev.window_id);
  if (w == nullptr) {
    return;
  }
  if (ev.kind == davewm::Event::Kind::Motion ||
      ev.kind == davewm::Event::Kind::Button) {
    pointer_win_ = w->id;
    pointer_x_ = w->x + ev.x;
    pointer_y_ = w->y + ev.y;
  }
  if (ev.kind == davewm::Event::Kind::Key) {
    /* davewm publishes both the physical key and translated terminal bytes.
     * X clients translate keycodes themselves. State precedes the event. */
    if (ev.hid == 0) {
      return;
    }
    send_key(w, ev.hid, hid_mods_ | ev.mods, ev.pressed);
    if (ev.hid >= 0xe0 && ev.hid <= 0xe7) {
      const uint32_t bit = 1u << (ev.hid - 0xe0);
      hid_mods_ = ev.pressed ? hid_mods_ | bit : hid_mods_ & ~bit;
    }
  } else if (ev.kind == davewm::Event::Kind::Button) {
    send_button(w, ev.x, ev.y, ev.button, ev.pressed);
    if (ev.button >= 1 && ev.button <= 5) {
      const uint16_t bit = static_cast<uint16_t>(1u << (7 + ev.button));
      buttons_ = ev.pressed ? buttons_ | bit : buttons_ & ~bit;
    }
    if (ev.pressed && !w->override_redirect) {
      focus_ = w->id;
    }
  } else if (ev.kind == davewm::Event::Kind::Motion) {
    send_motion(w, ev.x, ev.y);
  } else if (ev.kind == davewm::Event::Kind::Close) {
    Client* c = client_for_window(w->id);
    const uint32_t proto = intern_atom("WM_PROTOCOLS", false);
    const uint32_t del = intern_atom("WM_DELETE_WINDOW", false);
    auto it = w->props.find(proto);
    bool sent = false;
    if (c != nullptr && it != w->props.end()) {
      uint8_t evb[32] = {};
      evb[0] = 33;
      evb[1] = 32;
      memcpy(evb + 4, &w->id, 4);
      memcpy(evb + 8, &proto, 4);
      memcpy(evb + 12, &del, 4);
      send_event(c, evb);
      sent = true;
    }
    if (!sent) {
      destroy_window(w->id);
    }
  } else if (ev.kind == davewm::Event::Kind::Focus) {
    Client* c = client_for_window(w->id);
    if (c != nullptr && (w->event_mask & kFocusChangeMask) != 0) {
      uint8_t evb[32] = {};
      evb[0] = ev.focused ? 9 : 10;
      evb[1] = 3;  // NotifyNonlinear: focus passed between top-levels.
      memcpy(evb + 4, &w->id, 4);
      send_event(c, evb);
    }
    if (ev.focused) {
      focus_ = w->id;
    } else if (top_level_of(focus_) == w) {
      focus_ = kRoot;
      hid_mods_ = 0;
      buttons_ = 0;
    }
  } else if (ev.kind == davewm::Event::Kind::Configure) {
    if (!rootful_ && (ev.x != w->x || ev.y != w->y)) {
      w->x = ev.x;
      w->y = ev.y;
      send_configure_notify(w);
    }
  } else if (ev.kind == davewm::Event::Kind::Resized) {
    w->w = static_cast<int>(ev.width);
    w->h = static_cast<int>(ev.height);
    w->bits.reset(w->w, w->h, w->bg);
    if (w->davewm_id != 0) {
      (void)wm_.resize_buffer(w->davewm_id, ev.width, ev.height, ev.width * 4u);
      (void)wm_.attach_buffer(w->davewm_id);
    }
    send_configure_notify(w);
    send_expose(w);
    mark_dirty(w);
  }
}

void XServer::handle_request(Client* c, std::span<const uint8_t> req) {
  const uint8_t op = req[0];
  const bool swap = c->swap();
  const uint32_t nbytes = static_cast<uint32_t>(req.size());
  auto need = [&](uint32_t n) { return nbytes >= n; };
  auto u16 = [&](size_t off) { return read_u16(req.subspan(off), swap); };
  auto u32 = [&](size_t off) { return read_u32(req.subspan(off), swap); };

  switch (op) {
    case kCreateWindow: {
      if (!need(32)) {
        return;
      }
      Window w;
      w.id = u32(4);
      w.parent = u32(8);
      w.x = static_cast<int16_t>(u16(12));
      w.y = static_cast<int16_t>(u16(14));
      w.w = u16(16);
      w.h = u16(18);
      w.border = u16(20);
      w.depth = req[1] == 0 ? 24 : req[1];
      w.client = c->id_base();
      w.input_only = u16(22) == 2;
      const uint32_t mask = u32(28);
      size_t v = 32;
      auto take = [&]() {
        const uint32_t x = read_u32(req.subspan(v), swap);
        v += 4;
        return x;
      };
      for (int bit = 0; bit < 15; bit++) {
        if ((mask & (1u << bit)) == 0) {
          continue;
        }
        const uint32_t val = take();
        if (bit == 1) {
          w.bg = val;
        } else if (bit == 9) {
          w.override_redirect = val != 0;
        } else if (bit == 11) {
          w.event_mask = val;
        } else if (bit == 13) {
          w.colormap = val;
        }
      }
      w.bits.reset(w.w, w.h, w.bg);
      const uint32_t parent = w.parent;
      const uint32_t id = w.id;
      windows_[id] = std::move(w);
      if (window(parent) != nullptr) {
        window(parent)->children.push_back(id);
      }
      break;
    }
    case kChangeWindowAttributes: {
      if (!need(12)) {
        return;
      }
      const uint32_t id = u32(4);
      Window* w = window(id);
      if (w == nullptr) {
        send_error(c, 3, id, op);
        return;
      }
      const uint32_t mask = u32(8);
      size_t v = 12;
      auto take = [&]() {
        const uint32_t x = read_u32(req.subspan(v), swap);
        v += 4;
        return x;
      };
      for (int bit = 0; bit < 15; bit++) {
        if ((mask & (1u << bit)) == 0) {
          continue;
        }
        const uint32_t val = take();
        if (bit == 1) {
          w->bg = val;
        } else if (bit == 9) {
          w->override_redirect = val != 0;
        } else if (bit == 11) {
          w->event_mask = val;
        } else if (bit == 13) {
          w->colormap = val;
        }
      }
      break;
    }
    case kGetWindowAttributes: {
      const uint32_t id = u32(4);
      const Window* w = window(id);
      if (w == nullptr) {
        send_error(c, 3, id, op);
        return;
      }
      std::vector<uint8_t> r(44, 0);
      r[1] = 0;
      r[8] = static_cast<uint8_t>(kVisual);
      r[9] = static_cast<uint8_t>(kVisual >> 8);
      r[10] = static_cast<uint8_t>(kVisual >> 16);
      r[11] = static_cast<uint8_t>(kVisual >> 24);
      r[12] = w->input_only ? 2 : 1;
      r[26] = w->mapped ? 2 : 0;  // IsViewable / IsUnmapped
      r[27] = w->override_redirect;
      memcpy(r.data() + 28, &w->colormap, 4);
      memcpy(r.data() + 32, &w->event_mask, 4);
      memcpy(r.data() + 36, &w->event_mask, 4);
      send_reply(c, r);
      break;
    }
    case kDestroyWindow:
      destroy_window(u32(4));
      break;
    case kDestroySubwindows: {
      if (Window* w = window(u32(4))) {
        const auto kids = w->children;
        for (uint32_t cid : kids) {
          destroy_window(cid);
        }
      }
      break;
    }
    case kMapWindow:
      if (Window* w = window(u32(4))) {
        map_window(w);
      } else {
        map_window(&windows_[u32(4)]);
      }
      break;
    case kMapSubwindows: {
      if (Window* w = window(u32(4))) {
        const auto kids = w->children;
        for (uint32_t cid : kids) {
          if (Window* child = window(cid)) {
            map_window(child);
          }
        }
      }
      break;
    }
    case kUnmapWindow:
      unmap_window(window(u32(4)));
      break;
    case kConfigureWindow: {
      const uint32_t id = u32(4);
      Window* w = window(id);
      if (w == nullptr) {
        return;
      }
      const uint16_t mask = u16(8);
      size_t v = 12;
      auto take16 = [&]() {
        const int x = static_cast<int16_t>(read_u16(req.subspan(v), swap));
        v += 4;
        return x;
      };
      if (mask & 1) {
        w->x = take16();
      }
      if (mask & 2) {
        w->y = take16();
      }
      if (mask & 4) {
        w->w = take16();
      }
      if (mask & 8) {
        w->h = take16();
      }
      if (w->w != w->bits.width() || w->h != w->bits.height()) {
        w->bits.reset(w->w, w->h, w->bg);
      }
      if (w->mapped) {
        mark_dirty(rootful_ ? window(kRoot) : top_level_of(id));
      }
      break;
    }
    case kGetGeometry: {
      const uint32_t id = u32(4);
      int w = 0, h = 0, d = 24, x = 0, y = 0;
      if (const Window* win = window(id)) {
        w = win->w;
        h = win->h;
        d = win->depth;
        x = win->x;
        y = win->y;
      } else if (pixmaps_.count(id)) {
        w = pixmaps_[id].bits.width();
        h = pixmaps_[id].bits.height();
        d = pixmaps_[id].bits.depth();
      } else {
        send_error(c, 9, id, op);
        return;
      }
      std::vector<uint8_t> r(32, 0);
      r[1] = static_cast<uint8_t>(d);
      memcpy(r.data() + 8, &kRoot, 4);
      r[12] = static_cast<uint8_t>(x);
      r[13] = static_cast<uint8_t>(x >> 8);
      r[14] = static_cast<uint8_t>(y);
      r[15] = static_cast<uint8_t>(y >> 8);
      r[16] = static_cast<uint8_t>(w);
      r[17] = static_cast<uint8_t>(w >> 8);
      r[18] = static_cast<uint8_t>(h);
      r[19] = static_cast<uint8_t>(h >> 8);
      send_reply(c, r);
      break;
    }
    case kQueryTree: {
      const uint32_t id = u32(4);
      const Window* w = window(id);
      if (w == nullptr) {
        send_error(c, 3, id, op);
        return;
      }
      std::vector<uint8_t> r(32, 0);
      memcpy(r.data() + 8, &kRoot, 4);
      uint32_t parent = w->parent;
      memcpy(r.data() + 12, &parent, 4);
      const uint16_t n = static_cast<uint16_t>(w->children.size());
      r[16] = static_cast<uint8_t>(n);
      r[17] = static_cast<uint8_t>(n >> 8);
      for (uint32_t cid : w->children) {
        r.push_back(static_cast<uint8_t>(cid));
        r.push_back(static_cast<uint8_t>(cid >> 8));
        r.push_back(static_cast<uint8_t>(cid >> 16));
        r.push_back(static_cast<uint8_t>(cid >> 24));
      }
      send_reply(c, r);
      break;
    }
    case kInternAtom: {
      const uint16_t n = u16(4);
      const bool only = req[1] != 0;
      std::string name(reinterpret_cast<const char*>(req.data() + 8), n);
      const uint32_t atom = intern_atom(name, only);
      std::vector<uint8_t> r(32, 0);
      memcpy(r.data() + 8, &atom, 4);
      send_reply(c, r);
      break;
    }
    case kGetAtomName: {
      const uint32_t atom = u32(4);
      const char* name = atom_name(atom);
      const uint16_t n = static_cast<uint16_t>(strlen(name));
      std::vector<uint8_t> r(32, 0);
      r[8] = static_cast<uint8_t>(n);
      r[9] = static_cast<uint8_t>(n >> 8);
      for (uint16_t i = 0; i < n; i++) {
        r.push_back(static_cast<uint8_t>(name[i]));
      }
      pad4(&r);
      send_reply(c, r);
      break;
    }
    case kChangeProperty: {
      const uint32_t win = u32(4);
      const uint32_t prop = u32(8);
      const uint32_t type = u32(12);
      const uint8_t format = req[16];
      const uint32_t nitems = u32(20);
      Window* w = window(win);
      if (w == nullptr) {
        return;
      }
      Property p;
      p.type = type;
      p.format = format;
      const uint32_t bytes = nitems * (format / 8);
      if (24 + bytes <= nbytes) {
        p.data.assign(req.begin() + 24, req.begin() + 24 + bytes);
      }
      w->props[prop] = std::move(p);
      break;
    }
    case kGetProperty: {
      const uint32_t win = u32(4);
      const uint32_t prop = u32(8);
      Window* w = window(win);
      std::vector<uint8_t> r(32, 0);
      if (w != nullptr && w->props.count(prop)) {
        const Property& p = w->props[prop];
        r[1] = p.format;
        memcpy(r.data() + 8, &p.type, 4);
        const uint32_t nitems =
            p.format ? static_cast<uint32_t>(p.data.size() / (p.format / 8)) : 0;
        memcpy(r.data() + 16, &nitems, 4);
        r.insert(r.end(), p.data.begin(), p.data.end());
        pad4(&r);
      }
      send_reply(c, r);
      break;
    }
    case kDeleteProperty: {
      if (Window* w = window(u32(4))) {
        w->props.erase(u32(8));
      }
      break;
    }
    case kListProperties: {
      const Window* w = window(u32(4));
      std::vector<uint8_t> r(32, 0);
      if (w != nullptr) {
        const uint16_t n = static_cast<uint16_t>(w->props.size());
        r[8] = static_cast<uint8_t>(n);
        r[9] = static_cast<uint8_t>(n >> 8);
        for (const auto& kv : w->props) {
          const uint32_t a = kv.first;
          r.push_back(static_cast<uint8_t>(a));
          r.push_back(static_cast<uint8_t>(a >> 8));
          r.push_back(static_cast<uint8_t>(a >> 16));
          r.push_back(static_cast<uint8_t>(a >> 24));
        }
      }
      send_reply(c, r);
      break;
    }
    case kSetSelectionOwner: {
      const uint32_t owner = u32(4);
      const uint32_t sel = u32(8);
      if (sel < 256) {
        sel_owner_[sel] = owner;
      }
      break;
    }
    case kGetSelectionOwner: {
      const uint32_t sel = u32(4);
      const uint32_t owner = sel < 256 ? sel_owner_[sel] : 0;
      std::vector<uint8_t> r(32, 0);
      memcpy(r.data() + 8, &owner, 4);
      send_reply(c, r);
      break;
    }
    case kConvertSelection: {
      const uint32_t requestor = u32(4);
      const uint32_t sel = u32(8);
      const uint32_t target = u32(12);
      const uint32_t prop = u32(16);
      if (Client* rc = client_for_window(requestor)) {
        uint8_t ev[32] = {};
        ev[0] = 31;
        memcpy(ev + 8, &requestor, 4);
        memcpy(ev + 12, &sel, 4);
        memcpy(ev + 16, &target, 4);
        memcpy(ev + 20, &prop, 4);
        send_event(rc, ev);
      }
      break;
    }
    case kQueryPointer: {
      std::vector<uint8_t> r(32, 0);
      r[1] = 1;
      memcpy(r.data() + 8, &kRoot, 4);
      const Window* win = window(u32(4));
      if (win && win->id == kRoot && pointer_win_ != kRoot) {
        memcpy(r.data() + 12, &pointer_win_, 4);
      }
      const int16_t rx = static_cast<int16_t>(pointer_x_);
      const int16_t ry = static_cast<int16_t>(pointer_y_);
      memcpy(r.data() + 16, &rx, 2);
      memcpy(r.data() + 18, &ry, 2);
      const int16_t x = rx - (win ? win->x : 0);
      const int16_t y = ry - (win ? win->y : 0);
      const uint16_t state = input_state(hid_mods_, buttons_);
      memcpy(r.data() + 20, &x, 2);
      memcpy(r.data() + 22, &y, 2);
      memcpy(r.data() + 24, &state, 2);
      send_reply(c, r);
      break;
    }
    case kSetInputFocus:
      focus_ = u32(4);
      break;
    case kGetInputFocus: {
      std::vector<uint8_t> r(32, 0);
      r[1] = 1;
      memcpy(r.data() + 8, &focus_, 4);
      send_reply(c, r);
      break;
    }
    case kQueryKeymap: {
      std::vector<uint8_t> r(40, 0);
      send_reply(c, r);
      break;
    }
    case kOpenFont:
    case kCloseFont:
      break;
    case kQueryFont: {
      std::vector<uint8_t> r(60, 0);
      r[8 + 4] = 0;
      r[8 + 5] = kFontW;
      r[8 + 8] = 10;
      r[36] = 10;
      r[38] = 3;
      send_reply(c, r);
      break;
    }
    case kQueryTextExtents: {
      uint32_t n = nbytes - 8;
      if (req[1]) {
        n -= 2;
      }
      n /= 2;
      std::vector<uint8_t> r(32, 0);
      r[1] = 0;
      const int16_t width = static_cast<int16_t>(n * kFontW);
      r[16] = 10;
      r[18] = 3;
      memcpy(r.data() + 20, &width, 2);
      memcpy(r.data() + 24, &width, 2);
      send_reply(c, r);
      break;
    }
    case kListFonts: {
      constexpr const char* kName = "fixed";
      std::vector<uint8_t> r(32, 0);
      r[8] = 1;
      r.push_back(5);
      for (int i = 0; i < 5; i++) {
        r.push_back(static_cast<uint8_t>(kName[i]));
      }
      pad4(&r);
      send_reply(c, r);
      break;
    }
    case kCreatePixmap: {
      Pixmap p;
      p.id = u32(4);
      p.bits.reset(u16(12), u16(14), 0, req[1]);
      pixmaps_[p.id] = std::move(p);
      break;
    }
    case kFreePixmap:
      pixmaps_.erase(u32(4));
      break;
    case kCreateGC: {
      Gc gc;
      gc.id = u32(4);
      const uint32_t mask = u32(12);
      size_t v = 16;
      auto take = [&]() {
        const uint32_t x = read_u32(req.subspan(v), swap);
        v += 4;
        return x;
      };
      if (mask & (1 << 0)) {
        gc.function = static_cast<int>(take());
      }
      if (mask & (1 << 2)) {
        gc.fg = take();
      }
      if (mask & (1 << 3)) {
        gc.bg = take();
      }
      gcs_[gc.id] = gc;
      break;
    }
    case kChangeGC: {
      const uint32_t id = u32(4);
      const uint32_t mask = u32(8);
      size_t v = 12;
      auto take = [&]() {
        const uint32_t x = read_u32(req.subspan(v), swap);
        v += 4;
        return x;
      };
      Gc& gc = gcs_[id];
      gc.id = id;
      if (mask & 1) {
        gc.function = static_cast<int>(take());
      }
      if (mask & 4) {
        gc.fg = take();
      }
      if (mask & 8) {
        gc.bg = take();
      }
      break;
    }
    case kFreeGC:
      gcs_.erase(u32(4));
      break;
    case kClearArea: {
      const uint32_t id = u32(4);
      if (Window* w = window(id)) {
        const int x = static_cast<int16_t>(u16(8));
        const int y = static_cast<int16_t>(u16(10));
        int cw = u16(12);
        int ch = u16(14);
        if (cw == 0) {
          cw = w->w - x;
        }
        if (ch == 0) {
          ch = w->h - y;
        }
        w->bits.fill_rect(x, y, cw, ch, w->bg);
        mark_dirty(rootful_ ? window(kRoot) : top_level_of(id));
        if (req[1]) {
          send_expose(w);
        }
      }
      break;
    }
    case kCopyArea: {
      Surface* s = drawable(u32(4));
      Surface* d = drawable(u32(8));
      const int sx = static_cast<int16_t>(u16(16));
      const int sy = static_cast<int16_t>(u16(18));
      const int dx = static_cast<int16_t>(u16(20));
      const int dy = static_cast<int16_t>(u16(22));
      const int cw = u16(24);
      const int ch = u16(26);
      if (s != nullptr && d != nullptr) {
        for (int y = 0; y < ch; y++) {
          for (int x = 0; x < cw; x++) {
            d->put_pixel(dx + x, dy + y, s->get_pixel(sx + x, sy + y));
          }
        }
        if (window(u32(8)) != nullptr) {
          mark_dirty(rootful_ ? window(kRoot) : top_level_of(u32(8)));
        }
      }
      break;
    }
    case kFillPoly: {
      const uint32_t id = u32(4);
      Surface* d = drawable(id);
      Gc& gc = gcs_[u32(8)];
      if (d == nullptr || nbytes < 16) {
        break;
      }
      const bool relative = req[13] == 1;
      std::vector<int> xs;
      std::vector<int> ys;
      int cx = 0;
      int cy = 0;
      for (uint32_t off = 16; off + 4 <= nbytes; off += 4) {
        int x = static_cast<int16_t>(u16(off));
        int y = static_cast<int16_t>(u16(off + 2));
        if (relative && !xs.empty()) {
          x += cx;
          y += cy;
        }
        xs.push_back(x);
        ys.push_back(y);
        cx = x;
        cy = y;
      }
      if (xs.size() >= 3) {
        int miny = ys[0], maxy = ys[0];
        for (size_t i = 1; i < ys.size(); i++) {
          if (ys[i] < miny) miny = ys[i];
          if (ys[i] > maxy) maxy = ys[i];
        }
        for (int y = miny; y <= maxy; y++) {
          std::vector<int> nodes;
          size_t j = xs.size() - 1;
          for (size_t i = 0; i < xs.size(); i++) {
            if ((ys[i] < y && ys[j] >= y) || (ys[j] < y && ys[i] >= y)) {
              const int dy = ys[j] - ys[i];
              nodes.push_back(xs[i] + (dy == 0 ? 0 : (y - ys[i]) * (xs[j] - xs[i]) / dy));
            }
            j = i;
          }
          for (size_t a = 0; a < nodes.size(); a++) {
            for (size_t b = a + 1; b < nodes.size(); b++) {
              if (nodes[b] < nodes[a]) {
                const int tmp = nodes[a];
                nodes[a] = nodes[b];
                nodes[b] = tmp;
              }
            }
          }
          for (size_t n = 0; n + 1 < nodes.size(); n += 2) {
            for (int x = nodes[n]; x < nodes[n + 1]; x++) {
              d->put_pixel(x, y, gc.fg);
            }
          }
        }
      }
      if (window(id) != nullptr) {
        mark_dirty(rootful_ ? window(kRoot) : top_level_of(id));
      }
      break;
    }
    case kPolyFillRectangle:
    case kPolyRectangle: {
      const uint32_t id = u32(4);
      Surface* d = drawable(id);
      Gc& gc = gcs_[u32(8)];
      if (d == nullptr) {
        return;
      }
      for (uint32_t off = 12; off + 8 <= nbytes; off += 8) {
        const int x = static_cast<int16_t>(u16(off));
        const int y = static_cast<int16_t>(u16(off + 2));
        const int cw = u16(off + 4);
        const int ch = u16(off + 6);
        if (op == kPolyFillRectangle) {
          d->fill_rect(x, y, cw, ch, gc.fg);
        } else {
          d->fill_rect(x, y, cw, 1, gc.fg);
          d->fill_rect(x, y + ch, cw, 1, gc.fg);
          d->fill_rect(x, y, 1, ch, gc.fg);
          d->fill_rect(x + cw, y, 1, ch, gc.fg);
        }
      }
      if (window(id) != nullptr) {
        mark_dirty(rootful_ ? window(kRoot) : top_level_of(id));
      }
      break;
    }
    case kPolyPoint:
    case kPolyLine:
    case kPolySegment: {
      const uint32_t id = u32(4);
      Surface* d = drawable(id);
      Gc& gc = gcs_[u32(8)];
      if (d == nullptr) {
        return;
      }
      int prevx = 0, prevy = 0;
      bool have = false;
      for (uint32_t off = 12; off + 4 <= nbytes; off += 4) {
        const int x = static_cast<int16_t>(u16(off));
        const int y = static_cast<int16_t>(u16(off + 2));
        if (op == kPolyPoint || !have) {
          d->put_pixel(x, y, gc.fg);
        } else {
          int x0 = prevx, y0 = prevy, x1 = x, y1 = y;
          int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
          int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
          int err = dx + dy;
          for (;;) {
            d->put_pixel(x0, y0, gc.fg);
            if (x0 == x1 && y0 == y1) {
              break;
            }
            const int e2 = 2 * err;
            if (e2 >= dy) {
              err += dy;
              x0 += sx;
            }
            if (e2 <= dx) {
              err += dx;
              y0 += sy;
            }
          }
        }
        prevx = x;
        prevy = y;
        have = op != kPolySegment || ((off / 4) & 1);
        if (op == kPolySegment && ((off - 12) / 4) % 2 == 1) {
          have = false;
        }
      }
      if (window(id) != nullptr) {
        mark_dirty(rootful_ ? window(kRoot) : top_level_of(id));
      }
      break;
    }
    case kPutImage: {
      const uint32_t id = u32(4);
      const int cw = u16(12);
      const int ch = u16(14);
      const int dx = static_cast<int16_t>(u16(16));
      const int dy = static_cast<int16_t>(u16(18));
      const uint8_t depth = req[21];
      Surface* d = drawable(id);
      if (d == nullptr) {
        return;
      }
      const uint32_t avail = nbytes > 24 ? nbytes - 24 : 0;
      if (depth >= 24) {
        for (int y = 0; y < ch; y++) {
          for (int x = 0; x < cw; x++) {
            const uint32_t off = static_cast<uint32_t>((y * cw + x) * 4);
            if (off + 3 >= avail) {
              break;
            }
            d->put_pixel(dx + x, dy + y, read_u32(req.subspan(24 + off), swap));
          }
        }
      }
      if (window(id) != nullptr) {
        mark_dirty(rootful_ ? window(kRoot) : top_level_of(id));
      }
      break;
    }
    case kGetImage: {
      const uint32_t id = u32(4);
      const int x = static_cast<int16_t>(u16(8));
      const int y = static_cast<int16_t>(u16(10));
      const int cw = u16(12);
      const int ch = u16(14);
      Surface* d = drawable(id);
      std::vector<uint8_t> r(32, 0);
      r[1] = 24;
      memcpy(r.data() + 8, &kVisual, 4);
      if (d != nullptr) {
        for (int yy = 0; yy < ch; yy++) {
          for (int xx = 0; xx < cw; xx++) {
            const uint32_t pix = d->get_pixel(x + xx, y + yy);
            r.push_back(static_cast<uint8_t>(pix));
            r.push_back(static_cast<uint8_t>(pix >> 8));
            r.push_back(static_cast<uint8_t>(pix >> 16));
            r.push_back(static_cast<uint8_t>(pix >> 24));
          }
        }
      }
      send_reply(c, r);
      break;
    }
    case kPolyText8:
    case kImageText8: {
      const uint32_t id = u32(4);
      Surface* d = drawable(id);
      Gc& gc = gcs_[u32(8)];
      if (d == nullptr) {
        return;
      }
      int x = static_cast<int16_t>(u16(12));
      const int y = static_cast<int16_t>(u16(14));
      uint32_t off = 16;
      while (off < nbytes) {
        const uint8_t n = req[off];
        if (n == 255) {
          off += 5;
          continue;
        }
        if (off + 2 + n > nbytes) {
          break;
        }
        x += static_cast<int8_t>(req[off + 1]);
        d->draw_text(x, y, reinterpret_cast<const char*>(req.data() + off + 2), n,
                     gc.fg, gc.bg, op == kImageText8);
        x += static_cast<int>(n) * kFontW;
        off += 2 + n;
      }
      if (window(id) != nullptr) {
        mark_dirty(rootful_ ? window(kRoot) : top_level_of(id));
      }
      break;
    }
    case kCreateColormap:
    case kFreeColormap:
    case kInstallColormap:
    case kFreeColors:
    case kCreateGlyphCursor:
    case kFreeCursor:
    case kChangeKeyboardControl:
    case kBell:
    case kSetScreenSaver:
    case kSetCloseDownMode:
    case kKillClient:
    case kForceScreenSaver:
    case kGrabPointer:
    case kUngrabPointer:
    case kGrabKeyboard:
    case kUngrabKeyboard:
    case kSendEvent:
    case kReparentWindow:
    case kUnmapSubwindows:
    case kCopyGC:
    case kNoOperation:
      if (op == kGrabPointer || op == kGrabKeyboard) {
        std::vector<uint8_t> r(32, 0);
        send_reply(c, r);
      }
      break;
    case kAllocColor: {
      const uint16_t red = u16(8);
      const uint16_t green = u16(10);
      const uint16_t blue = u16(12);
      const uint32_t pixel =
          ((red >> 8) << 16) | ((green >> 8) << 8) | (blue >> 8);
      std::vector<uint8_t> r(32, 0);
      memcpy(r.data() + 8, &red, 2);
      memcpy(r.data() + 10, &green, 2);
      memcpy(r.data() + 12, &blue, 2);
      memcpy(r.data() + 16, &pixel, 4);
      send_reply(c, r);
      break;
    }
    case kAllocNamedColor:
    case kLookupColor: {
      std::vector<uint8_t> r(32, 0);
      const uint16_t v = 0xffff;
      memcpy(r.data() + 8, &v, 2);
      memcpy(r.data() + 10, &v, 2);
      memcpy(r.data() + 12, &v, 2);
      memcpy(r.data() + 14, &v, 2);
      memcpy(r.data() + 16, &v, 2);
      memcpy(r.data() + 18, &v, 2);
      send_reply(c, r);
      break;
    }
    case kQueryColors: {
      const uint32_t n = (nbytes - 8) / 4;
      std::vector<uint8_t> r(32, 0);
      r[8] = static_cast<uint8_t>(n);
      r[9] = static_cast<uint8_t>(n >> 8);
      for (uint32_t i = 0; i < n; i++) {
        const uint32_t pix = u32(8 + i * 4);
        const uint16_t red = static_cast<uint16_t>(((pix >> 16) & 0xff) * 257);
        const uint16_t green = static_cast<uint16_t>(((pix >> 8) & 0xff) * 257);
        const uint16_t blue = static_cast<uint16_t>((pix & 0xff) * 257);
        r.push_back(static_cast<uint8_t>(red));
        r.push_back(static_cast<uint8_t>(red >> 8));
        r.push_back(static_cast<uint8_t>(green));
        r.push_back(static_cast<uint8_t>(green >> 8));
        r.push_back(static_cast<uint8_t>(blue));
        r.push_back(static_cast<uint8_t>(blue >> 8));
        r.push_back(0);
        r.push_back(0);
      }
      send_reply(c, r);
      break;
    }
    case kQueryBestSize: {
      std::vector<uint8_t> r(32, 0);
      r[8] = req[8];
      r[9] = req[9];
      r[10] = req[10];
      r[11] = req[11];
      send_reply(c, r);
      break;
    }
    case kQueryExtension:
    case kListExtensions: {
      std::vector<uint8_t> r(32, 0);
      send_reply(c, r);
      break;
    }
    case kGetKeyboardMapping: {
      const uint8_t first = req[4];
      const uint8_t count = req[5];
      std::vector<uint8_t> r(32, 0);
      r[1] = 2;
      for (uint8_t i = 0; i < count; i++) {
        const uint32_t hid = static_cast<uint32_t>(first + i) - 8;
        const uint32_t un = hid_keysym(hid, 0);
        const uint32_t sh = hid_keysym(hid, 0x22);
        r.push_back(static_cast<uint8_t>(un));
        r.push_back(static_cast<uint8_t>(un >> 8));
        r.push_back(static_cast<uint8_t>(un >> 16));
        r.push_back(static_cast<uint8_t>(un >> 24));
        r.push_back(static_cast<uint8_t>(sh));
        r.push_back(static_cast<uint8_t>(sh >> 8));
        r.push_back(static_cast<uint8_t>(sh >> 16));
        r.push_back(static_cast<uint8_t>(sh >> 24));
      }
      send_reply(c, r);
      break;
    }
    case kGetKeyboardControl: {
      std::vector<uint8_t> r(52, 0);
      r[1] = 1;
      send_reply(c, r);
      break;
    }
    case kGetPointerControl:
    case kGetScreenSaver: {
      std::vector<uint8_t> r(32, 0);
      send_reply(c, r);
      break;
    }
    case kGetPointerMapping: {
      std::vector<uint8_t> r(36, 0);
      r[1] = 3;
      r[32] = 1;
      r[33] = 2;
      r[34] = 3;
      send_reply(c, r);
      break;
    }
    case kGetModifierMapping: {
      std::vector<uint8_t> r(40, 0);
      r[1] = 1;
      r[32] = 8 + 0xe1;
      r[34] = 8 + 0xe0;
      r[35] = 8 + 0xe2;
      send_reply(c, r);
      break;
    }
    case kTranslateCoords: {
      const Window* src = window(u32(4));
      const Window* dst = window(u32(8));
      if (!src || !dst) {
        send_error(c, 3, src ? u32(8) : u32(4), op);
        break;
      }
      std::vector<uint8_t> r(32, 0);
      r[1] = 1;
      const int16_t x = static_cast<int16_t>(u16(12)) + src->x - dst->x;
      const int16_t y = static_cast<int16_t>(u16(14)) + src->y - dst->y;
      memcpy(r.data() + 12, &x, 2);
      memcpy(r.data() + 14, &y, 2);
      send_reply(c, r);
      break;
    }
    default:
      if (op == kXkbOpcode) {
        const uint8_t sub = nbytes >= 2 ? req[1] : 0xff;
        std::vector<uint8_t> r(32, 0);
        if (sub == kXkbUseExtension) {
          r[1] = 0;
        }
        send_reply(c, r);
        break;
      }
      send_error(c, 1, 0, op);
      break;
  }
}

bool XServer::read_more(Client* c) {
  uint8_t buf[4096];
  const ssize_t n = read(c->fd(), buf, sizeof(buf));
  if (n < 0) {
    return errno == EINTR || errno == EAGAIN;
  }
  if (n == 0) {
    return false;
  }
  c->in().insert(c->in().end(), buf, buf + n);
  return true;
}

bool XServer::process_client(Client* c) {
  if (!c->setup_done()) {
    if (c->in().size() < 12) {
      return true;
    }
    const char order = static_cast<char>(c->in()[0]);
    c->set_swap(order == 'B');
    const uint16_t n = read_u16(std::span<const uint8_t>(c->in().data() + 6, 2),
                                c->swap());
    const uint16_t d = read_u16(std::span<const uint8_t>(c->in().data() + 8, 2),
                                c->swap());
    const uint32_t need = 12 + ((n + 3u) & ~3u) + ((d + 3u) & ~3u);
    if (c->in().size() < need) {
      return true;
    }
    c->in().erase(c->in().begin(), c->in().begin() + static_cast<long>(need));
    if (!send_setup(c)) {
      return false;
    }
    c->set_setup_done();
  }
  while (c->in().size() >= 4) {
    const uint16_t len_units =
        read_u16(std::span<const uint8_t>(c->in().data() + 2, 2), c->swap());
    const uint32_t nbytes = static_cast<uint32_t>(len_units) * 4u;
    if (nbytes < 4 || c->in().size() < nbytes) {
      break;
    }
    const uint8_t op = c->in()[0];
    if (c->draws_this_frame() >= kDrawsPerFrame && is_draw_op(op)) {
      break;
    }
    c->bump_seq();
    handle_request(c, std::span<const uint8_t>(c->in().data(), nbytes));
    c->in().erase(c->in().begin(), c->in().begin() + static_cast<long>(nbytes));
    if (is_draw_op(op)) {
      c->note_draw();
    }
  }
  return true;
}

bool XServer::drain_client(Client* c) {
  for (int i = 0; i < 64; i++) {
    if (!read_more(c) || !process_client(c)) {
      return false;
    }
    if (c->draws_this_frame() >= kDrawsPerFrame) {
      return true;
    }
    pollfd pfd{c->fd(), POLLIN, 0};
    const int pr = poll(&pfd, 1, 0);
    if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0 &&
        (pfd.revents & POLLIN) == 0) {
      return false;
    }
    if (pr <= 0 || (pfd.revents & POLLIN) == 0) {
      return true;
    }
  }
  return process_client(c);
}

void XServer::accept_clients(int listen_fd) {
  for (;;) {
    const int cfd = accept(listen_fd, nullptr, nullptr);
    if (cfd < 0) {
      break;
    }
    set_nonblock(cfd);
    clients_.push_back(std::make_unique<Client>(
        UniqueFd(cfd), kIdStride * (++next_client_)));
  }
}

UniqueFd XServer::listen_x(const char* path) {
  (void)mkdir("/tmp/.X11-unix", 01777);
  (void)unlink(path);
  UniqueFd fd(socket(AF_UNIX, SOCK_STREAM, 0));
  if (!fd) {
    return {};
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
  if (bind(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    return {};
  }
  (void)chmod(path, 0777);
  if (listen(fd.get(), 8) != 0) {
    return {};
  }
  set_nonblock(fd.get());
  return fd;
}

UniqueFd XServer::listen_abstract(const char* path) {
  UniqueFd fd(socket(AF_UNIX, SOCK_STREAM, 0));
  if (!fd) {
    return {};
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const size_t n = strlen(path);
  if (n == 0 || n + 1 >= sizeof(addr.sun_path)) {
    return {};
  }
  addr.sun_path[0] = '\0';
  memcpy(addr.sun_path + 1, path, n);
  const socklen_t len =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + n);
  if (bind(fd.get(), reinterpret_cast<sockaddr*>(&addr), len) != 0) {
    return {};
  }
  if (listen(fd.get(), 8) != 0) {
    return {};
  }
  set_nonblock(fd.get());
  return fd;
}

int XServer::run() {
  while (!g_stop.load()) {
    const int64_t frame_start = monotonic_ns();
    for (auto& c : clients_) {
      c->reset_draws();
    }
    std::vector<pollfd> pfds;
    pfds.push_back({listen_fd_.get(), POLLIN, 0});
    pfds.push_back({abstract_fd_.get(), POLLIN, 0});
    pfds.push_back({wm_.fd(), POLLIN, 0});
    std::vector<size_t> cmap;
    for (size_t i = 0; i < clients_.size(); i++) {
      if (clients_[i]->alive()) {
        pfds.push_back({clients_[i]->fd(), POLLIN, 0});
        cmap.push_back(i);
      }
    }
    const int pr = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 50);
    if (pr < 0 && errno != EINTR) {
      break;
    }
    if (pfds[0].revents & POLLIN) {
      accept_clients(listen_fd_.get());
    }
    if (pfds[1].revents & POLLIN) {
      accept_clients(abstract_fd_.get());
    }
    // A synchronous create_window can queue input while consuming the
    // eventfd wake. Drain those events even when the fd is now quiet.
    davewm::Event ev;
    while (wm_.next_event(&ev, false)) {
      handle_wm_event(ev);
    }
    for (size_t i = 0; i < cmap.size(); i++) {
      Client& c = *clients_[cmap[i]];
      const bool ready =
          (pfds[i + 3].revents & (POLLIN | POLLHUP | POLLERR)) != 0;
      if (!ready && c.in().empty()) {
        continue;
      }
      if (!drain_client(&c)) {
        close_client(&c);
      }
    }
    if (!dirty_.empty()) {
      pollfd extra[32];
      nfds_t nextra = 0;
      std::vector<size_t> extra_map;
      for (size_t i = 0; i < clients_.size() && nextra < 32; i++) {
        if (clients_[i]->alive()) {
          extra[nextra++] = {clients_[i]->fd(), POLLIN, 0};
          extra_map.push_back(i);
        }
      }
      if (nextra > 0 && poll(extra, nextra, 2) > 0) {
        for (nfds_t i = 0; i < nextra; i++) {
          if ((extra[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
            continue;
          }
          Client& c = *clients_[extra_map[i]];
          if (c.alive() && !drain_client(&c)) {
            close_client(&c);
          }
        }
      }
    }
    const bool presented = !dirty_.empty();
    flush_presents();
    if (presented) {
      while (!g_stop.load()) {
        const int64_t elapsed = monotonic_ns() - frame_start;
        if (elapsed >= kFrameNs) {
          break;
        }
        const int remain_ms =
            static_cast<int>((kFrameNs - elapsed + 999999) / 1000000);
        pollfd wfd{wm_.fd(), POLLIN, 0};
        const int wr = poll(&wfd, 1, remain_ms > 0 ? remain_ms : 1);
        if (wr > 0 && (wfd.revents & POLLIN) != 0) {
          davewm::Event ev;
          while (wm_.next_event(&ev, false)) {
            handle_wm_event(ev);
          }
        }
      }
    }
  }
  unlink("/tmp/.X11-unix/X0");
  return 0;
}

}  // namespace xserver

