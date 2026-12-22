#pragma once

#include "loaded_device.h"

#include <cstddef>
#include <cstdint>

/*
 * Kernel log. printf and uart.puts/write append here. The bytes are the
 * same text the console shows (newlines, no CR). A ring drops the oldest
 * whole lines when it fills. The console mirror is on by default.
 *
 * syslog(2) uses the Linux action numbers (aarch64 __NR_syslog).
 * /dev/kmsg reads a snapshot taken at open and appends on write.
 */
inline constexpr int SYSLOG_ACTION_CLOSE = 0;
inline constexpr int SYSLOG_ACTION_OPEN = 1;
inline constexpr int SYSLOG_ACTION_READ = 2;
inline constexpr int SYSLOG_ACTION_READ_ALL = 3;
inline constexpr int SYSLOG_ACTION_READ_CLEAR = 4;
inline constexpr int SYSLOG_ACTION_CLEAR = 5;
inline constexpr int SYSLOG_ACTION_CONSOLE_OFF = 6;
inline constexpr int SYSLOG_ACTION_CONSOLE_ON = 7;
inline constexpr int SYSLOG_ACTION_CONSOLE_LEVEL = 8;
inline constexpr int SYSLOG_ACTION_SIZE_UNREAD = 9;
inline constexpr int SYSLOG_ACTION_SIZE_BUFFER = 10;

class Klog {
 public:
  static constexpr size_t k_cap = 64 * 1024;

  /* Record |data| and, when the console mirror is on, send it to the UART. */
  void write(const char* data, size_t len);
  void clear();
  void set_console(bool on);
  [[nodiscard]] bool console();
  [[nodiscard]] size_t size();

  /* Absolute sequence range retained at this instant. */
  void snapshot(uint64_t* cursor, uint64_t* end);
  /* Bytes of [cursor, end) still in the ring. Advances *cursor. */
  [[nodiscard]] size_t read_from(char* dst, size_t len, uint64_t* cursor,
                                 uint64_t end);
  [[nodiscard]] bool readable(uint64_t cursor, uint64_t end);

  /* Linux syslog(2). Returns a byte count, 0, or -1. */
  [[nodiscard]] int64_t syslog(int type, uintptr_t user_buf, int64_t len);

  /* Smoke: ring, console switch, line-aligned wrap, clear. */
  void self_check();

 private:
  void append(const char* data, size_t len);
  void drop_oldest_line();
  [[nodiscard]] size_t used_locked() const;
  [[nodiscard]] size_t copy_bytes(char* dst, size_t dst_len, uint64_t from,
                                  uint64_t to) const;
  [[nodiscard]] uint64_t tail_start(size_t want) const;
  [[nodiscard]] int64_t read_user(uintptr_t user, size_t want, bool do_clear);
  [[nodiscard]] bool contains(const char* needle);

  uint64_t start_seq_ = 0;
  uint64_t next_seq_ = 0;
  bool console_ = true;
  bool writing_ = false;
};

extern Klog klog;

/* /dev/kmsg. open() snapshots the ring; later reads stop at that point. */
class KmsgDevice final : public LoadedDevice {
 public:
  explicit KmsgDevice(int flags = 0);

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override;
  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  [[nodiscard]] uint32_t mode() const override;

 private:
  uint64_t cursor_ = 0;
  uint64_t end_ = 0;
};

/* Copy the next kernel printf/write into a buffer as well as the UART.
 * User fault reports use this so the text can also be written to the
 * process's terminal. Nested begin is ignored. */
void kernel_log_capture_begin();
void kernel_log_capture_end(const char** data, size_t* len);
