#pragma once

#include "device.h"
#include "kresult.h"
#include "poll_wait.h"

#include <stddef.h>
#include <cstdint>
#include <memory>

class Process;
class Thread;

/* Linux-compatible pidfd / clone bits (subset). */
inline constexpr unsigned DAVEOS_PIDFD_NONBLOCK = 0x800u; /* O_NONBLOCK */
inline constexpr uint64_t DAVEOS_CLONE_PIDFD = 0x1000ull;
inline constexpr int DAVEOS_P_ALL = 0;
inline constexpr int DAVEOS_P_PID = 1;
inline constexpr int DAVEOS_P_PIDFD = 3;
inline constexpr int DAVEOS_WNOHANG = 1;
inline constexpr int DAVEOS_WUNTRACED = 2;
inline constexpr int DAVEOS_WEXITED = 4;
inline constexpr int DAVEOS_WCONTINUED = 8;
inline constexpr int DAVEOS_WNOWAIT = 0x01000000;
inline constexpr int DAVEOS_WALL = 0x40000000;
inline constexpr int DAVEOS_CLD_EXITED = 1;
inline constexpr int DAVEOS_CLD_KILLED = 2;
inline constexpr int DAVEOS_CLD_STOPPED = 5;
inline constexpr int DAVEOS_CLD_CONTINUED = 6;

/* Guest siginfo layout for waitid: Linux AArch64 glibc, 128 bytes. */
struct DaveosSiginfo {
  int32_t si_signo;
  int32_t si_errno;
  int32_t si_code;
  int32_t pad0_;
  int32_t si_pid;
  int32_t si_uid;
  union {
    int32_t si_status;
    int64_t si_value;
  };
  uint8_t pad1_[128 - 32];
};
static_assert(sizeof(DaveosSiginfo) == 128, "DaveosSiginfo must be 128 bytes");
static_assert(__builtin_offsetof(DaveosSiginfo, si_pid) == 16,
              "DaveosSiginfo.si_pid must match glibc");

class PidFd : public Device {
 public:
  [[nodiscard]] static std::unique_ptr<PidFd> create(Process* target)
      pre(target != nullptr);

  ~PidFd() override;

  [[nodiscard]] uint32_t pid() const { return pid_; }
  [[nodiscard]] bool exited() const { return exited_; }
  [[nodiscard]] int exit_status() const { return exit_status_; }
  [[nodiscard]] bool reaped() const { return reaped_; }

  /* Called when the target becomes a zombie (IRQ-safe). */
  void on_exit(int status);

  /*
   * Reap the zombie if we are its parent. |info_uaddr| is an optional user
   * DaveosSiginfo*. Blocks unless WNOHANG.
   */
  [[nodiscard]] KResult<int64_t> wait_uaddr(uintptr_t info_uaddr, int options);

  [[nodiscard]] KStatus send_signal(int sig);

  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] PidFd* as_pidfd() override { return this; }

  /* Notify every PidFd watching |p|. */
  static void notify_process_exit(Process* p, int status) pre(p != nullptr);
  /* Detach every PidFd watching |p| before |p| is deleted. */
  static void detach_all(Process* p);

 private:
  PidFd() = default;

  static bool cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out);
  void unlink_from_process();

  uint32_t pid_ = 0;
  Process* target_ = nullptr; /* non-owning; null after unlink */
  PidFd* next_ = nullptr;     /* intrusive list on Process::pidfds_ */
  bool exited_ = false;
  bool reaped_ = false;
  int exit_status_ = 0;

  Thread* wait_ = nullptr;
  Process* wait_proc_ = nullptr;
  uintptr_t wait_info_uaddr_ = 0;
  mutable PollWaitQueue pollers_;

  friend class Process;
};
