#pragma once

/*
 * Private service endpoints for drivers that run as user processes.
 *
 * Requests and replies are Phaser messages on two PrivateChannels. The
 * driver can write both channels at any time, so the request table stays in
 * the kernel: a reply only names a request, it never describes one, and it
 * is copied out of its slot before it is parsed. Requests are built in
 * kernel memory for the same reason, because a Phaser buffer holds its own
 * allocator state.
 *
 * A caller blocked in ioctl is parked with IoBlock, so nothing on its kernel
 * stack has to be unwound if it is killed. Each request is finished exactly
 * once, by whichever of reply, cancel, timeout, or service death removes it
 * from the table under lock_.
 */

#include "kref.h"
#include "kresult.h"
#include "mutex.h"
#include "proto/service.phaser.h"
#include "service_protocol.h"
#include "subspace/private_channel.h"

#include <cstddef>
#include <cstdint>
#include <memory>

class Process;
struct Thread;

/* One open file on a service device. Allocated at open so that the final
 * close never needs memory to report the release. */
struct ServiceObject {
  uint64_t id = 0;
  ServiceObject* next = nullptr;
};

/* Translates one ioctl to and from its Phaser messages. */
struct ServiceIoctl {
  uint32_t request;
  uint32_t in_len;
  uint32_t out_len;
  /* |in| holds in_len bytes copied from the caller. */
  void (*encode)(const void* in, davesvc::phaser::ServiceRequest& msg);
  /* Fill out_len bytes. False when |msg| does not answer this ioctl. Null
   * when the ioctl returns no data. */
  bool (*decode)(const davesvc::phaser::ServiceReply& msg, void* out);
};

class ServiceEndpoint {
 public:
  /* Channel slots exceed kMaxRequests, which leaves room for notices. */
  static constexpr size_t kMaxRequests = 32;
  /* Open files plus releases the service has not taken. Bounds what callers
   * can queue against a driver that has stopped reading. */
  static constexpr size_t kMaxObjects = 1024;
  static constexpr size_t kMaxArg = 128;
  static constexpr uint32_t kTimeoutTicks = 500; /* 5 s at SCHED_HZ */

  [[nodiscard]] static KRefPtr<ServiceEndpoint> create(uint64_t generation);

  void ref() { ref_++; }
  void put() {
    if (--ref_ == 0) {
      delete this;
    }
  }

  [[nodiscard]] bool dead() const { return dead_; }

  /*
   * Send an ioctl and park the caller; returns IoBlock on success. |op| must
   * be static. A successful reply's data goes to |user_out|. Again when the
   * request table or the channel is full.
   */
  [[nodiscard]] KResult<int64_t> submit(uint64_t object_id,
                                        const ServiceIoctl& op, const void* in,
                                        uintptr_t user_out);
  /* Record a new open file. Nomem, or Again at the limit. Does not sleep. */
  [[nodiscard]] KResult<std::unique_ptr<ServiceObject>> add_object(uint64_t id);
  /* Final close of an object. Takes ownership. */
  void release(ServiceObject* object);

  /* Doorbell: finish the calls whose replies have been published, and queue
   * any notices that were waiting for a free slot. False once dead. */
  [[nodiscard]] bool drain_replies();

  /* Fail every caller with EIO, refuse new ones and wake the service, which
   * then sees POLLHUP. Safe to call more than once. */
  void shutdown();

  [[nodiscard]] const subspace::PrivateChannel& requests() const {
    return requests_;
  }
  [[nodiscard]] const subspace::PrivateChannel& replies() const {
    return replies_;
  }
  [[nodiscard]] const DaveosServiceStats& stats() const { return stats_; }

 private:
  enum class State : uint8_t {
    Free,
    Pending,
    CancelNotice, /* caller gone; the slot is reused once CANCEL is queued */
  };
  struct Request {
    State state = State::Free;
    uint64_t id = 0;
    uint64_t object_id = 0;
    const ServiceIoctl* op = nullptr;
    Thread* thread = nullptr;
    Process* proc = nullptr;
    uintptr_t user_out = 0;
  };

  explicit ServiceEndpoint(uint64_t generation) : generation_(generation) {}
  ~ServiceEndpoint();
  friend class KRefPtr<ServiceEndpoint>;

  static bool cancel_io(Thread* t, void* ctx, int64_t* partial_out);
  /* Caller holds lock_ and drops one endpoint reference afterwards. */
  void finish_locked(Request& r, int64_t result, State next);
  void flush_notices_locked();
  /* Build a request with |fill| and publish it. */
  template <class Fill>
  [[nodiscard]] KStatus send_locked(uint64_t request_id, uint64_t object_id,
                                    Fill&& fill);
  /* True when a call was finished. */
  [[nodiscard]] bool complete_locked(char* wire, size_t len);

  Mutex lock_;
  subspace::PrivateChannel requests_;
  subspace::PrivateChannel replies_;
  const uint64_t generation_;
  uint64_t next_request_ = 1;
  Request table_[kMaxRequests]{};
  ServiceObject* released_ = nullptr;
  size_t objects_ = 0;
  DaveosServiceStats stats_{};
  bool dead_ = false;
  int ref_ = 1;
};

/* DAVEOS_SYS_SERVICE_BIND. Returns the binding fd. */
[[nodiscard]] KResult<int> service_bind(uint32_t service_class, uint32_t flags);
