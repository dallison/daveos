#pragma once

/*
 * Userspace side of kernel/abi/service_protocol.h.
 *
 * A driver receives its endpoint on kEndpointFd from the supervisor and runs
 * a next() / reply() loop. next() returning null means the endpoint was
 * revoked and the driver should exit. The supervisor chooses the transport;
 * a driver does not need to know which it has. On Subspace, requests are read
 * and replies built in the shared channel slots.
 */

#include "proto/service.phaser.h"
#include "service_admin.h"
#include "subspace.h"
#include "net_service.h"

#include <errno.h>
#include <memory>
#include <new>
#include <optional>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

namespace daveos::service {

using Request = davesvc::phaser::ServiceRequest;
using Reply = davesvc::phaser::ServiceReply;

/* The driver's end of an endpoint. Does not own the endpoint fd. */
class Endpoint {
 public:
  explicit Endpoint(int fd) : fd_(fd) {
    DaveosServiceAttach a{};
    if (fd_result(syscall(SYS_ioctl, fd,
                          static_cast<long>(DAVEOS_SERVICE_IOC_ATTACH), &a)) <
        0) {
      return;
    }
    message_max_ = a.message_max;
    instance_ = a.instance;
    if (a.transport == DAVEOS_SERVICE_TRANSPORT_PIPE) {
      pipe_in_.reset(new (std::nothrow) uint8_t[message_max_]);
      pipe_out_.reset(new (std::nothrow) uint8_t[message_max_]);
      ok_ = pipe_in_ && pipe_out_;
      return;
    }
    doorbell_ = a.doorbell_fd;
    const SubspacePrivateChannel in = channel(a.requests);
    const SubspacePrivateChannel out = channel(a.replies);
    has_requests_ = subspace_attach_subscriber(&in, &requests_);
    has_replies_ = subspace_attach_publisher(&out, &replies_);
    ok_ = has_requests_ && has_replies_;
    /* NET endpoints also carry the builtin Ethernet bridge. */
    if (a.rx_frames.ccb_fd >= 0) {
      const SubspacePrivateChannel rx = channel(a.rx_frames);
      rx_pub_.reset(new (std::nothrow) SubspacePublisher);
      has_rx_ = rx_pub_ && subspace_attach_publisher(&rx, rx_pub_.get());
      ok_ = ok_ && has_rx_;
    }
    if (a.tx_frames.ccb_fd >= 0) {
      const SubspacePrivateChannel tx = channel(a.tx_frames);
      tx_sub_.reset(new (std::nothrow) SubspaceSubscriber);
      has_tx_ = tx_sub_ && subspace_attach_subscriber(&tx, tx_sub_.get());
      ok_ = ok_ && has_tx_;
    }
  }
  ~Endpoint() {
    request_.reset();
    if (has_requests_) {
      subspace_subscriber_close(&requests_);
    }
    if (has_replies_) {
      subspace_publisher_close(&replies_);
    }
    if (has_rx_ && rx_pub_) {
      subspace_publisher_close(rx_pub_.get());
    }
    if (has_tx_ && tx_sub_) {
      subspace_subscriber_close(tx_sub_.get());
    }
    if (doorbell_ >= 0) {
      close(doorbell_);
    }
  }
  Endpoint(const Endpoint&) = delete;
  Endpoint& operator=(const Endpoint&) = delete;

  [[nodiscard]] bool ok() const { return ok_; }
  /* The endpoint descriptor; for ioctls beyond attach and stats. */
  [[nodiscard]] int fd() const { return fd_; }
  [[nodiscard]] uint32_t instance() const { return instance_; }
  [[nodiscard]] bool is_pipe() const { return pipe_in_ != nullptr; }
  /* Largest read or write payload. */
  [[nodiscard]] size_t payload_max() const { return message_max_ - kHead; }

  /* Hold back up to |n| replies while more requests are queued, so that one
   * doorbell finishes them all. A pipe sends each reply at once. */
  void set_batch(int n) { batch_ = n; }

  /* The next request if one is queued, else null. Valid until the next call
   * to try_next() or next(), which gives its slot back. */
  [[nodiscard]] const Request* try_next() {
    if (is_pipe()) {
      pollfd p{fd_, POLLIN, 0};
      return poll(&p, 1, 0) == 1 && (p.revents & POLLIN) != 0 ? read_pipe()
                                                             : nullptr;
    }
    if (request_) {
      request_.reset();
      freed_++;
    }
    SubspaceMessage msg{};
    if (!ok() || !subspace_read_message(&requests_, &msg, /*wait=*/false)) {
      return nullptr;
    }
    return parse(static_cast<const uint8_t*>(msg.buffer), msg.length);
  }

