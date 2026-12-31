#pragma once

#include "ip_link.h"
#include "service.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <new>
#include <poll.h>

namespace netd {

// One copy per matching socket. Neither the link table nor an Ethernet
// buffer is guaranteed to survive the event that supplied it.
class PacketEngine {
 public:
  explicit PacketEngine(Transport& io) : io_(io) {}

  bool owns(uint64_t id) const { return find(id) != nullptr; }

  int open(uint64_t id, uint32_t protocol) {
    if (!id || owns(id) || protocol > 0xffff) return -EINVAL;
    for (auto& s : sockets_) {
      if (s) continue;
      s.reset(new (std::nothrow) Capture());
      if (!s) return -ENOMEM;
      s->id = id;
      s->protocol = protocol ? static_cast<uint16_t>(protocol) : kAll;
      return 0;
    }
    return -ENOMEM;
  }

  void release(uint64_t id) {
    for (auto& s : sockets_) {
      if (s && s->id == id) {
        s.reset();
        return;
      }
    }
  }

  void note(uint64_t ns, const char* device, Bytes ethernet) {
    if (ns || ethernet.size() < 14 || ethernet.size() > DAVEOS_NET_FRAME_MAX)
      return;
    const uint16_t type = be16(ethernet.data() + 12);
    for (auto& s : sockets_) {
      if (!s || (s->protocol != kAll && s->protocol != type)) continue;
      if (s->device[0] &&
          (!device || std::strncmp(s->device, device, sizeof(s->device)))) continue;
      if (s->count == kFrames || s->queued + ethernet.size() > kBudget) continue;

      auto& frame = s->inbox[(s->head + s->count) % kFrames];
      frame.data.reset(new (std::nothrow) uint8_t[ethernet.size()]);
      if (!frame.data) continue;
      frame.size = ethernet.size();
      std::memcpy(frame.data.get(), ethernet.data(), frame.size);
      s->queued += frame.size;
      ++s->count;
      io_.ready(s->id);
    }
  }

  bool handle(daveos::service::Endpoint& ep, const daveos::service::Request& req,
              std::span<Link> links) {
    using daveos::service::Reply;
    using daveos::service::Request;
    auto* s = find(req.object_id());
    if (!s) return ep.reply(req, -EBADF);
    switch (req.body_case()) {
      case Request::kSockBindFieldNumber: {
        // PacketSock encodes the one-based interface index and EtherType
        // in one IPv4 bind. Zero index means all links.
        const auto& bind = req.sock_bind();
        const auto& addr = bind.addr();
        const uint32_t protocol = addr.port();
        if (s->bound || addr.family() != kInet || protocol > 0xffff)
          return ep.reply(req, -EINVAL);
        const size_t index = addr.ipv4();
        if (index > links.size() || (index && !links[index - 1].name[0]))
          return ep.reply(req, -ENOENT);

        // Keep the filter in sync with PacketSock::local_addr even if a
        // signal cancels bind. No frame can arrive mid-handler in netd.
        bool delivered;
        const bool ok = ep.reply_socket_data(
            req, [](Reply&) {}, 0, [](uint8_t*) {}, delivered);
        if (!delivered) return ok;
        if (index)
          std::memcpy(s->device, links[index - 1].name, sizeof(s->device));
        if (protocol) s->protocol = static_cast<uint16_t>(protocol);
        s->bound = true;
        return ok;
      }
      case Request::kReadFieldNumber: {
        if (!s->count) return ep.reply(req, -EAGAIN);
        auto& frame = s->inbox[s->head];
        const size_t n = std::min<size_t>(req.read().size(), frame.size);
        bool delivered;
        const bool ok = ep.reply_socket_data(
            req, [](Reply&) {}, n,
            [&](uint8_t* out) { std::memcpy(out, frame.data.get(), n); },
            delivered);
        // A short read discards the tail; a cancelled read keeps the frame.
        if (delivered) {
          s->queued -= frame.size;
          frame.data.reset();
          s->head = (s->head + 1) % kFrames;
          --s->count;
        }
        return ok;
      }
      case Request::kSockPollFieldNumber: {
        const auto events = req.sock_poll().events();
        const auto rev = events & (POLLOUT | (s->count ? POLLIN : 0));
        return ep.reply(req, 0, [rev](Reply& msg) {
          msg.mutable_sock_poll_result()->set_revents(rev);
        });
      }
      default:
        return ep.reply(req, -EINVAL);
    }
  }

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

  Capture* find(uint64_t id) const {
    for (const auto& s : sockets_) if (s && s->id == id) return s.get();
    return nullptr;
  }

  Transport& io_;
  std::unique_ptr<Capture> sockets_[kSockets]{};
};

}  // namespace netd
