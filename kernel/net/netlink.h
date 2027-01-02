#pragma once

#include "device.h"
#include "kresult.h"
#include "memacct.h"
#include "poll_wait.h"

#include <cstdint>
#include <inplace_vector>
#include <memory>
#include <optional>
#include <span>

class Thread;

/*
 * AF_NETLINK / NETLINK_ROUTE.
 * Values match the Linux aarch64 uapi so iproute2-style messages work.
 * Dumps cover links, IPv4 addresses, and the connected plus default routes
 * already stored on an interface. Address and default-route messages update
 * that same table. Multicast groups are remembered and not delivered.
 */

inline constexpr int DAVEOS_AF_UNSPEC = 0;
inline constexpr int DAVEOS_AF_NETLINK = 16;
inline constexpr int DAVEOS_NETLINK_ROUTE = 0;
inline constexpr int DAVEOS_SOCK_RAW = 3;
inline constexpr unsigned DAVEOS_NL_ADDR_LEN = 12;
inline constexpr size_t DAVEOS_NL_REQ_MAX = 2048;

inline constexpr uint16_t DAVEOS_NLMSG_NOOP = 1;
inline constexpr uint16_t DAVEOS_NLMSG_ERROR = 2;
inline constexpr uint16_t DAVEOS_NLMSG_DONE = 3;

inline constexpr uint16_t DAVEOS_NLM_F_REQUEST = 0x01;
inline constexpr uint16_t DAVEOS_NLM_F_MULTI = 0x02;
inline constexpr uint16_t DAVEOS_NLM_F_ACK = 0x04;
inline constexpr uint16_t DAVEOS_NLM_F_ROOT = 0x100;
inline constexpr uint16_t DAVEOS_NLM_F_MATCH = 0x200;
inline constexpr uint16_t DAVEOS_NLM_F_DUMP =
    static_cast<uint16_t>(DAVEOS_NLM_F_ROOT | DAVEOS_NLM_F_MATCH);

inline constexpr uint16_t DAVEOS_RTM_NEWLINK = 16;
inline constexpr uint16_t DAVEOS_RTM_DELLINK = 17;
inline constexpr uint16_t DAVEOS_RTM_GETLINK = 18;
inline constexpr uint16_t DAVEOS_RTM_SETLINK = 19;
inline constexpr uint16_t DAVEOS_RTM_NEWADDR = 20;
inline constexpr uint16_t DAVEOS_RTM_DELADDR = 21;
inline constexpr uint16_t DAVEOS_RTM_GETADDR = 22;
inline constexpr uint16_t DAVEOS_RTM_NEWROUTE = 24;
inline constexpr uint16_t DAVEOS_RTM_DELROUTE = 25;
inline constexpr uint16_t DAVEOS_RTM_GETROUTE = 26;

inline constexpr uint16_t DAVEOS_IFLA_ADDRESS = 1;
inline constexpr uint16_t DAVEOS_IFLA_BROADCAST = 2;
inline constexpr uint16_t DAVEOS_IFLA_IFNAME = 3;
inline constexpr uint16_t DAVEOS_IFLA_MTU = 4;
inline constexpr uint16_t DAVEOS_IFLA_OPERSTATE = 16;

inline constexpr uint16_t DAVEOS_IFA_ADDRESS = 1;
inline constexpr uint16_t DAVEOS_IFA_LOCAL = 2;
inline constexpr uint16_t DAVEOS_IFA_LABEL = 3;
inline constexpr uint16_t DAVEOS_IFA_BROADCAST = 4;

inline constexpr uint16_t DAVEOS_RTA_DST = 1;
inline constexpr uint16_t DAVEOS_RTA_OIF = 4;
inline constexpr uint16_t DAVEOS_RTA_GATEWAY = 5;
inline constexpr uint16_t DAVEOS_RTA_PREFSRC = 7;

inline constexpr uint16_t DAVEOS_ARPHRD_ETHER = 1;
inline constexpr uint16_t DAVEOS_ARPHRD_LOOPBACK = 772;

inline constexpr uint32_t DAVEOS_IFF_UP = 0x1;
inline constexpr uint32_t DAVEOS_IFF_BROADCAST = 0x2;
inline constexpr uint32_t DAVEOS_IFF_LOOPBACK = 0x8;
inline constexpr uint32_t DAVEOS_IFF_RUNNING = 0x40;
inline constexpr uint32_t DAVEOS_IFF_MULTICAST = 0x1000;

inline constexpr uint8_t DAVEOS_IF_OPER_DOWN = 2;
inline constexpr uint8_t DAVEOS_IF_OPER_UP = 6;

