#pragma once

#include "inet.h"
#include "inet_socket.h"
#include "kresult.h"
#include "ns.h"
#include "poll_wait.h"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

class Process;
class Thread;

inline constexpr size_t DAVEOS_TCP_RX_DEFAULT = 65536;
inline constexpr size_t DAVEOS_TCP_RX_MAX = 4u * 1024u * 1024u;
inline constexpr size_t DAVEOS_TCP_BACKLOG_MAX = 4096;
inline constexpr size_t DAVEOS_TCP_MSS = 1460;
inline constexpr int DAVEOS_TCP_KEEPIDLE = 4;
inline constexpr int DAVEOS_TCP_KEEPINTVL = 5;
inline constexpr int DAVEOS_TCP_KEEPCNT = 6;

struct DaveOsSockInfo;

namespace Tcp {

/* Demux a TCP segment from IPv4 or IPv6 input (may run in IRQ / nested TX). */
void input(uint32_t src_ip, uint32_t dst_ip, std::span<const uint8_t> tcp);
void input6(uint8_t const src[16], uint8_t const dst[16],
            std::span<const uint8_t> tcp);

/* Retransmit and keepalive timers. Safe to call from the system timer tick. */
void service(uint64_t now_ns);

/* Snapshot listen + connection table into |out[0..max)|; returns count. */
[[nodiscard]] int snapshot(DaveOsSockInfo* out, int max) pre(out != nullptr)
    pre(max >= 0);

}  // namespace Tcp

/* AF_INET SOCK_STREAM open-file backend. */
class TcpSock : public InetSocketBackend {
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

  /* Retransmit unanswered SYNs and data, probe idle connections. */
  static void service_timers(uint64_t now_ns);

  ~TcpSock() override;

