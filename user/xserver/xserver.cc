// SPDX-License-Identifier: Apache-2.0
// Minimal X11 server that presents through davewm.
//
// Default is rootless: each mapped top-level X window is a davewm window.
// -rootful puts the whole X screen in one davewm window.

#include "davewm_client.h"
#include "font6x13.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr uint32_t kRoot = 0x00000001;
constexpr uint32_t kColormap = 0x00000002;
constexpr uint32_t kVisual = 0x00000021;
constexpr uint32_t kDefaultFont = 0x00000030;
constexpr uint8_t kMinKeycode = 8;
constexpr uint8_t kMaxKeycode = 255;
constexpr int kMaxClients = 32;
constexpr uint8_t kXkbOpcode = 135;
constexpr uint8_t kXkbEvent = 85;
constexpr uint8_t kXkbError = 137;
constexpr uint8_t kXkbUseExtension = 0;

enum {
  X_CreateWindow = 1,
  X_ChangeWindowAttributes = 2,
  X_GetWindowAttributes = 3,
  X_DestroyWindow = 4,
  X_DestroySubwindows = 5,
  X_ReparentWindow = 7,
  X_MapWindow = 8,
  X_MapSubwindows = 9,
  X_UnmapWindow = 10,
  X_UnmapSubwindows = 11,
  X_ConfigureWindow = 12,
  X_GetGeometry = 14,
  X_QueryTree = 15,
  X_InternAtom = 16,
  X_GetAtomName = 17,
  X_ChangeProperty = 18,
  X_DeleteProperty = 19,
  X_GetProperty = 20,
  X_ListProperties = 21,
  X_SetSelectionOwner = 22,
  X_GetSelectionOwner = 23,
  X_ConvertSelection = 24,
  X_SendEvent = 25,
  X_GrabPointer = 26,
  X_UngrabPointer = 27,
  X_GrabKeyboard = 31,
  X_UngrabKeyboard = 32,
  X_QueryPointer = 38,
  X_TranslateCoords = 40,
  X_SetInputFocus = 42,
  X_GetInputFocus = 43,
  X_QueryKeymap = 44,
  X_OpenFont = 45,
  X_CloseFont = 46,
  X_QueryFont = 47,
  X_QueryTextExtents = 48,
  X_ListFonts = 49,
  X_CreatePixmap = 53,
  X_FreePixmap = 54,
  X_CreateGC = 55,
  X_ChangeGC = 56,
  X_CopyGC = 57,
  X_FreeGC = 60,
  X_ClearArea = 61,
  X_CopyArea = 62,
  X_PolyPoint = 64,
  X_PolyLine = 65,
  X_PolySegment = 66,
  X_PolyRectangle = 67,
  X_FillPoly = 69,
  X_PolyFillRectangle = 70,
  X_PutImage = 72,
  X_GetImage = 73,
  X_PolyText8 = 74,
  X_ImageText8 = 76,
  X_CreateColormap = 78,
  X_FreeColormap = 79,
  X_InstallColormap = 81,
  X_AllocColor = 84,
  X_AllocNamedColor = 85,
  X_FreeColors = 88,
  X_QueryColors = 91,
  X_LookupColor = 92,
  X_CreateGlyphCursor = 94,
  X_FreeCursor = 95,
  X_QueryBestSize = 97,
  X_QueryExtension = 98,
  X_ListExtensions = 99,
  X_GetKeyboardMapping = 101,
  X_ChangeKeyboardControl = 102,
  X_GetKeyboardControl = 103,
  X_Bell = 104,
  X_GetPointerControl = 106,
  X_SetScreenSaver = 107,
  X_GetScreenSaver = 108,
  X_SetCloseDownMode = 112,
  X_KillClient = 113,
  X_ForceScreenSaver = 115,
  X_GetPointerMapping = 117,
  X_GetModifierMapping = 119,
  X_NoOperation = 127,
};

enum {
  KeyPressMask = 1 << 0,
  KeyReleaseMask = 1 << 1,
  ButtonPressMask = 1 << 2,
  ButtonReleaseMask = 1 << 3,
  PointerMotionMask = 1 << 6,
  ExposureMask = 1 << 15,
  StructureNotifyMask = 1 << 17,
  FocusChangeMask = 1 << 21,
  PropertyChangeMask = 1 << 22,
};

struct Prop {
  uint32_t type = 0;
  uint8_t format = 8;
  std::vector<uint8_t> data;
};

struct Drawable {
  uint32_t id = 0;
  int w = 0;
  int h = 0;
  int depth = 24;
  std::vector<uint32_t> px;
};

struct Window {
  uint32_t id = 0;
  uint32_t parent = 0;
  uint32_t client = 0;
  int x = 0;
  int y = 0;
  int w = 1;
  int h = 1;
  int border = 0;
  int depth = 24;
  bool mapped = false;
  bool override_redirect = false;
  bool input_only = false;
  uint32_t bg = 0x00c0c0c0;
  uint32_t event_mask = 0;
  uint32_t colormap = kColormap;
  uint32_t davewm_id = 0;
  std::string shm_name;
  std::vector<uint32_t> children;
  std::unordered_map<uint32_t, Prop> props;
  Drawable bits;
};

struct Pixmap {
  uint32_t id = 0;
  Drawable bits;
};

struct GC {
  uint32_t id = 0;
  uint32_t fg = 0;
  uint32_t bg = 0x00ffffff;
  uint32_t font = kDefaultFont;
  int function = 3;  // GXcopy
};

struct Client {
  int fd = -1;
  bool setup_done = false;
  bool swap = false;
  uint16_t seq = 0;
  uint32_t id_base = 0;
  uint32_t id_mask = 0x001fffff;
  std::vector<uint8_t> in;
};

struct AtomName {
  uint32_t atom = 0;
  std::string name;
};

bool g_rootful = false;
int g_screen_w = 800;
int g_screen_h = 600;
davewm::Client g_wm;
std::vector<Client> g_clients;
std::unordered_map<uint32_t, Window> g_windows;
std::unordered_map<uint32_t, Pixmap> g_pixmaps;
std::unordered_map<uint32_t, GC> g_gcs;
std::vector<AtomName> g_atoms;
uint32_t g_next_atom = 1;
uint32_t g_focus = kRoot;
uint32_t g_pointer_win = kRoot;
int g_pointer_x = 0;
int g_pointer_y = 0;
uint32_t g_sel_owner[256];
uint32_t g_next_client = 0;
uint32_t g_root_davewm = 0;
std::string g_root_shm;
volatile sig_atomic_t g_stop = 0;

void on_signal(int) { g_stop = 1; }

uint16_t r16(const uint8_t* p, bool swap) {
  uint16_t v = static_cast<uint16_t>(p[0] | (p[1] << 8));
  if (swap) {
    v = static_cast<uint16_t>((v << 8) | (v >> 8));
  }
  return v;
}

uint32_t r32(const uint8_t* p, bool swap) {
  uint32_t v = static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16) |
                                    (p[3] << 24));
  if (swap) {
    v = ((v & 0xff) << 24) | ((v & 0xff00) << 8) | ((v >> 8) & 0xff00) |
        (v >> 24);
  }
  return v;
}

void w16(std::vector<uint8_t>* o, uint16_t v, bool swap) {
  if (swap) {
    o->push_back(static_cast<uint8_t>(v >> 8));
    o->push_back(static_cast<uint8_t>(v));
  } else {
    o->push_back(static_cast<uint8_t>(v));
    o->push_back(static_cast<uint8_t>(v >> 8));
  }
}

void w32(std::vector<uint8_t>* o, uint32_t v, bool swap) {
  if (swap) {
    o->push_back(static_cast<uint8_t>(v >> 24));
    o->push_back(static_cast<uint8_t>(v >> 16));
    o->push_back(static_cast<uint8_t>(v >> 8));
    o->push_back(static_cast<uint8_t>(v));
  } else {
    o->push_back(static_cast<uint8_t>(v));
    o->push_back(static_cast<uint8_t>(v >> 8));
    o->push_back(static_cast<uint8_t>(v >> 16));
    o->push_back(static_cast<uint8_t>(v >> 24));
  }
}

