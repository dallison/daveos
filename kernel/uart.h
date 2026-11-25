#ifndef DAVEOS_UART_H_
#define DAVEOS_UART_H_

#include <stddef.h>

/* PL011 serial console. */
class Uart {
 public:
  static void putc(char c);
  static void write(const char* data, size_t len);
  static void puts(const char* s);
};

#endif /* DAVEOS_UART_H_ */
