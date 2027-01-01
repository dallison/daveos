#include "subspace/service_endpoint.h"

#include "cgroup.h"
#include "dev/service_wifi.h"
#include "dev/usb_peer.h"
#if DAVEOS_CONFIG_USB_XHCI
#include "dev/service_xhci.h"
#endif
#include "file.h"
#include "irqsave.h"
#include "phaser/runtime/wireformat.h"
#include "process.h"
#include "net_service.h"
#include "thread.h"
#include "uaccess.h"

#include <cstring>
#include <new>

namespace {

using davesvc::phaser::ServiceReply;
using davesvc::phaser::ServiceRequest;
using subspace::PrivateChannel;

constexpr size_t kWireMax = DAVEOS_SERVICE_PAYLOAD_OFFSET;
constexpr size_t kBounceSize = 16384;

static_assert(ServiceEndpoint::kMaxRequests < PrivateChannel::kSlots);

/* Only TCP has a protocol timeout distinct from the RPC watchdog. */
int64_t caller_result(int32_t status, bool ioctl, bool tcp) {
  if (status == 0) {
    return 0;
  }
  if (status > 0 || status < -133 || status == -DAVEOS_EINTR ||
      (!tcp && status == -DAVEOS_ETIMEDOUT)) {
    return -DAVEOS_EIO;
  }
  /* The ioctl syscall reports an invalid request as ENOTTY. A parked caller
   * bypasses that translation, so do it here. */
  return ioctl && status == -DAVEOS_EINVAL ? -DAVEOS_ENOTTY : status;
}

}  // namespace

KRefPtr<ServiceEndpoint> ServiceEndpoint::create(
    uint64_t generation, uint32_t transport, size_t max_payload,
    const HwGrantManifest& grants, uint32_t service_class, uint32_t instance) {
  const size_t message_max = kWireMax + max_payload;
  auto ep = KRefPtr<ServiceEndpoint>::adopt(
      new (std::nothrow) ServiceEndpoint(generation, message_max, grants));
  if (!ep) {
    return {};
  }
  ep->service_class_ = service_class;
  ep->instance_ = instance;
  if ((ep->is_nic() || service_class == DAVEOS_SERVICE_CLASS_NET) &&
      transport != DAVEOS_SERVICE_TRANSPORT_SUBSPACE) {
    return {};
  }
  const auto slot_size = static_cast<int64_t>(message_max);
  if (transport == DAVEOS_SERVICE_TRANSPORT_PIPE) {
    auto pipe = Pipe::create_socket(PIPE_CAP_MAX, /*reliable=*/true,
                                    /*packet=*/true);
    if (!pipe || !pipe->reshape(PrivateChannel::kSlots, slot_size)) {
      return {};
    }
    if (max_payload != 0) {
      ep->bounce_.reset(new (std::nothrow) uint8_t[kBounceSize]);
      if (!ep->bounce_) {
        return {};
      }
    }
    pipe->attach_reader();
    pipe->attach_writer();
    ep->pipe_ = std::move(pipe);
  } else if (!ep->requests_.create("service.requests", slot_size) ||
             !ep->replies_.create("service.replies", slot_size)) {
    return {};
  }
  if (ep->has_frames()) {
    constexpr int64_t kNetSlotSize =
        subspace::AlignedSlotSize(DAVEOS_NET_FRAME_MAX + sizeof(DaveosNetFrame));
    if (!ep->rx_frames_.create("service.net.rx", kNetSlotSize) ||
        !ep->tx_frames_.create("service.net.tx", kNetSlotSize)) {
      return {};
    }
  }
  return ep;
}

bool ServiceEndpoint::nic_activate(const char* name, uint32_t kind) {
  MutexGuard g(lock_);
  if (nic_active_ || dead_) {
    return false;
  }
  std::memset(nic_name_, 0, sizeof(nic_name_));
  std::strncpy(nic_name_, name, sizeof(nic_name_) - 1);
  nic_kind_ = kind;
  nic_active_ = true;
  return true;
}

bool ServiceEndpoint::nic_deactivate() {
  MutexGuard g(lock_);
  if (!nic_active_) {
    return false;
  }
  nic_active_ = false;
  return true;
}

ServiceEndpoint::~ServiceEndpoint() {
  while (released_ != nullptr) {
    ServiceObject* next = released_->next;
    delete released_;
    released_ = next;
  }
}

