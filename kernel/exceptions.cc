#include "exceptions.h"

#include "uart.h"

#include <stdio.h>

extern "C" void exception_sync(uint64_t esr, uint64_t far, uint64_t elr) {
  printf("SYNC: ESR=%016llx FAR=%016llx ELR=%016llx\n",
         (unsigned long long)esr, (unsigned long long)far,
         (unsigned long long)elr);
  Uart::puts("halting\n");
  for (;;) {
  }
}

extern "C" void exception_unexpected(uint64_t kind, uint64_t esr, uint64_t far,
                                     uint64_t elr) {
  printf("EXC[%llu]: ESR=%016llx FAR=%016llx ELR=%016llx\n",
         (unsigned long long)kind, (unsigned long long)esr,
         (unsigned long long)far, (unsigned long long)elr);
  Uart::puts("halting\n");
  for (;;) {
  }
}
