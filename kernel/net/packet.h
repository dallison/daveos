#pragma once

#include "device.h"
#include "kresult.h"
#include "poll_wait.h"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

class NetDevice;
class Process;
class Thread;

inline constexpr int DAVEOS_AF_PACKET = 17;
inline constexpr uint16_t DAVEOS_ETH_P_ALL = 0x0003;
inline constexpr size_t DAVEOS_PACKET_FRAME_MAX = 2048;
inline constexpr size_t DAVEOS_PACKET_BUDGET = 256u * 1024u;
inline constexpr unsigned DAVEOS_SOCKADDR_LL_LEN = 20;

struct PacketAddr {
  uint16_t protocol = DAVEOS_ETH_P_ALL;
  int ifindex = 0;
};

class PacketSock;

namespace Packet {

/* Copy one Ethernet frame to matching AF_PACKET sockets (IRQ-safe). */
void note(NetDevice* dev, std::span<const uint8_t> frame, bool outgoing);

}  // namespace Packet

/* AF_PACKET SOCK_RAW open-file backend. Captures frames the stack sees. */
class PacketSock : public Device {
 public:
  [[nodiscard]] static std::unique_ptr<PacketSock> create(uint16_t protocol);

  ~PacketSock() override;

  [[nodiscard]] KStatus bind(const PacketAddr& addr);
  [[nodiscard]] PacketAddr local_addr() const { return local_; }

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;

  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] PacketSock* as_packet() override { return this; }

  /* Called from Packet::note under IrqSave. Returns false if dropped. */
  bool enqueue(NetDevice* dev, std::span<const uint8_t> frame, bool outgoing);

 private:
  PacketSock() = default;

  static bool cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out);
  [[nodiscard]] bool matches(NetDevice* dev, std::span<const uint8_t> frame) const;

  struct Frame {
    size_t len = 0;
    std::unique_ptr<uint8_t[]> data;
  };

  uint16_t protocol_ = DAVEOS_ETH_P_ALL;
  PacketAddr local_{};
  bool bound_ = false;
  char ifname_[16]{};
  std::vector<Frame> inbox_;
  size_t inbox_bytes_ = 0;
  Thread* wait_ = nullptr;
  Process* wait_proc_ = nullptr;
  mutable PollWaitQueue pollers_;
};