void ServiceObject::unlink() {
  IrqSave lock;
  if (live_link == nullptr) {
    return;
  }
  *live_link = live_next;
  if (live_next != nullptr) {
    live_next->live_link = live_link;
  }
  live_next = nullptr;
  live_link = nullptr;
}

void ServiceEndpoint::wake_objects(uint64_t id, bool all) {
  IrqSave lock;
  /* The id comes from the driver, so do not rely on it being unique. */
  for (ServiceObject* o = live_; o != nullptr; o = o->live_next) {
    if (all || o->id == id) {
      o->pollers.wake_all();
    }
  }
}

void ServiceEndpoint::finish_locked(Request& r, int64_t result, State next) {
  Thread* t = r.thread;
  r.state = next;
  r.thread = nullptr;
  r.proc = nullptr;
  r.user_out = 0;
  r.kernel_out = nullptr;
  r.rx_kbuf = nullptr;
  r.mount_source = nullptr;
  /* A driver can itself report ETIMEDOUT (e.g. a TCP retransmit limit).
   * This is a completed reply, not the scheduler expiring the RPC. */
  t->io_timed = 0;
  thread_complete_io(*t, result);
  scheduler.wake(*t);
}

template <class Fill>
KStatus ServiceEndpoint::send_locked(uint64_t request_id, uint64_t object_id,
                                     uintptr_t payload, size_t payload_len,
                                     Fill&& fill, bool payload_is_kernel) {
  /* Cleared because the driver sees all of it, padding included. */
  alignas(8) char wire[kWireMax];
  std::memset(wire, 0, sizeof(wire));
  auto created = ServiceRequest::TryCreateMutable(wire, sizeof(wire));
  if (!created.ok()) {
    return kerr(KError::Nomem);
  }
  ServiceRequest msg = std::move(*created);
  msg.set_version(DAVEOS_SERVICE_VERSION);
  msg.set_generation(generation_);
  msg.set_request_id(request_id);
  msg.set_object_id(object_id);
  if (payload_len != 0) {
    msg.set_payload_size(static_cast<uint32_t>(payload_len));
  }
  fill(msg);
  /* Nested messages and strings allocate after TryCreateMutable. Publishing
   * a failed buffer loses the request id and strands the caller until timeout. */
  if (msg.AllocationFailed()) {
    return kerr(KError::Nomem);
  }
  msg.Finalize();
  const size_t head = payload_len != 0 ? sizeof(wire) : msg.Size();
  return pipe_ ? pipe_->try_write_message(wire, head, payload, payload_len,
                                          payload_is_kernel)
               : requests_.publish(wire, head, payload, payload_len,
                                   payload_is_kernel);
}

void ServiceEndpoint::flush_notices_locked() {
  if (dead_) {
    return;
  }
  for (Request& r : table_) {
    if (r.state != State::CancelNotice) {
      continue;
    }
    if (!send_locked(0, r.object_id, 0, 0, [&r](ServiceRequest& msg) {
          msg.mutable_cancel()->set_request_id(r.id);
        })) {
      return;
    }
    r.state = State::Free;
  }
  while (released_ != nullptr) {
    if (!send_locked(0, released_->id, 0, 0, [](ServiceRequest& msg) {
          msg.mutable_release()->set_reserved(0);
        })) {
      return;
    }
    ServiceObject* next = released_->next;
    delete released_;
    released_ = next;
    objects_--;
  }
}

KResult<std::unique_ptr<ServiceObject>> ServiceEndpoint::add_object(
    uint64_t id) {
  if (objects_ >= kMaxObjects) {
    return kerr_t<std::unique_ptr<ServiceObject>>(KError::Again);
  }
  std::unique_ptr<ServiceObject> object(new (std::nothrow) ServiceObject());
  if (!object) {
    return kerr_t<std::unique_ptr<ServiceObject>>(KError::Nomem);
  }
  object->id = id;
  objects_++;
  IrqSave lock;
  object->live_next = live_;
  object->live_link = &live_;
  if (live_ != nullptr) {
    live_->live_link = &object->live_next;
  }
  live_ = object.get();
  return object;
}

KResult<int64_t> ServiceEndpoint::submit(uint64_t object_id,
                                         const ServiceIoctl& op, const void* in,
                                         uintptr_t user_out) {
  Request call;
  call.object_id = object_id;
  call.op = &op;
  call.user_out = user_out;
  return start(call, 0, 0, [&](ServiceRequest& msg) { op.encode(in, msg); });
}

