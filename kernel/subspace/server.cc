#include "subspace/server.h"

#include "thread.h"

#include <stdio.h>

namespace subspace {

namespace {

constexpr uint32_t kStackSize = THREAD_KSTACK_SIZE;
uint8_t g_server_stack[kStackSize] __attribute__((aligned(16)));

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
  if (auto st = ::scheduler.create("subspace", thread_entry, this, 12,
                                   g_server_stack, kStackSize);
      !st) {
    started_ = false;
    return kerr(st.error());
  }
  return kok();
}

void Server::thread_entry(void* arg) {
  auto* self = static_cast<Server*>(arg);
  self->sched_.spawn(self->main_task());
  self->sched_.run();
  printf("subspace server exited\n");
  for (;;) {
    ::scheduler.delay(10000);
  }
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

    Response resp;
    switch (req.which) {
      case RequestKind::Init: {
        resp.which = ResponseKind::Init;
        resp.init.session_id = 1;
        resp.init.scb_fd_index = -1;
        resp.init.error = "not implemented";
        break;
      }
      case RequestKind::CreatePublisher: {
        resp.which = ResponseKind::CreatePublisher;
        resp.create_publisher.error = "not implemented";
        break;
      }
      case RequestKind::CreateSubscriber: {
        resp.which = ResponseKind::CreateSubscriber;
        resp.create_subscriber.error = "not implemented";
        break;
      }
      case RequestKind::GetTriggers: {
        resp.which = ResponseKind::GetTriggers;
        resp.get_triggers.error = "not implemented";
        break;
      }
      case RequestKind::RemovePublisher: {
        resp.which = ResponseKind::RemovePublisher;
        resp.remove_publisher.error = "not implemented";
        break;
      }
      case RequestKind::RemoveSubscriber: {
        resp.which = ResponseKind::RemoveSubscriber;
        resp.remove_subscriber.error = "not implemented";
        break;
      }
      case RequestKind::GetChannelInfo: {
        resp.which = ResponseKind::GetChannelInfo;
        resp.get_channel_info.error = "not implemented";
        break;
      }
      case RequestKind::GetChannelStats: {
        resp.which = ResponseKind::GetChannelStats;
        resp.get_channel_stats.error = "not implemented";
        break;
      }
    }

    Thread* waiter = nullptr;
    {
      MutexGuard g(rpc_lock_);
      rpc_resp_ = resp;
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

KStatus Server::call(uint64_t /*session_id*/, const Request& req,
                     Response* resp) {
  if (resp == nullptr) {
    return kerr(KError::Inval);
  }
  if (!ready_) {
    return kerr(KError::Again);
  }

  MutexGuard call(call_lock_);

  {
    MutexGuard g(rpc_lock_);
    if (rpc_pending_ || rpc_done_) {
      return kerr(KError::Again);
    }
    rpc_req_ = req;
    rpc_resp_ = {};
    rpc_pending_ = true;
    rpc_done_ = false;
    rpc_waiter_ = ::scheduler.current;
    if (rpc_waiter_ == nullptr) {
      rpc_pending_ = false;
      return kerr(KError::Inval);
    }
    rpc_waiter_->state = THREAD_WAITING;
  }

  req_event_.signal();
  thread_block();

  {
    MutexGuard g(rpc_lock_);
    if (!rpc_done_) {
      return kerr(KError::Again);
    }
    *resp = rpc_resp_;
    rpc_done_ = false;
  }
  return kok();
}

void Server::stop() {
  sched_.stop();
  req_event_.signal();
}

}  // namespace subspace
