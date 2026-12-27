#include "uart.h"

#include "boot_timer.h"
#include "cpu.h"
#include "daveos_syscalls.h"
#include "dev_registry.h"
#include "intc.h"
#include "klog.h"
#include "irqsave.h"
#include "poll.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "timer.h"
#include "tty_vmin.h"
#include "uaccess.h"
#include "vfs.h"
#include "virtio_console.h"
#include "vmm.h"

#include <new>
#include <string.h>
#include <string_view>

#define UART_DR 0x00u
#define UART_FR 0x18u
#define UART_IBRD 0x24u
#define UART_FBRD 0x28u
#define UART_LCRH 0x2cu
#define UART_CR 0x30u
#define UART_IMSC 0x38u
#define UART_ICR 0x44u

#define UART_FR_BUSY (1u << 3)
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

void Uart::set_baud(uint32_t baud) {
  if (baud == 0) {
    baud = BOARD_UART_DEFAULT_BAUD;
  }
#if defined(DAVEOS_BOARD_RPI4)
  /*
   * Firmware/U-Boot already programmed IBRD/FBRD for 115200 against the
   * live PL011 clock. BOARD_UART_CLK_HZ (48 MHz) is only a guess — writing
   * new divisors garbles the console on real Pi 4. Keep the hardware rate;
   * record the requested baud for termios.
   */
  baud_ = baud;
  ready_ = true;
  return;
#else
  /* divisor = CLK / (16 * baud); IBRD = floor, FBRD = frac * 64. */
  uint64_t const clk = BOARD_UART_CLK_HZ;
  uint64_t const div = (clk * 64u) / (16u * static_cast<uint64_t>(baud));
  uint32_t ibrd = static_cast<uint32_t>(div / 64u);
  uint32_t fbrd = static_cast<uint32_t>(div % 64u);
  if (ibrd == 0) {
    ibrd = 1;
    fbrd = 0;
  }
  reg(UART_CR) = 0;
  reg(UART_IBRD) = ibrd;
  reg(UART_FBRD) = fbrd;
  reg(UART_LCRH) = UART_LCRH_FEN | UART_LCRH_WLEN_8;
  reg(UART_CR) = UART_CR_UARTEN | UART_CR_TXE | UART_CR_RXE;
  baud_ = baud;
  ready_ = true;
#endif
}

void Uart::ensure_init() {
  if (ready_) {
    return;
  }
#if defined(DAVEOS_BOARD_RPI4)
  /* Adopt the live UART; do not reprogram baud (see set_baud). */
  baud_ = BOARD_UART_DEFAULT_BAUD;
  ready_ = true;
#else
  /* Program the PL011; QEMU ignores baud, real hardware will not. */
  set_baud(BOARD_UART_DEFAULT_BAUD);
#endif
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
  /* Wait for TX FIFO space, store, then drain. On BCM2711 a bare TXFF
   * poll still dropped bytes (mashed serial: "helfram…ve0osrandom"); BUSY
   * plus a DMA barrier keeps each character on the wire before the next
   * store. */
  while (reg(UART_FR) & UART_FR_TXFF) {
  }
  cpu_dma_barrier();
  reg(UART_DR) = static_cast<uint32_t>(static_cast<unsigned char>(c));
  cpu_dma_barrier();
  while (reg(UART_FR) & UART_FR_BUSY) {
  }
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
  if (!console_accept_input(&c)) {
    return;
  }
  if (rx_used_ >= k_rx_cap) {
    return; /* drop on overrun */
  }
  rx_[rx_tail_] = c;
  rx_tail_ = (rx_tail_ + 1) % k_rx_cap;
  rx_used_++;
  console_note_queued_byte();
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
  if (reader_wait_ == nullptr) {
    return;
  }
  const int act = console_reader_action(rx_used_, reader_len_);
  if (act == -2) {
    return;
  }

  char tmp[64];
  size_t n = 0;
  if (act > 0) {
    size_t want = static_cast<size_t>(act);
    if (want > sizeof(tmp)) {
      want = sizeof(tmp);
    }
    if (want > reader_len_) {
      want = reader_len_;
    }
    n = pop_bytes(tmp, want);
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
  bool ok = n == 0 || UAccess::copyout(buf, tmp, n).has_value();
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
  thread_complete_io(*t, ok ? static_cast<int64_t>(n) : int64_t{-1});
  scheduler.wake(*t);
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
  console_vtime_disarm();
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
  const ConsoleTermBits bits = console_term_bits();
  const bool nb = io_nonblock_now();
  const TtyMin d = tty_min_decision(bits.canon, bits.vmin, bits.vtime, rx_used_,
                                    len, nb, false);
  if (d == TtyMin::ReadyZero) {
    console_vtime_disarm();
    return int64_t{0};
  }
  if (d == TtyMin::Ready) {
    console_vtime_disarm();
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
  if (reader_wait_ != nullptr || nb || scheduler.current == nullptr ||
      Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Again);
  }
  reader_wait_ = scheduler.current;
  reader_proc_ = Process::current;
  reader_buf_ = user_buf;
  reader_len_ = len;
  thread_arm_io_cancel(*scheduler.current, &Uart::cancel_reader_io, this, 0,
                       true);
  scheduler.current->state = THREAD_WAITING;
  if (d == TtyMin::WaitTimer) {
    console_arm_vtime();
  }
  return kerr_t<int64_t>(KError::IoBlock);
}

void Uart::recheck_reader() {
  IrqSave lock;
  try_complete_reader();
  wake_pollers();
}

void Uart::on_vtime() {
  IrqSave lock;
  if (reader_wait_ == nullptr) {
    console_tty_clear_force();
    return;
  }
  try_complete_reader();
  wake_pollers();
}

uint16_t Uart::poll(uint16_t events) const {
  IrqSave lock;
  uint16_t rev = 0;
  const ConsoleTermBits bits = console_term_bits();
  const size_t need = tty_poll_need(bits.canon, bits.vmin, bits.vtime);
  if ((events & DAVEOS_POLLIN) != 0 && rx_used_ >= need) {
    rev |= DAVEOS_POLLIN;
  }
  if ((events & DAVEOS_POLLOUT) != 0) {
    rev |= DAVEOS_POLLOUT;
  }
  return rev;
}

void Uart::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.add(&w);
}