  /* Wait for the next request. Null once the endpoint is revoked. */
  [[nodiscard]] const Request* next() {
    if (is_pipe()) {
      return read_pipe();
    }
    while (ok()) {
      if (const Request* r = try_next()) {
        return r;
      }
      /* The kernel may hold notices that did not fit; see doorbell_fd. */
      if (unrung_ > 0 || freed_ >= requests_.num_slots) {
        if (!ring()) {
          return nullptr;
        }
        continue;
      }
      /* Revocation wakes us once. A doorbell that worked since the last wake
       * shows it has not happened yet, which saves asking. */
      if (!alive_) {
        pollfd p{fd_, 0, 0};
        if (poll(&p, 1, 0) != 0) {
          return nullptr;
        }
      }
      uint64_t count;
      if (read(requests_.poll_fd, &count, sizeof(count)) < 0 &&
          errno != EINTR) {
        return nullptr;
      }
      alive_ = false;
    }
    return nullptr;
  }

  /* Data of the write request that next() returned: payload_size() bytes. */
  [[nodiscard]] const uint8_t* payload() const { return payload_; }

  /* |status| is 0 or -errno. |fill| sets the reply's body. Unless replies are
   * batched, the caller has the result when this returns; it may have gone,
   * which is not an error. False when the endpoint is revoked. */
  template <class Fill>
  bool reply(const Request& req, int status, Fill&& fill) {
    return send(req.generation(), req.request_id(), status, fill);
  }
  bool reply(const Request& req, int status) {
    return reply(req, status, [](Reply&) {});
  }
  bool reply_written(const Request& req, uint32_t count) {
    return reply(req, 0, [count](Reply& msg) {
      msg.mutable_written()->set_count(count);
    });
  }
  /* Answer a read with |len| bytes, which |write| stores where it is told. */
  template <class Write>
  bool reply_data(const Request& req, size_t len, Write&& write) {
    return build(req.generation(), req.request_id(), 0, [](Reply&) {}, len,
                 write);
  }
  template <class Fill, class Write>
  bool reply_with_data(const Request& req, Fill&& fill, size_t len,
                       Write&& write) {
    return build(req.generation(), req.request_id(), 0, fill, len, write);
  }

  /* A cancelled read must not consume stream bytes or a datagram, even
   * an empty one. Use a synchronous doorbell instead of batching. */
  template <class Fill, class Write>
  bool reply_socket_data(const Request& req, Fill&& fill, size_t len,
                      Write&& write, bool& delivered) {
    delivered = false;
    if (is_pipe()) return false;
    return build(req.generation(), req.request_id(), 0, fill, len, write,
                 &delivered);
  }

  template <class Fill>
  bool commit_socket(uint64_t generation, uint64_t id, Fill&& fill, bool& delivered) {
    delivered = false;
    return !is_pipe() && build(generation, id, 0, fill, 0, [](uint8_t*) {}, &delivered);
  }

  template <class Fill>
  bool send(uint64_t generation, uint64_t request_id, int status,
            Fill&& fill) {
    return build(generation, request_id, status, fill, 0, [](uint8_t*) {});
  }

  /* Report that |object_id| may have become readable, acceptable or closed.
   * Callers that were told EAGAIN, or are polling it, then ask again. */
  bool object_ready(uint64_t generation, uint64_t object_id) {
    return send(generation, /*request_id=*/0, 0, [object_id](Reply& msg) {
      msg.mutable_sock_ready()->set_object_id(object_id);
    });
  }

  /* Tell the kernel to take what has been published. */
  bool ring() {
    if (is_pipe()) {
      return true;
    }
    const uint64_t one = 1;
    alive_ = write(doorbell_, &one, sizeof(one)) == sizeof(one);
    freed_ = 0;
    unrung_ = 0;
    return alive_;
  }

  [[nodiscard]] DaveosServiceStats stats() const {
    DaveosServiceStats s{};
    (void)syscall(SYS_ioctl, fd_, static_cast<long>(DAVEOS_SERVICE_IOC_STATS),
                  &s);
    return s;
  }

  /* For tests that break the protocol. */
  bool send_raw(const void* bytes, size_t len) {
    if (is_pipe()) {
      return write(fd_, bytes, len) == static_cast<ssize_t>(len);
    }
    SubspacePublisherSlot slot{};
    if (!subspace_get_message_buffer(&replies_, 0, &slot)) {
      return false;
    }
    memcpy(slot.buffer, bytes, len);
    return subspace_publish_message(&replies_, len) != 0 && ring();
  }
  SubspaceSubscriber& raw_requests() { return requests_; }
  SubspacePublisher& raw_replies() { return replies_; }

