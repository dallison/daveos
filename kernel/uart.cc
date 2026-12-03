#include "uart.h"

#include "daveos_syscalls.h"
#include "intc.h"
#include "klog.h"
#include "irqsave.h"
#include "poll.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"
#include "virtio_console.h"
#include "vmm.h"

#include <new>
#include <string.h>

#define UART_DR 0x00u
#define UART_FR 0x18u
#define UART_IBRD 0x24u
#define UART_FBRD 0x28u
#define UART_LCRH 0x2cu
#define UART_CR 0x30u
#define UART_IMSC 0x38u
#define UART_ICR 0x44u

#define UART_FR_RXFE (1u << 4)
#define UART_FR_TXFF (1u << 5)
#define UART_CR_UARTEN (1u << 0)
#define UART_CR_TXE (1u << 8)
#define UART_CR_RXE (1u << 9)
#define UART_LCRH_FEN (1u << 4)
#define UART_LCRH_WLEN_8 (3u << 5)
#define UART_IMSC_RXIM (1u << 4)
#define UART_IMSC_RTIM (1u << 6)

namespace {

/* Capture printk before virtio-console is ready (-serial none). */
constexpr size_t k_early_cap = 4096;
char g_early[k_early_cap];
size_t g_early_len = 0;
bool g_early_flushed = false;

void early_putc(char c) {
  if (g_early_flushed || g_early_len >= k_early_cap) {
    return;
  }
  g_early[g_early_len++] = c;
}

}  // namespace

void Uart::ensure_init() {
  if (ready_) {
    return;
  }

  /* Program the PL011; QEMU ignores baud, real hardware will not. */
  reg(UART_CR) = 0;
  reg(UART_IBRD) = 16;
  reg(UART_FBRD) = 12;
  reg(UART_LCRH) = UART_LCRH_FEN | UART_LCRH_WLEN_8;
  reg(UART_CR) = UART_CR_UARTEN | UART_CR_TXE | UART_CR_RXE;
  ready_ = true;
}

void Uart::init_irq() {
  ensure_init();
  if (irq_ready_) {
    return;
  }
  reg(UART_ICR) = 0x7ffu; /* clear pending */
  reg(UART_IMSC) = UART_IMSC_RXIM | UART_IMSC_RTIM;
  Intc::enable_irq(BOARD_IRQ_UART0);
  irq_ready_ = true;
}

void Uart::putc(char c) {
  ensure_init();
  while (reg(UART_FR) & UART_FR_TXFF) {
  }
  reg(UART_DR) = static_cast<uint32_t>(static_cast<unsigned char>(c));
  if (VirtioConsole::ready() && g_early_flushed) {
    VirtioConsole::write_kernel(&c, 1);
  } else {
    early_putc(c);
  }
}

void Uart::console_write(const char* data, size_t len) {
  if (data == nullptr || len == 0) {
    return;
  }
  for (size_t i = 0; i < len; i++) {
    if (data[i] == '\n') {
      putc('\r');
    }
    putc(data[i]);
  }
}

void Uart::write(const char* data, size_t len) { klog.write(data, len); }

void Uart::puts(const char* s) {
  if (s == nullptr) {
    return;
  }
  write(s, strlen(s));
}

void Uart::flush_early_to_virtio() {
  if (g_early_flushed || !VirtioConsole::ready()) {
    return;
  }
  if (g_early_len > 0) {
    VirtioConsole::write_kernel(g_early, g_early_len);
  }
  g_early_flushed = true;
  g_early_len = 0;
}

void Uart::push_byte(char c) {
  if (c == '\r') {
    c = '\n';
  }
  if (Process::tty_input_control(c)) {
    return;
  }
  if (rx_used_ >= k_rx_cap) {
    return; /* drop on overrun */
  }
  rx_[rx_tail_] = c;
  rx_tail_ = (rx_tail_ + 1) % k_rx_cap;
  rx_used_++;
}

size_t Uart::pop_bytes(char* dst, size_t n) {
  size_t got = 0;
  while (got < n && rx_used_ > 0) {
    dst[got++] = rx_[rx_head_];
    rx_head_ = (rx_head_ + 1) % k_rx_cap;
    rx_used_--;
  }
  return got;
}

