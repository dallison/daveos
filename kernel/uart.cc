#include "uart.h"

#define UART_DR 0x00u
#define UART_FR 0x18u
#define UART_IBRD 0x24u
#define UART_FBRD 0x28u
#define UART_LCRH 0x2cu
#define UART_CR 0x30u

#define UART_FR_TXFF (1u << 5)
#define UART_CR_UARTEN (1u << 0)
#define UART_CR_TXE (1u << 8)
#define UART_CR_RXE (1u << 9)
#define UART_LCRH_FEN (1u << 4)
#define UART_LCRH_WLEN_8 (3u << 5)

void Uart::ensure_init() {
  if (ready_) {
    return;
  }

  /* Program the PL011; QEMU ignores baud, real hardware will not. */
  reg(UART_CR) = 0;
  reg(UART_IBRD) = 16;
  reg(UART_FBRD) = 12;
  reg(UART_LCRH) = UART_LCRH_FEN | UART_LCRH_WLEN_8;
  reg(UART_CR) = UART_CR_UARTEN | UART_CR_TXE | UART_CR_RXE;
  ready_ = true;
}

void Uart::putc(char c) {
  ensure_init();
  while (reg(UART_FR) & UART_FR_TXFF) {
  }
  reg(UART_DR) = static_cast<uint32_t>(static_cast<unsigned char>(c));
}

void Uart::write(const char* data, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (data[i] == '\n') {
      putc('\r');
    }
    putc(data[i]);
  }
}

void Uart::puts(const char* s) {
  while (*s) {
    if (*s == '\n') {
      putc('\r');
    }
    putc(*s++);
  }
}

Uart uart;
