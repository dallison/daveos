#include <stdint.h>
#include <stdio.h>

/* Relocated by ld-daveos. A missed relative reloc leaves this as a file VA. */
static int pie_slot = 0x187b;

int main(void) {
  uintptr_t addr = (uintptr_t)&pie_slot;
  if (pie_slot != 0x187b) {
    printf("pie bad slot %d\n", pie_slot);
    return 1;
  }
  if (addr < 0x80000000ull || addr >= 0x88000000ull) {
    printf("pie bad %lx\n", (unsigned long)addr);
    return 2;
  }
  printf("pie ok %lx\n", (unsigned long)addr);
  return 0;
}
