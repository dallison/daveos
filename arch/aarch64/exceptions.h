#pragma once

#include <stdint.h>

/* Install the EL1 vector table into VBAR_EL1 (defined in vectors.S). */
extern "C" void exceptions_init(void);

/* Called from the Current-EL SPx synchronous vector. Does not return. */
extern "C" void exception_sync(uint64_t esr, uint64_t far, uint64_t elr);

/* Catch-all for unused vector slots. kind identifies which entry fired. */
extern "C" void exception_unexpected(uint64_t kind, uint64_t esr, uint64_t far,
                                     uint64_t elr);

/* Dedicated SError slots (0x300 / 0x500). */
extern "C" void exception_serror(uint64_t esr, uint64_t far, uint64_t elr);

