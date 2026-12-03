#pragma once

#include <concepts>
#include <cstdint>
#include <expected>
#include <string_view>
#include <type_traits>
#include <utility>

/*
 * Typed fallible results for kernel APIs. Prefer KResult inside the kernel;
 * at the syscall ABI boundary use kstatus_to_errno() so EL0 still sees -1.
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
};

template <class T>
using KResult = std::expected<T, KError>;

using KStatus = KResult<void>;

inline constexpr int64_t k_io_block_errno = -3;
inline constexpr int64_t k_intr_errno = -12; /* -DAVEOS_EINTR */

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

/* EL0-facing: success 0, I/O block marker, otherwise -1. */
[[nodiscard]] constexpr int64_t kstatus_to_errno(const KStatus& s) noexcept {
  if (s.has_value()) {
    return 0;
  }
  if (s.error() == KError::IoBlock) {
    return k_io_block_errno;
  }
  if (s.error() == KError::Intr) {
    return k_intr_errno;
  }
  return -1;
}

template <class T>
[[nodiscard]] constexpr int64_t kresult_to_errno(const KResult<T>& r) noexcept {
  if (!r.has_value()) {
    if (r.error() == KError::IoBlock) {
      return k_io_block_errno;
    }
    if (r.error() == KError::Intr) {
      return k_intr_errno;
    }
    return -1;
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

