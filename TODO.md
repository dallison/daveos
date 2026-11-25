# DaveOS TODO

1. Make pipe buffers configurable.
2. Add irqsave critical sections (disable IRQs / tiny spinlock) around shared
   kernel data so timer preemption cannot race mid-update. Full sleeping
   mutexes and SMP spinlocks can wait until longer critical sections or a
   second CPU.
3. Signal mask (`sa_mask` / `rt_sigprocmask`), `SA_RESTART`, and stop/cont
   (`SIGSTOP` / `SIGCONT`).
