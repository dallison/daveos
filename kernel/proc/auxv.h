#pragma once

#include <cstdint>

/*
 * Linux auxiliary vector keys (uapi/linux/auxvec.h). Written after envp on
 * the EL0 stack for PT_INTERP exec / create_elf.
 */
inline constexpr uint64_t AT_NULL = 0;
inline constexpr uint64_t AT_IGNORE = 1;
inline constexpr uint64_t AT_EXECFD = 2;
inline constexpr uint64_t AT_PHDR = 3;
inline constexpr uint64_t AT_PHENT = 4;
inline constexpr uint64_t AT_PHNUM = 5;
inline constexpr uint64_t AT_PAGESZ = 6;
inline constexpr uint64_t AT_BASE = 7;
inline constexpr uint64_t AT_FLAGS = 8;
inline constexpr uint64_t AT_ENTRY = 9;
inline constexpr uint64_t AT_UID = 11;
inline constexpr uint64_t AT_EUID = 12;
inline constexpr uint64_t AT_GID = 13;
inline constexpr uint64_t AT_EGID = 14;
inline constexpr uint64_t AT_HWCAP = 16;
inline constexpr uint64_t AT_CLKTCK = 17;
inline constexpr uint64_t AT_SECURE = 23;
inline constexpr uint64_t AT_RANDOM = 25;
inline constexpr uint64_t AT_EXECFN = 31;
inline constexpr uint64_t AT_SYSINFO_EHDR = 33;

/*
 * User page holding a copy of the executable's program headers (AT_PHDR).
 * Placed with the fixed helper pages (sigtramp/uthread/vDSO) so a large
 * ET_EXEC whose RX→RW hole used to sit at 0x82002000 cannot clobber it
 * if the loader ever spans PT_LOAD segments with a single MAP_FIXED mmap.
 */
inline constexpr uintptr_t USER_AUX_PHDR_BASE = UINT64_C(0x88002000);
