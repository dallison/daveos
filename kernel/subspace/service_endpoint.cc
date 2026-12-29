#include "subspace/service_endpoint.h"

#include "phaser/runtime/wireformat.h"
#include "process.h"
#include "thread.h"
#include "uaccess.h"

#include <cstring>
#include <new>

namespace {

using davesvc::phaser::ServiceReply;
using davesvc::phaser::ServiceRequest;
using subspace::PrivateChannel;

constexpr size_t kWireMax = static_cast<size_t>(PrivateChannel::kSlotSize);

static_assert(ServiceEndpoint::kMaxRequests < PrivateChannel::kSlots);

/* A service may only return errors a driver could. ETIMEDOUT is the kernel's
 * own marker (see submit), and out-of-range values are internal markers. */
int64_t caller_result(int32_t status) {
  if (status == 0) {
    return 0;
  }
  if (status > 0 || status < -133 || status == -DAVEOS_ETIMEDOUT ||
      status == -DAVEOS_EINTR) {
    return -DAVEOS_EIO;
  }
  /* The ioctl syscall reports an invalid request as ENOTTY. A parked caller
   * bypasses that translation, so do it here. */
  return status == -DAVEOS_EINVAL ? -DAVEOS_ENOTTY : status;
}

}  // namespace

KRefPtr<ServiceEndpoint> ServiceEndpoint::create(uint64_t generation) {
  auto ep = KRefPtr<ServiceEndpoint>::adopt(new (std::nothrow)
                                                ServiceEndpoint(generation));
  if (!ep || !ep->requests_.create("service.requests") ||
      !ep->replies_.create("service.replies")) {
    return {};
  }
  return ep;
}

ServiceEndpoint::~ServiceEndpoint() {
  while (released_ != nullptr) {
    ServiceObject* next = released_->next;
    delete released_;
    released_ = next;
  }
}

void ServiceEndpoint::finish_locked(Request& r, int64_t result, State next) {
  Thread* t = r.thread;
  r.state = next;
  r.thread = nullptr;
  r.proc = nullptr;
  r.user_out = 0;
  thread_complete_io(*t, result);
  scheduler.wake(*t);
}

template <class Fill>
KStatus ServiceEndpoint::send_locked(uint64_t request_id, uint64_t object_id,
                                     Fill&& fill) {
  /* Cleared because the whole buffer, padding included, is published. */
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
  fill(msg);
  msg.Finalize();
  return requests_.publish(wire, msg.Size());
}

void ServiceEndpoint::flush_notices_locked() {
  if (dead_) {
    return;
  }
  for (Request& r : table_) {
    if (r.state != State::CancelNotice) {
      continue;
    }
    if (!send_locked(0, r.object_id, [&r](ServiceRequest& msg) {
          msg.mutable_cancel()->set_request_id(r.id);
        })) {
      return;
    }
    r.state = State::Free;
  }
  while (released_ != nullptr) {
    if (!send_locked(0, released_->id, [](ServiceRequest& msg) {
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
  return object;
}

KResult<int64_t> ServiceEndpoint::submit(uint64_t object_id,
                                         const ServiceIoctl& op, const void* in,
                                         uintptr_t user_out) {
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
  Request* slot = nullptr;
  for (Request& r : table_) {
    if (r.state == State::Free) {
      slot = &r;
      break;
    }
  }
  if (slot == nullptr) {
    return kerr_t<int64_t>(KError::Again);
  }

  const uint64_t id = next_request_;
  if (auto st = send_locked(id, object_id, [&](ServiceRequest& msg) {
        auto* caller = msg.mutable_caller();
        caller->set_pid(proc->id);
        caller->set_uid(proc->euid());
        caller->set_gid(proc->egid());
        op.encode(in, msg);
      });
      !st) {
    return kerr_t<int64_t>(st.error());
  }
  next_request_++;

  /* The service can already be running, but its reply needs lock_. Nothing
   * below may sleep once the thread state changes. */
  slot->state = State::Pending;
  slot->id = id;
  slot->object_id = object_id;
  slot->thread = self;
  slot->proc = proc;
  slot->user_out = user_out;
  slot->op = &op;
  /* The cancel hook gets a bare pointer. This reference keeps it valid until
   * the request leaves the table, even if the device is closed first. */
  ref();
  thread_arm_io_cancel(*self, &ServiceEndpoint::cancel_io, this);
  self->io_timed = 1;
  /* Distinct from every other result: a timeout leaves the cancel hook armed
   * so that the caller removes its own request after waking. */
  self->io_timeout_result = -DAVEOS_ETIMEDOUT;
  scheduler.sleep_current(kTimeoutTicks);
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
      r.state = self->dead_ ? State::Free : State::CancelNotice;
      r.thread = nullptr;
      r.proc = nullptr;
      r.user_out = 0;
      cancelled = true;
      break;
    }
    self->flush_notices_locked();
  }
  if (cancelled) {
    self->put();
  }
  return cancelled;
}

void ServiceEndpoint::release(ServiceObject* object) {
  MutexGuard g(lock_);
  if (dead_) {
    delete object;
    return;
  }
  object->next = released_;
  released_ = object;
  flush_notices_locked();
}

bool ServiceEndpoint::complete_locked(char* wire, size_t len) {
  /* |wire| is a private copy, so what is checked here stays true. The header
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
  int64_t result = caller_result(status);
  alignas(8) uint8_t out[kMaxArg] = {};
  const ServiceIoctl& op = *hit->op;
  const bool has_data = status == 0 && op.decode != nullptr;
  if (has_data ? !op.decode(msg, out) : msg.body_case() != 0) {
    stats_.malformed++;
    result = -DAVEOS_EIO;
  } else {
    stats_.completed++;
    /* lock_ stays held so that a caller being killed waits in cancel_io
     * until this copy has left its address space. */
    if (has_data && !UAccess::copyout_process(hit->proc, hit->user_out, out,
                                              op.out_len)) {
      result = -DAVEOS_EFAULT;
    }
  }
  finish_locked(*hit, result, State::Free);
  return true;
}

bool ServiceEndpoint::drain_replies() {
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
      alignas(8) char wire[kWireMax];
      size_t len = 0;
      const auto taken = replies_.take(wire, &len);
      if (taken == PrivateChannel::Taken::Empty) {
        break;
      }
      freed = true;
      if (taken == PrivateChannel::Taken::Corrupt) {
        stats_.corrupt++;
      } else if (complete_locked(wire, len)) {
        finished++;
      }
    }
    if (freed) {
      replies_.wake();
    }
    /* The driver has probably released request slots as well. */
    flush_notices_locked();
  }
  while (finished-- > 0) {
    put(); /* the request's reference */
  }
  return true;
}

void ServiceEndpoint::shutdown() {
  auto pin = KRefPtr<ServiceEndpoint>::share(this);
  size_t finished = 0;
  {
    MutexGuard g(lock_);
    if (dead_) {
      return;
    }
    dead_ = true;
    for (Request& r : table_) {
      if (r.state == State::Pending) {
        finish_locked(r, -DAVEOS_EIO, State::Free);
        finished++;
      }
      r.state = State::Free;
    }
  }
  requests_.wake();
  while (finished-- > 0) {
    put();
  }
}
