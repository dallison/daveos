#pragma once

/*
 * Pseudo terminals. /dev/ptmx opens a master and allocates a pair; the
 * slave is /dev/pts/N (rdev VFS_RDEV_PTS_BASE + N, N < kPtyCount). Each pair
 * has a termios line discipline: ICRNL, IGNCR, INLCR, ISIG (VINTR, VQUIT,
 * VSUSP), ICANON with VERASE / VKILL / VEOF, ECHO / ECHOE / ECHOK / ECHONL /
 * ECHOCTL, and OPOST with ONLCR. A canonical slave read blocks until a line
 * is complete. A non-canonical read honors VMIN and VTIME (the timer is the
 * CPU-0 clock). Reads and writes block when a ring is full.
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

/* True when the pty slave |rdev| has TOSTOP set. False if |rdev| is not an
 * allocated slave. */
[[nodiscard]] bool pty_tostop(uint32_t rdev);

/* Queue |data| as slave output so the terminal (master) displays it.
 * Used for kernel fault reports. Drops whatever does not fit. */
void pty_kernel_output(uint32_t rdev, const char* data, size_t len);

/* Directory of kPtyCount character nodes 0..N-1 for mounting on /dev/pts. */
[[nodiscard]] KRefPtr<Vnode> pty_make_pts_root();

/* Soonest armed VTIME, or UINT64_MAX. The CPU-0 timer calls the service. */
[[nodiscard]] uint64_t pty_next_deadline_ns();
void pty_service_timeouts(uint64_t now_mono_ns);

/* USB keyboard byte. If the focused pty has ISIG and |c| is VINTR, VQUIT,
 * or VSUSP, signal the foreground group now and return true. The caller
 * must not also queue that byte for the window manager. */
[[nodiscard]] bool pty_keyboard_signal(uint8_t c);

/* One open end of a pty pair: the master (/dev/ptmx) or a slave (/dev/pts/N). */
class PtyEnd final : public LoadedDevice {
 public:
  PtyEnd(uint32_t rdev, const char* name, Pair* pair, bool master, int flags);
  ~PtyEnd() override;

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override;
  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  /* TCGETS/TCSETS*, TIOCGPTN, TIOCSPTLCK, window size, FIONREAD, TIOCSCTTY,
   * TIOCGPGRP, TIOCSPGRP. Returns the request result (0 or a value). */
  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req,
                                       uintptr_t arg) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;

 private:
  Pair* pair_;
  bool master_;
};
