#pragma once

#include <stdint.h>

// US keyboard and terminal shortcuts shared by USB boot reports and
// virtio-input. Physical key presses/releases travel separately from text.
namespace HidText {

inline char printable(uint8_t usage, bool shift) {
  if (usage >= 4 && usage <= 0x1d)
    return static_cast<char>((shift ? 'A' : 'a') + usage - 4);
  if (usage >= 0x1e && usage <= 0x27)
    return (shift ? "!@#$%^&*()" : "1234567890")[usage - 0x1e];
  if (usage >= 0x28 && usage <= 0x38) {
    // 0x32 is the non-US hash key.
    constexpr char plain[] = "\n\x1b\x7f\t -=[]\\\0;'`,./";
    constexpr char shifted[] = "\n\x1b\x7f\t _+{}|\0:\"~<>?";
    return (shift ? shifted : plain)[usage - 0x28];
  }
  return 0;
}

// Returns the byte count, including an optional Alt prefix. Longest
// sequence is CSI 27 ; 6 ; 88 ~ (xterm modifyOtherKeys).
inline uint8_t translate(uint8_t usage, uint8_t mods, char (&out)[12]) {
  const bool shift = mods & 0x22;
  const bool ctrl = mods & 0x11;
  const bool alt = mods & 0x44;
  uint8_t n = 0;
  auto esc = [&](char c) {
    out[n++] = 0x1b;
    out[n++] = c;
  };
  auto tilde = [&](int code) {
    if (code >= 10) out[n++] = '0' + code / 10;
    out[n++] = '0' + code % 10;
    out[n++] = '~';
  };
  auto chord = [&](char modifier, int code) {
    esc('[');
    out[n++] = '2';
    out[n++] = '7';
    out[n++] = ';';
    out[n++] = modifier;
    out[n++] = ';';
    tilde(code);
  };
  if (usage >= 0x49 && usage <= 0x52) {
    // Insert, Home, Page Up, Delete, End, Page Down and arrows.
    esc('[');
    const char c = "2H53F6CDBA"[usage - 0x49];
    if (c >= '0' && c <= '9') tilde(c - '0');
    else out[n++] = c;
  } else if (alt && !ctrl && usage == 0x3d) {
    esc(0x04);  // Alt+F4 closes the focused window.
  } else if (usage >= 0x3a && usage <= 0x3d) {
    esc('O');
    out[n++] = 'P' + usage - 0x3a;
  } else if (usage >= 0x3e && usage <= 0x45) {
    constexpr int fn[] = {15, 17, 18, 19, 20, 21, 23, 24};
    esc('[');
    tilde(fn[usage - 0x3e]);
  } else if (ctrl && !alt && (usage == 0x2b || usage == 0x11 || usage == 0x17)) {
    esc(usage == 0x2b ? '\t' : usage == 0x11 ? 'n' : 't');
  } else if (!alt && (usage == 0x57 || usage == 0x56)) {
    const char sign = usage == 0x57 ? '+' : '-';
    if (shift) chord(ctrl && sign == '+' ? '6' : '2', sign);
    else out[n++] = sign;
  } else if (!alt && ctrl && shift && (usage == 0x2e || usage == 0x2d)) {
    chord('6', usage == 0x2e ? '=' : '-');
  } else {
    char c = printable(usage, shift);
    if (!c) return 0;
    if (ctrl && !alt && shift && (c == 'C' || c == 'V' || c == 'X')) {
      chord('6', c);
    } else if (alt && !ctrl) {
      esc(c);
    } else {
      if (ctrl && usage >= 4 && usage <= 0x1d) c = usage - 3;
      out[n++] = c;
    }
  }
  return n;
}

}  // namespace HidText