KResult<int64_t> ServiceEndpoint::submit_kernel(
    uint64_t object_id, const ServiceIoctl& op, const void* in,
    void* kernel_out, const void* tx_kbuf, size_t tx_len,
    uintptr_t rx_user_buf, size_t rx_max, void* rx_kbuf) {
  const size_t max = message_max_ - kWireMax;
  if (tx_len > max) {
    tx_len = max;
  }
  if (rx_max > max) {
    rx_max = max;
  }
  Request call;
  call.object_id = object_id;
  call.op = &op;
  call.kernel_out = kernel_out;
  call.user_out = rx_user_buf;
  call.rx_kbuf = rx_kbuf;
  call.len = rx_max;
  call.payload_is_kernel = tx_kbuf != nullptr && tx_len != 0;
  call.hold_on_signal =
      is_net() && (tx_len != 0 || rx_max != 0 || rx_kbuf != nullptr);
  return start(call, reinterpret_cast<uintptr_t>(tx_kbuf), tx_len,
               [&](ServiceRequest& msg) { op.encode(in, msg); });
}

KResult<int64_t> ServiceEndpoint::submit_user_payload(
    uint64_t object_id, const ServiceIoctl& op, const void* in,
    void* kernel_out, uintptr_t user, size_t len) {
  if (len > message_max_ - kWireMax) return kerr_t<int64_t>(KError::Inval);
  Request call;
  call.object_id = object_id;
  call.op = &op;
  call.kernel_out = kernel_out;
  return start(call, user, len, [&](ServiceRequest& msg) { op.encode(in, msg); });
}

KResult<int64_t> ServiceEndpoint::submit_mount(uint64_t object_id,
    const ServiceIoctl& op, File& source, uint32_t* root_id) {
  Request call;
  call.object_id = object_id;
  call.op = &op;
  call.kernel_out = root_id;
  call.mount_source = &source;
  return start(call, 0, 0, [&](ServiceRequest& msg) { op.encode(nullptr, msg); });
}

KResult<uint64_t> ServiceEndpoint::volume_io_token(uint64_t object_id,
                                                   uint64_t request_id) {
  MutexGuard g(lock_);
  for (const auto& r : table_) {
    if (r.state == State::Pending && r.id == request_id && r.object_id == object_id)
      return CgroupCtl::io_token(r.proc);
  }
  return kerr_t<uint64_t>(KError::NotFound);
}

KResult<int> ServiceEndpoint::claim_mount_fd(uint64_t request_id) {
  KRefPtr<File> source;
  {
    MutexGuard g(lock_);
    for (Request& r : table_) {
      if (r.state == State::Pending && r.id == request_id && r.mount_source) {
        // A timeout can drop the caller's reference as soon as we unlock.
        source = KRefPtr<File>::share(r.mount_source);
        r.mount_source = nullptr;
        break;
      }
    }
  }
  if (!source) {
    return kerr_t<int>(KError::NotFound);
  }
  return Process::current->fds.share_file(source.get(), /*cloexec=*/true);
}

KResult<int64_t> ServiceEndpoint::transfer(uint64_t object_id, bool write,
                                           uintptr_t user, size_t len) {
  const size_t max = message_max_ - kWireMax;
  Request call;
  call.object_id = object_id;
  call.kind = write ? Kind::Write : Kind::Read;
  call.len = len < max ? len : max;
  call.hold_on_signal = is_net();
  if (write) {
    return start(call, user, call.len, [](ServiceRequest& msg) {
      msg.mutable_write()->set_reserved(0);
    });
  }
  call.user_out = user;
  return start(call, 0, 0, [&call](ServiceRequest& msg) {
    msg.mutable_read()->set_size(static_cast<uint32_t>(call.len));
  });
}