void Uart::wake_pollers() { pollers_.wake_all(); }

void Uart::try_complete_reader() {
  if (reader_wait_ == nullptr || rx_used_ == 0) {
    return;
  }

  char tmp[64];
  size_t want = reader_len_;
  if (want > sizeof(tmp)) {
    want = sizeof(tmp);
  }
  size_t n = pop_bytes(tmp, want);
  if (n == 0) {
    return;
  }

  Process* saved = Process::current;
  Process::current = reader_proc_;
  if (reader_proc_ != nullptr && reader_proc_->as.root != nullptr) {
    reader_proc_->as.activate();
  }
  uintptr_t buf = reader_buf_;
  Thread* t = reader_wait_;
  reader_wait_ = nullptr;
  reader_proc_ = nullptr;
  reader_buf_ = 0;
  reader_len_ = 0;
  bool ok = UAccess::copyout(buf, tmp, n).has_value();
  Process::current = saved;
  if (saved != nullptr && saved->as.root != nullptr) {
    saved->as.activate();
  } else {
    AddrSpace::activate_kernel();
  }
  if (!ok) {
    /* Put bytes back so a retry can recover (best-effort). */
    for (size_t i = 0; i < n && rx_used_ < k_rx_cap; i++) {
      /* Re-push in order: prepend by walking backward into head. */
      rx_head_ = (rx_head_ + k_rx_cap - 1) % k_rx_cap;
      rx_[rx_head_] = tmp[n - 1 - i];
      rx_used_++;
    }
  }
  thread_complete_io(t, ok ? static_cast<int64_t>(n) : int64_t{-1});
  scheduler.wake(t);
}

bool Uart::cancel_reader_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<Uart*>(ctx);
  IrqSave lock;
  if (self->reader_wait_ != t) {
    return false;
  }
  self->reader_wait_ = nullptr;
  self->reader_proc_ = nullptr;
  self->reader_buf_ = 0;
  self->reader_len_ = 0;
  return true;
}

void Uart::handle_irq() {
  ensure_init();
  while ((reg(UART_FR) & UART_FR_RXFE) == 0) {
    uint32_t dr = reg(UART_DR);
    push_byte(static_cast<char>(dr & 0xffu));
  }
  reg(UART_ICR) = UART_IMSC_RXIM | UART_IMSC_RTIM;
  try_complete_reader();
  wake_pollers();
}

void Uart::queue_input(const char* data, size_t len) {
  if (data == nullptr || len == 0) {
    return;
  }
  if (VirtioConsole::ready()) {
    VirtioConsole::queue_input(data, len);
    return;
  }
  IrqSave lock;
  ensure_init();
  for (size_t i = 0; i < len; i++) {
    push_byte(data[i]);
  }
  try_complete_reader();
  wake_pollers();
}

void Uart::drain_rx() {
  if (VirtioConsole::ready()) {
    VirtioConsole::drain_rx();
  }
  IrqSave lock;
  ensure_init();
  while ((reg(UART_FR) & UART_FR_RXFE) == 0) {
    (void)reg(UART_DR);
  }
  reg(UART_ICR) = UART_IMSC_RXIM | UART_IMSC_RTIM;
  rx_head_ = 0;
  rx_tail_ = 0;
  rx_used_ = 0;
}

KResult<int64_t> Uart::read(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return int64_t{0};
  }
  if (auto st = Process::tty_check_read(); !st) {
    return kerr_t<int64_t>(st.error());
  }
  IrqSave lock;
  ensure_init();
  if (rx_used_ == 0) {
    if (reader_wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
        Process::current == nullptr) {
      return kerr_t<int64_t>(KError::Again);
    }
    reader_wait_ = scheduler.current;
    reader_proc_ = Process::current;
    reader_buf_ = user_buf;
    reader_len_ = len;
    thread_arm_io_cancel(scheduler.current, &Uart::cancel_reader_io, this, 0,
                         true);
    scheduler.current->state = THREAD_WAITING;
    return kerr_t<int64_t>(KError::IoBlock);
  }

  char tmp[64];
  size_t want = len < sizeof(tmp) ? len : sizeof(tmp);
  size_t n = pop_bytes(tmp, want);
  if (!UAccess::copyout(user_buf, tmp, n)) {
    for (size_t i = 0; i < n && rx_used_ < k_rx_cap; i++) {
      rx_head_ = (rx_head_ + k_rx_cap - 1) % k_rx_cap;
      rx_[rx_head_] = tmp[n - 1 - i];
      rx_used_++;
    }
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(n);
}

