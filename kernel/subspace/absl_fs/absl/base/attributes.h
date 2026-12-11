#pragma once

/* Freestanding attributes for DaveOS Phaser builds. */

#include "absl/base/optimization.h"

#define ABSL_ATTRIBUTE_ALWAYS_INLINE __attribute__((always_inline))
#define ABSL_ATTRIBUTE_NOINLINE __attribute__((noinline))
#define ABSL_ATTRIBUTE_UNUSED __attribute__((unused))
