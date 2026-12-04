#include "klog.h"

#include "irqsave.h"
#include "poll.h"
#include "uaccess.h"
#include "uart.h"
#include "vfs.h"

#include <new>
#include <stdio.h>
#include <string.h>

/* BSS: boot does not run dynamic constructors. */
static char g_buf[Klog::k_cap];

Klog klog;

size_t Klog::used_locked() const {
  return static_cast<size_t>(next_seq_ - start_seq_);
}

void Klog::drop_oldest_line() {
  size_t n = used_locked();
  if (n == 0) {
    return;
  }
  size_t base = static_cast<size_t>(start_seq_ % k_cap);
  size_t drop = n;
  for (size_t i = 0; i < n; i++) {
    if (g_buf[(base + i) % k_cap] == '\n') {
      drop = i + 1;
      break;
    }
  }
  start_seq_ += drop;
}

void Klog::append(const char* data, size_t len) {
  if (len >= k_cap) {
    data += len - k_cap;
    len = k_cap;
    start_seq_ = next_seq_;
  }
  while (used_locked() + len > k_cap) {
    drop_oldest_line();
  }
  size_t idx = static_cast<size_t>(next_seq_ % k_cap);
  size_t first = k_cap - idx;
  if (first > len) {
    first = len;
  }
  memcpy(g_buf + idx, data, first);
  if (len > first) {
    memcpy(g_buf, data + first, len - first);
  }
  next_seq_ += len;
}

void Klog::write(const char* data, size_t len) {
  if (data == nullptr || len == 0) {
    return;
  }
  bool mirror = false;
  {
    IrqSave lock;
    if (writing_) {
      append(data, len);
      return;
    }
    writing_ = true;
    append(data, len);
    mirror = console_;
  }
  if (mirror) {
    uart.console_write(data, len);
  }
  {
    IrqSave lock;
    writing_ = false;
  }
}

void Klog::clear() {
  IrqSave lock;
  start_seq_ = next_seq_;
}

void Klog::set_console(bool on) {
  IrqSave lock;
  console_ = on;
}

bool Klog::console() {
  IrqSave lock;
  return console_;
}

size_t Klog::size() {
  IrqSave lock;
  return used_locked();
}

void Klog::snapshot(uint64_t* cursor, uint64_t* end) {
  IrqSave lock;
  if (cursor != nullptr) {
    *cursor = start_seq_;
  }
  if (end != nullptr) {
    *end = next_seq_;
  }
}

size_t Klog::copy_bytes(char* dst, size_t dst_len, uint64_t from,
                        uint64_t to) const {
  if (from < start_seq_) {
    from = start_seq_;
  }
  if (to > next_seq_) {
    to = next_seq_;
  }
  if (dst == nullptr || dst_len == 0 || from >= to) {
    return 0;
  }
  size_t n = static_cast<size_t>(to - from);
  if (n > dst_len) {
    n = dst_len;
  }
  size_t idx = static_cast<size_t>(from % k_cap);
  size_t first = k_cap - idx;
  if (first > n) {
    first = n;
  }
  memcpy(dst, g_buf + idx, first);
  if (n > first) {
    memcpy(dst + first, g_buf, n - first);
  }
  return n;
}

size_t Klog::read_from(char* dst, size_t len, uint64_t* cursor, uint64_t end) {
  if (cursor == nullptr) {
    return 0;
  }
  IrqSave lock;
  uint64_t from = *cursor;
  size_t n = copy_bytes(dst, len, from, end);
  if (from < start_seq_) {
    from = start_seq_;
  }
  *cursor = from + n;
  return n;
}

bool Klog::readable(uint64_t cursor, uint64_t end) {
  IrqSave lock;
  if (cursor < start_seq_) {
    cursor = start_seq_;
  }
  if (end > next_seq_) {
    end = next_seq_;
  }
  return cursor < end;
}

uint64_t Klog::tail_start(size_t want) const {
  size_t have = used_locked();
  if (want > have) {
    want = have;
  }
  uint64_t from = next_seq_ - want;
  if (from <= start_seq_) {
    return start_seq_;
  }
  uint64_t i = from;
  while (i < next_seq_) {
    char c = g_buf[static_cast<size_t>(i % k_cap)];
    i++;
    if (c == '\n') {
      return i;
    }
  }
  return from;
}

int64_t Klog::read_user(uintptr_t user, size_t want, bool do_clear) {
  uint64_t from = 0;
  uint64_t to = 0;
  {
    IrqSave lock;
    to = next_seq_;
    from = tail_start(want);
  }
  size_t copied = 0;
  while (from < to) {
    char tmp[256];
    size_t n = 0;
    {
      IrqSave lock;
      if (from < start_seq_) {
        from = start_seq_;
      }
      if (from >= to || from >= next_seq_) {
        from = to;
        break;
      }
      n = copy_bytes(tmp, sizeof(tmp), from, to);
      from += n;
    }
    if (n == 0) {
      break;
    }
    if (!UAccess::copyout(user + copied, tmp, n)) {
      return -1;
    }
    copied += n;
  }
  if (do_clear) {
    clear();
  }
  return static_cast<int64_t>(copied);
}

