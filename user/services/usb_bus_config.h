#pragma once

#include "usb_peer.h"

namespace usb::bus {

constexpr uint8_t kFull = 1, kLow = 2, kHigh = 3, kSuper = 4;
constexpr uint8_t kHub = 9;
constexpr unsigned kMaxEndpoints = 4;  // Message::eps

inline uint16_t le16(const uint8_t* p) {
  return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

struct Function {
  uint8_t kind = 0, number = 0;
  Endpoint in{}, out{};
};

struct Configuration {
  uint8_t value = 0;
  unsigned count = 0;
  Function functions[kMaxEndpoints]{};

  bool add(const Function& f, unsigned& endpoints) {
    if (!f.kind) return true;
    if (!f.in.address || (f.kind == kStorage && !f.out.address)) return false;
    endpoints += f.kind == kStorage ? 2 : 1;
    if (endpoints > kMaxEndpoints) return false;
    functions[count++] = f;
    return true;
  }
};

inline uint8_t classify(const uint8_t* iface, bool tablet) {
  const uint8_t cls = iface[5], subclass = iface[6], proto = iface[7];
  if (cls == kHub) return kHub;
  if (cls == 8 && subclass == 6 && proto == 0x50) return kStorage;
  if (cls == 3) {
    if (subclass == 1 && proto == 1) return kKeyboard;
    if (subclass == 1 && proto == 2) return kMouse;
    // The report layout is specific to QEMU's 0627:0001 tablet. Other
    // non-boot HID interfaces include multimedia keys, not just pointers.
    if (tablet && !subclass && !proto) return kTablet;
  }
  return 0;
}

inline bool valid_packet(uint8_t speed, const Endpoint& ep) {
  const unsigned n = ep.packet;
  if (!n || n > 1024) return false;  // No high-bandwidth transactions.
  if (ep.attributes == 2) {
    if (speed == kSuper) return n == 1024;
    if (speed == kHigh) return n == 512;
    return speed == kFull && (n == 8 || n == 16 || n == 32 || n == 64);
  }
  if (!ep.interval || (speed >= kHigh && ep.interval > 16)) return false;
  return speed == kLow ? n <= 8 : speed != kFull || n <= 64;
}

// Only alternate setting zero is active after SET_CONFIGURATION. Validate the
// entire chain before programming anything; never join endpoints from different
// interfaces, or expose an ambiguous endpoint address to two owners.
inline bool parse_config(const uint8_t* data, unsigned size, uint8_t speed,
                         bool tablet, Configuration& config) {
  if (size < 9 || data[0] != 9 || data[1] != 2 || le16(data + 2) != size ||
      !data[4] || !data[5]) return false;
  config.value = data[5];
  bool seen[256]{};
  unsigned interfaces = 0, remaining = 0, endpoints = 0;
  uint32_t addresses = 0;
  bool active = false;
  Function f;
  Endpoint* companion = nullptr;
  for (unsigned offset = 9; offset < size;) {
    const uint8_t* d = data + offset;
    if (size - offset < 2 || d[0] < 2 || d[0] > size - offset) return false;
    offset += d[0];
    if (companion) {
      if (d[1] != 48 || d[0] < 6 || d[2] > 15) return false;
      companion->burst = d[2];
      companion = nullptr;
      continue;
    }
    if (d[1] == 2) return false;
    if (d[1] == 4) {
      if (d[0] < 9 || remaining || !config.add(f, endpoints)) return false;
      f = Function{};
      remaining = d[4];
      active = !d[3];
      if (!active) continue;
      if (seen[d[2]]) return false;
      seen[d[2]] = true;
      ++interfaces;
      f.number = d[2];
      f.kind = classify(d, tablet);
    } else if (d[1] == 5) {
      if (d[0] < 7 || !remaining) return false;
      --remaining;
      if (!active) continue;
      const uint8_t addr = d[2];
      if (!(addr & 15) || (addr & 0x70)) return false;
      const uint32_t bit = 1u << (2 * (addr & 15) + (addr >> 7));
      if (addresses & bit) return false;
      addresses |= bit;
      const uint8_t type = d[3] & 3;
      const bool in = addr & 0x80;
      if (!f.kind || (f.kind == kStorage ? type != 2 : !in || type != 3))
        continue;
      Endpoint& ep = in ? f.in : f.out;
      if (ep.address) return false;
      ep = {addr, type, le16(d + 4), d[6], 0};
      if (!valid_packet(speed, ep)) return false;
      if (speed == kSuper) companion = &ep;
    }
  }
  return !companion && !remaining && interfaces == data[4] &&
         config.add(f, endpoints);
}

}  // namespace usb::bus
