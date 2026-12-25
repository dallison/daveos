// SPDX-License-Identifier: Apache-2.0
// X11 protocol constants used by the DaveOS xserver.

#pragma once

#include <cstdint>

namespace xserver {

inline constexpr uint32_t kRoot = 0x00000001;
inline constexpr uint32_t kColormap = 0x00000002;
inline constexpr uint32_t kVisual = 0x00000021;
inline constexpr uint32_t kDefaultFont = 0x00000030;
inline constexpr uint8_t kMinKeycode = 8;
inline constexpr uint8_t kMaxKeycode = 255;
inline constexpr int kMaxClients = 32;
inline constexpr uint8_t kXkbOpcode = 135;
inline constexpr uint8_t kXkbUseExtension = 0;
inline constexpr int kDrawsPerFrame = 2;
inline constexpr int64_t kFrameNs = 16'666'667;
inline constexpr uint32_t kIdMask = 0x001fffff;
inline constexpr uint32_t kIdStride = 0x00400000u;

enum Opcode : uint8_t {
  kCreateWindow = 1,
  kChangeWindowAttributes = 2,
  kGetWindowAttributes = 3,
  kDestroyWindow = 4,
  kDestroySubwindows = 5,
  kReparentWindow = 7,
  kMapWindow = 8,
  kMapSubwindows = 9,
  kUnmapWindow = 10,
  kUnmapSubwindows = 11,
  kConfigureWindow = 12,
  kGetGeometry = 14,
  kQueryTree = 15,
  kInternAtom = 16,
  kGetAtomName = 17,
  kChangeProperty = 18,
  kDeleteProperty = 19,
  kGetProperty = 20,
  kListProperties = 21,
  kSetSelectionOwner = 22,
  kGetSelectionOwner = 23,
  kConvertSelection = 24,
  kSendEvent = 25,
  kGrabPointer = 26,
  kUngrabPointer = 27,
  kGrabKeyboard = 31,
  kUngrabKeyboard = 32,
  kQueryPointer = 38,
  kTranslateCoords = 40,
  kSetInputFocus = 42,
  kGetInputFocus = 43,
  kQueryKeymap = 44,
  kOpenFont = 45,
  kCloseFont = 46,
  kQueryFont = 47,
  kQueryTextExtents = 48,
  kListFonts = 49,
  kCreatePixmap = 53,
  kFreePixmap = 54,
  kCreateGC = 55,
  kChangeGC = 56,
  kCopyGC = 57,
  kFreeGC = 60,
  kClearArea = 61,
  kCopyArea = 62,
  kPolyPoint = 64,
  kPolyLine = 65,
  kPolySegment = 66,
  kPolyRectangle = 67,
  kFillPoly = 69,
  kPolyFillRectangle = 70,
  kPutImage = 72,
  kGetImage = 73,
  kPolyText8 = 74,
  kImageText8 = 76,
  kCreateColormap = 78,
  kFreeColormap = 79,
  kInstallColormap = 81,
  kAllocColor = 84,
  kAllocNamedColor = 85,
  kFreeColors = 88,
  kQueryColors = 91,
  kLookupColor = 92,
  kCreateGlyphCursor = 94,
  kFreeCursor = 95,
  kQueryBestSize = 97,
  kQueryExtension = 98,
  kListExtensions = 99,
  kGetKeyboardMapping = 101,
  kChangeKeyboardControl = 102,
  kGetKeyboardControl = 103,
  kBell = 104,
  kGetPointerControl = 106,
  kSetScreenSaver = 107,
  kGetScreenSaver = 108,
  kSetCloseDownMode = 112,
  kKillClient = 113,
  kForceScreenSaver = 115,
  kGetPointerMapping = 117,
  kGetModifierMapping = 119,
  kNoOperation = 127,
};

enum EventMask : uint32_t {
  kKeyPressMask = 1u << 0,
  kKeyReleaseMask = 1u << 1,
  kButtonPressMask = 1u << 2,
  kButtonReleaseMask = 1u << 3,
  kPointerMotionMask = 1u << 6,
  kExposureMask = 1u << 15,
  kStructureNotifyMask = 1u << 17,
  kFocusChangeMask = 1u << 21,
};

[[nodiscard]] constexpr bool is_draw_op(uint8_t op) {
  switch (op) {
    case kClearArea:
    case kCopyArea:
    case kPolyPoint:
    case kPolyLine:
    case kPolySegment:
    case kPolyRectangle:
    case kFillPoly:
    case kPolyFillRectangle:
    case kPutImage:
    case kPolyText8:
    case kImageText8:
      return true;
    default:
      return false;
  }
}

}  // namespace xserver
