#include "netlink.h"

#include "irqsave.h"
#include "poll.h"
#include "process.h"
#include "sched.h"
#include "uaccess.h"
#include "vfs.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <utility>

namespace {

// All operations require IrqSave. Entries borrow the socket until its
// destructor unregisters it; a lookup must not escape the critical section.
class PortTable {
 public:
  [[nodiscard]] NlSock* find(uint32_t port) const {
    for (auto* socket : sockets_) {
      if (socket && socket->port() == port) return socket;
    }
    return nullptr;
  }

  [[nodiscard]] KResult<uint32_t> bind(NlSock& socket, uint32_t port) {
    if (port && find(port)) return kerr_t<uint32_t>(KError::Exist);
    for (auto& entry : sockets_) {
      if (entry) continue;
      // With a free slot there are fewer occupied ports than slots.
      if (!port) {
        do {
          if (++last_ == 0) ++last_;  // Port zero belongs to the kernel.
        } while (find(last_));
        port = last_;
      }
      entry = &socket;
      return port;
    }
    return kerr_t<uint32_t>(KError::Nomem);
  }

  void remove(NlSock& socket) {
    for (auto& entry : sockets_) {
      if (entry == &socket) {
        entry = nullptr;
        return;
      }
    }
  }

 private:
  std::array<NlSock*, 32> sockets_{};
  uint32_t last_ = 0;
};

// Kernel startup does not run global constructors.
constinit PortTable ports{};

}  // namespace

std::unique_ptr<NlSock> NlSock::create(int protocol) {
  if (protocol != DAVEOS_NETLINK_ROUTE) return {};
  return std::unique_ptr<NlSock>(new (std::nothrow) NlSock());
}

NlSock::~NlSock() {
  IrqSave lock;
  ports.remove(*this);
  complete_wait_locked(-1);
  pollers_.wake_all();
}

KStatus NlSock::bind_port(uint32_t port, uint32_t groups) {
  IrqSave lock;
  if (local_.port) return kerr(KError::Inval);
  auto assigned = ports.bind(*this, port);
  if (!assigned) return kerr(assigned.error());
  local_ = {*assigned, groups};
  return kok();
}

KStatus NlSock::ensure_bound() {
  if (local_.port) return kok();
  return bind_port(0, 0);
}

KStatus NlSock::connect_port(uint32_t port, uint32_t groups) {
  if (auto st = ensure_bound(); !st) return st;
  peer_ = NlAddr{port, groups};
  return kok();
}

KStatus NlSock::local(NlAddr& out) {
  if (auto st = ensure_bound(); !st) return st;
  out = local_;
  return kok();
}

KStatus NlSock::peer(NlAddr& out) {
  if (!peer_) return kerr(KError::Inval);
  out = *peer_;
  return kok();
}

void NlSock::complete_wait_locked(int64_t result) {
  auto* waiter = std::exchange(wait_, nullptr);
  if (!waiter) return;
  thread_complete_io(*waiter, result);
  if (waiter->state == THREAD_WAITING) scheduler.wake(*waiter);
}

bool NlSock::enqueue_locked(uint32_t src_port, std::unique_ptr<uint8_t[]> data,
                            uint32_t len) {
  if (!inbox_.try_emplace_back(src_port, std::move(data), len)) return false;
  pollers_.wake_all();
  complete_wait_locked(0);
  return true;
}

KResult<int64_t> NlSock::send_kbuf(std::span<const uint8_t> data,
                                   const NlAddr* dest) {
  if (data.size() > DAVEOS_NL_REQ_MAX) return kerr_t<int64_t>(KError::Inval);
  if (data.empty()) return int64_t{0};
  if (auto st = ensure_bound(); !st) return kerr_t<int64_t>(st.error());
  if (dest && !dest->port && dest->groups) return kerr_t<int64_t>(KError::Inval);

  const uint32_t target = dest ? dest->port : (peer_ ? peer_->port : 0);
  if (!target) {
    if (auto st = deliver_kernel(data); !st) return kerr_t<int64_t>(st.error());
  } else {
    auto copy = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[data.size()]);
    if (!copy) return kerr_t<int64_t>(KError::Nomem);
    std::memcpy(copy.get(), data.data(), data.size());
    IrqSave lock;
    auto* receiver = ports.find(target);
    if (!receiver) return kerr_t<int64_t>(KError::NotFound);
    if (!receiver->enqueue_locked(port(), std::move(copy), data.size())) {
      return kerr_t<int64_t>(KError::Nomem);
    }
  }
  return static_cast<int64_t>(data.size());
}

KResult<int64_t> NlSock::send_user(uintptr_t user_buf, size_t len,
                                   const NlAddr* dest) {
  if (len > DAVEOS_NL_REQ_MAX) return kerr_t<int64_t>(KError::Inval);
  uint8_t stack[DAVEOS_NL_REQ_MAX];
  if (len && !UAccess::copyin(stack, user_buf, len)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return send_kbuf({stack, len}, dest);
}

KResult<NlSock::Dgram> NlSock::dequeue(bool may_wait) {
  for (;;) {
    {
      IrqSave lock;
      if (!inbox_.empty()) {
        auto msg = std::move(inbox_.front());
        inbox_.erase(inbox_.begin());
        return msg;
      }
      if (!may_wait || wait_ || io_nonblock_now() || !scheduler.current ||
          !Process::current) {
        return kerr_t<Dgram>(KError::Again);
      }
      wait_ = scheduler.current;
      thread_arm_io_cancel(*wait_, &NlSock::cancel_wait_io, this);
      wait_->state = THREAD_WAITING;
    }
    const auto result = thread_wait_io();
    if (result == -DAVEOS_EINTR) return kerr_t<Dgram>(KError::Intr);
    if (result < 0) return kerr_t<Dgram>(KError::Inval);
  }
}

KResult<int64_t> NlSock::recv_kbuf(std::span<uint8_t> buf, NlAddr& src) {
  auto msg = dequeue(false);
  if (!msg) return kerr_t<int64_t>(msg.error());
  const size_t n = std::min<size_t>(msg->len, buf.size());
  if (n) std::memcpy(buf.data(), msg->data.get(), n);
  src = {msg->src_port, 0};
  return static_cast<int64_t>(n);
}

KResult<int64_t> NlSock::recv_user(uintptr_t user_buf, size_t len, NlAddr* src) {
  auto msg = dequeue(true);
  if (!msg) return kerr_t<int64_t>(msg.error());
  const size_t n = std::min<size_t>(msg->len, len);
  if (n && !UAccess::copyout(user_buf, msg->data.get(), n)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (src) *src = {msg->src_port, 0};
  return static_cast<int64_t>(n);
}

bool NlSock::cancel_wait_io(Thread* t, void* ctx, int64_t*) {
  auto* self = static_cast<NlSock*>(ctx);
  IrqSave lock;
  if (self->wait_ != t) return false;
  self->wait_ = nullptr;
  return true;
}

KResult<int64_t> NlSock::read(uintptr_t user_buf, size_t len) {
  return recv_user(user_buf, len, nullptr);
}

KResult<int64_t> NlSock::write(uintptr_t user_buf, size_t len) {
  return send_user(user_buf, len, nullptr);
}

uint16_t NlSock::poll(uint16_t events) const {
  IrqSave lock;
  return events & (DAVEOS_POLLOUT | (inbox_.empty() ? 0 : DAVEOS_POLLIN));
}

void NlSock::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.add(&w);
}

void NlSock::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.remove(&w);
}

uint32_t NlSock::mode() const { return VFS_S_IFSOCK | 0600; }
