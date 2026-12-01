#pragma once

/* Top-level IRQ dispatch, invoked from the EL1 IRQ vector (context.S). */
extern "C" void irq_handle(struct TrapFrame* tf);

/* True when the IRQ in progress interrupted EL0. Valid only from the IRQ. */
[[nodiscard]] bool irq_from_el0();

