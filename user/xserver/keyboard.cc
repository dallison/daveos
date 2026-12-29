// SPDX-License-Identifier: Apache-2.0

#include "keyboard.h"

namespace xserver {

uint32_t hid_keysym(uint32_t hid, uint32_t mods) {
  const bool shift = (mods & 0x22) != 0;
  if (hid >= 0x04 && hid <= 0x1d) {
    return static_cast<uint32_t>((shift ? 'A' : 'a') + (hid - 0x04));
  }
  if (hid >= 0x1e && hid <= 0x26) {
    static constexpr char kUnshifted[] = "123456789";
    static constexpr char kShifted[] = "!@#$%^&*(";
    return static_cast<uint32_t>(shift ? kShifted[hid - 0x1e]
                                       : kUnshifted[hid - 0x1e]);
  }
  if (hid == 0x27) {
    return shift ? ')' : '0';
  }
  switch (hid) {
    case 0x28:
      return 0xff0d;
    case 0x29:
      return 0xff1b;
    case 0x2a:
      return 0xff08;
    case 0x2b:
      return 0xff09;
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
    case 0x4a:
      return 0xff50;  // Home
    case 0x4b:
      return 0xff55;  // Page Up
    case 0x4d:
      return 0xff57;  // End
    case 0x4e:
      return 0xff56;  // Page Down
    case 0x4f:
      return 0xff53;
    case 0x50:
      return 0xff51;
    case 0x51:
      return 0xff54;
    case 0x52:
      return 0xff52;
    case 0xe0:
      return 0xffe3;
    case 0xe1:
      return 0xffe1;
    case 0xe2:
      return 0xffe9;
    case 0xe3:
      return 0xffeb;
    case 0xe4:
      return 0xffe4;
    case 0xe5:
      return 0xffe2;
    case 0xe6:
      return 0xffea;
    case 0xe7:
      return 0xffec;
    default:
      return 0;
  }
}

}  // namespace xserver
