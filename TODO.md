# DaveOS TODO

1. Make pipe buffers configurable.
2. Add irqsave critical sections (disable IRQs / tiny spinlock) around shared
   kernel data so timer preemption cannot race mid-update. Full sleeping
   mutexes and SMP spinlocks can wait until longer critical sections or a
   second CPU.
3. User-space signal handlers (`sigaction` / `rt_sigreturn`) and masked
   delivery; stop/cont (`SIGSTOP` / `SIGCONT`).