inline constexpr uint8_t DAVEOS_RT_TABLE_MAIN = 254;
inline constexpr uint8_t DAVEOS_RTPROT_KERNEL = 2;
inline constexpr uint8_t DAVEOS_RTPROT_STATIC = 4;
inline constexpr uint8_t DAVEOS_RT_SCOPE_UNIVERSE = 0;
inline constexpr uint8_t DAVEOS_RT_SCOPE_LINK = 253;
inline constexpr uint8_t DAVEOS_RT_SCOPE_HOST = 254;
inline constexpr uint8_t DAVEOS_RTN_UNICAST = 1;
inline constexpr uint8_t DAVEOS_RTN_LOCAL = 2;

struct DaveNlMsgHdr {
  uint32_t nlmsg_len;
  uint16_t nlmsg_type;
  uint16_t nlmsg_flags;
  uint32_t nlmsg_seq;
  uint32_t nlmsg_pid;
};

struct DaveNlAttr {
  uint16_t nla_len;
  uint16_t nla_type;
};

struct DaveIfInfoMsg {
  uint8_t ifi_family;
  uint8_t ifi_pad;
  uint16_t ifi_type;
  int32_t ifi_index;
  uint32_t ifi_flags;
  uint32_t ifi_change;
};

struct DaveIfAddrMsg {
  uint8_t ifa_family;
  uint8_t ifa_prefixlen;
  uint8_t ifa_flags;
  uint8_t ifa_scope;
  uint32_t ifa_index;
};

struct DaveRtMsg {
  uint8_t rtm_family;
  uint8_t rtm_dst_len;
  uint8_t rtm_src_len;
  uint8_t rtm_tos;
  uint8_t rtm_table;
  uint8_t rtm_protocol;
  uint8_t rtm_scope;
  uint8_t rtm_type;
  uint32_t rtm_flags;
};

struct DaveSockaddrNl {
  uint16_t nl_family;
  uint16_t nl_pad;
  uint32_t nl_pid;
  uint32_t nl_groups;
};

/* Kernel view of a sockaddr_nl. Port 0 is the kernel. */
struct NlAddr {
  uint32_t port = 0;
  uint32_t groups = 0;
};

class NlSock final : public Device {
 public:
  [[nodiscard]] static std::unique_ptr<NlSock> create(int protocol);

  ~NlSock() override;

  [[nodiscard]] KStatus bind_port(uint32_t port, uint32_t groups);
  [[nodiscard]] KStatus connect_port(uint32_t port, uint32_t groups);
  [[nodiscard]] KStatus local(NlAddr& out);
  [[nodiscard]] KStatus peer(NlAddr& out);

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> send_user(uintptr_t user_buf, size_t len,
                                           const NlAddr* dest);
  [[nodiscard]] KResult<int64_t> send_kbuf(std::span<const uint8_t> data,
                                           const NlAddr* dest);
  [[nodiscard]] KResult<int64_t> recv_user(uintptr_t user_buf, size_t len,
                                           NlAddr* src);
  [[nodiscard]] KResult<int64_t> recv_kbuf(std::span<uint8_t> buf, NlAddr& src);

  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;
  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] NlSock* as_nl() override { return this; }

  [[nodiscard]] uint32_t port() const { return local_.port; }

 private:
  NlSock() = default;

  static bool cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out);
  [[nodiscard]] KStatus ensure_bound();
  [[nodiscard]] bool enqueue_locked(uint32_t src_port,
                                    std::unique_ptr<uint8_t[]> data,
                                    uint32_t len);
  [[nodiscard]] KStatus deliver_kernel(std::span<const uint8_t> data);
  void complete_wait_locked(int64_t result);

  /*
   * A queued datagram. Its bytes are counted as heap "net" while data is
   * owned; a moved-from Dgram owns nothing, so the count moves with data.
   */
  struct Dgram {
    uint32_t src_port = 0;
    uint32_t len = 0;
    std::unique_ptr<uint8_t[]> data;

    Dgram(uint32_t port, std::unique_ptr<uint8_t[]> bytes, uint32_t size)
        : src_port(port), len(size), data(std::move(bytes)) {
      memacct::heap_add(memacct::HeapUse::Net, len);
    }
    Dgram(Dgram&& o) noexcept
        : src_port(o.src_port), len(o.len), data(std::move(o.data)) {
      o.len = 0;
    }
    Dgram& operator=(Dgram&& o) noexcept {
      if (this != &o) {
        release();
        src_port = o.src_port;
        len = o.len;
        data = std::move(o.data);
        o.len = 0;
      }
      return *this;
    }
    ~Dgram() { release(); }

   private:
    void release() {
      if (data) {
        memacct::heap_sub(memacct::HeapUse::Net, len);
        data.reset();
      }
    }
  };

  [[nodiscard]] KResult<Dgram> dequeue(bool may_wait);

  NlAddr local_{};
  std::optional<NlAddr> peer_;
  std::inplace_vector<Dgram, 32> inbox_;
  Thread* wait_ = nullptr;
  mutable PollWaitQueue pollers_;
};

void netlink_self_check();
