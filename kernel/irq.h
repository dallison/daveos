#pragma once

/* Top-level IRQ dispatch, invoked from the EL1 IRQ vector (vectors.S). */
extern "C" void irq_handle(void);

