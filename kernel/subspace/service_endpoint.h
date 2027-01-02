#pragma once

/*
 * Private service endpoints for drivers that run as user processes.
 *
 * Requests and replies are Phaser messages on two PrivateChannels, or on a
 * Pipe and write(2). The request table is the same for both and stays in the
 * kernel: a reply only names a request, it never describes one, and it is
 * copied to private memory before it is parsed. Requests are built in kernel
 * memory because a shared Phaser buffer would expose its allocator state.
 * Read and write data is not parsed, so it is copied directly between the
 * caller and the slot. A pipe needs a second copy on the driver's side.
 *
 * A caller blocked in ioctl is parked with IoBlock, so nothing on its kernel
 * stack has to be unwound if it is killed. Each request is finished exactly
 * once, by whichever of reply, cancel, timeout, or service death removes it
 * from the table under lock_.
 */

#include "kref.h"
#include "dev/hw_grant.h"
#include "kresult.h"
#include "mutex.h"
#include "pipe.h"
#include "poll_wait.h"
#include "proto/service.phaser.h"
#include "service_protocol.h"
#include "subspace/private_channel.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

class File;
class Process;
struct Thread;

/* One open file on a service device. Allocated at open so that the final
 * close never needs memory to report the release. */
struct ServiceObject {
  ServiceObject() = default;
  ~ServiceObject() { unlink(); }
  ServiceObject(const ServiceObject&) = delete;
  ServiceObject& operator=(const ServiceObject&) = delete;

  void unlink();

  uint64_t id = 0;
  ServiceObject* next = nullptr;
  /* Threads waiting for the service to report this object ready. */
  PollWaitQueue pollers;
  /* The endpoint's list of open objects. */
  ServiceObject* live_next = nullptr;
  ServiceObject** live_link = nullptr;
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
  static constexpr size_t kMaxArg = 320;
  static constexpr uint32_t kTimeoutTicks = 500; /* 5 s at SCHED_HZ */

  [[nodiscard]] static KRefPtr<ServiceEndpoint> create(
      uint64_t generation, uint32_t transport, size_t max_payload,
      const HwGrantManifest& grants = {}, uint32_t service_class = 0,
      uint32_t instance = 0);

