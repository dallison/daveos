#include "packet.h"

#include "net.h"
#include "vfs.h"

#include <new>

#if DAVEOS_CONFIG_SERVICES
#include "dev/service_net.h"
#include "netlink.h"
#else
#include "irqsave.h"
#include "memacct.h"
#include "poll.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "uaccess.h"

#include <cstring>
#endif

namespace {

constexpr size_t kEthHdr = 14;
#if !DAVEOS_CONFIG_SERVICES
constexpr size_t kSockSlots = 16;
constexpr size_t kInboxReserve = 256;

PacketSock* g_socks[kSockSlots]{};

void wake_one(Thread* t) {
  if (t != nullptr && t->state == THREAD_WAITING) {
    scheduler.wake(*t);
  }
}

void set_result(Thread* t, int64_t result) {
  if (t == nullptr) {
    return;
  }
  thread_complete_io(*t, result);
}

uint16_t ethertype(std::span<const uint8_t> frame) {
  return static_cast<uint16_t>((frame[12] << 8) | frame[13]);
}

KStatus register_sock(PacketSock* sock) {
  for (PacketSock*& slot : g_socks) {
    if (slot == nullptr) {
      slot = sock;
      return kok();
    }
  }
  return kerr(KError::Nomem);
}

void unregister_sock(PacketSock* sock) {
  for (PacketSock*& slot : g_socks) {
    if (slot == sock) {
      slot = nullptr;
      return;
    }
  }
}
#endif

}  // namespace

namespace Packet {

void note(NetDevice* dev, std::span<const uint8_t> frame, bool outgoing) {
  if (dev == nullptr || frame.size() < kEthHdr) {
    return;
  }
  if (outgoing) {
    dev->note_tx(frame.size());
  } else {
    dev->note_rx(frame.size());
  }
#if !DAVEOS_CONFIG_SERVICES
  IrqSave lock;
  for (PacketSock* sock : g_socks) {
    if (sock != nullptr) {
      (void)sock->enqueue(dev, frame, outgoing);
    }
  }
#endif
}

}  // namespace Packet

#if DAVEOS_CONFIG_SERVICES
std::unique_ptr<PacketSock> PacketSock::create(uint16_t protocol) {
  auto sock = std::unique_ptr<PacketSock>(new (std::nothrow) PacketSock());
  if (!sock) return nullptr;
  auto inet = service_net_socket(DAVEOS_AF_PACKET, DAVEOS_SOCK_RAW, protocol);
  if (!inet) return nullptr;
  sock->inet_ = std::move(*inet);
  sock->local_.protocol = protocol == 0 ? DAVEOS_ETH_P_ALL : protocol;
  return sock;
}

PacketSock::~PacketSock() = default;

KStatus PacketSock::bind(const PacketAddr& addr) {
  if (addr.ifindex < 0) return kerr(KError::Inval);
  // PacketEngine applies both filters in one bind, using the IPv4 wire
  // fields for the one-based interface index and host-order EtherType.
  InetAddr filter{};
  filter.family = DAVEOS_AF_INET;
  filter.addr = static_cast<uint32_t>(addr.ifindex);
  filter.port = addr.protocol;
  auto st = inet_->bind(filter);
  if (st) local_ = addr;
  return st;
}

KResult<int64_t> PacketSock::read(uintptr_t user_buf, size_t len) {
  return inet_->read(user_buf, len);
}

uint16_t PacketSock::poll(uint16_t events) const {
  return inet_->poll(events);
}

void PacketSock::poll_subscribe(PollWaiter& w) { inet_->poll_subscribe(w); }

void PacketSock::poll_unsubscribe(PollWaiter& w) { inet_->poll_unsubscribe(w); }

#else
std::unique_ptr<PacketSock> PacketSock::create(uint16_t protocol) {
  auto sock = std::unique_ptr<PacketSock>(new (std::nothrow) PacketSock());
  if (!sock) {
    return nullptr;
  }
  sock->protocol_ = protocol == 0 ? DAVEOS_ETH_P_ALL : protocol;
  sock->local_.protocol = sock->protocol_;
  sock->inbox_.reserve(kInboxReserve);
  IrqSave lock;
  if (auto st = register_sock(sock.get()); !st) {
    return nullptr;
  }
  return sock;
}

PacketSock::~PacketSock() {
  IrqSave lock;
  unregister_sock(this);
  if (wait_ != nullptr) {
    Thread* w = wait_;
    wait_ = nullptr;
    wait_proc_ = nullptr;
    set_result(w, -1);
    wake_one(w);
  }
  for (Frame& f : inbox_) {
    if (f.data) {
      memacct::heap_sub(memacct::HeapUse::Net, f.len);
      f.data.reset();
    }
  }
  inbox_.clear();
  inbox_bytes_ = 0;
  pollers_.wake_all();
}