void pad4(std::vector<uint8_t>* o) {
  while ((o->size() & 3u) != 0) {
    o->push_back(0);
  }
}

bool write_all(int fd, const uint8_t* p, size_t n) {
  size_t off = 0;
  while (off < n) {
    ssize_t w = write(fd, p + off, n - off);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (w == 0) {
      return false;
    }
    off += static_cast<size_t>(w);
  }
  return true;
}

uint32_t intern_atom(const std::string& name, bool only_if_exists) {
  for (const AtomName& a : g_atoms) {
    if (a.name == name) {
      return a.atom;
    }
  }
  if (only_if_exists) {
    return 0;
  }
  AtomName a;
  a.atom = g_next_atom++;
  a.name = name;
  g_atoms.push_back(a);
  return a.atom;
}

const char* atom_name(uint32_t atom) {
  for (const AtomName& a : g_atoms) {
    if (a.atom == atom) {
      return a.name.c_str();
    }
  }
  return "";
}

void seed_atoms() {
  static const char* kPre[] = {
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

void alloc_bits(Drawable* d, int w, int h, uint32_t fill) {
  d->w = w < 1 ? 1 : w;
  d->h = h < 1 ? 1 : h;
  d->px.assign(static_cast<size_t>(d->w) * static_cast<size_t>(d->h), fill);
}

void put_pixel(Drawable* d, int x, int y, uint32_t c) {
  if (d == nullptr || x < 0 || y < 0 || x >= d->w || y >= d->h) {
    return;
  }
  d->px[static_cast<size_t>(y) * static_cast<size_t>(d->w) +
        static_cast<size_t>(x)] = c | 0xff000000u;
}

uint32_t get_pixel(const Drawable& d, int x, int y) {
  if (x < 0 || y < 0 || x >= d.w || y >= d.h) {
    return 0;
  }
  return d.px[static_cast<size_t>(y) * static_cast<size_t>(d.w) +
              static_cast<size_t>(x)];
}

void fill_rect(Drawable* d, int x, int y, int w, int h, uint32_t c) {
  if (d == nullptr || w <= 0 || h <= 0) {
    return;
  }
  for (int yy = y; yy < y + h; yy++) {
    for (int xx = x; xx < x + w; xx++) {
      put_pixel(d, xx, yy, c);
    }
  }
}

void draw_glyph(Drawable* d, int x, int y, unsigned char ch, uint32_t fg,
                uint32_t bg, bool opaque) {
  if (ch >= 128) {
    ch = '?';
  }
  for (int row = 0; row < kFontH; row++) {
    uint8_t bits = kFont6x13[ch][row];
    for (int col = 0; col < kFontW; col++) {
      const bool on = (bits & (1u << col)) != 0;
      if (on) {
        put_pixel(d, x + col, y + row, fg);
      } else if (opaque) {
        put_pixel(d, x + col, y + row, bg);
      }
    }
  }
}

void draw_text(Drawable* d, int x, int y, const char* s, int n, uint32_t fg,
               uint32_t bg, bool opaque) {
  // X text y is the baseline.
  const int top = y - 10;
  for (int i = 0; i < n; i++) {
    draw_glyph(d, x + i * kFontW, top, static_cast<unsigned char>(s[i]), fg, bg,
               opaque);
  }
}

Drawable* drawable_of(uint32_t id) {
  auto wit = g_windows.find(id);
  if (wit != g_windows.end()) {
    return &wit->second.bits;
  }
  auto pit = g_pixmaps.find(id);
  if (pit != g_pixmaps.end()) {
    return &pit->second.bits;
  }
  return nullptr;
}

Window* top_level_of(uint32_t id) {
  auto it = g_windows.find(id);
  if (it == g_windows.end()) {
    return nullptr;
  }
  Window* w = &it->second;
  while (w->parent != 0 && w->parent != kRoot) {
    auto pit = g_windows.find(w->parent);
    if (pit == g_windows.end()) {
      break;
    }
    w = &pit->second;
  }
  if (w->id == kRoot) {
    return &g_windows[kRoot];
  }
  return w;
}

void present_window(Window* w);

void composite_into(Window* dst, Window* src, int ox, int oy) {
  if (!src->mapped || src->input_only) {
    return;
  }
  for (int y = 0; y < src->h; y++) {
    for (int x = 0; x < src->w; x++) {
      put_pixel(&dst->bits, ox + src->x + x, oy + src->y + y,
                get_pixel(src->bits, x, y));
    }
  }
  for (uint32_t cid : src->children) {
    auto it = g_windows.find(cid);
    if (it != g_windows.end()) {
      composite_into(dst, &it->second, ox + src->x, oy + src->y);
    }
  }
}

void refresh_tree(Window* top) {
  if (top == nullptr) {
    return;
  }
  if (top->id == kRoot) {
    alloc_bits(&top->bits, g_screen_w, g_screen_h, 0x00202020);
    for (uint32_t cid : top->children) {
      auto it = g_windows.find(cid);
      if (it != g_windows.end()) {
        composite_into(top, &it->second, 0, 0);
      }
    }
  } else {
    Drawable saved = top->bits;
    alloc_bits(&top->bits, top->w, top->h, top->bg);
    if (!saved.px.empty() && saved.w == top->w && saved.h == top->h) {
      top->bits.px.swap(saved.px);
    }
    for (uint32_t cid : top->children) {
      auto it = g_windows.find(cid);
      if (it != g_windows.end()) {
        composite_into(top, &it->second, 0, 0);
      }
    }
  }
  present_window(top);
}

void present_window(Window* w) {
  if (w == nullptr || w->davewm_id == 0) {
    return;
  }
  uint8_t* buf = g_wm.buffer(w->davewm_id);
  const uint32_t stride = g_wm.buffer_stride(w->davewm_id);
  if (buf == nullptr || stride == 0) {
    return;
  }
  const int bw = static_cast<int>(g_wm.buffer_width(w->davewm_id));
  const int bh = static_cast<int>(g_wm.buffer_height(w->davewm_id));
  for (int y = 0; y < bh && y < w->bits.h; y++) {
    auto* row = reinterpret_cast<uint32_t*>(buf + static_cast<size_t>(y) * stride);
    for (int x = 0; x < bw && x < w->bits.w; x++) {
      row[x] = get_pixel(w->bits, x, y) & 0x00ffffffu;
    }
  }
  (void)g_wm.damage_all(w->davewm_id);
}

bool attach_davewm(Window* w, const char* title, bool popup) {
  if (w->w < 1) {
    w->w = 1;
  }
  if (w->h < 1) {
    w->h = 1;
  }
  const bool undecorated = !g_rootful || popup || w->override_redirect;
  w->davewm_id = g_wm.create_window(title, static_cast<uint32_t>(w->w),
                                    static_cast<uint32_t>(w->h), w->x, w->y,
                                    false, undecorated || !g_rootful, popup);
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
  if (!g_wm.set_buffer(w->davewm_id, name, static_cast<uint32_t>(w->w),
                       static_cast<uint32_t>(w->h), stride)) {
    return false;
  }
  return true;
}

void send_event(Client* c, const uint8_t ev[32]) {
  if (c == nullptr || c->fd < 0) {
    return;
  }
  uint8_t out[32];
  memcpy(out, ev, 32);
  out[2] = static_cast<uint8_t>(c->seq);
  out[3] = static_cast<uint8_t>(c->seq >> 8);
  (void)write_all(c->fd, out, 32);
}

Client* client_by_idbase(uint32_t id) {
  for (Client& c : g_clients) {
    if (c.fd >= 0 && (id & ~c.id_mask) == c.id_base) {
      return &c;
    }
  }
  return nullptr;
}

Client* client_for_window(uint32_t wid) {
  auto it = g_windows.find(wid);
  if (it == g_windows.end()) {
    return nullptr;
  }
  for (Client& c : g_clients) {
    if (c.fd >= 0 && c.id_base == it->second.client) {
      return &c;
    }
  }
  return nullptr;
}

void send_expose(Window* w) {
  if (w == nullptr || (w->event_mask & ExposureMask) == 0) {
    return;
  }
  Client* c = client_for_window(w->id);
  if (c == nullptr) {
    return;
  }
  uint8_t ev[32] = {};
  ev[0] = 12;  // Expose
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

void send_map_notify(Window* w) {
  if (w == nullptr || (w->event_mask & StructureNotifyMask) == 0) {
    return;
  }
  Client* c = client_for_window(w->id);
  if (c == nullptr) {
    return;
  }
  uint8_t ev[32] = {};
  ev[0] = 19;  // MapNotify
  memcpy(ev + 4, &w->id, 4);
  memcpy(ev + 8, &w->id, 4);
  send_event(c, ev);
}

void send_reply(Client* c, std::vector<uint8_t> body) {
  // body starts at byte 0 of the 32-byte reply; we fill seq and length.
  while (body.size() < 32) {
    body.push_back(0);
  }
  body[0] = 1;
  body[2] = static_cast<uint8_t>(c->seq);
  body[3] = static_cast<uint8_t>(c->seq >> 8);
  const uint32_t extra = static_cast<uint32_t>((body.size() - 32) / 4);
  body[4] = static_cast<uint8_t>(extra);
  body[5] = static_cast<uint8_t>(extra >> 8);
  body[6] = static_cast<uint8_t>(extra >> 16);
  body[7] = static_cast<uint8_t>(extra >> 24);
  (void)write_all(c->fd, body.data(), body.size());
}

void send_error(Client* c, uint8_t code, uint32_t bad, uint8_t opcode) {
  uint8_t ev[32] = {};
  ev[0] = 0;
  ev[1] = code;
  ev[2] = static_cast<uint8_t>(c->seq);
  ev[3] = static_cast<uint8_t>(c->seq >> 8);
  ev[4] = static_cast<uint8_t>(bad);
  ev[5] = static_cast<uint8_t>(bad >> 8);
  ev[6] = static_cast<uint8_t>(bad >> 16);
  ev[7] = static_cast<uint8_t>(bad >> 24);
  ev[10] = opcode;
  (void)write_all(c->fd, ev, 32);
}

void map_window(Window* w) {
  if (w == nullptr || w->mapped) {
    return;
  }
  w->mapped = true;
  if (w->bits.px.empty()) {
    alloc_bits(&w->bits, w->w, w->h, w->bg);
  }
  if (g_rootful) {
    if (w->id != kRoot) {
      refresh_tree(&g_windows[kRoot]);
    }
  } else if (w->parent == kRoot && w->id != kRoot) {
    std::string title = "X11";
    auto pit = w->props.find(intern_atom("WM_NAME", true));
    if (pit != w->props.end() && !pit->second.data.empty()) {
      title.assign(reinterpret_cast<char*>(pit->second.data.data()),
                   pit->second.data.size());
    }
    if (w->davewm_id == 0) {
      (void)attach_davewm(w, title.c_str(), w->override_redirect);
    }
    refresh_tree(w);
  } else if (w->parent != 0) {
    Window* top = top_level_of(w->id);
    refresh_tree(top);
  }
  send_map_notify(w);
  send_expose(w);
  if (w->id != kRoot) {
    g_focus = w->id;
  }
}

void unmap_window(Window* w) {
  if (w == nullptr || !w->mapped) {
    return;
  }
  w->mapped = false;
  if (!g_rootful && w->davewm_id != 0) {
    (void)g_wm.destroy_window(w->davewm_id);
    w->davewm_id = 0;
  } else if (g_rootful) {
    refresh_tree(&g_windows[kRoot]);
  } else {
    refresh_tree(top_level_of(w->parent));
  }
}

void destroy_window(uint32_t id) {
  auto it = g_windows.find(id);
  if (it == g_windows.end() || id == kRoot) {
    return;
  }
  Window w = it->second;
  for (uint32_t cid : w.children) {
    destroy_window(cid);
  }
  unmap_window(&g_windows[id]);
  if (w.parent != 0) {
    auto pit = g_windows.find(w.parent);
    if (pit != g_windows.end()) {
      auto& ch = pit->second.children;
      for (size_t i = 0; i < ch.size(); i++) {
        if (ch[i] == id) {
          ch.erase(ch.begin() + static_cast<long>(i));
          break;
        }
      }
    }
  }
  g_windows.erase(id);
}

uint32_t hid_keysym(uint32_t hid, uint32_t mods) {
  const bool shift = (mods & 0x22) != 0;
  if (hid >= 0x04 && hid <= 0x1d) {
    return static_cast<uint32_t>((shift ? 'A' : 'a') + (hid - 0x04));
  }
  if (hid >= 0x1e && hid <= 0x26) {
    static const char* un = "123456789";
    static const char* sh = "!@#$%^&*(";
    return static_cast<uint32_t>(shift ? sh[hid - 0x1e] : un[hid - 0x1e]);
  }
  if (hid == 0x27) {
    return shift ? ')' : '0';
  }
  switch (hid) {
    case 0x28:
      return 0xff0d;  // Return
    case 0x29:
      return 0xff1b;  // Escape
    case 0x2a:
      return 0xff08;  // BackSpace
    case 0x2b:
      return 0xff09;  // Tab
    case 0x2c:
      return 0x20;
    case 0x2d:
      return shift ? '_' : '-';
    case 0x2e:
      return shift ? '+' : '=';
    case 0x2f:
      return shift ? '{' : '[';
    case 0x30:
      return shift ? '}' : ']';
    case 0x31:
      return shift ? '|' : '\\';
    case 0x33:
      return shift ? ':' : ';';
    case 0x34:
      return shift ? '"' : '\'';
    case 0x35:
      return shift ? '~' : '`';
    case 0x36:
      return shift ? '<' : ',';
    case 0x37:
      return shift ? '>' : '.';
    case 0x38:
      return shift ? '?' : '/';
    case 0x4f:
      return 0xff53;
    case 0x50:
      return 0xff51;
    case 0x51:
      return 0xff54;
    case 0x52:
      return 0xff52;
    default:
      return 0;
  }
}

void send_key(Window* w, uint32_t hid, uint32_t mods, bool pressed, char ch) {
  if (w == nullptr) {
    return;
  }
  const uint32_t mask = pressed ? KeyPressMask : KeyReleaseMask;
  if ((w->event_mask & mask) == 0 && w->id != g_focus) {
    // Still deliver to the focused window if it asked.
  }
  Window* target = g_windows.count(g_focus) ? &g_windows[g_focus] : w;
  if ((target->event_mask & mask) == 0) {
    return;
  }
  Client* c = client_for_window(target->id);
  if (c == nullptr) {
    return;
  }
  uint32_t keycode = hid != 0 ? hid + 8 : 0;
  if (keycode < kMinKeycode || keycode > kMaxKeycode) {
    keycode = 8 + 0x2c;  // space-ish fallback
    if (ch != 0) {
      keycode = 8 + 0x04;  // 'a' slot; keysym still comes from mapping
    }
  }
  uint8_t ev[32] = {};
  ev[0] = pressed ? 2 : 3;
  ev[1] = static_cast<uint8_t>(keycode);
  memcpy(ev + 4, &kRoot, 4);
  memcpy(ev + 8, &target->id, 4);
  memcpy(ev + 12, &target->id, 4);
  int16_t rx = static_cast<int16_t>(g_pointer_x);
  int16_t ry = static_cast<int16_t>(g_pointer_y);
  memcpy(ev + 20, &rx, 2);
  memcpy(ev + 22, &ry, 2);
  memcpy(ev + 24, &rx, 2);
  memcpy(ev + 26, &ry, 2);
  uint16_t state = 0;
  if (mods & 0x22) {
    state |= 1;  // Shift
  }
  if (mods & 0x11) {
    state |= 4;  // Control
  }
  memcpy(ev + 28, &state, 2);
  ev[30] = 1;
  send_event(c, ev);
}

void send_button(Window* w, int x, int y, uint32_t button, bool pressed) {
  if (w == nullptr) {
    return;
  }
  const uint32_t mask = pressed ? ButtonPressMask : ButtonReleaseMask;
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
  memcpy(ev + 4, &kRoot, 4);
  memcpy(ev + 8, &w->id, 4);
  memcpy(ev + 12, &w->id, 4);
  int16_t rx = static_cast<int16_t>(x);
  int16_t ry = static_cast<int16_t>(y);
  memcpy(ev + 20, &rx, 2);
  memcpy(ev + 22, &ry, 2);
  memcpy(ev + 24, &rx, 2);
  memcpy(ev + 26, &ry, 2);
  ev[30] = 1;
  send_event(c, ev);
}

void send_motion(Window* w, int x, int y) {
  if (w == nullptr || (w->event_mask & PointerMotionMask) == 0) {
    return;
  }
  Client* c = client_for_window(w->id);
  if (c == nullptr) {
    return;
  }
  uint8_t ev[32] = {};
  ev[0] = 6;
  memcpy(ev + 4, &kRoot, 4);
  memcpy(ev + 8, &w->id, 4);
  memcpy(ev + 12, &w->id, 4);
  int16_t rx = static_cast<int16_t>(x);
  int16_t ry = static_cast<int16_t>(y);
  memcpy(ev + 20, &rx, 2);
  memcpy(ev + 22, &ry, 2);
  memcpy(ev + 24, &rx, 2);
  memcpy(ev + 26, &ry, 2);
  ev[30] = 1;
  send_event(c, ev);
}

Window* window_from_davewm(uint32_t id) {
  for (auto& kv : g_windows) {
    if (kv.second.davewm_id == id) {
      return &kv.second;
    }
  }
  return nullptr;
}

void handle_wm_event(const davewm::Event& ev) {
  Window* w = window_from_davewm(ev.window_id);
  if (w == nullptr) {
    return;
  }
  g_pointer_win = w->id;
  g_pointer_x = ev.x;
  g_pointer_y = ev.y;
  if (ev.kind == davewm::Event::Kind::Key) {
    if (ev.hid != 0 || ev.pressed || !ev.utf8.empty() || ev.code != 0) {
      send_key(w, ev.hid, ev.mods, ev.hid != 0 ? ev.pressed : true,
               ev.utf8.empty() ? static_cast<char>(ev.code) : ev.utf8[0]);
      if (ev.hid == 0) {
        send_key(w, ev.hid, ev.mods, false,
                 ev.utf8.empty() ? static_cast<char>(ev.code) : ev.utf8[0]);
      }
    }
  } else if (ev.kind == davewm::Event::Kind::Button) {
    send_button(w, ev.x, ev.y, ev.button, ev.pressed);
    if (ev.pressed) {
      g_focus = w->id;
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
      evb[0] = 33;  // ClientMessage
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
    if (c != nullptr && (w->event_mask & FocusChangeMask) != 0) {
      uint8_t evb[32] = {};
      evb[0] = ev.focused ? 9 : 10;
      memcpy(evb + 4, &w->id, 4);
      send_event(c, evb);
    }
    if (ev.focused) {
      g_focus = w->id;
    }
  } else if (ev.kind == davewm::Event::Kind::Resized) {
    w->w = static_cast<int>(ev.width);
    w->h = static_cast<int>(ev.height);
    alloc_bits(&w->bits, w->w, w->h, w->bg);
    if (w->davewm_id != 0) {
      (void)g_wm.resize_buffer(w->davewm_id, ev.width, ev.height,
                               ev.width * 4u);
      (void)g_wm.attach_buffer(w->davewm_id);
    }
    send_expose(w);
    refresh_tree(w);
  }
}

bool send_setup(Client* c) {
  std::vector<uint8_t> o;
  o.push_back(1);
  o.push_back(0);
  w16(&o, 11, c->swap);
  w16(&o, 0, c->swap);
  // length filled later
  w16(&o, 0, c->swap);
  w32(&o, 1, c->swap);  // release
  w32(&o, c->id_base, c->swap);
  w32(&o, c->id_mask, c->swap);
  w32(&o, 256, c->swap);
  const char* vendor = "DaveOS";
  const uint16_t vlen = static_cast<uint16_t>(strlen(vendor));
  w16(&o, vlen, c->swap);
  w16(&o, 65535, c->swap);
  o.push_back(1);  // screens
  o.push_back(2);  // formats
  o.push_back(0);  // LSBFirst
  o.push_back(0);  // bitmap bit order
  o.push_back(32);
  o.push_back(32);
  o.push_back(kMinKeycode);
  o.push_back(kMaxKeycode);
  w32(&o, 0, c->swap);
  for (uint16_t i = 0; i < vlen; i++) {
    o.push_back(static_cast<uint8_t>(vendor[i]));
  }
  pad4(&o);
  // pixmap formats: depth 1 and 24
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
  // screen
  w32(&o, kRoot, c->swap);
  w32(&o, kColormap, c->swap);
  w32(&o, 0x00ffffff, c->swap);
  w32(&o, 0x00000000, c->swap);
  w32(&o, 0, c->swap);
  w16(&o, static_cast<uint16_t>(g_screen_w), c->swap);
  w16(&o, static_cast<uint16_t>(g_screen_h), c->swap);
  w16(&o, static_cast<uint16_t>(g_screen_w * 254 / 960), c->swap);
  w16(&o, static_cast<uint16_t>(g_screen_h * 254 / 960), c->swap);
  w16(&o, 1, c->swap);
  w16(&o, 1, c->swap);
  w32(&o, kVisual, c->swap);
  o.push_back(0);
  o.push_back(0);
  o.push_back(24);
  o.push_back(2);  // depths
  // depth 1
  o.push_back(1);
  o.push_back(0);
  w16(&o, 0, c->swap);
  w32(&o, 0, c->swap);
  // depth 24 with one visual
  o.push_back(24);
  o.push_back(0);
  w16(&o, 1, c->swap);
  w32(&o, 0, c->swap);
  w32(&o, kVisual, c->swap);
  o.push_back(4);  // TrueColor
  o.push_back(8);
  w16(&o, 256, c->swap);
  w32(&o, 0xff0000, c->swap);
  w32(&o, 0x00ff00, c->swap);
  w32(&o, 0x0000ff, c->swap);
  w32(&o, 0, c->swap);

  const uint16_t extra =
      static_cast<uint16_t>((o.size() - 8) / 4);
  if (c->swap) {
    o[6] = static_cast<uint8_t>(extra >> 8);
    o[7] = static_cast<uint8_t>(extra);
  } else {
    o[6] = static_cast<uint8_t>(extra);
    o[7] = static_cast<uint8_t>(extra >> 8);
  }
  return write_all(c->fd, o.data(), o.size());
}

void handle_request(Client* c, const uint8_t* req, uint32_t nbytes) {
  const uint8_t op = req[0];
  const bool swap = c->swap;
  auto need = [&](uint32_t n) { return nbytes >= n; };

  switch (op) {
    case X_CreateWindow: {
      if (!need(32)) {
        return;
      }
      Window w;
      w.id = r32(req + 4, swap);
      w.parent = r32(req + 8, swap);
      w.x = static_cast<int16_t>(r16(req + 12, swap));
      w.y = static_cast<int16_t>(r16(req + 14, swap));
      w.w = r16(req + 16, swap);
      w.h = r16(req + 18, swap);
      w.border = r16(req + 20, swap);
      w.depth = req[1] == 0 ? 24 : req[1];
      w.client = c->id_base;
      w.input_only = r16(req + 22, swap) == 2;
      uint32_t mask = r32(req + 28, swap);
      const uint8_t* v = req + 32;
      auto take = [&]() {
        uint32_t x = r32(v, swap);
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
      alloc_bits(&w.bits, w.w, w.h, w.bg);
      g_windows[w.id] = w;
      if (g_windows.count(w.parent)) {
        g_windows[w.parent].children.push_back(w.id);
      }
      break;
    }
    case X_ChangeWindowAttributes: {
      if (!need(12)) {
        return;
      }
      uint32_t id = r32(req + 4, swap);
      auto it = g_windows.find(id);
      if (it == g_windows.end()) {
        send_error(c, 3, id, op);
        return;
      }
      uint32_t mask = r32(req + 8, swap);
      const uint8_t* v = req + 12;
      auto take = [&]() {
        uint32_t x = r32(v, swap);
        v += 4;
        return x;
      };
      for (int bit = 0; bit < 15; bit++) {
        if ((mask & (1u << bit)) == 0) {
          continue;
        }
        const uint32_t val = take();
        if (bit == 1) {
          it->second.bg = val;
        } else if (bit == 9) {
          it->second.override_redirect = val != 0;
        } else if (bit == 11) {
          it->second.event_mask = val;
        } else if (bit == 13) {
          it->second.colormap = val;
        }
      }
      break;
    }
    case X_GetWindowAttributes: {
      uint32_t id = r32(req + 4, swap);
      auto it = g_windows.find(id);
      if (it == g_windows.end()) {
        send_error(c, 3, id, op);
        return;
      }
      std::vector<uint8_t> r(44, 0);
      r[1] = 0;  // backing store
      // visual
      r[8] = static_cast<uint8_t>(kVisual);
      r[9] = static_cast<uint8_t>(kVisual >> 8);
      r[10] = static_cast<uint8_t>(kVisual >> 16);
      r[11] = static_cast<uint8_t>(kVisual >> 24);
      r[12] = it->second.input_only ? 2 : 1;
      r[14] = it->second.mapped ? 2 : 0;
      r[26] = 1;  // map_installed
      send_reply(c, r);
      break;
    }
    case X_DestroyWindow:
      destroy_window(r32(req + 4, swap));
      break;
    case X_DestroySubwindows: {
      auto it = g_windows.find(r32(req + 4, swap));
      if (it != g_windows.end()) {
        auto kids = it->second.children;
        for (uint32_t cid : kids) {
          destroy_window(cid);
        }
      }
      break;
    }
    case X_MapWindow:
      map_window(&g_windows[r32(req + 4, swap)]);
      break;
    case X_MapSubwindows: {
      auto it = g_windows.find(r32(req + 4, swap));
      if (it != g_windows.end()) {
        for (uint32_t cid : it->second.children) {
          map_window(&g_windows[cid]);
        }
      }
      break;
    }
    case X_UnmapWindow:
      unmap_window(&g_windows[r32(req + 4, swap)]);
      break;
    case X_ConfigureWindow: {
      uint32_t id = r32(req + 4, swap);
      auto it = g_windows.find(id);
      if (it == g_windows.end()) {
        return;
      }
      uint16_t mask = r16(req + 8, swap);
      const uint8_t* v = req + 12;
      auto take16 = [&]() {
        int x = static_cast<int16_t>(r16(v, swap));
        v += 4;
        return x;
      };
      if (mask & 1) {
        it->second.x = take16();
      }
      if (mask & 2) {
        it->second.y = take16();
      }
      if (mask & 4) {
        it->second.w = take16();
      }
      if (mask & 8) {
        it->second.h = take16();
      }
      alloc_bits(&it->second.bits, it->second.w, it->second.h, it->second.bg);
      if (it->second.mapped) {
        refresh_tree(g_rootful ? &g_windows[kRoot] : top_level_of(id));
      }
      break;
    }
    case X_GetGeometry: {
      uint32_t id = r32(req + 4, swap);
      int w = 0, h = 0, d = 24, x = 0, y = 0;
      uint32_t root = kRoot;
      if (g_windows.count(id)) {
        w = g_windows[id].w;
        h = g_windows[id].h;
        d = g_windows[id].depth;
        x = g_windows[id].x;
        y = g_windows[id].y;
      } else if (g_pixmaps.count(id)) {
        w = g_pixmaps[id].bits.w;
        h = g_pixmaps[id].bits.h;
        d = g_pixmaps[id].bits.depth;
      } else {
        send_error(c, 9, id, op);
        return;
      }
      std::vector<uint8_t> r(32, 0);
      r[1] = static_cast<uint8_t>(d);
      memcpy(r.data() + 8, &root, 4);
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
    case X_QueryTree: {
      uint32_t id = r32(req + 4, swap);
      auto it = g_windows.find(id);
      if (it == g_windows.end()) {
        send_error(c, 3, id, op);
        return;
      }
      std::vector<uint8_t> r(32, 0);
      memcpy(r.data() + 8, &kRoot, 4);
      uint32_t parent = it->second.parent;
      memcpy(r.data() + 12, &parent, 4);
      uint16_t n = static_cast<uint16_t>(it->second.children.size());
      r[16] = static_cast<uint8_t>(n);
      r[17] = static_cast<uint8_t>(n >> 8);
      for (uint32_t cid : it->second.children) {
        r.push_back(static_cast<uint8_t>(cid));
        r.push_back(static_cast<uint8_t>(cid >> 8));
        r.push_back(static_cast<uint8_t>(cid >> 16));
        r.push_back(static_cast<uint8_t>(cid >> 24));
      }
      send_reply(c, r);
      break;
    }
    case X_InternAtom: {
      uint16_t n = r16(req + 4, swap);
      bool only = req[1] != 0;
      std::string name(reinterpret_cast<const char*>(req + 8), n);
      uint32_t atom = intern_atom(name, only);
      std::vector<uint8_t> r(32, 0);
      memcpy(r.data() + 8, &atom, 4);
      send_reply(c, r);
      break;
    }
    case X_GetAtomName: {
      uint32_t atom = r32(req + 4, swap);
      const char* name = atom_name(atom);
      uint16_t n = static_cast<uint16_t>(strlen(name));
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
    case X_ChangeProperty: {
      uint32_t win = r32(req + 4, swap);
      uint32_t prop = r32(req + 8, swap);
      uint32_t type = r32(req + 12, swap);
      uint8_t format = req[16];
      uint32_t nitems = r32(req + 20, swap);
      auto it = g_windows.find(win);
      if (it == g_windows.end()) {
        return;
      }
      Prop p;
      p.type = type;
      p.format = format;
      const uint32_t bytes = nitems * (format / 8);
      if (24 + bytes <= nbytes) {
        p.data.assign(req + 24, req + 24 + bytes);
      }
      it->second.props[prop] = std::move(p);
      break;
    }
    case X_GetProperty: {
      uint32_t win = r32(req + 4, swap);
      uint32_t prop = r32(req + 8, swap);
      auto it = g_windows.find(win);
      std::vector<uint8_t> r(32, 0);
      if (it != g_windows.end() && it->second.props.count(prop)) {
        const Prop& p = it->second.props[prop];
        r[1] = p.format;
        memcpy(r.data() + 8, &p.type, 4);
        uint32_t nitems = p.format ? static_cast<uint32_t>(p.data.size() /
                                                           (p.format / 8))
                                   : 0;
        memcpy(r.data() + 16, &nitems, 4);
        r.insert(r.end(), p.data.begin(), p.data.end());
        pad4(&r);
      }
      send_reply(c, r);
      break;
    }
    case X_DeleteProperty: {
      auto it = g_windows.find(r32(req + 4, swap));
      if (it != g_windows.end()) {
        it->second.props.erase(r32(req + 8, swap));
      }
      break;
    }
    case X_ListProperties: {
      auto it = g_windows.find(r32(req + 4, swap));
      std::vector<uint8_t> r(32, 0);
      if (it != g_windows.end()) {
        uint16_t n = static_cast<uint16_t>(it->second.props.size());
        r[8] = static_cast<uint8_t>(n);
        r[9] = static_cast<uint8_t>(n >> 8);
        for (const auto& kv : it->second.props) {
          uint32_t a = kv.first;
          r.push_back(static_cast<uint8_t>(a));
          r.push_back(static_cast<uint8_t>(a >> 8));
          r.push_back(static_cast<uint8_t>(a >> 16));
          r.push_back(static_cast<uint8_t>(a >> 24));
        }
      }
      send_reply(c, r);
      break;
    }
    case X_SetSelectionOwner: {
      uint32_t owner = r32(req + 4, swap);
      uint32_t sel = r32(req + 8, swap);
      if (sel < 256) {
        g_sel_owner[sel] = owner;
      }
      break;
    }
    case X_GetSelectionOwner: {
      uint32_t sel = r32(req + 4, swap);
      uint32_t owner = sel < 256 ? g_sel_owner[sel] : 0;
      std::vector<uint8_t> r(32, 0);
      memcpy(r.data() + 8, &owner, 4);
      send_reply(c, r);
      break;
    }
    case X_ConvertSelection: {
      // Reply with SelectionNotify and empty property so clients do not hang.
      uint32_t requestor = r32(req + 4, swap);
      uint32_t sel = r32(req + 8, swap);
      uint32_t target = r32(req + 12, swap);
      uint32_t prop = r32(req + 16, swap);
      Client* rc = client_for_window(requestor);
      if (rc != nullptr) {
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
    case X_QueryPointer: {
      std::vector<uint8_t> r(32, 0);
      r[1] = 1;
      memcpy(r.data() + 8, &kRoot, 4);
      memcpy(r.data() + 12, &g_pointer_win, 4);
      int16_t rx = static_cast<int16_t>(g_pointer_x);
      int16_t ry = static_cast<int16_t>(g_pointer_y);
      memcpy(r.data() + 16, &rx, 2);
      memcpy(r.data() + 18, &ry, 2);
      memcpy(r.data() + 20, &rx, 2);
      memcpy(r.data() + 22, &ry, 2);
      send_reply(c, r);
      break;
    }
    case X_SetInputFocus:
      g_focus = r32(req + 4, swap);
      break;
    case X_GetInputFocus: {
      std::vector<uint8_t> r(32, 0);
      r[1] = 1;
      memcpy(r.data() + 8, &g_focus, 4);
      send_reply(c, r);
      break;
    }
    case X_QueryKeymap: {
      std::vector<uint8_t> r(40, 0);
      send_reply(c, r);
      break;
    }
    case X_OpenFont:
    case X_CloseFont:
      break;
    case X_QueryFont: {
      std::vector<uint8_t> r(60, 0);
      // min bounds / max bounds
      r[8 + 4] = 0;
      r[8 + 5] = kFontW;
      r[8 + 8] = 10;  // ascent-ish in CHARINFO
      // font ascent/descent at offsets 36/38 of CHARINFO block... keep simple
      r[36] = 10;
      r[38] = 3;
      send_reply(c, r);
      break;
    }
    case X_QueryTextExtents: {
      uint32_t n = (nbytes - 8) ;
      // odd length flag in req[1]
      if (req[1]) {
        n -= 2;
      }
      n /= 2;
      std::vector<uint8_t> r(32, 0);
      r[1] = 0;
      int16_t width = static_cast<int16_t>(n * kFontW);
      r[16] = 10;
      r[18] = 3;
      memcpy(r.data() + 20, &width, 2);
      memcpy(r.data() + 24, &width, 2);
      send_reply(c, r);
      break;
    }
    case X_ListFonts: {
      const char* name = "fixed";
      std::vector<uint8_t> r(32, 0);
      r[8] = 1;
      r[32 - 0] = 0;
      r.push_back(5);
      for (int i = 0; i < 5; i++) {
        r.push_back(static_cast<uint8_t>(name[i]));
      }
      pad4(&r);
      send_reply(c, r);
      break;
    }
    case X_CreatePixmap: {
      Pixmap p;
      p.id = r32(req + 4, swap);
      int w = r16(req + 12, swap);
      int h = r16(req + 14, swap);
      p.bits.depth = req[1];
      alloc_bits(&p.bits, w, h, 0);
      g_pixmaps[p.id] = std::move(p);
      break;
    }
    case X_FreePixmap:
      g_pixmaps.erase(r32(req + 4, swap));
      break;
    case X_CreateGC: {
      GC gc;
      gc.id = r32(req + 4, swap);
      uint32_t mask = r32(req + 12, swap);
      const uint8_t* v = req + 16;
      auto take = [&]() {
        uint32_t x = r32(v, swap);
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
      g_gcs[gc.id] = gc;
      break;
    }
    case X_ChangeGC: {
      uint32_t id = r32(req + 4, swap);
      uint32_t mask = r32(req + 8, swap);
      const uint8_t* v = req + 12;
      auto take = [&]() {
        uint32_t x = r32(v, swap);
        v += 4;
        return x;
      };
      GC& gc = g_gcs[id];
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
    case X_FreeGC:
      g_gcs.erase(r32(req + 4, swap));
      break;
    case X_ClearArea: {
      uint32_t id = r32(req + 4, swap);
      auto it = g_windows.find(id);
      if (it != g_windows.end()) {
        int x = static_cast<int16_t>(r16(req + 8, swap));
        int y = static_cast<int16_t>(r16(req + 10, swap));
        int w = r16(req + 12, swap);
        int h = r16(req + 14, swap);
        if (w == 0) {
          w = it->second.w - x;
        }
        if (h == 0) {
          h = it->second.h - y;
        }
        fill_rect(&it->second.bits, x, y, w, h, it->second.bg);
        refresh_tree(g_rootful ? &g_windows[kRoot] : top_level_of(id));
        if (req[1]) {
          send_expose(&it->second);
        }
      }
      break;
    }
    case X_CopyArea: {
      uint32_t src = r32(req + 4, swap);
      uint32_t dst = r32(req + 8, swap);
      uint32_t gc = r32(req + 12, swap);
      (void)gc;
      int sx = static_cast<int16_t>(r16(req + 16, swap));
      int sy = static_cast<int16_t>(r16(req + 18, swap));
      int dx = static_cast<int16_t>(r16(req + 20, swap));
      int dy = static_cast<int16_t>(r16(req + 22, swap));
      int w = r16(req + 24, swap);
      int h = r16(req + 26, swap);
      Drawable* s = drawable_of(src);
      Drawable* d = drawable_of(dst);
      if (s && d) {
        for (int y = 0; y < h; y++) {
          for (int x = 0; x < w; x++) {
            put_pixel(d, dx + x, dy + y, get_pixel(*s, sx + x, sy + y));
          }
        }
        if (g_windows.count(dst)) {
          refresh_tree(g_rootful ? &g_windows[kRoot] : top_level_of(dst));
        }
      }
      break;
    }
    case X_FillPoly: {
      uint32_t id = r32(req + 4, swap);
      uint32_t gcid = r32(req + 8, swap);
      Drawable* d = drawable_of(id);
      GC& gc = g_gcs[gcid];
      if (d == nullptr || nbytes < 16) {
        break;
      }
      const bool relative = req[13] == 1;
      std::vector<int> xs;
      std::vector<int> ys;
      int cx = 0;
      int cy = 0;
      for (uint32_t off = 16; off + 4 <= nbytes; off += 4) {
        int x = static_cast<int16_t>(r16(req + off, swap));
        int y = static_cast<int16_t>(r16(req + off + 2, swap));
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
              put_pixel(d, x, y, gc.fg);
            }
          }
        }
      }
      if (g_windows.count(id)) {
        refresh_tree(g_rootful ? &g_windows[kRoot] : top_level_of(id));
      }
      break;
    }
    case X_PolyFillRectangle:
    case X_PolyRectangle: {
      uint32_t id = r32(req + 4, swap);
      uint32_t gcid = r32(req + 8, swap);
      Drawable* d = drawable_of(id);
      GC& gc = g_gcs[gcid];
      if (d == nullptr) {
        return;
      }
      for (uint32_t off = 12; off + 8 <= nbytes; off += 8) {
        int x = static_cast<int16_t>(r16(req + off, swap));
        int y = static_cast<int16_t>(r16(req + off + 2, swap));
        int w = r16(req + off + 4, swap);
        int h = r16(req + off + 6, swap);
        if (op == X_PolyFillRectangle) {
          fill_rect(d, x, y, w, h, gc.fg);
        } else {
          fill_rect(d, x, y, w, 1, gc.fg);
          fill_rect(d, x, y + h, w, 1, gc.fg);
          fill_rect(d, x, y, 1, h, gc.fg);
          fill_rect(d, x + w, y, 1, h, gc.fg);
        }
      }
      if (g_windows.count(id)) {
        refresh_tree(g_rootful ? &g_windows[kRoot] : top_level_of(id));
      }
      break;
    }
    case X_PolyPoint:
    case X_PolyLine:
    case X_PolySegment: {
      uint32_t id = r32(req + 4, swap);
      uint32_t gcid = r32(req + 8, swap);
      Drawable* d = drawable_of(id);
      GC& gc = g_gcs[gcid];
      if (d == nullptr) {
        return;
      }
      int prevx = 0, prevy = 0;
      bool have = false;
      for (uint32_t off = 12; off + 4 <= nbytes; off += 4) {
        int x = static_cast<int16_t>(r16(req + off, swap));
        int y = static_cast<int16_t>(r16(req + off + 2, swap));
        if (op == X_PolyPoint || !have) {
          put_pixel(d, x, y, gc.fg);
        } else {
          int x0 = prevx, y0 = prevy, x1 = x, y1 = y;
          int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
          int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
          int err = dx + dy;
          for (;;) {
            put_pixel(d, x0, y0, gc.fg);
            if (x0 == x1 && y0 == y1) {
              break;
            }
            int e2 = 2 * err;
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
        have = op != X_PolySegment || ((off / 4) & 1);
        if (op == X_PolySegment && ((off - 12) / 4) % 2 == 1) {
          have = false;
        }
      }
      if (g_windows.count(id)) {
        refresh_tree(g_rootful ? &g_windows[kRoot] : top_level_of(id));
      }
      break;
    }
    case X_PutImage: {
      uint32_t id = r32(req + 4, swap);
      uint32_t gcid = r32(req + 8, swap);
      (void)gcid;
      int w = r16(req + 12, swap);
      int h = r16(req + 14, swap);
      int dx = static_cast<int16_t>(r16(req + 16, swap));
      int dy = static_cast<int16_t>(r16(req + 18, swap));
      uint8_t depth = req[21];
      Drawable* d = drawable_of(id);
      if (d == nullptr) {
        return;
      }
      const uint8_t* pix = req + 24;
      const uint32_t avail = nbytes > 24 ? nbytes - 24 : 0;
      if (depth >= 24) {
        for (int y = 0; y < h; y++) {
          for (int x = 0; x < w; x++) {
            uint32_t off = static_cast<uint32_t>((y * w + x) * 4);
            if (off + 3 >= avail) {
              break;
            }
            uint32_t c = r32(pix + off, swap);
            put_pixel(d, dx + x, dy + y, c);
          }
        }
      }
      if (g_windows.count(id)) {
        refresh_tree(g_rootful ? &g_windows[kRoot] : top_level_of(id));
      }
      break;
    }
    case X_GetImage: {
      uint32_t id = r32(req + 4, swap);
      int x = static_cast<int16_t>(r16(req + 8, swap));
      int y = static_cast<int16_t>(r16(req + 10, swap));
      int w = r16(req + 12, swap);
      int h = r16(req + 14, swap);
      Drawable* d = drawable_of(id);
      std::vector<uint8_t> r(32, 0);
      r[1] = 24;
      memcpy(r.data() + 8, &kVisual, 4);
      if (d != nullptr) {
        for (int yy = 0; yy < h; yy++) {
          for (int xx = 0; xx < w; xx++) {
            uint32_t c = get_pixel(*d, x + xx, y + yy);
            r.push_back(static_cast<uint8_t>(c));
            r.push_back(static_cast<uint8_t>(c >> 8));
            r.push_back(static_cast<uint8_t>(c >> 16));
            r.push_back(static_cast<uint8_t>(c >> 24));
          }
        }
      }
      send_reply(c, r);
      break;
    }
    case X_PolyText8:
    case X_ImageText8: {
      uint32_t id = r32(req + 4, swap);
      uint32_t gcid = r32(req + 8, swap);
      int x = static_cast<int16_t>(r16(req + 12, swap));
      int y = static_cast<int16_t>(r16(req + 14, swap));
      Drawable* d = drawable_of(id);
      GC& gc = g_gcs[gcid];
      if (d == nullptr) {
        return;
      }
      uint32_t off = 16;
      while (off < nbytes) {
        uint8_t n = req[off];
        if (n == 255) {
          off += 5;
          continue;
        }
        if (off + 2 + n > nbytes) {
          break;
        }
        int dx = static_cast<int8_t>(req[off + 1]);
        x += dx;
        draw_text(d, x, y, reinterpret_cast<const char*>(req + off + 2), n,
                  gc.fg, gc.bg, op == X_ImageText8);
        x += static_cast<int>(n) * kFontW;
        off += 2 + n;
      }
      if (g_windows.count(id)) {
        refresh_tree(g_rootful ? &g_windows[kRoot] : top_level_of(id));
      }
      break;
    }
    case X_CreateColormap:
    case X_FreeColormap:
    case X_InstallColormap:
    case X_FreeColors:
    case X_CreateGlyphCursor:
    case X_FreeCursor:
    case X_ChangeKeyboardControl:
    case X_Bell:
    case X_SetScreenSaver:
    case X_SetCloseDownMode:
    case X_KillClient:
    case X_ForceScreenSaver:
    case X_GrabPointer:
    case X_UngrabPointer:
    case X_GrabKeyboard:
    case X_UngrabKeyboard:
    case X_SendEvent:
    case X_ReparentWindow:
    case X_UnmapSubwindows:
    case X_CopyGC:
    case X_NoOperation:
      if (op == X_GrabPointer || op == X_GrabKeyboard) {
        std::vector<uint8_t> r(32, 0);
        send_reply(c, r);
      }
      break;
    case X_AllocColor: {
      uint16_t red = r16(req + 8, swap);
      uint16_t green = r16(req + 10, swap);
      uint16_t blue = r16(req + 12, swap);
      uint32_t pixel = ((red >> 8) << 16) | ((green >> 8) << 8) | (blue >> 8);
      std::vector<uint8_t> r(32, 0);
      memcpy(r.data() + 8, &red, 2);
      memcpy(r.data() + 10, &green, 2);
      memcpy(r.data() + 12, &blue, 2);
      memcpy(r.data() + 16, &pixel, 4);
      send_reply(c, r);
      break;
    }
    case X_AllocNamedColor:
    case X_LookupColor: {
      std::vector<uint8_t> r(32, 0);
      uint16_t v = 0xffff;
      memcpy(r.data() + 8, &v, 2);
      memcpy(r.data() + 10, &v, 2);
      memcpy(r.data() + 12, &v, 2);
      memcpy(r.data() + 14, &v, 2);
      memcpy(r.data() + 16, &v, 2);
      memcpy(r.data() + 18, &v, 2);
      send_reply(c, r);
      break;
    }
    case X_QueryColors: {
      uint32_t n = (nbytes - 8) / 4;
      std::vector<uint8_t> r(32, 0);
      r[8] = static_cast<uint8_t>(n);
      r[9] = static_cast<uint8_t>(n >> 8);
      for (uint32_t i = 0; i < n; i++) {
        uint32_t pix = r32(req + 8 + i * 4, swap);
        uint16_t red = static_cast<uint16_t>(((pix >> 16) & 0xff) * 257);
        uint16_t green = static_cast<uint16_t>(((pix >> 8) & 0xff) * 257);
        uint16_t blue = static_cast<uint16_t>((pix & 0xff) * 257);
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
    case X_QueryBestSize: {
      std::vector<uint8_t> r(32, 0);
      r[8] = req[8];
      r[9] = req[9];
      r[10] = req[10];
      r[11] = req[11];
      send_reply(c, r);
      break;
    }
    case X_QueryExtension: {
      std::vector<uint8_t> r(32, 0);
      uint16_t n = nbytes >= 6 ? r16(req + 4, swap) : 0;
      std::string name;
      if (nbytes >= 8u + n) {
        name.assign(reinterpret_cast<const char*>(req + 8), n);
      }
      if (name == "XKEYBOARD") {
        r[8] = 1;  // present
        r[9] = kXkbOpcode;
        r[10] = kXkbEvent;
        r[11] = kXkbError;
      }
      send_reply(c, r);
      break;
    }
    case X_ListExtensions: {
      std::vector<uint8_t> r(32, 0);
      const char* ext = "XKEYBOARD";
      const uint8_t n = 9;
      r[1] = 1;
      r.push_back(n);
      r.insert(r.end(), ext, ext + n);
      pad4(&r);
      send_reply(c, r);
      break;
    }
    case X_GetKeyboardMapping: {
      uint8_t first = req[4];
      uint8_t count = req[5];
      std::vector<uint8_t> r(32, 0);
      r[1] = 2;  // keysyms per keycode
      for (uint8_t i = 0; i < count; i++) {
        uint32_t hid = static_cast<uint32_t>(first + i) - 8;
        uint32_t un = hid_keysym(hid, 0);
        uint32_t sh = hid_keysym(hid, 0x22);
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
    case X_GetKeyboardControl: {
      std::vector<uint8_t> r(52, 0);
      r[1] = 1;
      send_reply(c, r);
      break;
    }
    case X_GetPointerControl: {
      std::vector<uint8_t> r(32, 0);
      send_reply(c, r);
      break;
    }
    case X_GetScreenSaver: {
      std::vector<uint8_t> r(32, 0);
      send_reply(c, r);
      break;
    }
    case X_GetPointerMapping: {
      std::vector<uint8_t> r(36, 0);
      r[1] = 3;
      r[32] = 1;
      r[33] = 2;
      r[34] = 3;
      send_reply(c, r);
      break;
    }
    case X_GetModifierMapping: {
      std::vector<uint8_t> r(40, 0);
      r[1] = 1;  // keycodes per modifier
      r[32] = 8 + 0xe1;  // left shift
      send_reply(c, r);
      break;
    }
    case X_TranslateCoords: {
      std::vector<uint8_t> r(32, 0);
      r[1] = 1;
      memcpy(r.data() + 8, &kRoot, 4);
      send_reply(c, r);
      break;
    }
    default:
      if (op == kXkbOpcode) {
        const uint8_t sub = nbytes >= 2 ? req[1] : 0xff;
        if (sub == kXkbUseExtension) {
          std::vector<uint8_t> r(32, 0);
          r[1] = 1;  // supported
          r[8] = 1;  // serverMajor
          r[10] = 0;  // serverMinor
          send_reply(c, r);
        } else {
          // Reply-bearing XKB requests get an empty reply so Xlib can continue.
          std::vector<uint8_t> r(32, 0);
          send_reply(c, r);
        }
        break;
      }
      send_error(c, 1, 0, op);  // BadRequest
      break;
  }
}

bool read_more(Client* c) {
  uint8_t buf[4096];
  ssize_t n = read(c->fd, buf, sizeof(buf));
  if (n < 0) {
    return errno == EINTR || errno == EAGAIN;
  }
  if (n == 0) {
    return false;
  }
  c->in.insert(c->in.end(), buf, buf + n);
  return true;
}

bool process_client(Client* c) {
  if (!c->setup_done) {
    if (c->in.size() < 12) {
      return true;
    }
    const char order = static_cast<char>(c->in[0]);
    c->swap = order == 'B';
    const uint16_t n = r16(c->in.data() + 6, c->swap);
    const uint16_t d = r16(c->in.data() + 8, c->swap);
    const uint32_t need =
        12 + ((n + 3u) & ~3u) + ((d + 3u) & ~3u);
    if (c->in.size() < need) {
      return true;
    }
    c->in.erase(c->in.begin(), c->in.begin() + static_cast<long>(need));
    if (!send_setup(c)) {
      return false;
    }
    c->setup_done = true;
  }
  while (c->in.size() >= 4) {
    const uint16_t len_units = r16(c->in.data() + 2, c->swap);
    const uint32_t nbytes = static_cast<uint32_t>(len_units) * 4u;
    if (nbytes < 4 || c->in.size() < nbytes) {
      break;
    }
    c->seq++;
    handle_request(c, c->in.data(), nbytes);
    c->in.erase(c->in.begin(), c->in.begin() + static_cast<long>(nbytes));
  }
  return true;
}

int listen_x(const char* path) {
  (void)mkdir("/tmp/.X11-unix", 01777);
  (void)unlink(path);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
  if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  (void)chmod(path, 0777);
  if (listen(fd, 8) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

int listen_abstract(const char* path) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const size_t n = strlen(path);
  if (n == 0 || n + 1 >= sizeof(addr.sun_path)) {
    close(fd);
    return -1;
  }
  addr.sun_path[0] = '\0';
  memcpy(addr.sun_path + 1, path, n);
  const socklen_t len =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + n);
  if (bind(fd, reinterpret_cast<sockaddr*>(&addr), len) != 0) {
    close(fd);
    return -1;
  }
  if (listen(fd, 8) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

}  // namespace

int main(int argc, char** argv) {
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-rootful") == 0) {
      g_rootful = true;
    }
  }
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  signal(SIGPIPE, SIG_IGN);

  if (!g_wm.connect("xserver")) {
    fprintf(stderr, "xserver: cannot connect to davewm\n");
    return 1;
  }
  g_screen_w = static_cast<int>(g_wm.screen_width());
  g_screen_h = static_cast<int>(g_wm.screen_height());
  if (g_screen_w < 320) {
    g_screen_w = 800;
  }
  if (g_screen_h < 200) {
    g_screen_h = 600;
  }

  seed_atoms();
  Window root;
  root.id = kRoot;
  root.w = g_screen_w;
  root.h = g_screen_h;
  root.mapped = true;
  root.bg = 0x00202020;
  alloc_bits(&root.bits, root.w, root.h, root.bg);
  g_windows[kRoot] = root;

  if (g_rootful) {
    Window* r = &g_windows[kRoot];
    r->w = g_screen_w > 80 ? g_screen_w - 80 : g_screen_w;
    r->h = g_screen_h > 120 ? g_screen_h - 120 : g_screen_h;
    alloc_bits(&r->bits, r->w, r->h, r->bg);
    if (!attach_davewm(r, "X11", false)) {
      fprintf(stderr, "xserver: cannot create davewm window\n");
      return 1;
    }
    g_root_davewm = r->davewm_id;
    present_window(r);
  }

  const char* path = "/tmp/.X11-unix/X0";
  int lfd = listen_x(path);
  if (lfd < 0) {
    fprintf(stderr, "xserver: cannot listen on %s\n", path);
    return 1;
  }
  int afd = listen_abstract(path);
  if (afd < 0) {
    fprintf(stderr, "xserver: cannot listen on abstract %s\n", path);
    close(lfd);
    unlink(path);
    return 1;
  }
  setvbuf(stderr, nullptr, _IONBF, 0);
  fprintf(stderr, "xserver: listening on %s (%s)\n", path,
          g_rootful ? "rootful" : "rootless");

  while (!g_stop) {
    std::vector<pollfd> pfds;
    pfds.push_back({lfd, POLLIN, 0});
    pfds.push_back({afd, POLLIN, 0});
    pfds.push_back({g_wm.fd(), POLLIN, 0});
    std::vector<size_t> cmap;
    for (size_t i = 0; i < g_clients.size(); i++) {
      if (g_clients[i].fd >= 0) {
        pfds.push_back({g_clients[i].fd, POLLIN, 0});
        cmap.push_back(i);
      }
    }
    int pr = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 50);
    if (pr < 0 && errno != EINTR) {
      break;
    }
    for (int li = 0; li < 2; li++) {
      if ((pfds[static_cast<size_t>(li)].revents & POLLIN) == 0) {
        continue;
      }
      int cfd = accept(li == 0 ? lfd : afd, nullptr, nullptr);
      if (cfd >= 0) {
        Client cl;
        cl.fd = cfd;
        cl.id_base = 0x00400000u * (++g_next_client);
        g_clients.push_back(cl);
      }
    }
    if (pfds[2].revents & POLLIN) {
      davewm::Event ev;
      while (g_wm.next_event(&ev, false)) {
        handle_wm_event(ev);
      }
    }
    for (size_t i = 0; i < cmap.size(); i++) {
      if ((pfds[i + 3].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
        continue;
      }
      Client& c = g_clients[cmap[i]];
      if (!read_more(&c) || !process_client(&c)) {
        close(c.fd);
        c.fd = -1;
      }
    }
  }
  close(lfd);
  close(afd);
  unlink(path);
  return 0;
}
