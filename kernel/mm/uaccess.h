#pragma once

#include "kresult.h"

#include <cstddef>
#include <cstdint>
#include <span>

class Process;

/*
 * Copy between kernel buffers and a user address space. Copies go through the
 * PTE's PA→KVA mapping so they do not depend on the live TTBR0 — safe if a
 * timer preempts a kernel thread that temporarily targeted a foreign process.
 * Privileged Access Never stays armed across the copy: the direct map is
 * privileged-only, so EL1 never loads or stores the user virtual address.
 */
namespace UAccess {

[[nodiscard]] KStatus copyin(void* dst, uintptr_t user_src, size_t len)
    pre(len == 0 || dst != nullptr);
[[nodiscard]] KStatus copyout(uintptr_t user_dst, const void* src, size_t len)
    pre(len == 0 || src != nullptr);

/* Same as copyin/copyout but target |p|'s address space (no Process::current). */
[[nodiscard]] KStatus copyin_process(Process* p, void* dst, uintptr_t user_src,
                                     size_t len)
    pre(len == 0 || dst != nullptr);
[[nodiscard]] KStatus copyout_process(Process* p, uintptr_t user_dst,
                                      const void* src, size_t len)
    pre(len == 0 || src != nullptr);
/*
 * ptrace POKE: write |p|'s memory even where EL0 has no write permission
 * (e.g. a breakpoint in R+X text). COW pages are made private first, and the
 * instruction cache is synced so the new bytes are fetched.
 */
[[nodiscard]] KStatus poke_process(Process* p, uintptr_t user_dst,
                                   const void* src, size_t len)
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