  [[nodiscard]] int sock_type() const override { return DAVEOS_SOCK_STREAM; }
  [[nodiscard]] KStatus bind(const InetAddr& addr) override;
  [[nodiscard]] KStatus listen(int backlog) override;
  [[nodiscard]] KResult<std::unique_ptr<TcpSock>> accept();
  [[nodiscard]] KResult<std::unique_ptr<InetSocketBackend>> accept_inet()
      override {
    auto r = accept();
    if (!r) {
      return kerr_t<std::unique_ptr<InetSocketBackend>>(r.error());
    }
    return std::unique_ptr<InetSocketBackend>(std::move(*r));
  }
  [[nodiscard]] KStatus connect(const InetAddr& addr) override;
  [[nodiscard]] KStatus shutdown(int how) override;
  [[nodiscard]] KStatus get_local_addr(InetAddr* out) const override {
    *out = local_;
    return kok();
  }
  [[nodiscard]] KStatus get_peer_addr(InetAddr* out) const override {
    if (peer_.port == 0 && peer_.addr == 0) {
      return kerr(KError::Inval);
    }
    *out = peer_;
    return kok();
  }

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;

  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] TcpSock* as_tcp() override { return this; }

  /* Grow or shrink the receive ring; live bytes are preserved when possible. */
  [[nodiscard]] KStatus set_rcvbuf(size_t bytes) override;

  struct Keepalive {
    bool enabled = false;
    int idle_sec = 7200;
    int interval_sec = 75;
    int count = 9;
  };
  [[nodiscard]] Keepalive keepalive() const;
  [[nodiscard]] bool keepalive_enabled() const override {
    return keepalive().enabled;
  }
  [[nodiscard]] int keepalive_idle() const override {
    return keepalive().idle_sec;
  }
  [[nodiscard]] int keepalive_intvl() const override {
    return keepalive().interval_sec;
  }
  [[nodiscard]] int keepalive_cnt() const override { return keepalive().count; }
  void set_keepalive(bool enabled) override;
  [[nodiscard]] KStatus set_keepalive_option(int optname, int value) override;

  /* SO_ERROR: returns the pending socket errno and clears it. */
  [[nodiscard]] int take_so_error() override;

  [[nodiscard]] State state() const { return state_; }
  [[nodiscard]] size_t rx_cap() const override { return rx_cap_; }
  [[nodiscard]] const InetAddr& local_addr() const { return local_; }
  [[nodiscard]] const InetAddr& peer_addr() const { return peer_; }
  void set_family(int family) { local_.family = family; }
  [[nodiscard]] bool matches_listen(uint32_t dst_ip, uint16_t dst_port) const;
  [[nodiscard]] bool matches_listen6(uint8_t const dst[16],
                                     uint16_t dst_port) const;
  [[nodiscard]] bool matches_conn(uint32_t dst_ip, uint16_t dst_port,
                                  uint32_t src_ip, uint16_t src_port) const;
  [[nodiscard]] bool matches_conn6(uint8_t const dst[16], uint16_t dst_port,
                                   uint8_t const src[16],
                                   uint16_t src_port) const;
  [[nodiscard]] NetNamespace* net_ns() const { return net_ns_.get(); }
  void set_net_ns(NetNamespace* ns) { net_ns_ = KRefPtr<NetNamespace>::share(ns); }

  /* Segment delivery (caller holds IrqSave or nested TX).
   * |syn_mss| is the peer's MSS when |flags| carries SYN, else 0. */
  void on_segment(InetAddr const& dst, InetAddr const& src, uint32_t seq,
                  uint32_t ack, uint8_t flags, uint16_t window,
                  std::span<const uint8_t> payload, uint16_t syn_mss);

 private:
  TcpSock() = default;

  static bool cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out);
  [[nodiscard]] KStatus ensure_bound();
  [[nodiscard]] static uint16_t alloc_ephemeral();
  [[nodiscard]] KStatus send_seg(uint8_t flags, uint32_t seq,
                                 std::span<const uint8_t> payload,
                                 uint32_t timeout_ms = 0);
  [[nodiscard]] size_t send_mss() const;
  void remember_tx(uint32_t seq, std::span<const uint8_t> payload);
  void forget_acked(uint32_t ack);
  void retransmit_due(uint64_t now_ns);
  void reset_keepalive();
  void keepalive_due(uint64_t now_ns);
  void fail_connection(int error);
  void wake_conn();
  void wake_rx();
  void wake_tx();
  void wake_accept();
  void queue_established(std::unique_ptr<TcpSock> child);
  [[nodiscard]] std::unique_ptr<TcpSock> take_handshake(InetAddr const& peer);
  [[nodiscard]] int64_t copy_rx_out(uintptr_t user_buf, size_t len);
  size_t push_rx(std::span<const uint8_t> payload);
  void queue_ooo(uint32_t seq, std::span<const uint8_t> payload, bool fin);
  void drain_ooo();
  void accept_fin();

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
  uint16_t snd_wnd_ = static_cast<uint16_t>(DAVEOS_TCP_RX_DEFAULT);
  /* RFC 1122: a SYN with no MSS option means 536. */
  uint16_t peer_mss_ = 536;

  /* Bytes sent and not yet acknowledged, oldest at [0]. Seq of [0] is tx_seq_. */
  static constexpr size_t kTxUnacked = 16384;
  std::unique_ptr<uint8_t[]> tx_;
  size_t tx_len_ = 0;
  uint32_t tx_seq_ = 0;
  uint64_t tx_sent_ns_ = 0;

  Keepalive keepalive_{};
  uint64_t keepalive_due_ns_ = 0;
  int keepalive_probes_ = 0;

  std::unique_ptr<uint8_t[]> rx_;
  size_t rx_cap_ = DAVEOS_TCP_RX_DEFAULT;
  size_t rx_head_ = 0;
  size_t rx_len_ = 0;
  struct OooSeg {
    uint32_t seq = 0;
    std::vector<uint8_t> data;
    bool fin = false;
  };
  std::vector<OooSeg> ooo_;
  bool peer_fin_ = false;
  bool shut_rd_ = false;
  bool shut_wr_ = false;
  int so_error_ = 0;

  std::vector<std::unique_ptr<TcpSock>> handshake_;
  std::vector<std::unique_ptr<TcpSock>> accept_q_;

  Thread* conn_wait_ = nullptr;
  Thread* rx_wait_ = nullptr;
  Process* rx_proc_ = nullptr;
  uintptr_t rx_buf_ = 0;
  size_t rx_req_ = 0;
  Thread* tx_wait_ = nullptr;
  Process* tx_proc_ = nullptr;
  uintptr_t tx_buf_ = 0;
  size_t tx_req_ = 0;
  Thread* accept_wait_ = nullptr;
  Process* accept_proc_ = nullptr;
  mutable PollWaitQueue pollers_;
  KRefPtr<NetNamespace> net_ns_;
};
