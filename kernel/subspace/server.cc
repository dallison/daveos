#include "subspace/server.h"

#include "irqsave.h"
#include "process.h"
#include "proto/subspace_telemetry.phaser.h"
#include "thread.h"
#include "timer.h"

#include <stdio.h>
#include <string>
#include <string_view>
#include <vector>

namespace subspace {

namespace {

constexpr uint32_t kStackSize = THREAD_KSTACK_SIZE;

int push_fd(std::vector<KRefPtr<File>>* fds, const KRefPtr<File>& f) {
  if (fds == nullptr || !f) {
    return -1;
  }
  int idx = static_cast<int>(fds->size());
  fds->push_back(f);
  return idx;
}

std::vector<uint8_t> type_bytes(std::string_view t) {
  return std::vector<uint8_t>(t.begin(), t.end());
}

template <typename Msg>
void set_type_field(Msg* msg, const std::vector<uint8_t>& type) {
  if (msg == nullptr || type.empty()) {
    return;
  }
  msg->set_type(std::string_view(reinterpret_cast<const char*>(type.data()),
                                 type.size()));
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
  void* server_stack = thread_alloc_kstack();
  void* stats_stack = thread_alloc_kstack();
  if (server_stack == nullptr || stats_stack == nullptr) {
    thread_free_kstack(server_stack);
    thread_free_kstack(stats_stack);
    started_ = false;
    return kerr(KError::Nomem);
  }
  /* Priority above init (10) so the co20 loop is ready before EL0 RPCs. */
  if (auto st = ::scheduler.create("subspace", thread_entry, this, 8,
                                   server_stack, kStackSize);
      !st) {
    thread_free_kstack(server_stack);
    thread_free_kstack(stats_stack);
    started_ = false;
    return kerr(st.error());
  }
  /* Fido ages a channel out of the pane when its sample is older than 3s. */
  if (auto st = ::scheduler.create("subspace-stats", stats_entry, this, 9,
                                     stats_stack, kStackSize);
      !st) {
    thread_free_kstack(stats_stack);
    printf("subspace: periodic statistics unavailable\n");
  }
  return kok();
}

void Server::stats_entry(void* arg) {
  auto* self = static_cast<Server*>(arg);
  for (;;) {
    /* SCHED_HZ is 100, so 200 ticks is the same 2s period fido expects. */
    ::scheduler.delay(200);
    MutexGuard call(self->call_lock_);
    if (self->ready_) {
      self->publish_statistics();
    }
  }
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

void Server::handle_request(const phaser::Request& req, phaser::Response* resp,
                            std::vector<KRefPtr<File>>* fds) {
  if (resp == nullptr || fds == nullptr) {
    return;
  }
  resp->Clear();
  fds->clear();
  const uint32_t caller_pid =
      Process::current != nullptr ? Process::current->id : 0u;

  if (req.has_init()) {
    auto* out = resp->mutable_init();
    out->set_session_id(next_session_id_++);
    out->set_user_id(0);
    out->set_group_id(0);
    if (!channels_.scb_file()) {
      (void)channels_.init_scb();
    }
    auto scb = channels_.scb_file();
    if (!scb) {
      out->set_error("scb not ready");
      out->set_scb_fd_index(-1);
    } else {
      out->set_scb_fd_index(push_fd(fds, scb));
      if (out->scb_fd_index() < 0) {
        out->set_error("fd push failed");
      }
    }
  } else if (req.has_create_publisher()) {
    auto* out = resp->mutable_create_publisher();
    const auto& r = req.create_publisher();
    auto ch = channels_.find_or_create(
        std::string(r.channel_name()), r.num_slots(), r.slot_size(),
        r.is_reliable(), type_bytes(r.type()), r.use_split_buffers(),
        r.checksum_size(), r.metadata_size());
    if (!ch) {
      out->set_error(r.use_split_buffers()
                         ? "split buffer setting mismatch or create failed"
                         : "channel create failed");
      return;
    }
    Channel* c = *ch;
    out->set_use_split_buffers(c->use_split_buffers);
    if (r.is_fixed_size()) {
      c->fixed_size = true;
    }
    if (r.max_slot_size() > 0) {
      c->max_slot_size = AlignedSlotSize(r.max_slot_size());
    }
    uint32_t pid = Process::current != nullptr ? Process::current->id : 0u;
    int32_t leases = r.max_outstanding_slot_leases() > 0
                         ? r.max_outstanding_slot_leases()
                         : 1;
    auto pub = channels_.add_publisher(c, r.is_reliable(), pid,
                                       r.notify_retirement(), leases);
    if (!pub) {
      out->set_error(leases > 1 ? "channel capacity exceeded for leases"
                                : "publisher create failed");
      return;
    }
    ChannelUser* u = *pub;
    out->set_channel_id(c->channel_id);
    out->set_publisher_id(u->id);
    out->set_num_slots(c->num_slots);
    out->set_metadata_size(c->metadata_size);
    out->set_checksum_size(c->checksum_size);
    set_type_field(out, c->type);
    out->set_ccb_fd_index(push_fd(fds, c->ccb.file));
    out->set_bcb_fd_index(push_fd(fds, c->bcb.file));
    out->set_pub_poll_fd_index(push_fd(fds, u->poll));
    out->set_pub_trigger_fd_index(push_fd(fds, u->trigger));
    for (auto& sub : c->subs) {
      out->add_sub_trigger_fd_indexes(push_fd(fds, sub.trigger));
    }
    if (u->retirement_read) {
      out->set_retirement_fd_index(push_fd(fds, u->retirement_read));
    }
    for (auto& op : c->pubs) {
      if (!op.retirement_write) {
        continue;
      }
      out->add_retirement_fd_indexes(push_fd(fds, op.retirement_write));
    }
    if (!c->buffers.empty()) {
      (void)push_fd(fds, c->buffers.back().file);
    }
    if (c->use_split_buffers && !c->payload_buffers.empty()) {
      (void)push_fd(fds, c->payload_buffers.back().file);
    }
  } else if (req.has_create_subscriber()) {
    auto* out = resp->mutable_create_subscriber();
    const auto& r = req.create_subscriber();
    Channel* c = channels_.find(std::string(r.channel_name()));
    if (c == nullptr) {
      auto created = channels_.find_or_create(
          std::string(r.channel_name()), 0, 0, r.is_reliable(),
          type_bytes(r.type()));
      if (!created) {
        out->set_error("channel create failed");
        return;
      }
      c = *created;
    }
    uint32_t pid = Process::current != nullptr ? Process::current->id : 0u;
    int32_t active =
        r.max_active_messages() > 0 ? r.max_active_messages() : 1;
    auto sub = channels_.add_subscriber(c, r.is_reliable(), pid, active);
    if (!sub) {
      out->set_error(active > 1 ? "channel capacity exceeded for subscribers"
                                : "subscriber create failed");
      return;
    }
    ChannelUser* u = *sub;
    out->set_channel_id(c->channel_id);
    out->set_subscriber_id(u->id);
    out->set_slot_size(c->slot_size);
    out->set_num_slots(c->num_slots);
    set_type_field(out, c->type);
    out->set_resolved_channel_name(c->name);
    if (c->ccb.file) {
      out->set_ccb_fd_index(push_fd(fds, c->ccb.file));
      out->set_bcb_fd_index(push_fd(fds, c->bcb.file));
    }
    out->set_trigger_fd_index(push_fd(fds, u->trigger));
    out->set_poll_fd_index(push_fd(fds, u->poll));
    for (auto& pub : c->pubs) {
      out->add_reliable_pub_trigger_fd_indexes(push_fd(fds, pub.trigger));
    }
    for (auto& pub : c->pubs) {
      if (pub.retirement_write) {
        out->add_retirement_fd_indexes(push_fd(fds, pub.retirement_write));
      }
    }
    out->set_checksum_size(c->checksum_size);
    out->set_metadata_size(c->metadata_size);
    out->set_use_split_buffers(c->use_split_buffers);
    if (!c->buffers.empty()) {
      (void)push_fd(fds, c->buffers.back().file);
    }
    if (c->use_split_buffers && !c->payload_buffers.empty()) {
      (void)push_fd(fds, c->payload_buffers.back().file);
    }
  } else if (req.has_get_triggers()) {
    auto* out = resp->mutable_get_triggers();
    Channel* c =
        channels_.find(std::string(req.get_triggers().channel_name()));
    if (c == nullptr) {
      out->set_error("no such channel");
      return;
    }
    for (auto& pub : c->pubs) {
      out->add_reliable_pub_trigger_fd_indexes(push_fd(fds, pub.trigger));
    }
    for (auto& sub : c->subs) {
      out->add_sub_trigger_fd_indexes(push_fd(fds, sub.trigger));
    }
    for (auto& pub : c->pubs) {
      if (pub.retirement_write) {
        out->add_retirement_fd_indexes(push_fd(fds, pub.retirement_write));
      }
    }
  } else if (req.has_remove_publisher()) {
    auto* out = resp->mutable_remove_publisher();
    if (auto st = channels_.remove_publisher(
            std::string(req.remove_publisher().channel_name()),
            req.remove_publisher().publisher_id(), /*socket=*/false, caller_pid);
        !st) {
      out->set_error(st.error() == KError::NotFound
                         ? "not found"
                         : (st.error() == KError::Perm ? "permission denied"
                                                       : "remove failed"));
    }
  } else if (req.has_remove_subscriber()) {
    auto* out = resp->mutable_remove_subscriber();
    if (auto st = channels_.remove_subscriber(
            std::string(req.remove_subscriber().channel_name()),
            req.remove_subscriber().subscriber_id(), /*socket=*/false,
            caller_pid);
        !st) {
      out->set_error(st.error() == KError::NotFound
                         ? "not found"
                         : (st.error() == KError::Perm ? "permission denied"
                                                       : "remove failed"));
    }
  } else if (req.has_get_channel_info()) {
    auto* out = resp->mutable_get_channel_info();
    std::vector<ChannelInfo> infos;
    channels_.snapshot_info(
        std::string(req.get_channel_info().channel_name()), &infos);
    if (infos.empty() && !req.get_channel_info().channel_name().empty()) {
      out->set_error("no such channel");
    }
    for (const auto& info : infos) {
      auto ch = out->add_channels();
      ch.set_name(info.name);
      ch.set_slot_size(info.slot_size);
      ch.set_num_slots(info.num_slots);
      set_type_field(&ch, info.type);
      ch.set_num_pubs(info.num_pubs);
      ch.set_num_subs(info.num_subs);
      ch.set_is_reliable(info.is_reliable);
      ch.set_is_local(info.is_local);
    }
  } else if (req.has_get_channel_stats()) {
    auto* out = resp->mutable_get_channel_stats();
    std::vector<ChannelStats> stats;
    channels_.snapshot_stats(
        std::string(req.get_channel_stats().channel_name()), &stats);
    if (stats.empty() && !req.get_channel_stats().channel_name().empty()) {
      out->set_error("no such channel");
    }
    for (const auto& s : stats) {
      auto ch = out->add_channels();
      ch.set_channel_name(s.name);
      ch.set_total_bytes(s.total_bytes);
      ch.set_total_messages(s.total_messages);
      ch.set_total_drops(s.total_drops);
      ch.set_max_message_size(s.max_message_size);
      ch.set_num_pubs(s.num_pubs);
      ch.set_num_subs(s.num_subs);
    }
  } else if (req.has_resize_channel()) {
    auto* out = resp->mutable_resize_channel();
    Channel* c =
        channels_.find(std::string(req.resize_channel().channel_name()));
    if (c == nullptr) {
      out->set_error("no such channel");
      return;
    }
    if (!channels_.has_publisher_for_pid(c, caller_pid)) {
      out->set_error("permission denied");
      return;
    }
    const int before = static_cast<int>(c->buffers.size());
    if (auto st =
            channels_.resize_channel(c, req.resize_channel().new_slot_size());
        !st) {
      out->set_error(c->fixed_size ? "fixed size channel" : "resize failed");
      return;
    }
    out->set_slot_size(c->slot_size);
    out->set_num_buffers(static_cast<int32_t>(c->buffers.size()));
    out->set_use_split_buffers(c->use_split_buffers);
    if (static_cast<int>(c->buffers.size()) > before && !c->buffers.empty()) {
      out->set_buffer_index(static_cast<int32_t>(c->buffers.size() - 1));
      out->set_new_buffer_fd_index(push_fd(fds, c->buffers.back().file));
      if (c->use_split_buffers && !c->payload_buffers.empty()) {
        out->set_new_payload_fd_index(
            push_fd(fds, c->payload_buffers.back().file));
      } else {
        out->set_new_payload_fd_index(-1);
      }
    } else {
      out->set_buffer_index(c->buffers.empty()
                                ? -1
                                : static_cast<int32_t>(c->buffers.size() - 1));
      out->set_new_buffer_fd_index(-1);
      out->set_new_payload_fd_index(-1);
    }
  } else if (req.has_get_buffers()) {
    auto* out = resp->mutable_get_buffers();
    Channel* c = channels_.find(std::string(req.get_buffers().channel_name()));
    if (c == nullptr) {
      out->set_error("no such channel");
      return;
    }
    out->set_slot_size(c->slot_size);
    out->set_num_buffers(static_cast<int32_t>(c->buffers.size()));
    out->set_use_split_buffers(c->use_split_buffers);
    out->set_checksum_size(c->checksum_size);
    out->set_metadata_size(c->metadata_size);
    for (auto& b : c->buffers) {
      out->add_buffer_fd_indexes(push_fd(fds, b.file));
    }
    for (auto& p : c->payload_buffers) {
      out->add_payload_fd_indexes(push_fd(fds, p.file));
    }
  }

  if (req.has_create_publisher() || req.has_create_subscriber() ||
      req.has_remove_publisher() || req.has_remove_subscriber()) {
    notify_discovery();
  }
}

void Server::ensure_discovery_pubs() {
  if (discovery_ready_) {
    return;
  }
  constexpr int kSlots = 8;
  constexpr int64_t kSlotSize = 4096;
  auto dir = channels_.create_publisher("/subspace/ChannelDirectory", kSlots,
                                        kSlotSize, false);
  auto stats = channels_.create_publisher("/subspace/Statistics", kSlots,
                                          kSlotSize, false);
  if (!dir || !stats) {
    printf("subspace: discovery publishers failed\n");
    return;
  }
  dir_pub_ = std::move(*dir);
  stats_pub_ = std::move(*stats);
  discovery_ready_ = true;
  publish_channel_directory();
  publish_statistics();
}

void Server::publish_channel_directory() {
  if (!dir_pub_.valid()) {
    return;
  }
  telemetry::phaser::ChannelDirectory directory;
  directory.set_server_id("daveos");
  std::vector<ChannelInfo> infos;
  channels_.snapshot_info("", &infos);
  for (const auto& info : infos) {
    if (info.name.rfind("/subspace/", 0) == 0) {
      continue;
    }
    auto ch = directory.add_channels();
    ch.set_name(info.name);
    ch.set_slot_size(info.slot_size);
    ch.set_num_slots(info.num_slots);
    set_type_field(&ch, info.type);
    ch.set_num_pubs(info.num_pubs);
    ch.set_num_subs(info.num_subs);
    ch.set_is_reliable(info.is_reliable);
    ch.set_is_local(info.is_local);
  }
  const size_t length = directory.SerializedSize();
  auto lease = dir_pub_.get_message_buffer(length);
  if (!lease || lease->payload == nullptr || lease->capacity < length) {
    return;
  }
  if (!directory.SerializeToArray(static_cast<char*>(lease->payload), length)) {
    dir_pub_.cancel_publish();
    return;
  }
  (void)dir_pub_.publish_message(length);
}

void Server::publish_statistics() {
  if (!stats_pub_.valid()) {
    return;
  }
  telemetry::phaser::Statistics stats;
  stats.set_server_id("daveos");
  stats.set_machine_name("daveos");
  stats.set_timestamp(static_cast<int64_t>(timer.monotonic_ns()));
  stats.set_sequence(++stats_sequence_);
  std::vector<ChannelStats> rows;
  channels_.snapshot_stats("", &rows);
  for (const auto& s : rows) {
    if (s.name.rfind("/subspace/", 0) == 0) {
      continue;
    }
    auto ch = stats.add_channels();
    ch.set_channel_name(s.name);
    ch.set_total_bytes(static_cast<int64_t>(s.total_bytes));
    ch.set_total_messages(static_cast<int64_t>(s.total_messages));
    ch.set_total_drops(static_cast<uint32_t>(s.total_drops));
    ch.set_max_message_size(static_cast<uint64_t>(s.max_message_size));
    ch.set_slot_size(s.slot_size);
    ch.set_num_slots(s.num_slots);
    ch.set_num_pubs(s.num_pubs);
    ch.set_num_subs(s.num_subs);
  }
  const size_t length = stats.SerializedSize();
  auto lease = stats_pub_.get_message_buffer(length);
  if (!lease) {
    return;
  }
  if (lease->payload == nullptr || lease->capacity < length ||
      !stats.SerializeToArray(static_cast<char*>(lease->payload), length)) {
    stats_pub_.cancel_publish();
    return;
  }
  (void)stats_pub_.publish_message(length);
}

void Server::notify_discovery() {
  ensure_discovery_pubs();
  publish_channel_directory();
  publish_statistics();
}

co20::Task Server::main_task() {
  printf("subspace server: co20 scheduler running\n");
  {
    MutexGuard call(call_lock_);
    ensure_discovery_pubs();
    ready_ = true;
  }

  /* Idle wait keeps the co20 scheduler alive; RPCs run on caller threads.
   * Directory/stats refresh on channel mutations via notify_discovery(). */
  for (;;) {
    req_event_.reset();
    co_await req_event_;
  }
  co_return;
}

KStatus Server::call(const phaser::Request& req, phaser::Response* resp,
                     std::vector<KRefPtr<File>>* out_fds) {
  if (resp == nullptr || out_fds == nullptr) {
    return kerr(KError::Inval);
  }
  if (!ready_) {
    return kerr(KError::Again);
  }

  /*
   * Phaser Request/Response are not safely memberwise-assignable (union
   * field caches + payload runtimes). handle_request is synchronous, so
   * fill *resp in place on the caller under call_lock_.
   */
  MutexGuard call(call_lock_);
  handle_request(req, resp, out_fds);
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