template <class Fill>
KResult<int64_t> ServiceEndpoint::start(const Request& call, uintptr_t payload,
                                        size_t payload_len, Fill&& fill) {
  Thread* self = scheduler.current;
  Process* proc = Process::current;
  if (self == nullptr || proc == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  MutexGuard g(lock_);
  if (dead_) {
    return kerr_t<int64_t>(KError::Io);
  }
  flush_notices_locked();
  // WLAN_JOIN is a single blocking association, including a 15 s handshake.
  const bool joining = is_nic() && service_wifi_slot(instance_);
  Request* slot = nullptr;
  for (Request& r : table_) {
    if (joining && r.state == State::Pending)
      return kerr_t<int64_t>(KError::Busy);
    if (!slot && r.state == State::Free) slot = &r;
    if (slot && !joining) break;
  }
  if (slot == nullptr) {
    capacity_waiters_ = is_net();
    return kerr_t<int64_t>(KError::Again);
  }

  const uint64_t id = next_request_;
  if (auto st = send_locked(
          id, call.object_id, payload, payload_len,
          [&](ServiceRequest& msg) {
            auto* caller = msg.mutable_caller();
            caller->set_pid(proc->id);
            caller->set_uid(proc->euid());
            caller->set_gid(proc->egid());
            fill(msg);
          },
          call.payload_is_kernel);
      !st) {
    if (st.error() == KError::Again && is_net()) capacity_waiters_ = true;
    return kerr_t<int64_t>(st.error());
  }
  next_request_++;

  /* The service can already be running, but its reply needs lock_. Nothing
   * below may sleep once the thread state changes. */
  *slot = call;
  slot->state = State::Pending;
  slot->id = id;
  slot->thread = self;
  slot->proc = proc;
  /* The cancel hook gets a bare pointer. This reference keeps it valid until
   * the request leaves the table, even if the device is closed first. */
  ref();
  thread_arm_io_cancel(*self, &ServiceEndpoint::cancel_io, this);
  self->io_timed = 1;
  /* A scheduler timeout leaves the cancel hook armed for the waiter. */
  self->io_timeout_result = -DAVEOS_ETIMEDOUT;
  scheduler.sleep_current(joining ? 6 * kTimeoutTicks : kTimeoutTicks);
  return kerr_t<int64_t>(KError::IoBlock);
}

bool ServiceEndpoint::cancel_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<ServiceEndpoint*>(ctx);
  /* Outlives the guard, so the last put() cannot free a held mutex. */
  auto pin = KRefPtr<ServiceEndpoint>::share(self);
  bool cancelled = false;
  {
    MutexGuard g(self->lock_);
    for (Request& r : self->table_) {
      if (r.state != State::Pending || r.thread != t) {
        continue;
      }
      /* netd may already have sent or consumed the bytes. Dropping the
       * reply and returning EINTR makes the caller retry a write, or lose
       * a read. Exit, timeout, and a dead service still cancel. */
      if (r.hold_on_signal && !self->dead_ && t->io_cancel_force == 0 &&
          (t->uflags & THREAD_UF_EXIT_REQ) == 0) {
        return false;
      }
      r.state = self->dead_ ? State::Free : State::CancelNotice;
      r.thread = nullptr;
      r.proc = nullptr;
      r.user_out = 0;
      r.kernel_out = nullptr;
      r.rx_kbuf = nullptr;
      r.mount_source = nullptr;
      cancelled = true;
      break;
    }
    self->flush_notices_locked();
    if (cancelled && self->capacity_waiters_) {
      self->capacity_waiters_ = false;
      self->wake_objects(0, true);
    }
  }
  if (cancelled) {
    self->put();
  }
  return cancelled;
}

void ServiceEndpoint::release(ServiceObject* object) {
  object->unlink();
  MutexGuard g(lock_);
  if (object->id == 0) {  // Unused reservation for accept.
    --objects_;
    delete object;
    return;
  }
  if (dead_) {
    delete object;
    return;
  }
  object->next = released_;
  released_ = object;
  flush_notices_locked();
}

KStatus ServiceEndpoint::copy_payload(const Request& r, const Payload& payload,
                                      size_t len) {
  if (r.rx_kbuf != nullptr) {
    if (payload.shared != nullptr) {
      std::memcpy(r.rx_kbuf, payload.shared, len);
      return kok();
    }
    return UAccess::copyin(r.rx_kbuf, payload.user, len);
  }
  if (payload.shared != nullptr) {
    return UAccess::copyout_process(r.proc, r.user_out, payload.shared, len);
  }
  for (size_t done = 0; done < len;) {
    const size_t n = len - done < kBounceSize ? len - done : kBounceSize;
    if (auto st = UAccess::copyin(bounce_.get(), payload.user + done, n); !st) {
      return st;
    }
    if (auto st = UAccess::copyout_process(r.proc, r.user_out + done,
                                           bounce_.get(), n);
        !st) {
      return st;
    }
    done += n;
  }
  return kok();
}

