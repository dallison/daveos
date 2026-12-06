#pragma once

#include "device.h"
#include "kresult.h"
#include "mutex.h"
#include "poll_wait.h"

#include <cstdint>
#include <memory>

/* Linux-compatible eventfd(2) flags. */
#define DAVEOS_EFD_SEMAPHORE 1u
#define DAVEOS_EFD_NONBLOCK 0x800u   /* 04000 octal */
#define DAVEOS_EFD_CLOEXEC 0x80000u  /* 02000000 octal; accepted, unused */

struct Thread;
class Process;

/*
 * Counter eventfd. read()/write() transfer an 8-byte little-endian uint64_t.
 * One open file description; shared across fork via File refcount.
 */
class EventFd : public Device {
 public:
  [[nodiscard]] static std::unique_ptr<EventFd> create(uint64_t initval,
                                                       uint32_t flags);
  ~EventFd() override;

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;

  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] EventFd* as_eventfd() override { return this; }

  /*
   * Kernel-side counter ops (no UAccess). Used by in-kernel producers such as
   * Subspace triggers. add() may return IoBlock if a user writer is already
   * parked; callers that must not block should use try_add().
   */
  [[nodiscard]] KStatus add(uint64_t n);
  [[nodiscard]] KStatus try_add(uint64_t n);
  /* Consume like read(2); returns Again if count is zero (never blocks). */
  [[nodiscard]] KResult<uint64_t> try_read();
  /*
   * Kernel-thread readable wait: park until the counter is non-zero, then
   * consume like try_read(). Unlike read(), does not require Process::current
   * or a user buffer (Subspace in-kernel pub/sub).
   */
  [[nodiscard]] KResult<uint64_t> wait_read();
  [[nodiscard]] uint64_t count() const;

 private:
  EventFd() = default;

  static bool cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out);
  [[nodiscard]] Thread* take_reader_locked(int64_t result);
  [[nodiscard]] Thread* take_writer_locked(int64_t result);
  void finish_reader(int64_t result);
  void finish_writer(int64_t result);
  /* Caller holds lock_. May wake waiters (ready_add only). */
  void try_wake_reader();
  void try_wake_writer();
  [[nodiscard]] Thread* take_kernel_reader_locked();
  void wake_pollers();

  mutable Mutex lock_;
  uint64_t count_ = 0;
  uint32_t flags_ = 0;
  PollWaitQueue pollers_;

  Thread* reader_wait_ = nullptr;
  Process* reader_proc_ = nullptr;
  uintptr_t reader_buf_ = 0;

  Thread* writer_wait_ = nullptr;
  Process* writer_proc_ = nullptr;
  uint64_t writer_add_ = 0;

  /* One in-kernel waiter for wait_read() (no user copyout). */
  Thread* kernel_reader_wait_ = nullptr;
};

