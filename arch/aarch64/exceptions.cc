#include "exceptions.h"

#include "esr.h"
#include "tombstone.h"
#include "uart.h"

#include <stdio.h>

static void print_esr(uint64_t esr) {
  FaultDecode d = fault_decode(esr);
  printf("%s", d.kind);
  if (d.detail != nullptr) {
    printf(", %s", d.detail);
  }
  if (d.sig_name[0] != '\0') {
    printf(" (%s)", d.sig_name);
  }
}

extern "C" void exception_sync(uint64_t esr, uint64_t far, uint64_t elr) {
  printf("SYNC: ");
  print_esr(esr);
  printf(" ESR=%016llx FAR=%016llx ELR=%016llx\n",
         (uint64_t)esr, (uint64_t)far,
         (uint64_t)elr);
  tombstone_kernel_panic("early kernel sync exception");
  uart.puts("halting\n");
  for (;;) {
  }
}

extern "C" void exception_unexpected(uint64_t kind, uint64_t esr, uint64_t far,
                                     uint64_t elr) {
  printf("EXC[%llu]: ", (uint64_t)kind);
  print_esr(esr);
  printf(" ESR=%016llx FAR=%016llx ELR=%016llx\n",
         (uint64_t)esr,
         (uint64_t)far, (uint64_t)elr);
  tombstone_kernel_panic("unexpected kernel exception");
  uart.puts("halting\n");
  for (;;) {
  }
}
