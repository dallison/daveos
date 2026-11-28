#include "subspace/pubsub.h"

#include "device.h"
#include "eventfd.h"
#include "file.h"
#include "subspace/channel.h"
#include "subspace/channel_ops.h"
#include "subspace/shm_file.h"
#include "thread.h"

#include <cstring>

namespace subspace {

namespace {

EventFd* file_efd(const KRefPtr<File>& f) {
  if (!f) {
    return nullptr;
  }
  Device* d = f->device();
  return d != nullptr ? d->as_eventfd() : nullptr;
}

void wake_efd(const KRefPtr<File>& f) {
  if (EventFd* e = file_efd(f); e != nullptr) {
    (void)e->try_add(1);
  }
}

EventFd* user_poll_efd(Channel* ch, int id, bool is_publisher) {
  if (ch == nullptr) {
    return nullptr;
  }
  if (is_publisher) {
    for (auto& u : ch->pubs) {
      if (u.id == id) {
        return file_efd(u.poll);
      }
    }
  } else {
    for (auto& u : ch->subs) {
      if (u.id == id) {
        return file_efd(u.poll);
      }
    }
  }
  return nullptr;
}

KStatus wait_peer(EventFd* efd) {
  if (efd == nullptr) {
    thread_yield();
    return kok();
  }
  if (auto st = efd->wait_read(); !st) {
    if (st.error() == KError::Again) {
      thread_yield();
      return kok();
    }
    return kerr(st.error());
  }
  return kok();
}

/* Multi-page SHM view for channel_ops. */
struct ShmMem {
  Vnode* vn = nullptr;

  void* ptr(size_t offset, size_t len) const {
    return shm_kptr(vn, offset, len);
  }
  bool write(size_t offset, const void* src, size_t len) const {
    return shm_kwrite(vn, offset, src, len).has_value();
  }
  bool read(size_t offset, void* dst, size_t len) const {
    return shm_kread(vn, offset, dst, len).has_value();
  }
};

}  // namespace

KResult<uint64_t> Publisher::publish(const void* data, size_t len) {
  if (!valid() || data == nullptr || !channel_->ccb.vnode ||
      !channel_->buffer.vnode) {
    return kerr_t<uint64_t>(KError::Inval);
  }

  ShmMem ccb_mem{channel_->ccb.vnode.get()};
  ShmMem buf_mem{channel_->buffer.vnode.get()};
  KError wait_err = KError::Ok;
  bool give_up = false;

  auto wait_slot = [&]() -> bool {
    if (!reliable_) {
      give_up = true;
      return false;
    }
    if (auto st = wait_peer(user_poll_efd(channel_, publisher_id_, true));
        !st) {
      wait_err = st.error();
      give_up = true;
      return false;
    }
    return true;
  };
  auto wake_subs = [&]() {
    for (auto& sub : channel_->subs) {
      wake_efd(sub.trigger);
    }
  };

  ops::PublishResult pr =
      ops::publish(ccb_mem, buf_mem, data, len, wait_slot, wake_subs);
  if (!pr.ok) {
    if (wait_err != KError::Ok) {
      return kerr_t<uint64_t>(wait_err);
    }
    if (give_up && !reliable_) {
      return kerr_t<uint64_t>(KError::Again);
    }
    if (pr.error != nullptr &&
        (std::strcmp(pr.error, "message too large") == 0 ||
         std::strcmp(pr.error, "bad ccb") == 0)) {
      return kerr_t<uint64_t>(KError::Inval);
    }
    return kerr_t<uint64_t>(KError::Fault);
  }

  channel_->total_messages++;
  channel_->total_bytes += len;
  if (static_cast<int64_t>(len) > channel_->max_message_size) {
    channel_->max_message_size = static_cast<int64_t>(len);
  }
  return pr.ordinal;
}

KResult<size_t> Subscriber::read(void* out, size_t cap, bool wait) {
  if (channel_ == nullptr || out == nullptr || subscriber_id_ < 0) {
    return kerr_t<size_t>(KError::Inval);
  }
  if (subscriber_id_ >= kDaveOsMaxSlotOwners) {
    return kerr_t<size_t>(KError::Inval);
  }

  /* Subscriber-first: wait until a publisher allocates the CCB. */
  for (;;) {
    if (channel_->ccb.vnode && channel_->buffer.vnode) {
      break;
    }
    if (!wait) {
      return kerr_t<size_t>(KError::Again);
    }
    if (auto st = wait_peer(user_poll_efd(channel_, subscriber_id_, false));
        !st) {
      return kerr_t<size_t>(st.error());
    }
  }

  ShmMem ccb_mem{channel_->ccb.vnode.get()};
  ShmMem buf_mem{channel_->buffer.vnode.get()};
  KError wait_err = KError::Ok;
  bool give_up = false;

  auto wait_msg = [&]() -> bool {
    if (!wait) {
      give_up = true;
      return false;
    }
    if (auto st = wait_peer(user_poll_efd(channel_, subscriber_id_, false));
        !st) {
      wait_err = st.error();
      give_up = true;
      return false;
    }
    return true;
  };

  ops::ReadResult rr =
      ops::read_next(ccb_mem, buf_mem, subscriber_id_, out, cap, wait_msg);
  if (!rr.ok) {
    if (wait_err != KError::Ok) {
      return kerr_t<size_t>(wait_err);
    }
    if (give_up) {
      return kerr_t<size_t>(KError::Again);
    }
    return kerr_t<size_t>(KError::Fault);
  }
  if (rr.retired) {
    for (auto& pub : channel_->pubs) {
      if (pub.reliable) {
        wake_efd(pub.trigger);
      }
    }
  }
  return rr.length;
}

}  // namespace subspace
