#ifndef DAVEOS_UART_H_
#define DAVEOS_UART_H_

#include <stddef.h>

/* QEMU virt machine PL011 UART0. Raspberry Pi will use a different base. */
#ifndef UART0_BASE
#define UART0_BASE 0x09000000UL
#endif

void uart_putc(char c);
void uart_write(const char *data, size_t len);
void uart_puts(const char *s);

#endif /* DAVEOS_UART_H_ */