void Uart::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.remove(&w);
}

Uart uart;

ConsoleDevice::ConsoleDevice(uint32_t rdev, const char* name, int flags)
    : LoadedDevice(rdev, name, flags) {}

KResult<std::unique_ptr<LoadedDevice>> ConsoleDevice::open(int flags) const {
  if (rdev_ == VFS_RDEV_TTY) {
    /* /dev/tty is this process's controlling terminal. The console is that
     * terminal only when the session is the console. */
    Process* p = Process::current;
    uint32_t ctty = p != nullptr ? p->ctty_rdev() : 0;
    if (ctty == 0 || ctty == VFS_RDEV_TTY) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::NotFound);
    }
    return DevRegistry::open(ctty, flags | VFS_O_NOCTTY);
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
    boot_timer.note_console(std::string_view(tmp, chunk));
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

void ConsoleDevice::poll_subscribe(PollWaiter& w) {
  if (VirtioConsole::ready()) {
    VirtioConsole::poll_subscribe(w);
    return;
  }
  uart.poll_subscribe(w);
}

void ConsoleDevice::poll_unsubscribe(PollWaiter& w) {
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
  t.c_ispeed = BOARD_UART_DEFAULT_BAUD;
  t.c_ospeed = BOARD_UART_DEFAULT_BAUD;
  return t;
}

void console_apply_baud(const DaveOsTermios& t) {
  uint32_t baud = t.c_ospeed != 0 ? t.c_ospeed : t.c_ispeed;
  if (baud == 0) {
    baud = BOARD_UART_DEFAULT_BAUD;
  }
  uart.set_baud(baud);
}

/* Stored termios. Boot does not run global constructors, so the default is
 * applied on first use rather than by this initializer. Input flags, ISIG,
 * and non-canonical VMIN/VTIME are applied. Canonical assembly and echo stay
 * in the reader. */
DaveOsTermios g_console_termios{};
bool g_termios_inited = false;

void console_termios_ensure() {
  if (g_termios_inited) {
    return;
  }
  g_console_termios = default_console_termios();
  g_termios_inited = true;
}

constexpr uint32_t kIcrnl = 0000400;
constexpr uint32_t kIgncr = 0000200;
constexpr uint32_t kInlcr = 0000100;
constexpr uint32_t kIsig = 0000001;
constexpr uint32_t kIcanon = 0000002;
constexpr uint32_t kTostop = 0000400;
constexpr size_t kVtime = 5;
constexpr size_t kVmin = 6;
constexpr size_t kVintr = 0;
constexpr size_t kVquit = 1;
constexpr size_t kVsusp = 10;

bool g_vtime_armed = false;
uint64_t g_vtime_deadline_ns = 0;
bool g_vtime_touch = false;
bool g_vtime_force = false;

}  // namespace

ConsoleSignals console_signals() {
  console_termios_ensure();
  ConsoleSignals s;
  s.isig = (g_console_termios.c_lflag & kIsig) != 0;
  s.vintr = g_console_termios.c_cc[kVintr];
  s.vquit = g_console_termios.c_cc[kVquit];
  s.vsusp = g_console_termios.c_cc[kVsusp];
  return s;
}