int64_t Klog::syslog(int type, uintptr_t user_buf, int64_t len) {
  switch (type) {
    case SYSLOG_ACTION_CLOSE:
    case SYSLOG_ACTION_OPEN:
      return 0;
    case SYSLOG_ACTION_READ_ALL:
    case SYSLOG_ACTION_READ_CLEAR: {
      if (len < 0) {
        return -1;
      }
      if (len == 0) {
        if (type == SYSLOG_ACTION_READ_CLEAR) {
          clear();
        }
        return 0;
      }
      if (user_buf == 0) {
        return -1;
      }
      return read_user(user_buf, static_cast<size_t>(len),
                       type == SYSLOG_ACTION_READ_CLEAR);
    }
    case SYSLOG_ACTION_CLEAR:
      clear();
      return 0;
    case SYSLOG_ACTION_CONSOLE_OFF:
      set_console(false);
      return 0;
    case SYSLOG_ACTION_CONSOLE_ON:
      set_console(true);
      return 0;
    case SYSLOG_ACTION_CONSOLE_LEVEL:
      if (len < 0 || len > 8) {
        return -1;
      }
      set_console(len > 0);
      return 0;
    case SYSLOG_ACTION_SIZE_UNREAD:
      return static_cast<int64_t>(size());
    case SYSLOG_ACTION_SIZE_BUFFER:
      return static_cast<int64_t>(k_cap);
    default:
      return -1;
  }
}

bool Klog::contains(const char* needle) {
  if (needle == nullptr || needle[0] == '\0') {
    return false;
  }
  size_t nlen = strlen(needle);
  IrqSave lock;
  size_t used = used_locked();
  if (nlen > used) {
    return false;
  }
  size_t base = static_cast<size_t>(start_seq_ % k_cap);
  for (size_t i = 0; i + nlen <= used; i++) {
    bool match = true;
    for (size_t j = 0; j < nlen; j++) {
      if (g_buf[(base + i + j) % k_cap] != needle[j]) {
        match = false;
        break;
      }
    }
    if (match) {
      return true;
    }
  }
  return false;
}

void Klog::self_check() {
  auto fail = [this](const char* why) {
    set_console(true);
    printf("klog FAIL: %s\n", why);
    for (;;) {
    }
  };

  if (!contains("Hello from DaveOS")) {
    fail("missing boot line");
  }
  write("klog-marker-ok\n", sizeof("klog-marker-ok\n") - 1);
  if (!contains("klog-marker-ok")) {
    fail("marker");
  }

  bool saved = console();
  set_console(false);
  if (console()) {
    fail("console off");
  }
  write("klog-silent-ok\n", sizeof("klog-silent-ok\n") - 1);
  set_console(true);
  if (!console()) {
    fail("console on");
  }
  if (!contains("klog-silent-ok")) {
    fail("silent line");
  }
  set_console(saved);

  set_console(false);
  static constexpr char k_line[] = "0123456789abcd\n";
  static constexpr size_t k_line_len = sizeof(k_line) - 1;
  size_t rounds = (k_cap / k_line_len) + 4;
  for (size_t i = 0; i < rounds; i++) {
    write(k_line, k_line_len);
  }
  write("KLOGWRAP\n", sizeof("KLOGWRAP\n") - 1);
  set_console(saved);

  if (!contains("KLOGWRAP")) {
    fail("wrap tail");
  }
  if (contains("klog-marker-ok")) {
    fail("wrap kept old line");
  }
  char head = 0;
  uint64_t cursor = 0;
  uint64_t end = 0;
  snapshot(&cursor, &end);
  if (read_from(&head, 1, &cursor, end) != 1 || head != '0') {
    fail("wrap alignment");
  }
  if (size() == 0 || size() > k_cap) {
    fail("wrap size");
  }

  clear();
  if (size() != 0 || contains("KLOGWRAP")) {
    fail("clear");
  }
  set_console(saved);
  printf("klog ok\n");
}

KmsgDevice::KmsgDevice(int flags)
    : LoadedDevice(VFS_RDEV_KMSG, "kmsg", flags) {}

KResult<std::unique_ptr<LoadedDevice>> KmsgDevice::open(int flags) const {
  auto* inst = new (std::nothrow) KmsgDevice(flags);
  if (inst == nullptr) {
    return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
  }
  klog.snapshot(&inst->cursor_, &inst->end_);
  return std::unique_ptr<LoadedDevice>(inst);
}

KResult<int64_t> KmsgDevice::read(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_WRONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0 || !klog.readable(cursor_, end_)) {
    return int64_t{0};
  }
  char tmp[256];
  size_t want = len < sizeof(tmp) ? len : sizeof(tmp);
  size_t n = klog.read_from(tmp, want, &cursor_, end_);
  if (n == 0) {
    return int64_t{0};
  }
  if (!UAccess::copyout(user_buf, tmp, n)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(n);
}

KResult<int64_t> KmsgDevice::write(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  bool nl = false;
  size_t done = 0;
  while (done < len) {
    char tmp[256];
    size_t chunk = len - done;
    if (chunk > sizeof(tmp)) {
      chunk = sizeof(tmp);
    }
    if (!UAccess::copyin(tmp, user_buf + done, chunk)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    klog.write(tmp, chunk);
    nl = tmp[chunk - 1] == '\n';
    done += chunk;
  }
  if (!nl) {
    klog.write("\n", 1);
  }
  return static_cast<int64_t>(len);
}

uint16_t KmsgDevice::poll(uint16_t events) const {
  uint16_t rev = 0;
  if ((events & DAVEOS_POLLIN) != 0 && klog.readable(cursor_, end_)) {
    rev |= DAVEOS_POLLIN;
  }
  if ((events & DAVEOS_POLLOUT) != 0 &&
      (flags_ & VFS_O_ACCMODE) != VFS_O_RDONLY) {
    rev |= DAVEOS_POLLOUT;
  }
  return rev;
}

uint32_t KmsgDevice::mode() const { return VFS_S_IFCHR | 0644; }
