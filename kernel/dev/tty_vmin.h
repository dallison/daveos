#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * POSIX non-canonical read (ICANON clear). VTIME is in deciseconds.
 *
 *   MIN > 0, TIME == 0  block until MIN bytes are queued
 *   MIN == 0, TIME > 0  return on the first byte, or 0 when TIME expires
 *   MIN > 0, TIME > 0   wait for the first byte, then return at MIN bytes
 *                       or when TIME passes since the previous byte
 *   MIN == 0, TIME == 0 return what is queued, or 0
 *
 * The threshold is never above the caller's buffer. O_NONBLOCK ignores
 * MIN/TIME: queued bytes, or a wait the caller turns into EAGAIN. A hangup
 * delivers what is left and then zero. Poll uses Linux's rule: VMIN bytes
 * only when VTIME is 0 and VMIN is non-zero, otherwise one byte.
 */

inline constexpr uint64_t kTtyDecisecondNs = 100000000ull;

enum class TtyMin : uint8_t {
  Wait,       /* block with no timer */
  WaitTimer,  /* block and arm VTIME */
  Ready,      /* a positive count is queued */
  ReadyZero,  /* succeed with zero bytes */
};

inline constexpr TtyMin tty_min_decision(bool canon, uint8_t vmin, uint8_t vtime,
                               size_t have, size_t req, bool nonblock,
                               bool hungup) {
  if (hungup) {
    return have > 0 ? TtyMin::Ready : TtyMin::ReadyZero;
  }
  if (nonblock) {
    return have > 0 ? TtyMin::Ready : TtyMin::Wait;
  }
  if (canon) {
    return have > 0 ? TtyMin::Ready : TtyMin::Wait;
  }
  if (vmin == 0 && vtime == 0) {
    return have > 0 ? TtyMin::Ready : TtyMin::ReadyZero;
  }
  const size_t need =
      static_cast<size_t>(vmin) < req ? static_cast<size_t>(vmin) : req;
  if (need > 0 && have >= need) {
    return TtyMin::Ready;
  }
  if (vmin == 0) {
    return have > 0 ? TtyMin::Ready : TtyMin::WaitTimer;
  }
  if (vtime > 0 && have > 0) {
    return TtyMin::WaitTimer;
  }
  return TtyMin::Wait;
}

/* Bytes poll/select should see before reporting readable. */
inline constexpr size_t tty_poll_need(bool canon, uint8_t vmin, uint8_t vtime) {
  if (!canon && vtime == 0 && vmin > 0) {
    return static_cast<size_t>(vmin);
  }
  return 1;
}
