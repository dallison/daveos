#pragma once

#include "device.h"
#include "poll_wait.h"

#include <cstdint>

class PosixMq;

/*
 * One open of a POSIX message queue. The queue itself is shared by every
 * descriptor of that name; this object holds the per-open access mode and
 * O_NONBLOCK flag (mq_setattr changes the flag, not the queue).
 */
class MqDevice : public Device {
 public:
  MqDevice(PosixMq* queue, int access, bool nonblock);
  ~MqDevice() override;

  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] MqDevice* as_mqueue() override { return this; }

  [[nodiscard]] int64_t timedsend(uintptr_t buf, size_t len, unsigned prio,
                                  uintptr_t timeout_uaddr);
  [[nodiscard]] int64_t timedreceive(uintptr_t buf, size_t len,
                                     uintptr_t prio_uaddr,
                                     uintptr_t timeout_uaddr);
  [[nodiscard]] int64_t getsetattr(uintptr_t new_uaddr, uintptr_t old_uaddr);
  [[nodiscard]] int64_t notify(uintptr_t sev_uaddr);

 private:
  PosixMq* queue_ = nullptr;
  int access_ = 0;
  bool nonblock_ = false;
};
