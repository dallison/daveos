#pragma once

/* USB and Pi Wi-Fi are not needed to reach the login prompt. Shell boots
 * start them from boot_late_devices() when that prompt is printed. Smoke
 * and SMP boots still start them before the scheduler. */
void boot_late_devices();
