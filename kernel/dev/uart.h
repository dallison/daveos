#pragma once

#include "kresult.h"
#include "loaded_device.h"
#include "poll_wait.h"

#include <stddef.h>
#include <stdint.h>

#include "board.h"

class Process;

/* Console termios that readers and the input IRQ share. Canonical editing
 * and echo stay in the program (login and the shell read one byte and echo
 * it). Input flags, ISIG, and non-canonical VMIN/VTIME are enforced here. */
struct ConsoleSignals {
  bool isig;
  uint8_t vintr;
  uint8_t vquit;
  uint8_t vsusp;
};

struct ConsoleTermBits {
  bool canon;
  uint8_t vmin;
  uint8_t vtime;
};

[[nodiscard]] ConsoleSignals console_signals();
[[nodiscard]] ConsoleTermBits console_term_bits();
/* True when the console termios has TOSTOP set. */
[[nodiscard]] bool console_tostop();
/* Map one byte through c_iflag and ISIG. False: drop it. */
bool console_accept_input(char* c);
/* A queued input byte restarts an inter-byte VTIME. */
void console_note_queued_byte();
/* -2 keep waiting, -1 complete with 0, otherwise bytes to copy. */
int console_reader_action(size_t have, size_t req);
void console_arm_vtime();
void console_vtime_disarm();
void console_tty_force_timeout();
void console_tty_clear_force();
[[nodiscard]] uint64_t console_tty_next_deadline_ns();
void console_tty_service_timeouts(uint64_t now_mono_ns);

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

  /* Program PL011 IBRD/FBRD from BOARD_UART_CLK_HZ. */
  void set_baud(uint32_t baud);
  [[nodiscard]] uint32_t baud() const { return baud_; }

  /* Enqueue bytes as if received on the wire (tests / boot helpers). */
  void queue_input(const char* data, size_t len);
  /* Drop pending RX bytes (and any blocked reader completes as empty retry). */
  void drain_rx();

  /* Replay early printk into virtio-console once it is ready. */
  void flush_early_to_virtio();

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len);
  [[nodiscard]] uint16_t poll(uint16_t events) const;
  /* Apply a termios change to a blocked reader, or a VTIME expiry. */
  void recheck_reader();
  void on_vtime();
  void poll_subscribe(PollWaiter& w);
  void poll_unsubscribe(PollWaiter& w);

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
  uint32_t baud_ = BOARD_UART_DEFAULT_BAUD;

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
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;
};
