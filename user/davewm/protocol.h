// SPDX-License-Identifier: Apache-2.0
// Shared compositor constants. Window traffic uses the subspace bus.

#pragma once

#include "result.h"

#include <cstddef>
#include <cstdint>

namespace davewm {

constexpr uint32_t kProtoVersion = 1;

[[nodiscard]] bool write_all(int fd, const char* p, size_t n);

}  // namespace davewm
