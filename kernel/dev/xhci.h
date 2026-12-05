#pragma once

/*
 * USB host controller (xHCI) on the PCI bus, with enumeration of root-hub
 * devices, a boot-protocol HID keyboard (keys → console), and a boot-protocol
 * HID mouse (events → /dev/input/event0).
 */

namespace Xhci {

/* Find and start the controller, then enumerate root ports. False if absent. */
bool probe();

}  // namespace Xhci
