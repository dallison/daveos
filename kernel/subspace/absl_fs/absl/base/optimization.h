#pragma once

/* Freestanding branch-prediction and assumption hints for DaveOS Phaser builds. */

#define ABSL_PREDICT_TRUE(x) (__builtin_expect(!!(x), 1))
#define ABSL_PREDICT_FALSE(x) (__builtin_expect(!!(x), 0))
#define ABSL_ASSUME(cond) \
  do {                    \
    if (!(cond)) {        \
      __builtin_unreachable(); \
    }                     \
  } while (0)
