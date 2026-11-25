#include "uart.h"

#include "board.h"

#include <stdint.h>

#define UART_DR (*(volatile uint32_t *)(BOARD_UART0_BASE + 0x00))
#define UART_FR (*(volatile uint32_t *)(BOARD_UART0_BASE + 0x18))
#define UART_IBRD (*(volatile uint32_t *)(BOARD_UART0_BASE + 0x24))
#define UART_FBRD (*(volatile uint32_t *)(BOARD_UART0_BASE + 0x28))
#define UART_LCRH (*(volatile uint32_t *)(BOARD_UART0_BASE + 0x2c))
#define UART_CR (*(volatile uint32_t *)(BOARD_UART0_BASE + 0x30))

#define UART_FR_TXFF (1u << 5)
#define UART_CR_UARTEN (1u << 0)
#define UART_CR_TXE (1u << 8)
#define UART_CR_RXE (1u << 9)
#define UART_LCRH_FEN (1u << 4)
#define UART_LCRH_WLEN_8 (3u << 5)

namespace {

int uart_ready;

void uart_init() {
  if (uart_ready) {
    return;
  }

  /* Program the PL011; QEMU ignores baud, real hardware will not. */
  UART_CR = 0;
  UART_IBRD = 16;
  UART_FBRD = 12;
  UART_LCRH = UART_LCRH_FEN | UART_LCRH_WLEN_8;
  UART_CR = UART_CR_UARTEN | UART_CR_TXE | UART_CR_RXE;
  uart_ready = 1;
}

}  // namespace

void Uart::putc(char c) {
  uart_init();
  while (UART_FR & UART_FR_TXFF) {
  }
  UART_DR = static_cast<uint32_t>(static_cast<unsigned char>(c));
}

void Uart::write(const char* data, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (data[i] == '\n') {
      Uart::putc('\r');
    }
    Uart::putc(data[i]);
  }
}

void Uart::puts(const char* s) {
  while (*s) {
    if (*s == '\n') {
      Uart::putc('\r');
    }
    Uart::putc(*s++);
  }
}
