#pragma once

#include "input_abi.h"
#include "kresult.h"

#include <cstddef>
#include <cstdint>

class ServiceEndpoint;
struct DaveosServiceInput;

namespace Input {

/* Register /dev/input/event0. False on allocation failure. */
[[nodiscard]] bool register_devices();
void unregister_devices();

/* Push one event from IRQ or thread context (xhci mouse reports). */
void push(uint16_t type, uint16_t code, int32_t value);
void push_syn();

#if DAVEOS_CONFIG_SERVICES
// USB_HID and VIRTIO_INPUT each own their held keys and buttons. Shutdown
// drops only the matching producer generation, not a replacement endpoint.
[[nodiscard]] KStatus submit(ServiceEndpoint& source, const DaveosServiceInput& event);
void release(ServiceEndpoint* source);
#endif

}  // namespace Input