ConsoleTermBits console_term_bits() {
  console_termios_ensure();
  ConsoleTermBits b;
  b.canon = (g_console_termios.c_lflag & kIcanon) != 0;
  b.vmin = g_console_termios.c_cc[kVmin];
  b.vtime = g_console_termios.c_cc[kVtime];
  return b;
}

bool console_tostop() {
  console_termios_ensure();
  return (g_console_termios.c_lflag & kTostop) != 0;
}

bool console_accept_input(char* c) {
  console_termios_ensure();
  unsigned char ch = static_cast<unsigned char>(*c);
  const uint32_t ifl = g_console_termios.c_iflag;
  if (ch == '\r') {
    if ((ifl & kIgncr) != 0) {
      return false;
    }
    if ((ifl & kIcrnl) != 0) {
      ch = '\n';
    }
  } else if (ch == '\n' && (ifl & kInlcr) != 0) {
    ch = '\r';
  }
  *c = static_cast<char>(ch);
  return !Process::tty_input_control(*c);
}

void console_note_queued_byte() { g_vtime_touch = true; }

void console_vtime_disarm() {
  g_vtime_armed = false;
  g_vtime_touch = false;
  g_vtime_force = false;
}

void console_arm_vtime() {
  const ConsoleTermBits b = console_term_bits();
  if (b.canon || b.vtime == 0) {
    g_vtime_armed = false;
    return;
  }
  const uint64_t now = timer.monotonic_ns();
  const uint64_t add = static_cast<uint64_t>(b.vtime) * kTtyDecisecondNs;
  g_vtime_deadline_ns = now > UINT64_MAX - add ? UINT64_MAX : now + add;
  g_vtime_armed = true;
  cpu_memory_barrier();
  timer.reprogram();
}

void console_tty_force_timeout() { g_vtime_force = true; }

void console_tty_clear_force() { g_vtime_force = false; }

int console_reader_action(size_t have, size_t req) {
  const ConsoleTermBits b = console_term_bits();
  if (g_vtime_force) {
    g_vtime_force = false;
    g_vtime_armed = false;
    g_vtime_touch = false;
    if (have == 0 && (b.canon || b.vmin > 0)) {
      return -2;
    }
    if (have == 0) {
      return -1;
    }
    return static_cast<int>(have < req ? have : req);
  }
  const TtyMin d =
      tty_min_decision(b.canon, b.vmin, b.vtime, have, req, false, false);
  if (d == TtyMin::Wait) {
    g_vtime_touch = false;
    return -2;
  }
  if (d == TtyMin::WaitTimer) {
    const bool restart = g_vtime_touch && b.vmin > 0;
    g_vtime_touch = false;
    if (restart || !g_vtime_armed) {
      console_arm_vtime();
    }
    return -2;
  }
  g_vtime_armed = false;
  g_vtime_touch = false;
  if (d == TtyMin::ReadyZero || have == 0) {
    return -1;
  }
  return static_cast<int>(have < req ? have : req);
}

uint64_t console_tty_next_deadline_ns() {
  return g_vtime_armed ? g_vtime_deadline_ns : UINT64_MAX;
}

void console_tty_service_timeouts(uint64_t now_mono_ns) {
  if (!g_vtime_armed || g_vtime_deadline_ns > now_mono_ns) {
    return;
  }
  g_vtime_armed = false;
  console_tty_force_timeout();
  if (VirtioConsole::ready()) {
    VirtioConsole::on_vtime();
  } else {
    uart.on_vtime();
  }
}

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
    case DAVEOS_TIOCGSID: {
      if (p == nullptr || p->ctty_rdev() == 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      int32_t sid = static_cast<int32_t>(p->sid());
      if (arg != 0 && !UAccess::copyout(arg, &sid, sizeof(sid))) {
        return kerr_t<int64_t>(KError::Fault);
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
      console_termios_ensure();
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
      g_termios_inited = true;
      console_apply_baud(in);
      if (req == DAVEOS_TCSETSF) {
        console_vtime_disarm();
        uart.drain_rx();
      }
      if (VirtioConsole::ready()) {
        VirtioConsole::recheck_reader();
      } else {
        uart.recheck_reader();
      }
      return int64_t{0};
    }
    case DAVEOS_TCSBRK:
    case DAVEOS_TCXONC:
      return int64_t{0};
    case DAVEOS_TCFLSH: {
      if (arg > 2) {
        return kerr_t<int64_t>(KError::Inval);
      }
      if (arg == 0 || arg == 2) { /* TCIFLUSH / TCIOFLUSH */
        console_vtime_disarm();
        uart.drain_rx();
      }
      return int64_t{0};
    }
    default:
      return kerr_t<int64_t>(KError::Inval);
  }
}
