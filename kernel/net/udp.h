#pragma once

#include "inet.h"
#include "inet_socket.h"
#include "kresult.h"
#include "net.h"
#include "net_service.h"
#include "ns.h"
#include "poll_wait.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

class Process;
class Thread;

/* IPv4/IPv6 UDP payload ceiling (65535 - IP - UDP). */
inline constexpr size_t DAVEOS_UDP_DGRAM_MAX = DAVEOS_UDP_MAX_PAYLOAD;
inline constexpr size_t DAVEOS_UDP6_DGRAM_MAX = DAVEOS_UDP_MAX_PAYLOAD;
/* Queued receive bytes per socket instead of a fixed packet count. */
inline constexpr size_t DAVEOS_UDP_DGRAM_BUDGET = 256u * 1024u;

class UdpSock;

struct DaveOsSockInfo;

namespace Udp {

/* Demux a UDP datagram from IPv4 or IPv6 input (may run in IRQ context). */
void input(uint32_t src_ip, uint32_t dst_ip, std::span<const uint8_t> udp,
           NetDevice* dev = nullptr);
void input6(uint8_t const src[16], uint8_t const dst[16],
            std::span<const uint8_t> udp, NetDevice* dev = nullptr);

/* Snapshot bound UDP ports into |out[0..max)|; returns count. */
[[nodiscard]] int snapshot(DaveOsSockInfo* out, int max) pre(out != nullptr)
    pre(max >= 0);

}  // namespace Udp

/* AF_INET SOCK_DGRAM open-file backend. */
class UdpSock : public InetSocketBackend {
 public:
  [[nodiscard]] static std::unique_ptr<UdpSock> create();

  ~UdpSock() override;

  [[nodiscard]] int sock_type() const override { return DAVEOS_SOCK_DGRAM; }
  void set_family(int family) { local_.family = family; }
  [[nodiscard]] KStatus bind(const InetAddr& addr) override;
  [[nodiscard]] KStatus connect(const InetAddr& addr) override;

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> sendto(uintptr_t user_buf, size_t len,
                                        const InetAddr* dest);
  [[nodiscard]] KResult<int64_t> sendto_kbuf(const uint8_t* data, size_t len,
                                             const InetAddr* dest) override;
  [[nodiscard]] KResult<int64_t> recvfrom(uintptr_t user_buf, size_t len,
                                          InetAddr* src_out) override;
  [[nodiscard]] KStatus get_local_addr(InetAddr* out) const override {
    *out = local_;
    return kok();
  }
  [[nodiscard]] KStatus get_peer_addr(InetAddr* out) const override {
    if (!connected_) {
      return kerr(KError::Inval);
    }
    *out = peer_;
    return kok();
  }
  [[nodiscard]] KStatus get_bound_if(char (&name)[16]) const override {
    std::memcpy(name, bound_ifname_, sizeof(name));
    return kok();
  }
  [[nodiscard]] KStatus set_bound_if_checked(const char* name) override {
    if (name != nullptr && name[0] != '\0' && NetRegistry::find(name) == nullptr) {
      return kerr(KError::NotFound);
    }
    set_bound_if(name);
    return kok();
  }

  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] UdpSock* as_udp() override { return this; }

  /* Called from Udp::input (IRQ-safe). Returns false if dropped. */
  bool enqueue_rx(uint32_t src_ip, uint16_t src_port,
                  std::span<const uint8_t> payload);
  bool enqueue_rx6(uint8_t const src[16], uint16_t src_port,
                   std::span<const uint8_t> payload);

  [[nodiscard]] bool matches(uint32_t dst_ip, uint16_t dst_port) const;
  [[nodiscard]] bool matches6(uint8_t const dst[16], uint16_t dst_port) const;
  [[nodiscard]] bool accepts_if(NetDevice const* dev) const;
  void set_bound_if(char const* name);
  [[nodiscard]] char const* bound_if() const { return bound_ifname_; }
  [[nodiscard]] uint32_t bound_addr() const { return local_.addr; }
  [[nodiscard]] const InetAddr& local_addr() const { return local_; }
  [[nodiscard]] const InetAddr& peer_addr() const { return peer_; }
  [[nodiscard]] bool connected() const { return connected_; }
  [[nodiscard]] NetNamespace* net_ns() const { return net_ns_.get(); }

 private:
  UdpSock() = default;

  static bool cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out);
  [[nodiscard]] KStatus ensure_bound();
  [[nodiscard]] static uint16_t alloc_ephemeral();

  struct Dgram {
    int family = DAVEOS_AF_INET;
    uint32_t src_ip = 0;
    uint8_t src6[16]{};
    uint16_t src_port = 0;
    size_t len = 0;
    std::unique_ptr<uint8_t[]> data;
  };

  bool bound_ = false;
  bool connected_ = false;
  InetAddr local_{};
  InetAddr peer_{};
  char bound_ifname_[16]{};
  std::vector<Dgram> inbox_;
  size_t inbox_bytes_ = 0;
  Thread* wait_ = nullptr;
  Process* wait_proc_ = nullptr;
  mutable PollWaitQueue pollers_;
  KRefPtr<NetNamespace> net_ns_;
};
