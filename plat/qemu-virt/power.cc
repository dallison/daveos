// SPDX-License-Identifier: Apache-2.0
// QEMU virt machine power-off and reset via PSCI 0.2.

#include "cpu.h"

extern "C" {
[[noreturn]] void psci_system_off(void);
[[noreturn]] void psci_system_reset(void);

[[noreturn]] void cpu_power_off(void) { psci_system_off(); }

[[noreturn]] void cpu_reboot(void) { psci_system_reset(); }
}
