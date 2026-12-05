#pragma once

#include "input_abi.h"
#include "kresult.h"

#include <cstddef>
#include <cstdint>

namespace Input {

/* Register /dev/input/event0. False on allocation failure. */
[[nodiscard]] bool register_devices();
void unregister_devices();

/* Push one event from IRQ or thread context (xhci mouse reports). */
void push(uint16_t type, uint16_t code, int32_t value);
void push_syn();

}  // namespace Input
