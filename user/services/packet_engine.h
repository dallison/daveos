#pragma once

#include "ip_link.h"
#include "service.h"

#include <memory>

namespace netd {

// One copy per matching socket. Neither the link table nor an Ethernet
// buffer is guaranteed to survive the event that supplied it.
class PacketEngine {
 public:
  explicit PacketEngine(Transport& io) : io_(io) {}

  bool owns(uint64_t id) const;

  int open(uint64_t id, uint32_t protocol);
  void release(uint64_t id);
  void note(uint64_t ns, const char* device, EthernetFrame ethernet);
  bool handle(daveos::service::Endpoint& ep, const daveos::service::Request& req,
              std::span<Link> links);

 private:
  // Match the built-in AF_PACKET limits, including the small-frame count cap.
  static constexpr uint16_t kAll = 0x0003;
  static constexpr size_t kSockets = 16, kFrames = 256;
  static constexpr size_t kBudget = 256 * 1024;

  struct Frame {
    std::unique_ptr<uint8_t[]> data;
    size_t size = 0;
  };

  struct Capture {
    uint64_t id = 0;
    uint16_t protocol = kAll;
    bool bound = false;
    char device[16]{};
    Frame inbox[kFrames]{};
    size_t head = 0, count = 0, queued = 0;
  };

  Capture* find(uint64_t id) const;

  Transport& io_;
  std::unique_ptr<Capture> sockets_[kSockets]{};
};

}  // namespace netd