uint16_t Uart::poll(uint16_t events) const {
  IrqSave lock;
  uint16_t rev = 0;
  if ((events & DAVEOS_POLLIN) != 0 && rx_used_ > 0) {
    rev |= DAVEOS_POLLIN;
  }
  if ((events & DAVEOS_POLLOUT) != 0) {
    rev |= DAVEOS_POLLOUT;
  }
  return rev;
}

void Uart::poll_subscribe(PollWaiter* w) {
  IrqSave lock;
  pollers_.add(w);
}

void Uart::poll_unsubscribe(PollWaiter* w) {
  IrqSave lock;
  pollers_.remove(w);
}

Uart uart;

ConsoleDevice::ConsoleDevice(uint32_t rdev, const char* name, int flags)
    : LoadedDevice(rdev, name, flags) {}

KResult<std::unique_ptr<LoadedDevice>> ConsoleDevice::open(int flags) const {
  if (rdev_ == VFS_RDEV_TTY) {
    Process* p = Process::current;
    if (p == nullptr || p->ctty_rdev() == 0) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::NotFound);
    }
  }
  auto* inst = new (std::nothrow) ConsoleDevice(rdev_, name_, flags);
  if (inst == nullptr) {
    return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
  }
  if (rdev_ != VFS_RDEV_TTY && Process::current != nullptr) {
    Process::current->maybe_acquire_ctty(
        rdev_ != 0 ? rdev_ : VFS_RDEV_CONSOLE, flags);
  }
  return std::unique_ptr<LoadedDevice>(inst);
}

KResult<int64_t> ConsoleDevice::read(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_WRONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (VirtioConsole::ready()) {
    return VirtioConsole::read(user_buf, len);
  }
  return uart.read(user_buf, len);
}

