#pragma once

#include "daveos_syscalls.h"

#include <concepts>
#include <cstdint>
#include <expected>
#include <string_view>
#include <type_traits>
#include <utility>

/*
 * Typed fallible results for kernel APIs. Prefer KResult inside the kernel;
 * at the syscall ABI boundary use kstatus_to_errno() so EL0 sees -DAVEOS_E*.
 */

enum class KError : int {
  Ok = 0,
  Inval = 1,
  Nomem = 2,
  IoBlock = 3, /* must sched_block_switch; numeric twin of VFS_IO_BLOCK */
  Fault = 4,
  NotFound = 5,
  Again = 6,
  Exist = 7,
  Intr = 8, /* interrupted by signal; maps to -DAVEOS_EINTR */
  Nxio = 9, /* no such device or address; maps to -DAVEOS_ENXIO */
  Loop = 10, /* O_NOFOLLOW hit a symlink; maps to -DAVEOS_ELOOP */
  Srch = 11, /* no such process; maps to -DAVEOS_ESRCH */
  Notsup = 12, /* maps to -DAVEOS_ENOTSUP */
  Perm = 13,   /* maps to -DAVEOS_EPERM */
  Busy = 14,   /* maps to -DAVEOS_EBUSY */
  Acces = 15,  /* maps to -DAVEOS_EACCES */
  NotDir = 16, /* maps to -DAVEOS_ENOTDIR */
  IsDir = 17,  /* maps to -DAVEOS_EISDIR */
  ConnRefused = 18, /* maps to -DAVEOS_ECONNREFUSED */
  ConnReset = 19,   /* maps to -DAVEOS_ECONNRESET */
  Badf = 20,        /* maps to -DAVEOS_EBADF */
  Xdev = 21,
  TimedOut = 22,
  Io = 23, /* maps to -DAVEOS_EIO */
};

template <class T>
using KResult = std::expected<T, KError>;

using KStatus = KResult<void>;

/* Outside the Linux errno range so a leaked marker is not ESRCH. */
inline constexpr int64_t k_io_block_errno = -4096;
inline constexpr int64_t k_intr_errno = -4; /* -DAVEOS_EINTR */

[[nodiscard]] constexpr KStatus kok() noexcept { return {}; }

[[nodiscard]] constexpr KStatus kerr(KError e) noexcept {
  return std::unexpected(e);
}

template <class T>
[[nodiscard]] constexpr KResult<T> kerr_t(KError e) noexcept {
  return std::unexpected(e);
}

[[nodiscard]] constexpr bool kfailed(const KStatus& s) noexcept {
  return !s.has_value();
}

template <class T>
[[nodiscard]] constexpr bool kfailed(const KResult<T>& r) noexcept {
  return !r.has_value();
}

[[nodiscard]] constexpr bool kis_block(const KStatus& s) noexcept {
  return !s.has_value() && s.error() == KError::IoBlock;
}

template <class T>
[[nodiscard]] constexpr bool kis_block(const KResult<T>& r) noexcept {
  return !r.has_value() && r.error() == KError::IoBlock;
}

/* Negated guest errno. IoBlock and Intr stay as the in-kernel markers.
 * NotFound is -DAVEOS_ENOENT, which is -2 because ENOENT is 2. */
[[nodiscard]] constexpr int64_t kerror_to_errno(KError e) noexcept {
  if (e == KError::Ok) {
    return 0;
  }
  if (e == KError::Inval) {
    return -DAVEOS_EINVAL;
  }
  if (e == KError::Nomem) {
    return -DAVEOS_ENOMEM;
  }
  if (e == KError::IoBlock) {
    return k_io_block_errno;
  }
  if (e == KError::Fault) {
    return -DAVEOS_EFAULT;
  }
  if (e == KError::NotFound) {
    return -DAVEOS_ENOENT;
  }
  if (e == KError::Again) {
    return -DAVEOS_EAGAIN;
  }
  if (e == KError::Exist) {
    return -DAVEOS_EEXIST;
  }
  if (e == KError::Intr) {
    return k_intr_errno;
  }
  if (e == KError::Nxio) {
    return -DAVEOS_ENXIO;
  }
  if (e == KError::Loop) {
    return -DAVEOS_ELOOP;
  }
  if (e == KError::Srch) {
    return -DAVEOS_ESRCH;
  }
  if (e == KError::Notsup) {
    return -DAVEOS_ENOTSUP;
  }
  if (e == KError::Perm) {
    return -DAVEOS_EPERM;
  }
  if (e == KError::Busy) {
    return -DAVEOS_EBUSY;
  }
  if (e == KError::Acces) {
    return -DAVEOS_EACCES;
  }
  if (e == KError::NotDir) {
    return -DAVEOS_ENOTDIR;
  }
  if (e == KError::IsDir) {
    return -DAVEOS_EISDIR;
  }
  if (e == KError::ConnRefused) {
    return -DAVEOS_ECONNREFUSED;
  }
  if (e == KError::ConnReset) {
    return -DAVEOS_ECONNRESET;
  }
  if (e == KError::Badf) {
    return -DAVEOS_EBADF;
  }
  if (e == KError::Xdev) {
    return -DAVEOS_EXDEV;
  }
  if (e == KError::TimedOut) {
    return -DAVEOS_ETIMEDOUT;
  }
  if (e == KError::Io) {
    return -DAVEOS_EIO;
  }
  return -DAVEOS_EIO;
}

/* EL0-facing: success 0, I/O block marker, otherwise -DAVEOS_E*. */
[[nodiscard]] constexpr int64_t kstatus_to_errno(const KStatus& s) noexcept {
  if (s.has_value()) {
    return 0;
  }
  return kerror_to_errno(s.error());
}

template <class T>
[[nodiscard]] constexpr int64_t kresult_to_errno(const KResult<T>& r) noexcept {
  if (!r.has_value()) {
    return kerror_to_errno(r.error());
  }
  if constexpr (std::is_void_v<T>) {
    return 0;
  } else if constexpr (std::is_integral_v<T>) {
    return static_cast<int64_t>(*r);
  } else {
    return 0;
  }
}

template <class S>
concept PathLike = std::convertible_to<S, std::string_view>;

/* Non-polymorphic kernel value types (no vtable / RTTI in -fno-exceptions). */
template <class T>
concept KernelObject = std::is_class_v<T> && !std::is_polymorphic_v<T>;

