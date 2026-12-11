#pragma once

/* Freestanding stub: DaveOS does not link Avro. */

#include "absl/status/status.h"
#include "absl/types/span.h"

#include <string>

namespace phaser {
namespace avro {

template <typename Message>
absl::Status WriteMessages(absl::Span<const Message> /*messages*/,
                           std::string* /*out*/) {
  return absl::UnimplementedError("Avro is not available on DaveOS");
}

}  // namespace avro
}  // namespace phaser