KResult<int64_t> ConsoleDevice::write(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if (auto st = Process::tty_check_write(); !st) {
    return kerr_t<int64_t>(st.error());
  }
  char tmp[128];
  size_t done = 0;
  while (done < len) {
    size_t chunk = len - done;
    if (chunk > sizeof(tmp)) {
      chunk = sizeof(tmp);
    }
    if (!UAccess::copyin(tmp, user_buf + done, chunk)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    /* \n → \r\n for host terminals (same as Uart::write). */
    char out[256];
    size_t o = 0;
    for (size_t i = 0; i < chunk && o + 1 < sizeof(out); i++) {
      if (tmp[i] == '\n') {
        out[o++] = '\r';
      }
      out[o++] = tmp[i];
    }
    if (VirtioConsole::ready()) {
      VirtioConsole::write_kernel(out, o);
    } else {
      uart.console_write(tmp, chunk);
    }
    done += chunk;
  }
  return static_cast<int64_t>(len);
}

uint16_t ConsoleDevice::poll(uint16_t events) const {
  uint16_t want = 0;
  int acc = flags_ & VFS_O_ACCMODE;
  if (acc != VFS_O_WRONLY) {
    want |= (events & DAVEOS_POLLIN);
  }
  if (acc != VFS_O_RDONLY) {
    want |= (events & DAVEOS_POLLOUT);
  }
  if (VirtioConsole::ready()) {
    return VirtioConsole::poll(want);
  }
  return uart.poll(want);
}

void ConsoleDevice::poll_subscribe(PollWaiter* w) {
  if (VirtioConsole::ready()) {
    VirtioConsole::poll_subscribe(w);
    return;
  }
  uart.poll_subscribe(w);
}

void ConsoleDevice::poll_unsubscribe(PollWaiter* w) {
  if (VirtioConsole::ready()) {
    VirtioConsole::poll_unsubscribe(w);
    return;
  }
  uart.poll_unsubscribe(w);
}

namespace {

constexpr DaveOsTermios default_console_termios() {
  DaveOsTermios t{};
  t.c_iflag = 0000400;                  /* ICRNL */
  t.c_oflag = 0000001 | 0000004;        /* OPOST | ONLCR */
  t.c_cflag = 0000060 | 0000200;        /* CS8 | CREAD */
  t.c_lflag = 0000001 | 0000002 | 0000010 | 0000020 | 0000040 |
              0001000; /* ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL */
  t.c_cc[0] = 0x03;    /* VINTR: ^C */
  t.c_cc[1] = 0x1c;    /* VQUIT: ^\ */
  t.c_cc[2] = 0x7f;    /* VERASE: DEL */
  t.c_cc[3] = 0x15;    /* VKILL: ^U */
  t.c_cc[4] = 0x04;    /* VEOF: ^D */
  t.c_cc[5] = 0;       /* VTIME */
  t.c_cc[6] = 1;       /* VMIN */
  t.c_cc[10] = 0x1a;   /* VSUSP: ^Z */
  return t;
}

/* Advisory termios for the hardware/virtio console (see TODO 151). */
DaveOsTermios g_console_termios = default_console_termios();

}  // namespace

KResult<int64_t> ConsoleDevice::ioctl(unsigned long req, uintptr_t arg) {
  Process* p = Process::current;
  switch (req) {
    case DAVEOS_TIOCSCTTY: {
      /* Steal not supported; require session leader with no ctty. */
      if (p == nullptr || p->sid() != p->id || p->ctty_rdev() != 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      p->maybe_acquire_ctty(VFS_RDEV_CONSOLE, 0);
      if (p->ctty_rdev() == 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      return int64_t{0};
    }
    case DAVEOS_TIOCGPGRP: {
      if (p == nullptr || p->ctty_rdev() == 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      int32_t fg = static_cast<int32_t>(Process::tty_fg_pgid());
      if (arg != 0 && !UAccess::copyout(arg, &fg, sizeof(fg))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    case DAVEOS_TIOCSPGRP: {
      if (p == nullptr) {
        return kerr_t<int64_t>(KError::Inval);
      }
      int32_t pg = 0;
      if (arg == 0 || !UAccess::copyin(&pg, arg, sizeof(pg)) || pg <= 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      if (auto st = Process::tty_set_fg_pgid(static_cast<uint32_t>(pg)); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{0};
    }
    case DAVEOS_TIOCGWINSZ: {
      if (arg != 0) {
        uint16_t rows = 24;
        uint16_t cols = 80;
        if (VirtioConsole::ready()) {
          VirtioConsole::winsize(&rows, &cols);
        }
        struct {
          uint16_t ws_row;
          uint16_t ws_col;
          uint16_t ws_xpixel;
          uint16_t ws_ypixel;
        } ws = {rows, cols, 0, 0};
        if (!UAccess::copyout(arg, &ws, sizeof(ws))) {
          return kerr_t<int64_t>(KError::Fault);
        }
      }
      return int64_t{0};
    }
    case DAVEOS_TIOCSWINSZ: {
      if (arg == 0 || !VirtioConsole::ready()) {
        return kerr_t<int64_t>(KError::Inval);
      }
      struct {
        uint16_t ws_row;
        uint16_t ws_col;
        uint16_t ws_xpixel;
        uint16_t ws_ypixel;
      } ws{};
      if (!UAccess::copyin(&ws, arg, sizeof(ws))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      VirtioConsole::set_winsize(ws.ws_row, ws.ws_col);
      return int64_t{0};
    }
    case DAVEOS_TCGETS: {
      if (!UAccess::copyout(arg, &g_console_termios,
                            sizeof(g_console_termios))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    case DAVEOS_TCSETS:
    case DAVEOS_TCSETSW:
    case DAVEOS_TCSETSF: {
      DaveOsTermios in{};
      if (!UAccess::copyin(&in, arg, sizeof(in))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      g_console_termios = in;
      return int64_t{0};
    }
    default:
      return kerr_t<int64_t>(KError::Inval);
  }
}
