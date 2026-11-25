#ifndef DAVEOS_EXCEPTIONS_H_
#define DAVEOS_EXCEPTIONS_H_

#include <stdint.h>

/* Install the EL1 vector table into VBAR_EL1. */
void exceptions_init(void);

/* Called from the Current-EL SPx synchronous vector. Does not return. */
void exception_sync(uint64_t esr, uint64_t far, uint64_t elr);

/* Catch-all for unused vector slots. kind identifies which entry fired. */
void exception_unexpected(uint64_t kind, uint64_t esr, uint64_t far,
                          uint64_t elr);

#endif /* DAVEOS_EXCEPTIONS_H_ */
