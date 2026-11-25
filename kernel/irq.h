#ifndef DAVEOS_IRQ_H_
#define DAVEOS_IRQ_H_

/* Top-level IRQ dispatch, invoked from the EL1 IRQ vector (vectors.S). */
extern "C" void irq_handle(void);

#endif /* DAVEOS_IRQ_H_ */
