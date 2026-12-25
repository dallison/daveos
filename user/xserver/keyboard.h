// SPDX-License-Identifier: Apache-2.0
// HID usage to X11 keysym mapping for the core keyboard.

#pragma once

#include <cstdint>

namespace xserver {

[[nodiscard]] uint32_t hid_keysym(uint32_t hid, uint32_t mods);

}  // namespace xserver
