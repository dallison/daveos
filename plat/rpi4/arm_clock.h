#pragma once

namespace PiArmClock {

/* Once after the architected timer is available, before SD bring-up. */
void init();

/* Read-only diagnostics for a profiled exec. */
void report();

}  // namespace PiArmClock
