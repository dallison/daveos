#ifndef DAVEOS_UART_H_
#define DAVEOS_UART_H_

#include <stddef.h>
#include <stdint.h>

#include "board.h"

/* PL011 serial console. */
class Uart {
 public:
  void putc(char c);
  void write(const char* data, size_t len);
  void puts(const char* s);

 private:
  void ensure_init();

  volatile uint32_t& reg(uint32_t off) {
    return *reinterpret_cast<volatile uint32_t*>(base_ + off);
  }

  /* In-class init: boot.S does not run C++ global constructors. */
  uintptr_t base_ = BOARD_UART0_BASE;
  bool ready_ = false;
};

extern Uart uart;

#endif /* DAVEOS_UART_H_ */
