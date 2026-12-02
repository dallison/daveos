#pragma once

/*
 * USB host controller (xHCI) on the PCI bus, with enumeration of root-hub
 * devices and a boot-protocol HID keyboard whose keys go to the console.
 */

namespace Xhci {

/* Find and start the controller, then enumerate root ports. False if absent. */
bool probe();

}  // namespace Xhci