KStatus PacketSock::bind(const PacketAddr& addr) {
  IrqSave lock;
  if (bound_) {
    return kerr(KError::Inval);
  }
  if (addr.ifindex < 0) {
    return kerr(KError::Inval);
  }
  ifname_[0] = '\0';
  if (addr.ifindex > 0) {
    NetDevice* dev = NetRegistry::at(static_cast<size_t>(addr.ifindex - 1));
    if (dev == nullptr || dev->name() == nullptr) {
      return kerr(KError::NotFound);
    }
    size_t i = 0;
    for (; i < sizeof(ifname_) - 1 && dev->name()[i] != '\0'; i++) {
      ifname_[i] = dev->name()[i];
    }
    ifname_[i] = '\0';
  }
  local_ = addr;
  if (addr.protocol != 0) {
    protocol_ = addr.protocol;
    local_.protocol = protocol_;
  }
  bound_ = true;
  return kok();
}

bool PacketSock::matches(NetDevice* dev,
                         std::span<const uint8_t> frame) const {
  if (dev == nullptr || frame.size() < kEthHdr) {
    return false;
  }
  if (bound_ && ifname_[0] != '\0') {
    if (dev->name() == nullptr || std::strcmp(dev->name(), ifname_) != 0) {
      return false;
    }
  }
  if (protocol_ != DAVEOS_ETH_P_ALL) {
    if (ethertype(frame) != protocol_) {
      return false;
    }
  }
  return true;
}

bool PacketSock::enqueue(NetDevice* dev, std::span<const uint8_t> frame,
                         bool outgoing) {
  (void)outgoing;
  if (!matches(dev, frame)) {
    return false;
  }
  if (frame.size() > DAVEOS_PACKET_FRAME_MAX) {
    return false;
  }
  if (inbox_bytes_ + frame.size() > DAVEOS_PACKET_BUDGET ||
      inbox_.size() >= inbox_.capacity()) {
    return false;
  }
  Frame msg{};
  msg.len = frame.size();
  msg.data.reset(new (std::nothrow) uint8_t[msg.len]);
  if (!msg.data) {
    return false;
  }
  std::memcpy(msg.data.get(), frame.data(), msg.len);
  memacct::heap_add(memacct::HeapUse::Net, msg.len);
  size_t const before = inbox_.size();
  inbox_.push_back(std::move(msg));
  if (inbox_.size() != before + 1) {
    memacct::heap_sub(memacct::HeapUse::Net, frame.size());
    return false;
  }
  inbox_bytes_ += frame.size();
  Thread* w = wait_;
  wait_ = nullptr;
  wait_proc_ = nullptr;
  pollers_.wake_all();
  if (w != nullptr) {
    set_result(w, 0);
    wake_one(w);
  }
  return true;
}

KResult<int64_t> PacketSock::read(uintptr_t user_buf, size_t len) {
  for (;;) {
    Frame msg{};
    bool have = false;
    {
      IrqSave lock;
      if (!inbox_.empty()) {
        msg = std::move(inbox_[0]);
        if (inbox_bytes_ >= msg.len) {
          inbox_bytes_ -= msg.len;
        } else {
          inbox_bytes_ = 0;
        }
        for (size_t i = 1; i < inbox_.size(); i++) {
          inbox_[i - 1] = std::move(inbox_[i]);
        }
        inbox_.pop_back();
        have = true;
      } else if (wait_ != nullptr || io_nonblock_now() ||
                 scheduler.current == nullptr || Process::current == nullptr) {
        return kerr_t<int64_t>(KError::Again);
      } else {
        wait_ = scheduler.current;
        wait_proc_ = Process::current;
        thread_arm_io_cancel(*scheduler.current, &PacketSock::cancel_wait_io,
                             this);
        scheduler.current->state = THREAD_WAITING;
      }
    }
    if (!have) {
      int64_t wres = thread_wait_io();
      if (wres == -DAVEOS_EINTR) {
        return kerr_t<int64_t>(KError::Intr);
      }
      if (wres < 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      continue;
    }
    size_t n = msg.len < len ? msg.len : len;
    if (n > 0 && !UAccess::copyout(user_buf, msg.data.get(), n)) {
      if (msg.data) {
        memacct::heap_sub(memacct::HeapUse::Net, msg.len);
        msg.data.reset();
      }
      return kerr_t<int64_t>(KError::Fault);
    }
    if (msg.data) {
      memacct::heap_sub(memacct::HeapUse::Net, msg.len);
      msg.data.reset();
    }
    return static_cast<int64_t>(n);
  }
}

bool PacketSock::cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<PacketSock*>(ctx);
  IrqSave lock;
  if (self->wait_ != t) {
    return false;
  }
  self->wait_ = nullptr;
  self->wait_proc_ = nullptr;
  return true;
}

uint16_t PacketSock::poll(uint16_t events) const {
  uint16_t re = 0;
  IrqSave lock;
  if ((events & DAVEOS_POLLIN) != 0 && !inbox_.empty()) {
    re |= DAVEOS_POLLIN;
  }
  if ((events & DAVEOS_POLLOUT) != 0) {
    re |= DAVEOS_POLLOUT;
  }
  return re;
}

void PacketSock::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.add(&w);
}

void PacketSock::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.remove(&w);
}
#endif  // DAVEOS_CONFIG_SERVICES

uint32_t PacketSock::mode() const { return VFS_S_IFSOCK | 0600; }
