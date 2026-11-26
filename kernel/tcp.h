#pragma once

#include "device.h"
#include "inet.h"
#include "kresult.h"
#include "poll_wait.h"

#include <cstdint>
#include <inplace_vector>
#include <memory>
#include <span>

class Process;
class Thread;

inline constexpr size_t DAVEOS_TCP_RX_MAX = 4096;
inline constexpr size_t DAVEOS_TCP_BACKLOG_MAX = 8;
inline constexpr size_t DAVEOS_TCP_MSS = 1460;

struct DaveOsSockInfo;

namespace Tcp {

/* Demux a TCP segment from IPv4 input (may run in IRQ / nested TX). */
void input(uint32_t src_ip, uint32_t dst_ip, std::span<const uint8_t> tcp);

/* Snapshot listen + connection table into |out[0..max)|; returns count. */
[[nodiscard]] int snapshot(DaveOsSockInfo* out, int max) pre(out != nullptr)
    pre(max >= 0);

}  // namespace Tcp

/* AF_INET SOCK_STREAM open-file backend. */
class TcpSock : public Device {
 public:
  enum class State : uint8_t {
    Closed,
    Listen,
    SynSent,
    SynReceived,
    Established,
    FinWait1,
    FinWait2,
    CloseWait,
    LastAck,
    TimeWait,
  };

  [[nodiscard]] static std::unique_ptr<TcpSock> create();

  ~TcpSock() override;

  [[nodiscard]] KStatus bind(const InetAddr& addr);
  [[nodiscard]] KStatus listen(int backlog);
  [[nodiscard]] KResult<std::unique_ptr<TcpSock>> accept();
  [[nodiscard]] KStatus connect(const InetAddr& addr);
  [[nodiscard]] KStatus shutdown(int how);

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;

  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter* w) override;
  void poll_unsubscribe(PollWaiter* w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] TcpSock* as_tcp() override { return this; }

  [[nodiscard]] State state() const { return state_; }
  [[nodiscard]] const InetAddr& local_addr() const { return local_; }
  [[nodiscard]] const InetAddr& peer_addr() const { return peer_; }
  [[nodiscard]] bool matches_listen(uint32_t dst_ip, uint16_t dst_port) const;
  [[nodiscard]] bool matches_conn(uint32_t dst_ip, uint16_t dst_port,
                                  uint32_t src_ip, uint16_t src_port) const;

  /* Segment delivery (caller holds IrqSave or nested TX). */
  void on_segment(uint32_t dst_ip, uint32_t src_ip, uint16_t src_port,
                  uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window,
                  std::span<const uint8_t> payload);

 private:
  TcpSock() = default;

  [[nodiscard]] KStatus ensure_bound();
  [[nodiscard]] static uint16_t alloc_ephemeral();
  [[nodiscard]] KStatus send_seg(uint8_t flags, uint32_t seq,
                                 std::span<const uint8_t> payload);
  void wake_conn();
  void wake_rx();
  void wake_accept();
  void queue_established(std::unique_ptr<TcpSock> child);
  [[nodiscard]] std::unique_ptr<TcpSock> take_handshake(uint32_t peer_ip,
                                                        uint16_t peer_port);
  [[nodiscard]] int64_t copy_rx_out(uintptr_t user_buf, size_t len);

  State state_ = State::Closed;
  bool bound_ = false;
  InetAddr local_{};
  InetAddr peer_{};
  int backlog_ = 0;

  uint32_t iss_ = 0;
  uint32_t irs_ = 0;
  uint32_t snd_una_ = 0;
  uint32_t snd_nxt_ = 0;
  uint32_t rcv_nxt_ = 0;
  uint16_t snd_wnd_ = DAVEOS_TCP_RX_MAX;

  uint8_t rx_[DAVEOS_TCP_RX_MAX]{};
  size_t rx_head_ = 0;
  size_t rx_len_ = 0;
  bool peer_fin_ = false;
  bool shut_rd_ = false;
  bool shut_wr_ = false;

  std::inplace_vector<std::unique_ptr<TcpSock>, DAVEOS_TCP_BACKLOG_MAX>
      handshake_;
  std::inplace_vector<std::unique_ptr<TcpSock>, DAVEOS_TCP_BACKLOG_MAX>
      accept_q_;

  Thread* conn_wait_ = nullptr;
  Thread* rx_wait_ = nullptr;
  Process* rx_proc_ = nullptr;
  uintptr_t rx_buf_ = 0;
  size_t rx_req_ = 0;
  Thread* accept_wait_ = nullptr;
  Process* accept_proc_ = nullptr;
  mutable PollWaitQueue pollers_;
};
