#pragma once

/*
 * Userspace ABI for /dev/input/event0 (DaveOS input events).
 * Major 13 matches Linux's input major; minor 64 is event0.
 */

#include <stdint.h>

#define DAVEOS_INPUT_MAJOR 13u
#define DAVEOS_INPUT_RDEV(minor) \
  (((DAVEOS_INPUT_MAJOR) << 20) | ((minor) & 0xfffffu))
#define DAVEOS_INPUT_EVENT0_RDEV DAVEOS_INPUT_RDEV(64)

/* Event types (Linux-ish subset). */
#define DAVEOS_EV_SYN 0x00
#define DAVEOS_EV_KEY 0x01
#define DAVEOS_EV_REL 0x02
#define DAVEOS_EV_ABS 0x03

/* Buttons / keys used by the compositor. */
#define DAVEOS_BTN_LEFT 0x110
#define DAVEOS_BTN_RIGHT 0x111
#define DAVEOS_BTN_MIDDLE 0x112

/* USB HID keyboard usages. These sit above the translated ASCII codes
 * (code < 256) and the mouse buttons, so a reader can tell them apart.
 * value is 1 on press and 0 on release. */
#define DAVEOS_KEY_HID_BASE 0x1000u
#define DAVEOS_KEY_HID(usage) \
  ((uint16_t)(DAVEOS_KEY_HID_BASE + ((usage) & 0xffu)))
#define DAVEOS_KEY_IS_HID(code) \
  ((code) >= DAVEOS_KEY_HID_BASE && (code) < DAVEOS_KEY_HID_BASE + 256u)
#define DAVEOS_KEY_HID_USAGE(code) ((uint16_t)((code) - DAVEOS_KEY_HID_BASE))

#define DAVEOS_REL_X 0x00
#define DAVEOS_REL_Y 0x01
#define DAVEOS_REL_WHEEL 0x08

#define DAVEOS_ABS_X 0x00
#define DAVEOS_ABS_Y 0x01

struct DaveosInputEvent {
  uint64_t time_ns;
  uint16_t type;
  uint16_t code;
  int32_t value;
};
