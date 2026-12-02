#pragma once

/*
 * Pseudo terminals. /dev/ptmx opens a master and allocates a pair; the
 * slave is /dev/pts/N (rdev VFS_RDEV_PTS_BASE + N, N < kPtyCount). Each pair
 * has a termios line discipline: ICRNL, IGNCR, INLCR, ISIG (VINTR, VQUIT,
 * VSUSP), ICANON with VERASE / VKILL / VEOF, ECHO / ECHOE / ECHOK / ECHONL /
 * ECHOCTL, and OPOST with ONLCR. A slave read blocks until a line is complete
 * in canonical mode; reads and writes block when a ring is full.
 *
 * Foreground process group and window size are per pair. The console keeps
 * its own job-control state in process.cc.
 */

#include "device.h"
#include "kref.h"
#include "kresult.h"
#include "loaded_device.h"
#include "vfs.h"

#include <memory>
#include <stddef.h>
#include <stdint.h>

struct PollWaiter;
struct Pair;

inline constexpr uint32_t kPtyCount = 16;

/* Registers /dev/ptmx and the kPtyCount slave prototypes in DevRegistry. */
[[nodiscard]] bool pty_register();

/* Foreground process group slot of the pty slave |rdev|, or null if |rdev|
 * is not an allocated slave. */
[[nodiscard]] uint32_t* pty_fg_slot(uint32_t rdev);

/* Directory of kPtyCount character nodes 0..N-1 for mounting on /dev/pts. */
[[nodiscard]] KRefPtr<Vnode> pty_make_pts_root();

/* TCGETS / TCSETS on the console. The console has no line discipline, so the
 * stored termios is advisory. Returns -1 for requests it does not handle. */
[[nodiscard]] int64_t console_termios_ioctl(unsigned long req, uintptr_t arg);

/* One open end of a pty pair: the master (/dev/ptmx) or a slave (/dev/pts/N). */
class PtyEnd final : public LoadedDevice {
 public:
  PtyEnd(uint32_t rdev, const char* name, Pair* pair, bool master, int flags);
  ~PtyEnd() override;

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override;
  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter* w) override;
  void poll_unsubscribe(PollWaiter* w) override;
  [[nodiscard]] bool is_terminal() const override { return true; }
  [[nodiscard]] PtyEnd* as_pty() override { return this; }

  /* TCGETS/TCSETS*, TIOCGPTN, TIOCSPTLCK, window size, FIONREAD, TIOCSCTTY,
   * TIOCGPGRP, TIOCSPGRP. Returns the request result (0 or a value). */
  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req, uintptr_t arg);

 private:
  Pair* pair_;
  bool master_;
};
