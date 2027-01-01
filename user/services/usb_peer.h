#pragma once

#include "service_protocol.h"
#include "service_usb_abi.h"

#include <memory>
#include <stdint.h>

namespace usb {

constexpr uint32_t kVersion = 1;
constexpr uint32_t kMaxData = DAVEOS_USB_BULK_MAX;
constexpr uint8_t kKeyboard = 1, kMouse = 2, kTablet = 3, kStorage = 4;

// RPCs from usbd to xhcid. A port is one-based; device is the opaque
// incarnation returned by Address, not a hardware slot number.
enum class Op : uint32_t {
  Ports = 1,   // returns count of root ports
  Port,        // port -> connected, changed (ack change), speed
  Reset,       // port -> speed
  Address,     // root port, speed, route, tt, tt_port -> device
  Release,     // disable device and discard pending reports
  Evaluate,    // update EP0 max_packet
  Control,     // device, setup, length, OUT data -> actual IN data
  Hub,         // device, count = ports, think = TT think time
  Configure,   // device, endpoint descriptors (count, eps), arm interrupt IN
  Interrupt,   // device, endpoint -> next report or -EAGAIN (do not wait)
  Bulk,        // device, endpoint, length, OUT data -> exact IN data
  Clear,       // recover halted endpoint ring after clearing USB halt

  // Class drivers to usbd. Claim is idempotent for the same peer.
  Claim,       // kind, optional failed storage token to retire -> token, kind
  Report,      // token -> next HID report or -EAGAIN
  Transfer,    // token, in, length, OUT data -> exact IN data
  Check,       // token -> 0 if still valid
  Cancel,      // id of timed-out request
};

struct Endpoint {
  uint8_t address;     // USB endpoint address including direction
  uint8_t attributes;  // USB transfer type
  uint16_t packet;
  uint8_t interval;
  uint8_t burst;
};

struct Message {
  uint32_t version = kVersion;
  Op op{};
  uint64_t sender = 0, receiver = 0, id = 0, deadline = 0; // monotonic ms
  int32_t status = 0; // zero or negative errno
  uint32_t size = 0;  // bytes present in data (not requested IN capacity)
  uint64_t device = 0, token = 0, tt = 0;
  uint32_t route = 0, length = 0;
  uint16_t max_packet = 0, value = 0, index = 0;
  uint8_t port = 0, speed = 0, tt_port = 0, think = 0;
  uint8_t connected = 0, changed = 0, count = 0;
  uint8_t request_type = 0, request = 0, endpoint = 0, kind = 0, in = 0;
  Endpoint eps[4]{};
  uint8_t data[kMaxData]{};
};

uint64_t now_ms();

// Single event-loop owner. One connection per authorized neighbor. A call
// consumes its request and replaces it with the response on success.
class Peer {
 public:
  Peer(int endpoint_fd, uint32_t remote_class);
  ~Peer();
  Peer(const Peer&) = delete;
  Peer& operator=(const Peer&) = delete;

  bool refresh();  // false when offline; compare generation() across refreshes
  uint64_t generation() const { return remote_; }
  int trigger() const;
  int call(Message& msg, int timeout_ms = 2000); // returns zero or negative errno
  bool receive(Message& msg); // nonblocking snapshot on server side
  bool reply(Message& msg, int status); // preserve request id/op; set size before reply

 private:
  struct Ends;
  void disconnect();
  bool current() const;
  bool send(Message& msg);
  int fd_;
  uint32_t target_;
  uint64_t local_ = 0, remote_ = 0, next_id_ = 0;
  std::unique_ptr<Ends> ends_;
};

}  // namespace usb
