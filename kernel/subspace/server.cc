#include "subspace/server.h"

#include "irqsave.h"
#include "process.h"
#include "thread.h"

#include <stdio.h>

namespace subspace {

namespace {

constexpr uint32_t kStackSize = THREAD_KSTACK_SIZE;
uint8_t g_server_stack[kStackSize] __attribute__((aligned(16)));

int push_fd(std::vector<KRefPtr<File>>* fds, const KRefPtr<File>& f) {
  if (fds == nullptr || !f) {
    return -1;
  }
  int idx = static_cast<int>(fds->size());
  fds->push_back(f);
  return idx;
}

}  // namespace

Server::Server() { req_event_.set_scheduler(&sched_); }

Server& Server::instance() {
  static Server server;
  return server;
}

KStatus subspace_start() { return Server::instance().start(); }

KStatus Server::start() {
  if (started_) {
    return kok();
  }
  started_ = true;
  /* Priority above init (10) so the co20 loop is ready before EL0 RPCs. */
  if (auto st = ::scheduler.create("subspace", thread_entry, this, 8,
                                   g_server_stack, kStackSize);
      !st) {
    started_ = false;
    return kerr(st.error());
  }
  return kok();
}

void Server::thread_entry(void* arg) {
  auto* self = static_cast<Server*>(arg);
  if (auto st = self->channels_.init_scb(); !st) {
    printf("subspace: SCB allocate failed\n");
  }
  self->sched_.spawn(self->main_task());
  self->sched_.run();
  printf("subspace server exited\n");
  for (;;) {
    ::scheduler.delay(10000);
  }
}

Response Server::handle_request(const Request& req,
                                std::vector<KRefPtr<File>>* fds) {
  Response resp;
  fds->clear();

  switch (req.which) {
    case RequestKind::Init: {
      resp.which = ResponseKind::Init;
      resp.init.session_id = next_session_id_++;
      resp.init.user_id = 0;
      resp.init.group_id = 0;
      if (!channels_.scb_file()) {
        (void)channels_.init_scb();
      }
      auto scb = channels_.scb_file();
      if (!scb) {
        resp.init.error = "scb not ready";
        resp.init.scb_fd_index = -1;
      } else {
        resp.init.scb_fd_index = push_fd(fds, scb);
        if (resp.init.scb_fd_index < 0) {
          resp.init.error = "fd push failed";
        }
      }
      break;
    }
    case RequestKind::CreatePublisher: {
      resp.which = ResponseKind::CreatePublisher;
      const auto& r = req.create_publisher;
      auto ch = channels_.find_or_create(r.channel_name, r.num_slots,
                                         r.slot_size, r.is_reliable, r.type);
      if (!ch) {
        resp.create_publisher.error = "channel create failed";
        break;
      }
      Channel* c = *ch;
      if (r.is_fixed_size) {
        c->fixed_size = true;
      }
      if (r.max_slot_size > 0) {
        c->max_slot_size = AlignedSlotSize(r.max_slot_size);
      }
      if (r.checksum_size > 0) {
        c->checksum_size = r.checksum_size;
      }
      if (r.metadata_size > 0) {
        c->metadata_size = r.metadata_size;
      }
      uint32_t pid =
          Process::current != nullptr ? Process::current->id : 0u;
      auto pub =
          channels_.add_publisher(c, r.is_reliable, pid, r.notify_retirement);
      if (!pub) {
        resp.create_publisher.error = "publisher create failed";
        break;
      }
      ChannelUser* u = *pub;
      resp.create_publisher.channel_id = c->channel_id;
      resp.create_publisher.publisher_id = u->id;
      resp.create_publisher.num_slots = c->num_slots;
      resp.create_publisher.type = c->type;
      resp.create_publisher.ccb_fd_index = push_fd(fds, c->ccb.file);
      resp.create_publisher.bcb_fd_index = push_fd(fds, c->bcb.file);
      resp.create_publisher.pub_poll_fd_index = push_fd(fds, u->poll);
      resp.create_publisher.pub_trigger_fd_index = push_fd(fds, u->trigger);
      for (auto& sub : c->subs) {
        resp.create_publisher.sub_trigger_fd_indexes.push_back(
            push_fd(fds, sub.trigger));
      }
      if (u->retirement_read) {
        resp.create_publisher.retirement_fd_index =
            push_fd(fds, u->retirement_read);
      }
      /* Include own write-end so self-drops (no subscribers) notify too. */
      for (auto& op : c->pubs) {
        if (!op.retirement_write) {
          continue;
        }
        resp.create_publisher.retirement_fd_indexes.push_back(
            push_fd(fds, op.retirement_write));
      }
      /* Newest (or only) message buffer last for clients that take fds[n-1]. */
      if (!c->buffers.empty()) {
        (void)push_fd(fds, c->buffers.back().file);
      }
      break;
    }
    case RequestKind::CreateSubscriber: {
      resp.which = ResponseKind::CreateSubscriber;
      const auto& r = req.create_subscriber;
      Channel* c = channels_.find(r.channel_name);
      if (c == nullptr) {
        /* Subscriber-first placeholder: create with zero slots until pub. */
        auto created = channels_.find_or_create(r.channel_name, 0, 0,
                                                 r.is_reliable, r.type);
        if (!created) {
          resp.create_subscriber.error = "channel create failed";
          break;
        }
        c = *created;
      }
      uint32_t pid =
          Process::current != nullptr ? Process::current->id : 0u;
      auto sub = channels_.add_subscriber(c, r.is_reliable, pid);
      if (!sub) {
        resp.create_subscriber.error = "subscriber create failed";
        break;
      }
      ChannelUser* u = *sub;
      resp.create_subscriber.channel_id = c->channel_id;
      resp.create_subscriber.subscriber_id = u->id;
      resp.create_subscriber.slot_size = c->slot_size;
      resp.create_subscriber.num_slots = c->num_slots;
      resp.create_subscriber.type = c->type;
      resp.create_subscriber.resolved_channel_name = c->name;
      if (c->ccb.file) {
        resp.create_subscriber.ccb_fd_index = push_fd(fds, c->ccb.file);
        resp.create_subscriber.bcb_fd_index = push_fd(fds, c->bcb.file);
      }
      resp.create_subscriber.trigger_fd_index = push_fd(fds, u->trigger);
      resp.create_subscriber.poll_fd_index = push_fd(fds, u->poll);
      for (auto& pub : c->pubs) {
        resp.create_subscriber.reliable_pub_trigger_fd_indexes.push_back(
            push_fd(fds, pub.trigger));
      }
      for (auto& pub : c->pubs) {
        if (pub.retirement_write) {
          resp.create_subscriber.retirement_fd_indexes.push_back(
              push_fd(fds, pub.retirement_write));
        }
      }
      resp.create_subscriber.checksum_size = c->checksum_size;
      resp.create_subscriber.metadata_size = c->metadata_size;
      /* Newest buffer last so clients can take fds[n-1] as the message arena. */
      if (!c->buffers.empty()) {
        (void)push_fd(fds, c->buffers.back().file);
      }
      break;
    }
    case RequestKind::GetTriggers: {
      resp.which = ResponseKind::GetTriggers;
      Channel* c = channels_.find(req.get_triggers.channel_name);
      if (c == nullptr) {
        resp.get_triggers.error = "no such channel";
        break;
      }
      for (auto& pub : c->pubs) {
        resp.get_triggers.reliable_pub_trigger_fd_indexes.push_back(
            push_fd(fds, pub.trigger));
      }
      for (auto& sub : c->subs) {
        resp.get_triggers.sub_trigger_fd_indexes.push_back(
            push_fd(fds, sub.trigger));
      }
      for (auto& pub : c->pubs) {
        if (pub.retirement_write) {
          resp.get_triggers.retirement_fd_indexes.push_back(
              push_fd(fds, pub.retirement_write));
        }
      }
      break;
    }
    case RequestKind::RemovePublisher: {
      resp.which = ResponseKind::RemovePublisher;
      if (auto st = channels_.remove_publisher(req.remove_publisher.channel_name,
                                              req.remove_publisher.publisher_id);
          !st) {
        resp.remove_publisher.error =
            st.error() == KError::NotFound ? "not found" : "remove failed";
      }
      break;
    }
    case RequestKind::RemoveSubscriber: {
      resp.which = ResponseKind::RemoveSubscriber;
      if (auto st = channels_.remove_subscriber(
              req.remove_subscriber.channel_name,
              req.remove_subscriber.subscriber_id);
          !st) {
        resp.remove_subscriber.error =
            st.error() == KError::NotFound ? "not found" : "remove failed";
      }
      break;
    }
    case RequestKind::GetChannelInfo: {
      resp.which = ResponseKind::GetChannelInfo;
      channels_.snapshot_info(req.get_channel_info.channel_name,
                              &resp.get_channel_info.channels);
      if (resp.get_channel_info.channels.empty() &&
          !req.get_channel_info.channel_name.empty()) {
        resp.get_channel_info.error = "no such channel";
      }
      break;
    }
    case RequestKind::GetChannelStats: {
      resp.which = ResponseKind::GetChannelStats;
      channels_.snapshot_stats(req.get_channel_stats.channel_name,
                               &resp.get_channel_stats.channels);
      if (resp.get_channel_stats.channels.empty() &&
          !req.get_channel_stats.channel_name.empty()) {
        resp.get_channel_stats.error = "no such channel";
      }
      break;
    }
    case RequestKind::ResizeChannel: {
      resp.which = ResponseKind::ResizeChannel;
      Channel* c = channels_.find(req.resize_channel.channel_name);
      if (c == nullptr) {
        resp.resize_channel.error = "no such channel";
        break;
      }
      const int before = static_cast<int>(c->buffers.size());
      if (auto st = channels_.resize_channel(c, req.resize_channel.new_slot_size);
          !st) {
        resp.resize_channel.error =
            c->fixed_size ? "fixed size channel" : "resize failed";
        break;
      }
      resp.resize_channel.slot_size = c->slot_size;
      resp.resize_channel.num_buffers =
          static_cast<int32_t>(c->buffers.size());
      if (static_cast<int>(c->buffers.size()) > before && !c->buffers.empty()) {
        resp.resize_channel.buffer_index =
            static_cast<int32_t>(c->buffers.size() - 1);
        resp.resize_channel.new_buffer_fd_index =
            push_fd(fds, c->buffers.back().file);
      } else {
        resp.resize_channel.buffer_index =
            c->buffers.empty()
                ? -1
                : static_cast<int32_t>(c->buffers.size() - 1);
        resp.resize_channel.new_buffer_fd_index = -1;
      }
      break;
    }
    case RequestKind::GetBuffers: {
      resp.which = ResponseKind::GetBuffers;
      Channel* c = channels_.find(req.get_buffers.channel_name);
      if (c == nullptr) {
        resp.get_buffers.error = "no such channel";
        break;
      }
      resp.get_buffers.slot_size = c->slot_size;
      resp.get_buffers.num_buffers =
          static_cast<int32_t>(c->buffers.size());
      for (auto& b : c->buffers) {
        resp.get_buffers.buffer_fd_indexes.push_back(push_fd(fds, b.file));
      }
      break;
    }
  }
  return resp;
}

co20::Task Server::main_task() {
  printf("subspace server: co20 scheduler running\n");
  ready_ = true;

  for (;;) {
    if (!rpc_pending_) {
      req_event_.reset();
      co_await req_event_;
    }

    Request req;
    {
      MutexGuard g(rpc_lock_);
      if (!rpc_pending_) {
        continue;
      }
      req = rpc_req_;
    }
    std::vector<KRefPtr<File>> fds;
    Response resp = handle_request(req, &fds);

    Thread* waiter = nullptr;
    {
      MutexGuard g(rpc_lock_);
      rpc_resp_ = resp;
      rpc_fds_ = std::move(fds);
      rpc_pending_ = false;
      rpc_done_ = true;
      waiter = rpc_waiter_;
      rpc_waiter_ = nullptr;
    }
    if (waiter != nullptr) {
      ::scheduler.wake(waiter);
    }
  }
  co_return;
}

KStatus Server::call(const Request& req, Response* resp,
                     std::vector<KRefPtr<File>>* out_fds) {
  if (resp == nullptr || out_fds == nullptr) {
    return kerr(KError::Inval);
  }
  if (!ready_) {
    return kerr(KError::Again);
  }

  MutexGuard call(call_lock_);

  Thread* self = ::scheduler.current;
  if (self == nullptr) {
    return kerr(KError::Inval);
  }

  {
    MutexGuard g(rpc_lock_);
    if (rpc_pending_ || rpc_done_) {
      return kerr(KError::Again);
    }
    rpc_req_ = req;
    rpc_resp_ = {};
    rpc_fds_.clear();
    rpc_pending_ = true;
    rpc_done_ = false;
    rpc_waiter_ = self;
  }

  req_event_.signal();

  /*
   * Park like Mutex::lock / Scheduler::delay: IRQs masked from WAITING
   * through thread_block so a tick cannot preempt with a half-saved frame.
   * Re-check rpc_done_ after arming WAITING in case the server finished
   * and wake() no-op'd while we were still RUNNING.
   */
  for (;;) {
    IrqSave irq;
    if (rpc_done_) {
      break;
    }
    self->state = THREAD_WAITING;
    if (rpc_done_) {
      self->state = THREAD_RUNNING;
      break;
    }
    thread_block();
  }

  {
    MutexGuard g(rpc_lock_);
    if (!rpc_done_) {
      return kerr(KError::Again);
    }
    *resp = rpc_resp_;
    *out_fds = std::move(rpc_fds_);
    rpc_done_ = false;
  }
  return kok();
}

KResult<Publisher> Server::create_publisher(const std::string& name,
                                            int num_slots, int64_t slot_size,
                                            bool reliable) {
  if (!ready_) {
    return kerr_t<Publisher>(KError::Again);
  }
  return channels_.create_publisher(name, num_slots, slot_size, reliable);
}

KResult<Subscriber> Server::create_subscriber(const std::string& name,
                                              bool reliable) {
  if (!ready_) {
    return kerr_t<Subscriber>(KError::Again);
  }
  return channels_.create_subscriber(name, reliable);
}

void Server::on_process_exit(uint32_t pid) {
  channels_.drop_process(pid);
}

void Server::stop() {
  sched_.stop();
  req_event_.signal();
}

}  // namespace subspace
