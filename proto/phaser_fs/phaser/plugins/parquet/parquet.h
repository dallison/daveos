#pragma once

/* Freestanding stub: DaveOS does not link Parquet. */

#include "absl/status/status.h"
#include "absl/types/span.h"

#include <string>

namespace phaser {
namespace parquet {

template <typename Message>
absl::Status WriteMessages(absl::Span<const Message> /*messages*/,
                           std::string* /*out*/) {
  return absl::UnimplementedError("Parquet is not available on DaveOS");
}

}  // namespace parquet
}  // namespace phaser
