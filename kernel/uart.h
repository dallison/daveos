#ifndef DAVEOS_UART_H_
#define DAVEOS_UART_H_

#include <stddef.h>

void uart_putc(char c);
void uart_write(const char *data, size_t len);
void uart_puts(const char *s);

#endif /* DAVEOS_UART_H_ */
