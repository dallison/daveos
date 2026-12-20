#include "kstat.h"

#include "cpu.h"
#include "ext4.h"
#include "irq_registry.h"
#include "kprof.h"
#include "process.h"
#include "thread.h"
#include "timer.h"

#include <stdio.h>
#include <string.h>

namespace {

constexpr uint32_t kMaxIrq = 1020;
uint64_t g_irq[kMaxIrq]{};
uint64_t g_irq_total = 0;
uint64_t g_ipi = 0;
uint64_t g_spurious = 0;

uint64_t live_threads() {
  uint64_t n = 0;
  for (size_t tid = 0; tid < scheduler.slot_count(); tid++) {
    Thread* t = scheduler.thread_slot(tid);
    if (t == nullptr || t->state == THREAD_UNUSED || t->state == THREAD_DEAD) {
      continue;
    }
    n++;
  }
  return n;
}

size_t append(char* buf, size_t buflen, size_t used, const char* line) {
  if (used + 1 >= buflen) {
    return used;
  }
  size_t n = strlen(line);
  if (used + n >= buflen) {
    n = buflen - used - 1;
  }
  memcpy(buf + used, line, n);
  used += n;
  buf[used] = '\0';
  return used;
}

}  // namespace

namespace KStat {

void note_irq(uint32_t irq) {
  g_irq_total += 1;
  if (irq < kMaxIrq) {
    g_irq[irq] += 1;
  }
  if (CpuLocal* cpu = this_cpu(); cpu != nullptr) {
    cpu->irqs += 1;
  }
}

void note_ipi(uint32_t) { g_ipi += 1; }

void note_spurious() { g_spurious += 1; }

void reset() {
  memset(g_irq, 0, sizeof(g_irq));
  g_irq_total = 0;
  g_ipi = 0;
  g_spurious = 0;
  uint32_t ncpu = g_cpu_count == 0 ? 1u : g_cpu_count;
  for (uint32_t i = 0; i < ncpu; i++) {
    g_cpus[i].irqs = 0;
    g_cpus[i].preempt = 0;
  }
  ext4fs.reset_cache_counters();
  ext4fs_ram.reset_cache_counters();
  cpu_tlb_shootdowns_reset();
  KProf::reset();
}

size_t format(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  buf[0] = '\0';
  uint32_t ncpu = g_cpu_count == 0 ? 1u : g_cpu_count;
  uint64_t ctxt = 0;
  uint64_t preempt = 0;
  uint64_t user = 0;
  uint64_t system = 0;
  uint64_t idle = 0;
  uint64_t cpu_irqs = 0;
  uint64_t pmu_cycles = 0;
  uint64_t pmu_inst = 0;
  uint64_t pmu_l1d = 0;
  uint64_t pmu_l2d = 0;
  uint64_t pmu_tlb = 0;
  CpuPmuCounts per_cpu_pmu[kMaxCpus]{};
  for (uint32_t i = 0; i < ncpu; i++) {
    ctxt += g_cpus[i].ctxt;
    preempt += g_cpus[i].preempt;
    user += g_cpus[i].user_ticks;
    system += g_cpus[i].system_ticks;
    idle += g_cpus[i].idle_ticks;
    cpu_irqs += g_cpus[i].irqs;
    cpu_pmu_counts(i, &per_cpu_pmu[i]);
    pmu_cycles += per_cpu_pmu[i].cycles;
    pmu_inst += per_cpu_pmu[i].inst;
    pmu_l1d += per_cpu_pmu[i].l1d_refill;
    pmu_l2d += per_cpu_pmu[i].l2d_refill;
    pmu_tlb += per_cpu_pmu[i].tlb_refill;
  }

  KProfSnap kp = KProf::snapshot();
  uint64_t hits = 0;
  uint64_t misses = 0;
  uint64_t h = 0;
  uint64_t m = 0;
  ext4fs.cache_counters(&h, &m);
  hits += h;
  misses += m;
  ext4fs_ram.cache_counters(&h, &m);
  hits += h;
  misses += m;

  int n = snprintf(
      buf, buflen,
      "uptime_ns %llu\n"
      "cpus %u\n"
      "user_ticks %llu\n"
      "system_ticks %llu\n"
      "idle_ticks %llu\n"
      "ctxt %llu\n"
      "preempt %llu\n"
      "threads %llu\n"
      "processes %llu\n"
      "ctxt_ns %llu\n"
      "ctxt_timed %llu\n"
      "ctxt_max_ns %llu\n"
      "irq_total %llu\n"
      "irq_cpu %llu\n"
      "ipi %llu\n"
      "spurious %llu\n"
      "syscall_count %llu\n"
      "syscall_ns %llu\n"
      "syscall_max_ns %llu\n"
      "fault_count %llu\n"
      "fault_ns %llu\n"
      "fault_max_ns %llu\n"
      "tlb_shootdowns %llu\n"
      "blk_reqs %llu\n"
      "blk_bytes %llu\n"
      "blk_wait_ns %llu\n"
      "cache_hits %llu\n"
      "cache_misses %llu\n"
      "pmu %u\n"
      "pmu_cycles %llu\n"
      "pmu_inst %llu\n"
      "pmu_l1d_refill %llu\n"
      "pmu_l2d_refill %llu\n"
      "pmu_tlb_refill %llu\n",
      static_cast<unsigned long long>(timer.monotonic_ns()), ncpu,
      static_cast<unsigned long long>(user),
      static_cast<unsigned long long>(system),
      static_cast<unsigned long long>(idle),
      static_cast<unsigned long long>(ctxt),
      static_cast<unsigned long long>(preempt),
      static_cast<unsigned long long>(live_threads()),
      static_cast<unsigned long long>(Process::live_count()),
      static_cast<unsigned long long>(kp.ctxt_ns),
      static_cast<unsigned long long>(kp.ctxt_count),
      static_cast<unsigned long long>(kp.ctxt_max_ns),
      static_cast<unsigned long long>(g_irq_total),
      static_cast<unsigned long long>(cpu_irqs),
      static_cast<unsigned long long>(g_ipi),
      static_cast<unsigned long long>(g_spurious),
      static_cast<unsigned long long>(kp.syscall_count),
      static_cast<unsigned long long>(kp.syscall_ns),
      static_cast<unsigned long long>(kp.syscall_max_ns),
      static_cast<unsigned long long>(kp.fault_count),
      static_cast<unsigned long long>(kp.fault_ns),
      static_cast<unsigned long long>(kp.fault_max_ns),
      static_cast<unsigned long long>(cpu_tlb_shootdowns()),
      static_cast<unsigned long long>(kp.blk_reqs),
      static_cast<unsigned long long>(kp.blk_bytes),
      static_cast<unsigned long long>(kp.blk_wait_ns),
      static_cast<unsigned long long>(hits),
      static_cast<unsigned long long>(misses),
      cpu_pmu_available() ? 1u : 0u,
      static_cast<unsigned long long>(pmu_cycles),
      static_cast<unsigned long long>(pmu_inst),
      static_cast<unsigned long long>(pmu_l1d),
      static_cast<unsigned long long>(pmu_l2d),
      static_cast<unsigned long long>(pmu_tlb));
  if (n < 0) {
    return 0;
  }
  size_t used = static_cast<size_t>(n);
  if (used >= buflen) {
    buf[buflen - 1] = '\0';
    return buflen - 1;
  }

  for (uint32_t i = 0; i < ncpu && used + 1 < buflen; i++) {
    char line[192];
    int ln = snprintf(
        line, sizeof(line),
        "cpu%u user %llu system %llu idle %llu ctxt %llu irq %llu "
        "preempt %llu pmu_cycles %llu pmu_l1d_refill %llu\n",
        i, static_cast<unsigned long long>(g_cpus[i].user_ticks),
        static_cast<unsigned long long>(g_cpus[i].system_ticks),
        static_cast<unsigned long long>(g_cpus[i].idle_ticks),
        static_cast<unsigned long long>(g_cpus[i].ctxt),
        static_cast<unsigned long long>(g_cpus[i].irqs),
        static_cast<unsigned long long>(g_cpus[i].preempt),
        static_cast<unsigned long long>(per_cpu_pmu[i].cycles),
        static_cast<unsigned long long>(per_cpu_pmu[i].l1d_refill));
    if (ln < 0) {
      break;
    }
    used = append(buf, buflen, used, line);
  }

  for (uint32_t irq = 0; irq < kMaxIrq && used + 1 < buflen; irq++) {
    if (g_irq[irq] == 0) {
      continue;
    }
    const char* name = IrqRegistry::name_of(irq);
    char line[96];
    int ln = snprintf(line, sizeof(line), "irq %u %s %llu\n", irq,
                      name != nullptr && name[0] != '\0' ? name : "-",
                      static_cast<unsigned long long>(g_irq[irq]));
    if (ln < 0) {
      break;
    }
    used = append(buf, buflen, used, line);
  }

  used = append(buf, buflen, used, "# write \"reset\" to clear\n");
  return used;
}

}  // namespace KStat
