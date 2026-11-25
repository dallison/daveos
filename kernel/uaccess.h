#ifndef DAVEOS_UACCESS_H_
#define DAVEOS_UACCESS_H_

#include "kresult.h"

#include <cstddef>
#include <cstdint>
#include <span>

/*
 * Copy between kernel buffers and the current process's user address space.
 * User VAs must fall in mapped L2/L3 pages (not kernel TTBR1 space).
 */
namespace UAccess {

[[nodiscard]] KStatus copyin(void* dst, uintptr_t user_src, size_t len)
    pre(len == 0 || dst != nullptr);
[[nodiscard]] KStatus copyout(uintptr_t user_dst, const void* src, size_t len)
    pre(len == 0 || src != nullptr);

template <class T>
[[nodiscard]] KStatus copyout(uintptr_t user_dst, std::span<const T> src) {
  return copyout(user_dst, src.data(), src.size_bytes());
}

template <class T>
[[nodiscard]] KStatus copyin(std::span<T> dst, uintptr_t user_src) {
  return copyin(dst.data(), user_src, dst.size_bytes());
}

/*
 * Copy a NUL-terminated string from user space into |dst| (capacity includes
 * the terminator).
 */
[[nodiscard]] KStatus copyinstr(std::span<char> dst, uintptr_t user_src)
    pre(!dst.empty());

[[nodiscard]] inline KStatus copyinstr(char* dst, uintptr_t user_src,
                                       size_t max)
    pre(dst != nullptr)
    pre(max > 0) {
  return copyinstr(std::span<char>{dst, max}, user_src);
}

}  // namespace UAccess

#endif /* DAVEOS_UACCESS_H_ */
