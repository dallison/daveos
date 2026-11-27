#pragma once

#include "kresult.h"
#include "mutex.h"
#include "subspace/co20.h"
#include "subspace/messages.h"

#include <cstdint>

struct Thread;

namespace subspace {

/*
 * In-kernel Subspace server. Runs on a dedicated EL1 thread with a
 * co20 coroutine scheduler. Control RPCs arrive via enqueue_request
 * (from syscalls on user threads); channel setup comes later.
 */
class Server {
 public:
  [[nodiscard]] static Server& instance();

  /* Spawn the kernel thread if not already running. */
  [[nodiscard]] KStatus start();

  [[nodiscard]] bool ready() const { return ready_; }
  [[nodiscard]] co20::Scheduler& co_scheduler() { return sched_; }

  /*
   * Submit a control request for the session. Blocks the calling DaveOS
   * thread until the server coroutine produces a response.
   * FD install into the caller's process is handled by the syscall layer.
   */
  [[nodiscard]] KStatus call(uint64_t session_id, const Request& req,
                             Response* resp);

  void stop();

 private:
  Server();

  static void thread_entry(void* arg);
  co20::Task main_task();

  co20::Scheduler sched_;
  co20::Event req_event_;
  volatile bool ready_ = false;
  volatile bool started_ = false;

  /* Single in-flight RPC slot (v1). */
  Mutex call_lock_;
  Mutex rpc_lock_;
  bool rpc_pending_ = false;
  bool rpc_done_ = false;
  Request rpc_req_{};
  Response rpc_resp_{};
  Thread* rpc_waiter_ = nullptr;
};

[[nodiscard]] KStatus subspace_start();

}  // namespace subspace
