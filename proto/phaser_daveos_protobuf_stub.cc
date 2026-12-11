// Freestanding stub for generated Phaser static initializers when libprotobuf
// is not linked (DaveOS kernel, davewm, and freestanding userspace).

#include "phaser/runtime/phaser_bank_protobuf.h"

namespace phaser {

void RegisterProtobufFileDescriptor(std::string_view /*serialized_file*/) {}

}  // namespace phaser