  [[nodiscard]] bool has_bridge() const { return has_rx_ && has_tx_; }
  [[nodiscard]] SubspacePublisher& rx_publisher() { return *rx_pub_; }
  [[nodiscard]] SubspaceSubscriber& tx_subscriber() { return *tx_sub_; }
  /* Wake the kernel to drain outbound frames immediately. */
  bool ring_doorbell() {
    const uint64_t one = 1;
    return doorbell_ >= 0 && write(doorbell_, &one, sizeof(one)) == sizeof(one);
  }

 private:
  static constexpr size_t kHead = DAVEOS_SERVICE_PAYLOAD_OFFSET;

  static SubspacePrivateChannel channel(const DaveosServiceChannel& c) {
    return {c.ccb_fd,    c.buffer_fd, c.trigger_fd,
            c.num_slots, c.slot_size, c.user_id};
  }

  const Request* parse(const uint8_t* bytes, size_t len) {
    payload_ = bytes + kHead;
    request_.emplace(Request::CreateReadonly(bytes, len < kHead ? len : kHead));
    return &*request_;
  }

  const Request* read_pipe() {
    request_.reset();
    for (;;) {
      const ssize_t n = read(fd_, pipe_in_.get(), message_max_);
      if (n > 0) {
        return parse(pipe_in_.get(), static_cast<size_t>(n));
      }
      if (n == 0 || errno != EINTR) {
        return nullptr;
      }
    }
  }

  bool allocation_error(uint64_t generation, uint64_t request_id) {
    return send(generation, request_id, -ENOMEM, [](Reply&) {});
  }

  template <class Fill, class Write>
  bool build(uint64_t generation, uint64_t request_id, int status, Fill&& fill,
             size_t payload_len, Write&& write_payload, bool* delivered = nullptr) {
    if (!ok() || payload_len > payload_max()) {
      return false;
    }
    uint8_t* out = pipe_out_.get();
    if (!is_pipe()) {
      SubspacePublisherSlot slot{};
      if (!subspace_get_message_buffer(&replies_, 0, &slot)) {
        return false;
      }
      out = static_cast<uint8_t*>(slot.buffer);
    }
    auto created = Reply::TryCreateMutable(out, kHead);
    if (!created.ok()) {
      if (!is_pipe()) {
        subspace_cancel_publish(&replies_);
      }
      return false;
    }
    Reply msg = std::move(*created);
    msg.set_version(DAVEOS_SERVICE_VERSION);
    msg.set_generation(generation);
    msg.set_request_id(request_id);
    msg.set_status(status);
    if (payload_len != 0) {
      msg.set_payload_size(static_cast<uint32_t>(payload_len));
      write_payload(out + kHead);
    }
    fill(msg);
    if (msg.AllocationFailed()) {
      // The body didn't fit. Answer with just the original request id and
      // an error instead of publishing an invalid buffer or losing the RPC.
      if (!is_pipe()) {
        subspace_cancel_publish(&replies_);
      }
      return status != -ENOMEM && allocation_error(generation, request_id);
    }
    msg.Finalize();
    const size_t len = payload_len != 0 ? kHead + payload_len : msg.Size();
    if (is_pipe()) {
      return write(fd_, out, len) == static_cast<ssize_t>(len);
    }
    if (subspace_publish_message(&replies_, len) == 0) {
      return false;
    }
    if (delivered) {
      const long rc = syscall(SYS_ioctl, fd_,
                              static_cast<long>(DAVEOS_SERVICE_IOC_NET_DELIVER),
                              request_id);
      *delivered = rc == 1;
      alive_ = rc >= 0;
      freed_ = unrung_ = 0;
      return alive_;
    }
    return ++unrung_ < batch_ || ring();
  }

  int fd_;
  uint32_t instance_ = 0;
  int doorbell_ = -1;
  size_t message_max_ = kHead;
  bool ok_ = false;
  bool has_requests_ = false;
  bool has_replies_ = false;
  bool alive_ = false;
  int batch_ = 1;
  int unrung_ = 0; /* replies published since the last doorbell */
  int freed_ = 0;  /* request slots given back since the last doorbell */
  const uint8_t* payload_ = nullptr;
  std::optional<Request> request_;
  /* Pipe transport. */
  std::unique_ptr<uint8_t[]> pipe_in_;
  std::unique_ptr<uint8_t[]> pipe_out_;
  /* Subspace transport. */
  SubspaceSubscriber requests_;
  SubspacePublisher replies_;
  std::unique_ptr<SubspacePublisher> rx_pub_;
  std::unique_ptr<SubspaceSubscriber> tx_sub_;
  bool has_rx_ = false;
  bool has_tx_ = false;
};

}  // namespace daveos::service
