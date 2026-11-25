# DaveOS TODO

1. Make pipe buffers configurable.
2. ~~Irqsave critical sections~~ (`IrqSave` / `cpu_irq_save`): scheduler,
   PMM, heap, process table, pipes. Full sleeping mutexes and SMP spinlocks
   can wait until longer critical sections or a second CPU.
3. Signal mask (`sa_mask` / `rt_sigprocmask`), `SA_RESTART`, and stop/cont
   (`SIGSTOP` / `SIGCONT`).
4. Safe-RTOS C++26 migration (in progress): `KResult` + `IrqSave` in place for
   the core kernel. Ready queues stay intrusive (RT O(1)). Next: signal mask /
   stop-cont (item 3); contracts once DaveCC exposes them.
