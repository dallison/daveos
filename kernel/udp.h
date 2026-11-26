#pragma once

#include "device.h"
#include "kresult.h"
#include "poll_wait.h"

#include <cstdint>
#include <inplace_vector>
#include <memory>
#include <span>

class Process;
class Thread;

inline constexpr int DAVEOS_AF_INET = 2;
inline constexpr size_t DAVEOS_UDP_DGRAM_MAX = 1472;
inline constexpr size_t DAVEOS_UDP_DGRAM_Q = 16;
inline constexpr size_t DAVEOS_SOCKADDR_IN_LEN = 16;

/* Parsed AF_INET address; IPs are host-endian (same as Ipv4). */
struct InetAddr {
  uint32_t addr = 0; /* INADDR_ANY = 0 */
  uint16_t port = 0; /* host-endian */
};

class UdpSock;

namespace Udp {

/* Demux a UDP datagram from IPv4 input (may run in IRQ context). */
void input(uint32_t src_ip, uint32_t dst_ip, std::span<const uint8_t> udp);

}  // namespace Udp

/* AF_INET SOCK_DGRAM open-file backend. */
class UdpSock : public Device {
 public:
  [[nodiscard]] static std::unique_ptr<UdpSock> create();

  ~UdpSock() override;

  [[nodiscard]] KStatus bind(const InetAddr& addr);
  [[nodiscard]] KStatus connect(const InetAddr& addr);

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> sendto(uintptr_t user_buf, size_t len,
                                        const InetAddr* dest);
  [[nodiscard]] KResult<int64_t> sendto_kbuf(const uint8_t* data, size_t len,
                                             const InetAddr* dest);
  [[nodiscard]] KResult<int64_t> recvfrom(uintptr_t user_buf, size_t len,
                                          InetAddr* src_out);

  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter* w) override;
  void poll_unsubscribe(PollWaiter* w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] UdpSock* as_udp() override { return this; }

  /* Called from Udp::input (IRQ-safe). Returns false if dropped. */
  bool enqueue_rx(uint32_t src_ip, uint16_t src_port,
                  std::span<const uint8_t> payload);

  [[nodiscard]] bool matches(uint32_t dst_ip, uint16_t dst_port) const;
  [[nodiscard]] uint32_t bound_addr() const { return local_.addr; }

 private:
  UdpSock() = default;

  [[nodiscard]] KStatus ensure_bound();
  [[nodiscard]] static uint16_t alloc_ephemeral();

  struct Dgram {
    uint32_t src_ip = 0;
    uint16_t src_port = 0;
    size_t len = 0;
    std::unique_ptr<uint8_t[]> data;
  };

  bool bound_ = false;
  bool connected_ = false;
  InetAddr local_{};
  InetAddr peer_{};
  std::inplace_vector<Dgram, DAVEOS_UDP_DGRAM_Q> inbox_;
  Thread* wait_ = nullptr;
  Process* wait_proc_ = nullptr;
  mutable PollWaitQueue pollers_;
};
