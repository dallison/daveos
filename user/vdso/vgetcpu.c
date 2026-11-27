/* UP: always cpu 0 / node 0 (matches libc sched_getcpu). */
int __kernel_getcpu(unsigned* cpu, unsigned* node, void* unused) {
  (void)unused;
  if (cpu != 0) {
    *cpu = 0;
  }
  if (node != 0) {
    *node = 0;
  }
  return 0;
}