bool ServiceEndpoint::complete_locked(const char* wire, size_t len,
                                      const Payload& payload, Delivery* receipt) {
  /* What is checked here stays true, because |wire| is private. The header
   * check does not compare full_size with the bytes received, and the field
   * accessors rely on it for their bounds. */
  if (!::phaser::internal::IsStructurallyValidPhaser(
          absl::Span<const char>(wire, len)) ||
      reinterpret_cast<const ::phaser::PayloadBuffer*>(wire)->full_size > len) {
    stats_.malformed++;
    return false;
  }
  const ServiceReply msg = ServiceReply::CreateReadonly(wire, len);
  if (msg.version() != DAVEOS_SERVICE_VERSION) {
    stats_.malformed++;
    return false;
  }
  if (msg.generation() == generation_ && msg.request_id() == 0 &&
      msg.has_sock_ready()) {
    wake_objects(msg.sock_ready().object_id(), /*all=*/false);
    return false;
  }
  Request* hit = nullptr;
  if (msg.generation() == generation_) {
    const uint64_t id = msg.request_id();
    for (Request& r : table_) {
      if (r.state == State::Pending && r.id == id) {
        hit = &r;
        break;
      }
    }
  }
  if (hit == nullptr) {
    /* Cancelled, timed out, already answered, or another generation. */
    stats_.stale++;
    return false;
  }

  const int32_t status = msg.status();
  const size_t data = msg.payload_size();
  const bool is_ioctl = hit->kind == Kind::Ioctl;
  int64_t result = caller_result(status, is_ioctl && hit->op->request != 0, is_net());
  alignas(8) uint8_t out[kMaxArg] = {};
  const bool decodes = is_ioctl && status == 0 && hit->op->decode != nullptr;
  bool valid;
  if (decodes) {
    if (hit->len != 0) {
      /* Kernel-decoded ioctl that also returns a user payload (e.g. recvfrom). */
      result = static_cast<int64_t>(data);
      valid = data <= hit->len && data <= payload.size &&
              hit->op->decode(msg, out);
    } else {
      valid = data == 0 && hit->op->decode(msg, out);
    }
  } else if (status == 0 && hit->kind == Kind::Write) {
    result = msg.has_written() ? int64_t{msg.written().count()} : -1;
    valid = data == 0 && result >= 0 && result <= static_cast<int64_t>(hit->len);
  } else if (status == 0 && hit->kind == Kind::Read) {
    result = static_cast<int64_t>(data);
    valid = msg.body_case() == 0 && data <= hit->len && data <= payload.size;
  } else {
    valid = data == 0 && msg.body_case() == 0;
  }
  if (!valid || (status == 0 && hit->mount_source != nullptr)) {
    stats_.malformed++;
    result = -DAVEOS_EIO;
  } else {
    stats_.completed++;
    /* lock_ stays held so that a caller being killed waits in cancel_io
     * until these copies have left its address space. */
    bool copy_ok = true;
    if (decodes && hit->op->out_len != 0) {
      if (hit->kernel_out != nullptr) {
        std::memcpy(hit->kernel_out, out, hit->op->out_len);
      } else {
        copy_ok = static_cast<bool>(UAccess::copyout_process(
            hit->proc, hit->user_out, out, hit->op->out_len));
      }
    }
    if (copy_ok && data != 0) {
      copy_ok = static_cast<bool>(copy_payload(*hit, payload, data));
    }
    if (!copy_ok) {
      result = -DAVEOS_EFAULT;
    } else if (receipt && receipt->request_id == hit->id && status == 0) {
      // A successful zero-byte UDP receive also consumes one datagram.
      // The same lock excludes cancel_io until finish_locked disarms it.
      receipt->copied = true;
    }
  }
  finish_locked(*hit, result, State::Free);
  return true;
}

