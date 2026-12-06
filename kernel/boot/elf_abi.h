#pragma once

#include <cstdint>

/*
 * ELF ABI constants that DaveCC guest <elf.h> may omit. Shared by
 * elf_load / dynload so the numeric values stay in one place.
 */
namespace ElfAbi {

inline constexpr uint16_t kEtNone = 0;
inline constexpr uint16_t kEtRel = 1;
inline constexpr uint16_t kEtExec = 2;
inline constexpr uint16_t kEtDyn = 3;
inline constexpr uint16_t kEtCore = 4;

inline constexpr uint32_t kPtNull = 0;
inline constexpr uint32_t kPtLoad = 1;
inline constexpr uint32_t kPtDynamic = 2;
inline constexpr uint32_t kPtInterp = 3;
inline constexpr uint32_t kPtNote = 4;
inline constexpr uint32_t kPtTls = 7;

inline constexpr unsigned kPfX = 1u;
inline constexpr unsigned kPfW = 2u;
inline constexpr unsigned kPfR = 4u;

inline constexpr int64_t kDtNull = 0;
inline constexpr int64_t kDtNeeded = 1;
inline constexpr int64_t kDtStrsz = 10;
inline constexpr int64_t kDtFini = 13;
inline constexpr int64_t kDtFiniArray = 26;
inline constexpr int64_t kDtFiniArraysz = 28;

}  // namespace ElfAbi
