#pragma once

/*
 * Userspace side of kernel/abi/service_protocol.h.
 *
 * A driver receives its endpoint on kEndpointFd from the supervisor and runs
 * a next() / reply() loop. next() returning null means the endpoint was
 * revoked and the driver should exit. Requests are read, and replies built,
 * in the shared channel slots.
 */

#include "proto/service.phaser.h"
#include "service_admin.h"
#include "subspace.h"

#include <errno.h>
#include <optional>
#include <poll.h>
#include <stdint.h>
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
    doorbell_ = a.doorbell_fd;
    const SubspacePrivateChannel in = channel(a.requests);
    const SubspacePrivateChannel out = channel(a.replies);
    has_requests_ = subspace_attach_subscriber(&in, &requests_);
    has_replies_ = subspace_attach_publisher(&out, &replies_);
  }
  ~Endpoint() {
    request_.reset();
    if (has_requests_) {
      subspace_subscriber_close(&requests_);
    }
    if (has_replies_) {
      subspace_publisher_close(&replies_);
    }
    if (doorbell_ >= 0) {
      close(doorbell_);
    }
  }
  Endpoint(const Endpoint&) = delete;
  Endpoint& operator=(const Endpoint&) = delete;

  [[nodiscard]] bool ok() const { return has_requests_ && has_replies_; }

  /* The next request if one is queued, else null. Valid until the next call
   * to try_next() or next(), which gives its slot back. */
  [[nodiscard]] const Request* try_next() {
    if (request_) {
      request_.reset();
      freed_++;
    }
    SubspaceMessage msg{};
    if (!ok() || !subspace_read_message(&requests_, &msg, /*wait=*/false)) {
      return nullptr;
    }
    request_.emplace(Request::CreateReadonly(msg.buffer, msg.length));
    return &*request_;
  }

  /* Wait for the next request. Null once the endpoint is revoked. */
  [[nodiscard]] const Request* next() {
    while (ok()) {
      if (const Request* r = try_next()) {
        return r;
      }
      /* The kernel may hold notices that did not fit; see doorbell_fd. */
      if (freed_ >= requests_.num_slots) {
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

  /* |status| is 0 or -errno. |fill| sets the reply's body. The caller has the
   * result when this returns; it may have gone, which is not an error. False
   * when the endpoint is revoked. */
  template <class Fill>
  bool reply(const Request& req, int status, Fill&& fill) {
    return send(req.generation(), req.request_id(), status, fill);
  }
  bool reply(const Request& req, int status) {
    return reply(req, status, [](Reply&) {});
  }

  template <class Fill>
  bool send(uint64_t generation, uint64_t request_id, int status,
            Fill&& fill) {
    SubspacePublisherSlot slot{};
    if (!ok() || !subspace_get_message_buffer(&replies_, 0, &slot)) {
      return false;
    }
    auto created = Reply::TryCreateMutable(slot.buffer, slot.capacity);
    if (!created.ok()) {
      subspace_cancel_publish(&replies_);
      return false;
    }
    Reply msg = std::move(*created);
    msg.set_version(DAVEOS_SERVICE_VERSION);
    msg.set_generation(generation);
    msg.set_request_id(request_id);
    msg.set_status(status);
    fill(msg);
    msg.Finalize();
    return subspace_publish_message(&replies_, msg.Size()) != 0 && ring();
  }

  /* Tell the kernel to take what has been published. */
  bool ring() {
    const uint64_t one = 1;
    alive_ = write(doorbell_, &one, sizeof(one)) == sizeof(one);
    freed_ = 0;
    return alive_;
  }

  [[nodiscard]] DaveosServiceStats stats() const {
    DaveosServiceStats s{};
    (void)syscall(SYS_ioctl, fd_, static_cast<long>(DAVEOS_SERVICE_IOC_STATS),
                  &s);
    return s;
  }

  /* For tests that break the protocol. */
  SubspaceSubscriber& raw_requests() { return requests_; }
  SubspacePublisher& raw_replies() { return replies_; }

 private:
  static SubspacePrivateChannel channel(const DaveosServiceChannel& c) {
    return {c.ccb_fd,    c.buffer_fd, c.trigger_fd,
            c.num_slots, c.slot_size, c.user_id};
  }

  int fd_;
  int doorbell_ = -1;
  bool has_requests_ = false;
  bool has_replies_ = false;
  bool alive_ = false;
  int freed_ = 0; /* request slots given back since the last doorbell */
  std::optional<Request> request_;
  SubspaceSubscriber requests_;
  SubspacePublisher replies_;
};

}  // namespace daveos::service
