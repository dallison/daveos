#pragma once

#include "file.h"
#include "kresult.h"
#include "mutex.h"
#include "proto/subspace.phaser.h"
#include "subspace/channel.h"
#include "subspace/co20.h"
#include "subspace/pubsub.h"

#include <cstdint>
#include <vector>

struct Thread;
class Process;

namespace subspace {

inline constexpr size_t kMaxRpcFds = 32;

/*
 * In-kernel Subspace server. Runs on a dedicated EL1 thread with a
 * co20 coroutine scheduler. Control RPCs arrive via Server::call from
 * syscalls on user threads; returned Files are installed into the
 * caller's FdTable by the syscall layer.
 *
 * Request/Response are native Phaser messages (ASIL-compatible wire).
 */
class Server {
 public:
  [[nodiscard]] static Server& instance();

  [[nodiscard]] KStatus start();

  [[nodiscard]] bool ready() const { return ready_; }
  [[nodiscard]] co20::Scheduler& co_scheduler() { return sched_; }
  [[nodiscard]] ChannelTable& channels() { return channels_; }

  /*
   * Submit a control request. Blocks the calling DaveOS thread until the
   * server coroutine produces a response. On success, |out_fds| receives
   * File refs indexed by the response's *_fd_index fields (caller installs).
   */
  [[nodiscard]] KStatus call(const phaser::Request& req, phaser::Response* resp,
                             std::vector<KRefPtr<File>>* out_fds);

  /* In-kernel publisher/subscriber (no syscall / RPC). */
  [[nodiscard]] KResult<Publisher> create_publisher(const std::string& name,
                                                    int num_slots,
                                                    int64_t slot_size,
                                                    bool reliable);
  [[nodiscard]] KResult<Subscriber> create_subscriber(const std::string& name,
                                                      bool reliable);

  /* Drop publishers/subscribers owned by a dying process. */
  void on_process_exit(uint32_t pid);

  void stop();

 private:
  Server();

  static void thread_entry(void* arg);
  co20::Task main_task();
  void handle_request(const phaser::Request& req, phaser::Response* resp,
                      std::vector<KRefPtr<File>>* fds);

  /* /subspace/ChannelDirectory + Statistics via Phaser SerializeToArray. */
  void ensure_discovery_pubs();
  void publish_channel_directory();
  void publish_statistics();
  void notify_discovery();

  co20::Scheduler sched_;
  co20::Event req_event_;
  ChannelTable channels_;
  volatile bool ready_ = false;
  volatile bool started_ = false;
  int64_t next_session_id_ = 1;

  Mutex call_lock_;
  Mutex rpc_lock_;
  bool rpc_pending_ = false;
  bool rpc_done_ = false;
  phaser::Request rpc_req_{};
  phaser::Response rpc_resp_{};
  std::vector<KRefPtr<File>> rpc_fds_;
  Thread* rpc_waiter_ = nullptr;

  Publisher dir_pub_;
  Publisher stats_pub_;
  uint64_t stats_sequence_ = 0;
  bool discovery_ready_ = false;
};

[[nodiscard]] KStatus subspace_start();

}  // namespace subspace