bool ServiceEndpoint::drain_replies(Delivery* receipt) {
  if (pipe_) {
    return false;
  }
  auto pin = KRefPtr<ServiceEndpoint>::share(this);
  size_t finished = 0;
  {
    MutexGuard g(lock_);
    if (dead_) {
      return false;
    }
    /* One pass over a full channel covers everything published before the
     * doorbell. A driver that keeps publishing can not hold us here. */
    bool freed = false;
    for (int n = 0; n < PrivateChannel::kSlots; n++) {
      PrivateChannel::Message msg;
      const auto taken = replies_.take(&msg);
      if (taken == PrivateChannel::Taken::Empty) {
        break;
      }
      freed = true;
      if (taken == PrivateChannel::Taken::Corrupt) {
        stats_.corrupt++;
        continue;
      }
      alignas(8) char wire[kWireMax];
      const size_t head = msg.size < kWireMax ? msg.size : kWireMax;
      std::memcpy(wire, msg.data, head);
      if (complete_locked(wire, head,
                          {msg.data + head, 0, msg.size - head}, receipt)) {
        finished++;
      }
      replies_.release(msg);
    }
    if (freed) {
      replies_.wake();
    }
    /* The driver has probably released request slots as well. */
    flush_notices_locked();
    // A failed poll submission doesn't tell netd which socket to wake.
    // Retry on the next doorbell, including a slots-only notification.
    if (capacity_waiters_) {
      capacity_waiters_ = false;
      wake_objects(0, true);
    }
  }
  while (finished-- > 0) {
    put(); /* the request's reference */
  }
  return true;
}

KResult<int64_t> ServiceEndpoint::receive(uintptr_t user_buf, size_t len) {
  if (!pipe_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len < message_max_) {
    return kerr_t<int64_t>(KError::Inval); /* it would lose the tail */
  }
  {
    MutexGuard g(lock_);
    flush_notices_locked();
  }
  return pipe_->read(user_buf, len);
}

KResult<int64_t> ServiceEndpoint::reply(uintptr_t user_buf, size_t len) {
  if (!pipe_ || len > message_max_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  alignas(8) char wire[kWireMax];
  const size_t head = len < kWireMax ? len : kWireMax;
  if (!UAccess::copyin(wire, user_buf, head)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  auto pin = KRefPtr<ServiceEndpoint>::share(this);
  bool finished = false;
  {
    MutexGuard g(lock_);
    if (dead_) {
      return kerr_t<int64_t>(KError::Io);
    }
    finished = complete_locked(wire, head, {nullptr, user_buf + head, len - head});
  }
  if (finished) {
    put(); /* the request's reference */
  }
  return static_cast<int64_t>(len);
}

void ServiceEndpoint::set_driver_shutdown_hook(void (*hook)(ServiceEndpoint*)) {
  MutexGuard g(lock_);
  if (!dead_) {
    driver_hook_ = hook;
  }
}

void ServiceEndpoint::shutdown() {
  auto pin = KRefPtr<ServiceEndpoint>::share(this);
  if (is_nic() || UsbPeer::member(service_class_)) {
    // The last driver close and a supervisor rebind can race. A dead
    // endpoint isn't necessarily finished resetting its hardware yet.
    MutexGuard guard(driver_shutdown_lock_);
    shutdown_once();
  } else {
    shutdown_once();
  }
}

void ServiceEndpoint::shutdown_once() {
  void (*driver_hook)(ServiceEndpoint*) = nullptr;
  size_t finished = 0;
  {
    MutexGuard g(lock_);
    if (dead_) {
      return;
    }
    dead_ = true;
    driver_hook = driver_hook_;
    driver_hook_ = nullptr;
    for (Request& r : table_) {
      if (r.state == State::Pending) {
        finish_locked(r, -DAVEOS_EIO, State::Free);
        finished++;
      }
      r.state = State::Free;
    }
  }
  UsbPeer::offline(*this);
#if DAVEOS_CONFIG_USB_XHCI
  if (service_class_ == DAVEOS_SERVICE_CLASS_USB_XHCI) service_xhci_shutdown(this);
#endif
  if (driver_hook != nullptr) {
    driver_hook(this);
  }
  wake_objects(0, /*all=*/true); /* they find the endpoint dead */
  if (pipe_) {
    pipe_->detach_writer(); /* end-of-file for the driver */
  } else {
    requests_.wake();
  }
  if (has_frames()) {
    rx_frames_.wake();
    tx_frames_.wake();
  }
  /* No frames in or out from here on. */
  if (nic_active_ && nic_hook_ != nullptr) {
    nic_hook_(this);
  }
  if (!grants_.revoke() && is_nic()) {
    /* Grant pools are separate from synchronous SDIO lease pins. */
    printf("service: NIC DMA did not stop, keeping its buffers pinned\n");
  }
  while (finished-- > 0) {
    put();
  }
}
