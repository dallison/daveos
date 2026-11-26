#pragma once

#include "device.h"
#include "kresult.h"
#include "poll_wait.h"

#include <stddef.h>
#include <stdint.h>

#include "board.h"

class Process;

/* PL011 serial hardware + shared RX ring (kernel printk and ConsoleDevice). */
class Uart {
 public:
  void putc(char c);
  void write(const char* data, size_t len);
  void puts(const char* s);

  /* Enable UART RX IRQ in the PL011 and GIC (call after gic.init). */
  void init_irq();
  void handle_irq();

  /* Enqueue bytes as if received on the wire (tests / boot helpers). */
  void queue_input(const char* data, size_t len);
  /* Drop pending RX bytes (and any blocked reader completes as empty retry). */
  void drain_rx();

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len);
  [[nodiscard]] uint16_t poll(uint16_t events) const;
  void poll_subscribe(PollWaiter* w) pre(w != nullptr);
  void poll_unsubscribe(PollWaiter* w) pre(w != nullptr);

 private:
  void ensure_init();
  void push_byte(char c);
  size_t pop_bytes(char* dst, size_t n);
  void try_complete_reader();
  void wake_pollers();

  volatile uint32_t& reg(uint32_t off) {
    return *reinterpret_cast<volatile uint32_t*>(base_ + off);
  }

  /* In-class init: boot.S does not run C++ global constructors. */
  uintptr_t base_ = BOARD_UART0_BASE;
  bool ready_ = false;
  bool irq_ready_ = false;

  static constexpr size_t k_rx_cap = 256;
  char rx_[k_rx_cap]{};
  size_t rx_head_ = 0;
  size_t rx_tail_ = 0;
  size_t rx_used_ = 0;

  Thread* reader_wait_ = nullptr;
  Process* reader_proc_ = nullptr;
  uintptr_t reader_buf_ = 0;
  size_t reader_len_ = 0;
  PollWaitQueue pollers_{};
};

extern Uart uart;

/*
 * Open-file backend for the console. Multiple Files share the global Uart
 * (stdin/stdout/stderr and open("/console")).
 */
class ConsoleDevice : public Device {
 public:
  explicit ConsoleDevice(int flags);

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter* w) override;
  void poll_unsubscribe(PollWaiter* w) override;

  [[nodiscard]] uint32_t mode() const override;

 private:
  int flags_ = 0;
};
