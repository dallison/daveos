// SPDX-License-Identifier: Apache-2.0
// DaveOS davewm backend for doomgeneric.

#include "doomgeneric.h"
#include "doomkeys.h"

#include "davewm_client.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

namespace {

constexpr int kQueueSize = 64;

davewm::Client g_wm;
uint32_t g_window = 0;
bool g_open = false;

unsigned short g_queue[kQueueSize];
unsigned g_qwrite = 0;
unsigned g_qread = 0;

void enqueue(int pressed, unsigned char key) {
  if (key == 0) {
    return;
  }
  const unsigned next = (g_qwrite + 1u) % kQueueSize;
  if (next == g_qread) {
    return;
  }
  g_queue[g_qwrite] = static_cast<unsigned short>((pressed ? 0x100 : 0) | key);
  g_qwrite = next;
}

unsigned char hid_to_doom(uint32_t hid) {
  if (hid >= 0x04 && hid <= 0x1d) {
    return static_cast<unsigned char>('a' + (hid - 0x04));
  }
  if (hid >= 0x1e && hid <= 0x26) {
    return static_cast<unsigned char>('1' + (hid - 0x1e));
  }
  switch (hid) {
    case 0x27:
      return '0';
    case 0x28:
      return KEY_ENTER;
    case 0x29:
      return KEY_ESCAPE;
    case 0x2a:
      return KEY_BACKSPACE;
    case 0x2b:
      return KEY_TAB;
    case 0x2c:
      return KEY_USE;
    case 0x2d:
      return KEY_MINUS;
    case 0x2e:
      return KEY_EQUALS;
    case 0x2f:
      return '[';
    case 0x30:
      return ']';
    case 0x31:
      return '\\';
    case 0x33:
      return ';';
    case 0x34:
      return '\'';
    case 0x35:
      return '`';
    case 0x36:
      return ',';
    case 0x37:
      return '.';
    case 0x38:
      return '/';
    case 0x3a:
      return KEY_F1;
    case 0x3b:
      return KEY_F2;
    case 0x3c:
      return KEY_F3;
    case 0x3d:
      return KEY_F4;
    case 0x3e:
      return KEY_F5;
    case 0x3f:
      return KEY_F6;
    case 0x40:
      return KEY_F7;
    case 0x41:
      return KEY_F8;
    case 0x42:
      return KEY_F9;
    case 0x43:
      return KEY_F10;
    case 0x44:
      return KEY_F11;
    case 0x45:
      return KEY_F12;
    case 0x4f:
      return KEY_RIGHTARROW;
    case 0x50:
      return KEY_LEFTARROW;
    case 0x51:
      return KEY_DOWNARROW;
    case 0x52:
      return KEY_UPARROW;
    case 0xe0:
    case 0xe4:
      return KEY_FIRE;
    case 0xe1:
    case 0xe5:
      return KEY_RSHIFT;
    case 0xe2:
    case 0xe6:
      return KEY_LALT;
    default:
      return 0;
  }
}

void pump_events() {
  if (!g_open) {
    return;
  }
  davewm::Event ev;
  while (g_wm.next_event(&ev, false)) {
    if (ev.kind == davewm::Event::Kind::Close) {
      g_open = false;
      exit(0);
    }
    if (ev.kind == davewm::Event::Kind::Key) {
      /* davewm also forwards the terminal translation of each key.
       * Arrow keys arrive there as ESC [ A, and the leading ESC opens
       * the Doom menu. Physical HID usages are the game's key source. */
      if (ev.hid == 0) {
        continue;
      }
      unsigned char key = hid_to_doom(ev.hid);
      enqueue(ev.pressed ? 1 : 0, key);
    } else if (ev.kind == davewm::Event::Kind::Button) {
      if (ev.button == 1) {
        enqueue(ev.pressed ? 1 : 0, KEY_FIRE);
      } else if (ev.button == 3) {
        enqueue(ev.pressed ? 1 : 0, KEY_USE);
      }
    }
  }
}

bool has_parm(int argc, char** argv, const char* name) {
  for (int i = 1; i < argc; i++) {
    if (argv[i] != nullptr && strcmp(argv[i], name) == 0) {
      return true;
    }
  }
  return false;
}

}  // namespace

extern "C" void DG_Init() {
  memset(g_queue, 0, sizeof(g_queue));
  g_qwrite = 0;
  g_qread = 0;
  if (!g_wm.connect("doom")) {
    fprintf(stderr, "doom: cannot connect to davewm\n");
    exit(1);
  }
  g_window = g_wm.create_window("Doom", DOOMGENERIC_RESX, DOOMGENERIC_RESY);
  if (g_window == 0) {
    fprintf(stderr, "doom: cannot create a davewm window\n");
    exit(1);
  }
  char shm_name[64];
  snprintf(shm_name, sizeof(shm_name), "/davewm-doom-%u", g_window);
  const size_t bytes =
      static_cast<size_t>(DOOMGENERIC_RESX) * DOOMGENERIC_RESY * 4u;
  int fd = -1;
  uint8_t* map = nullptr;
  if (!davewm::make_shm_buffer(shm_name, bytes, &fd, &map) ||
      !g_wm.set_buffer(g_window, shm_name, DOOMGENERIC_RESX, DOOMGENERIC_RESY,
                       DOOMGENERIC_RESX * 4u)) {
    fprintf(stderr, "doom: cannot attach the window buffer\n");
    exit(1);
  }
  g_open = true;
}

extern "C" void DG_DrawFrame() {
  pump_events();
  if (!g_open || DG_ScreenBuffer == nullptr) {
    return;
  }
  uint8_t* dst = g_wm.buffer();
  if (dst == nullptr) {
    return;
  }
  memcpy(dst, DG_ScreenBuffer,
         static_cast<size_t>(DOOMGENERIC_RESX) * DOOMGENERIC_RESY * 4u);
  (void)g_wm.damage_all(g_window);
}

extern "C" void DG_SleepMs(uint32_t ms) {
  timespec ts;
  ts.tv_sec = static_cast<time_t>(ms / 1000u);
  ts.tv_nsec = static_cast<long>((ms % 1000u) * 1000000u);
  nanosleep(&ts, nullptr);
}

extern "C" uint32_t DG_GetTicksMs() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint32_t>(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

extern "C" int DG_GetKey(int* pressed, unsigned char* key) {
  pump_events();
  if (g_qread == g_qwrite) {
    return 0;
  }
  const unsigned short data = g_queue[g_qread];
  g_qread = (g_qread + 1u) % kQueueSize;
  *pressed = data >> 8;
  *key = static_cast<unsigned char>(data & 0xff);
  return 1;
}

extern "C" void DG_SetWindowTitle(const char* title) {
  (void)title;
}

int main(int argc, char** argv) {
  char** args = argv;
  int nargs = argc;
  char* owned[64];
  if (!has_parm(argc, argv, "-nogui") && argc + 1 < 64) {
    for (int i = 0; i < argc; i++) {
      owned[i] = argv[i];
    }
    owned[argc] = const_cast<char*>("-nogui");
    owned[argc + 1] = nullptr;
    args = owned;
    nargs = argc + 1;
  }
  doomgeneric_Create(nargs, args);
  for (;;) {
    doomgeneric_Tick();
  }
}
