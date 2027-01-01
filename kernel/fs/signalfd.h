#pragma once

#include "device.h"
#include "kresult.h"
#include "poll_wait.h"

#include <cstdint>
#include <memory>

#define DAVEOS_SFD_NONBLOCK 0x800u
#define DAVEOS_SFD_CLOEXEC 0x80000u

struct Thread;
class Process;

/* Linux signalfd: read() returns 128-byte signalfd_siginfo records. */
class SignalFd : public Device {
 public:
  [[nodiscard]] static std::unique_ptr<SignalFd> create(uint64_t mask,
                                                        uint32_t flags);
  ~SignalFd() override;

  void set_mask(uint64_t mask);
  [[nodiscard]] uint64_t mask() const { return mask_; }
  [[nodiscard]] Process* owner() const { return owner_; }
  void notify();

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;
  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] SignalFd* as_signalfd() override { return this; }

  SignalFd* next_ = nullptr;
  static SignalFd* head_;
  static void notify_process(Process* p);
  static void detach_owner(Process* p);

 private:
  SignalFd() = default;
  [[nodiscard]] int pending_signal_locked() const;
  static bool cancel_reader_io(Thread* t, void* ctx, int64_t* partial_out);

  uint64_t mask_ = 0;
  uint32_t flags_ = 0;
  Process* owner_ = nullptr;
  PollWaitQueue pollers_;
  Thread* reader_wait_ = nullptr;
  Process* reader_proc_ = nullptr;
  uintptr_t reader_buf_ = 0;
};
