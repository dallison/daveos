#include "safety.h"
#include "tombstone.h"
#include "uart.h"

#include <stdio.h>

namespace {

SafetySErrorClaim g_claim = nullptr;

}  // namespace

void safety_serror_claim(SafetySErrorClaim fn) { g_claim = fn; }

extern "C" void exception_serror(uint64_t esr, uint64_t far, uint64_t elr) {
  printf("SError: ESR=%016llx FAR=%016llx ELR=%016llx\n",
         (unsigned long long)esr, (unsigned long long)far,
         (unsigned long long)elr);
  if (g_claim != nullptr && g_claim(esr, far)) {
    printf("SError: claimed by driver\n");
    return;
  }
  tombstone_kernel_panic("unclaimed SError");
  uart.puts("halting\n");
  for (;;) {
  }
}

void safety_serror_init() {}