  void ref() { ref_.fetch_add(1, std::memory_order_relaxed); }
  void put() {
    if (ref_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

  [[nodiscard]] bool dead() const { return dead_; }
  [[nodiscard]] uint32_t service_class() const { return service_class_; }
  [[nodiscard]] uint32_t instance() const { return instance_; }

  /*
   * Send an ioctl and park the caller; returns IoBlock on success. |op| must
   * be static. A successful reply's data goes to |user_out|. Again when the
   * request table or the channel is full.
   */
  [[nodiscard]] KResult<int64_t> submit(uint64_t object_id,
                                        const ServiceIoctl& op, const void* in,
                                        uintptr_t user_out);
  /* Kernel-buffer variant of submit: decoded reply goes to |kernel_out|.
   * Optional |tx_kbuf|/|tx_len| appends a kernel payload to the request, and
   * |rx_user_buf|/|rx_max| receives a reply payload into user memory (returning
   * the payload byte count as the result). A non-null |rx_kbuf| selects a
   * kernel destination instead, valid until completion or cancellation. */
  [[nodiscard]] KResult<int64_t> submit_kernel(
      uint64_t object_id, const ServiceIoctl& op, const void* in,
      void* kernel_out, const void* tx_kbuf = nullptr, size_t tx_len = 0,
      uintptr_t rx_user_buf = 0, size_t rx_max = 0, void* rx_kbuf = nullptr);
  // As with submit_kernel, but copy the outgoing data directly from EL0.
  [[nodiscard]] KResult<int64_t> submit_user_payload(
      uint64_t object_id, const ServiceIoctl& op, const void* in,
      void* kernel_out, uintptr_t user, size_t len);
  /* The mounting thread pins |source| until this request finishes. */
  [[nodiscard]] KResult<int64_t> submit_mount(uint64_t object_id,
      const ServiceIoctl& op, File& source, uint32_t* root_id);
  [[nodiscard]] KResult<int> claim_mount_fd(uint64_t request_id);
  [[nodiscard]] KResult<uint64_t> volume_io_token(uint64_t object_id,
                                                  uint64_t request_id);
  /* read(2) or write(2) of at most |max_payload| bytes at |user|. Returns
   * IoBlock on success; the call then ends with the byte count. */
  [[nodiscard]] KResult<int64_t> transfer(uint64_t object_id, bool write,
                                          uintptr_t user, size_t len);
  /* Record a new open file. Nomem, or Again at the limit. Does not sleep. */
  [[nodiscard]] KResult<std::unique_ptr<ServiceObject>> add_object(uint64_t id);
  /* Final close of an object. Takes ownership. */
  void release(ServiceObject* object);

  /* Doorbell: finish the calls whose replies have been published, and queue
   * any notices that were waiting for a free slot. False once dead. */
  struct Delivery {
    uint64_t request_id;
    bool copied = false;
  };
  [[nodiscard]] bool drain_replies(Delivery* receipt = nullptr);

  /* Pipe transport, called by the driver: next request, and one reply. */
  [[nodiscard]] KResult<int64_t> receive(uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> reply(uintptr_t user_buf, size_t len);

  /* Fail every caller with EIO, refuse new ones and wake the service, which
   * then sees POLLHUP. Safe to call more than once. */
  void shutdown();

  /* One driver hook per endpoint. Register before publishing driver state;
   * registration after death is ignored, so recheck dead() if racing shutdown.
   * The first shutdown calls the hook outside lock_, after marking the
   * endpoint dead and before revoking grants. It pins the endpoint for the
   * call; the hook must release any driver-owned references, not that pin. */
  void set_driver_shutdown_hook(void (*hook)(ServiceEndpoint*));

  [[nodiscard]] const subspace::PrivateChannel& requests() const {
    return requests_;
  }
  [[nodiscard]] const subspace::PrivateChannel& replies() const {
    return replies_;
  }
  /* Null unless the transport is a pipe. */
  [[nodiscard]] Pipe* pipe() const { return pipe_.get(); }
  [[nodiscard]] size_t message_max() const { return message_max_; }
  [[nodiscard]] uint64_t generation() const { return generation_; }
  [[nodiscard]] const DaveosServiceStats& stats() const { return stats_; }
  [[nodiscard]] HwGrantSet& grants() { return grants_; }

  /* NETNIC owns DMA grants. Only NET has builtin bridge channels. */
  [[nodiscard]] bool is_nic() const {
    return service_class_ == DAVEOS_SERVICE_CLASS_NETNIC;
  }
  [[nodiscard]] bool is_net() const {
    return service_class_ == DAVEOS_SERVICE_CLASS_NET;
  }
  [[nodiscard]] bool has_frames() const { return is_net(); }
  /* NIC-specific shutdown unregisters the NetDevice. */
  using NicShutdownHook = void (*)(ServiceEndpoint*);
  void set_nic_shutdown_hook(NicShutdownHook hook) { nic_hook_ = hook; }
  [[nodiscard]] subspace::PrivateChannel& rx_frames() { return rx_frames_; }
  [[nodiscard]] subspace::PrivateChannel& tx_frames() { return tx_frames_; }
  [[nodiscard]] bool nic_active() const { return nic_active_; }
  [[nodiscard]] uint32_t nic_kind() const { return nic_kind_; }
  [[nodiscard]] const char* nic_name() const { return nic_name_; }
  /* Record an announced NIC. False when one is already active, or the
   * endpoint is shut down and would never remove it. */
  bool nic_activate(const char* name, uint32_t kind);
  /* Clear the announcement. True when one was active (hook already ran or
   * is about to, exactly once across activate/shutdown either way). */
  bool nic_deactivate();

 private:
  enum class State : uint8_t {
    Free,
    Pending,
    CancelNotice, /* caller gone; the slot is reused once CANCEL is queued */
  };
  enum class Kind : uint8_t { Ioctl, Read, Write };
  struct Request {
    State state = State::Free;
    uint64_t id = 0;
    uint64_t object_id = 0;
    Kind kind = Kind::Ioctl;
    const ServiceIoctl* op = nullptr; /* Ioctl only */
    size_t len = 0;                   /* Read and Write: bytes asked for */
    Thread* thread = nullptr;
    Process* proc = nullptr;
    uintptr_t user_out = 0;
    void* kernel_out = nullptr;
    void* rx_kbuf = nullptr;
    File* mount_source = nullptr;
    bool payload_is_kernel = false;
    /* A net socket read or write may already have moved bytes. A signal
     * waits for the reply instead of dropping it and reporting EINTR. */
    bool hold_on_signal = false;
  };

  /* Where a reply's data is: in its slot, or in the driver writing it. */
  struct Payload {
    const uint8_t* shared = nullptr;
    uintptr_t user = 0;
    size_t size = 0;
  };

  ServiceEndpoint(uint64_t generation, size_t message_max,
                  const HwGrantManifest& grants)
      : generation_(generation), message_max_(message_max), grants_(grants) {}
  ~ServiceEndpoint();
  friend class KRefPtr<ServiceEndpoint>;

  static bool cancel_io(Thread* t, void* ctx, int64_t* partial_out);
  /* Caller holds lock_ and drops one endpoint reference afterwards. */
  void finish_locked(Request& r, int64_t result, State next);
  /* Wake the threads waiting on object |id|, or on every object. */
  void wake_objects(uint64_t id, bool all);
  void flush_notices_locked();
  /* Build a request with |fill| and send it, followed by |payload_len| bytes
   * from the current process. */
  template <class Fill>
  [[nodiscard]] KStatus send_locked(uint64_t request_id, uint64_t object_id,
                                    uintptr_t payload, size_t payload_len,
                                    Fill&& fill, bool payload_is_kernel = false);
  /* Send |call| for the current thread and park it. */
  template <class Fill>
  [[nodiscard]] KResult<int64_t> start(const Request& call, uintptr_t payload,
                                       size_t payload_len, Fill&& fill);
  /* |wire| is a private copy of the message. True when a call finished. */
  [[nodiscard]] bool complete_locked(const char* wire, size_t len,
                                     const Payload& payload,
                                     Delivery* receipt = nullptr);
  [[nodiscard]] KStatus copy_payload(const Request& r, const Payload& payload,
                                     size_t len);

  void shutdown_once();
  Mutex driver_shutdown_lock_;
  Mutex lock_;
  subspace::PrivateChannel requests_;
  subspace::PrivateChannel replies_;
  subspace::PrivateChannel rx_frames_;
  subspace::PrivateChannel tx_frames_;
  void (*driver_hook_)(ServiceEndpoint*) = nullptr;
  NicShutdownHook nic_hook_ = nullptr;
  char nic_name_[16]{};
  uint32_t nic_kind_ = 0;
  uint32_t service_class_ = 0;
  uint32_t instance_ = 0;
  bool nic_active_ = false;
  KRefPtr<Pipe> pipe_;
  std::unique_ptr<uint8_t[]> bounce_; /* pipe payloads, a piece at a time */
  const uint64_t generation_;
  const size_t message_max_;
  uint64_t next_request_ = 1;
  Request table_[kMaxRequests]{};
  bool capacity_waiters_ = false;
  ServiceObject* released_ = nullptr;
  ServiceObject* live_ = nullptr;
  size_t objects_ = 0;
  DaveosServiceStats stats_{};
  HwGrantSet grants_;
  bool dead_ = false;
  /* Atomic: the timer-driven NIC drain shares the endpoint from IRQ. */
  std::atomic<int> ref_{1};
};

/* DAVEOS_SYS_SERVICE_BIND. Returns the binding fd. */
[[nodiscard]] KResult<int> service_bind(uint32_t service_class,
                                        uint32_t transport);
