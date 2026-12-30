#pragma once

/*
 * USB host services for class-driver modules. The xHCI core (xhci.cc) is
 * built into the kernel and exports these to .ko modules (kapi.cc).
 *
 * A handle names one enumerated device whose interface has been opened.
 * Transfers are synchronous and serialized by the core.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Open the first attached mass-storage device (class 08, subclass 06,
 * protocol 50: bulk-only transport). Sets the configuration and configures
 * the bulk endpoints. Returns an exclusive opaque handle >= 0, or -1
 * if unavailable (including when a userspace driver owns the interface).
 */
int daveos_usb_open_mass_storage(void);

/*
 * Bulk transfer on |handle|. |dir_in| nonzero reads from the device into
 * |data|, zero writes |data| to the device. Returns 0 on success, -1 on error.
 * A stalled endpoint is cleared before the error is returned.
 */
int daveos_usb_bulk(int handle, int dir_in, void* data, uint32_t len);

/* Release the handle. Endpoints stay configured so a reload can reuse them. */
void daveos_usb_close(int handle);

#ifdef __cplusplus
}  // extern "C"
#endif
