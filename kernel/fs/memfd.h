#pragma once

#include "kresult.h"

#include <cstdint>

/* Linux memfd_create flags. */
inline constexpr unsigned kMfdCloexec = 0x0001u;
inline constexpr unsigned kMfdAllowSealing = 0x0002u;
inline constexpr unsigned kMfdHugetlb = 0x0004u;
inline constexpr unsigned kMfdNoexecSeal = 0x0008u;
inline constexpr unsigned kMfdExec = 0x0010u;

/* fcntl seal commands and bits (Linux F_LINUX_SPECIFIC_BASE + 9/10). */
inline constexpr int kFAddSeals = 1033;
inline constexpr int kFGetSeals = 1034;
inline constexpr uint32_t kFSealSeal = 0x0001u;
inline constexpr uint32_t kFSealShrink = 0x0002u;
inline constexpr uint32_t kFSealGrow = 0x0004u;
inline constexpr uint32_t kFSealWrite = 0x0008u;
inline constexpr uint32_t kFSealFutureWrite = 0x0010u;
inline constexpr uint32_t kFSealExec = 0x0020u;
inline constexpr uint32_t kFSealAll = kFSealSeal | kFSealShrink | kFSealGrow |
                                      kFSealWrite | kFSealFutureWrite |
                                      kFSealExec;

/* execveat flag: empty pathname means execute the file at dirfd. */
inline constexpr int kAtEmptyPath = 0x1000;

[[nodiscard]] KResult<int> memfd_sys_create(uintptr_t name_uaddr, unsigned flags);
[[nodiscard]] KResult<int> memfd_sys_secret(unsigned flags);
