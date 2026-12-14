#include "board.h"

#include <stdint.h>

/*
 * Pre-MMU / identity-mapped PL011 poke at the physical UART. U-Boot left
 * the baud programmed; we only transmit so bring-up can see progress before
 * DaveOS re-inits the console.
 */
namespace {

constexpr uint32_t kFr = 0x18u / 4u;
constexpr uint32_t kDr = 0x00u / 4u;
constexpr uint32_t kBusy = 1u << 3;
constexpr uint32_t kTxff = 1u << 5;

volatile uint32_t* uart_phys() {
  return reinterpret_cast<volatile uint32_t*>(BOARD_UART0_BASE_PHYS);
}

volatile uint32_t* uart_high() {
  return reinterpret_cast<volatile uint32_t*>(BOARD_UART0_BASE);
}

void putc_at(volatile uint32_t* uart, char c) {
  while (uart[kFr] & kTxff) {
  }
  __asm__ volatile("dsb sy" : : : "memory");
  uart[kDr] = static_cast<uint32_t>(static_cast<unsigned char>(c));
  __asm__ volatile("dsb sy" : : : "memory");
  while (uart[kFr] & kBusy) {
  }
}

void puts_at(volatile uint32_t* uart, const char* s) {
  for (; *s != '\0'; ++s) {
    if (*s == '\n') {
      putc_at(uart, '\r');
    }
    putc_at(uart, *s);
  }
}

}  // namespace

extern "C" void board_early_uart_putc(char c) { putc_at(uart_phys(), c); }

extern "C" void board_early_uart_banner(void) {
  puts_at(uart_phys(), "DaveOS rpi4: _start (phys UART)\n");
}

extern "C" void board_early_uart_mark(char c) {
  putc_at(uart_phys(), c);
  putc_at(uart_phys(), '\r');
  putc_at(uart_phys(), '\n');
}

/* Print CurrentEL>>2 as a decimal digit after 'E'. */
extern "C" void board_early_uart_el(void) {
  uint64_t el;
  asm volatile("mrs %0, CurrentEL" : "=r"(el));
  putc_at(uart_phys(), 'E');
  putc_at(uart_phys(), static_cast<char>('0' + ((el >> 2) & 3u)));
  putc_at(uart_phys(), '\r');
  putc_at(uart_phys(), '\n');
}

/*
 * Smoke-test TTBR1: poke UART via the high VA (needs L1[0xfe] on TTBR1).
 * Prints 'T' on success; hangs/faults if TTBR1 is broken.
 */
extern "C" void board_early_uart_test_high(void) {
  putc_at(uart_high(), 'T');
  putc_at(uart_high(), '\r');
  putc_at(uart_high(), '\n');
}
