#include "uart.h"

#include <string.h>

/*
 * First bring-up message goes through the UART driver.
 *
 * DaveCC libc is linked: we use strlen() here, and syscalls.c implements
 * write() so printf can target the UART once RAM is identity-mapped as
 * Normal memory (with the MMU off, unaligned libc loads fault).
 */

int main(void) {
  const char *msg = "Hello from DaveOS\n";
  uart_write(msg, strlen(msg));
  for (;;) {
  }
  return 0;
}
