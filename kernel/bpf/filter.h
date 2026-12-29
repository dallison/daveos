#pragma once

#include "kresult.h"

#include <memory>

namespace Seccomp {

// Linux sock_filter ABI. The installer supplies a stable kernel copy.
struct Instruction {
  uint16_t code;
  uint8_t jt, jf;
  uint32_t k;
};
static_assert(sizeof(Instruction) == 8);

class Filter {
 public:
  static constexpr uint32_t kMaxInstructions = 4096;
  static constexpr uint32_t kDataSize = 64;

  Filter() = default;
  Filter(const Filter&) = delete;
  Filter& operator=(const Filter&) = delete;

  // Compile before publishing. A successful compile freezes the filter.
  [[nodiscard]] KStatus compile(const Instruction* program, uint32_t length);

  // data points to a complete seccomp_data. On failure the caller must deny.
  [[nodiscard]] bool run(const void* data, uint32_t* verdict) const;

 private:
  std::unique_ptr<const uint64_t[]> insns_;
  uint32_t count_ = 0;
};

}  // namespace Seccomp
