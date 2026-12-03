#pragma once

#include "kresult.h"
#include "loaded_device.h"
#include "poll_wait.h"

#include <stddef.h>
#include <stdint.h>

#include "board.h"

class Process;

/* PL011 serial hardware + shared RX ring (kernel log and ConsoleDevice). */
class Uart {
 public:
  void putc(char c);
  /* Kernel log: record in the ring and mirror to the console when enabled. */
  void write(const char* data, size_t len);
  void puts(const char* s);
  /* Console only. Userspace tty output and the kernel-log mirror use this. */
  void console_write(const char* data, size_t len);

  /* Enable UART RX IRQ in the PL011 and GIC (call after Intc::init). */
  void init_irq();
  void handle_irq();

  /* Enqueue bytes as if received on the wire (tests / boot helpers). */
  void queue_input(const char* data, size_t len);
  /* Drop pending RX bytes (and any blocked reader completes as empty retry). */
  void drain_rx();

  /* Replay early printk into virtio-console once it is ready. */
  void flush_early_to_virtio();

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len);
  [[nodiscard]] uint16_t poll(uint16_t events) const;
  void poll_subscribe(PollWaiter* w) pre(w != nullptr);
  void poll_unsubscribe(PollWaiter* w) pre(w != nullptr);

 private:
  static bool cancel_reader_io(Thread* t, void* ctx, int64_t* partial_out);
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

  /* Smoke getty script is ~900 bytes; keep headroom for longer queued input. */
  static constexpr size_t k_rx_cap = 2048;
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
 * Console / TTY LoadedDevice. Registry holds prototypes; open() builds the
 * open-file instance. Multiple Files share the global Uart.
 */
class ConsoleDevice : public LoadedDevice {
 public:
  ConsoleDevice(uint32_t rdev, const char* name, int flags = 0);

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override;

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req,
                                       uintptr_t arg) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter* w) override;
  void poll_unsubscribe(PollWaiter* w) override;
};
