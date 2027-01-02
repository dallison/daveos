#include "memacct.h"

#include "irqsave.h"
#include "pmm.h"
#include "process.h"
#include "vmm.h"

#include <davecc/malloc_internal.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace memacct {
namespace {

/* Zero-initialized, so no constructor needs to run before use. */
size_t g_heap_bytes[static_cast<size_t>(HeapUse::kCount)];
size_t g_committed = 0;

struct FrameCensus {
  size_t total = 0;
  size_t free = 0;
  size_t kernel_local = 0;
  size_t kernel_shared = 0;
  size_t user_local = 0;
  size_t user_shared = 0;
  size_t shm_unmapped = 0;
  size_t shm_mapped = 0;
  size_t dma_unmapped = 0;
  size_t dma_mapped = 0;
};

/* Walk all frames. Locks in chunks so the timer is never held off long. */
FrameCensus census_frames() {
  FrameCensus c{};
  c.total = pmm.total_count();
  size_t span = pmm.span_count();
  constexpr size_t kChunk = 4096;
  for (size_t base = 0; base < span; base += kChunk) {
    size_t end = base + kChunk < span ? base + kChunk : span;
    IrqSave lock;
    for (size_t i = base; i < end; i++) {
      bool shared = pmm.refs_at(i) > 1;
      switch (pmm.use_at(i)) {
        case PageUse::Free:
        case PageUse::Unreleased:
        case PageUse::PoolFree:
          c.free++;
          break;
        case PageUse::Kernel:
          (shared ? c.kernel_shared : c.kernel_local)++;
          break;
        case PageUse::User:
          (shared ? c.user_shared : c.user_local)++;
          break;
        case PageUse::Shm:
          (shared ? c.shm_mapped : c.shm_unmapped)++;
          break;
        case PageUse::Dma:
          (shared ? c.dma_mapped : c.dma_unmapped)++;
          break;
        case PageUse::Secret:
          /* Hidden from the kernel map, still a shared-file frame. */
          (shared ? c.shm_mapped : c.shm_unmapped)++;
          break;
        case PageUse::Hole:
          break;
      }
    }
  }
  return c;
}

/* Bounded text writer over a kernel buffer; never overruns. */
class Writer {
 public:
  Writer(char* buf, size_t cap) : buf_(buf), cap_(cap) {
    if (cap_ > 0) {
      buf_[0] = '\0';
    }
  }

  template <typename... Args>
  void put(const char* fmt, Args... args) {
    if (len_ + 1 >= cap_) {
      return;
    }
    int n = snprintf(buf_ + len_, cap_ - len_, fmt, args...);
    if (n <= 0) {
      return;
    }
    size_t room = cap_ - len_ - 1;
    len_ += static_cast<size_t>(n) < room ? static_cast<size_t>(n) : room;
  }

  size_t len() const { return len_; }

 private:
  char* buf_;
  size_t cap_;
  size_t len_ = 0;
};

/* Frames to kB (4 KiB pages). */
unsigned long long kb(size_t pages) {
  return static_cast<unsigned long long>(pages) * (PAGE_SIZE / 1024u);
}

struct ProcRows {
  Writer* w;
};

void proc_row(Process* p, void* arg) {
  auto* rows = static_cast<ProcRows*>(arg);
  AddrSpace::Census c{};
  p->as.census(&c);
  rows->w->put("%5u %-16s %10llu %10llu %8llu %10llu\n",
               static_cast<unsigned>(p->id), p->name, kb(c.local_pages),
               kb(c.shared_pages), kb(c.zero_pages), kb(c.table_pages));
}

/* Page-table frames summed over every live address space. */
struct TableTotal {
  size_t pages = 0;
};

void sum_tables(Process* p, void* arg) {
  // CLONE_VM adds a process, not a second set of page tables.
  if (p->mm_ && p->mm_->owner != p) return;
  AddrSpace::Census c{};
  p->as.census(&c);
  static_cast<TableTotal*>(arg)->pages += c.table_pages;
}

/* Kernel heap bytes by consumer, sampled under one lock. */
struct HeapBytes {
  DaveHeapStats stats{};
  size_t pipe = 0;
  size_t net = 0;
  size_t other = 0;
};

HeapBytes sample_heap() {
  HeapBytes h;
  __davecc_heap_get_stats(&h.stats);
  {
    IrqSave lock;
    h.pipe = g_heap_bytes[static_cast<size_t>(HeapUse::Pipe)];
    h.net = g_heap_bytes[static_cast<size_t>(HeapUse::Net)];
  }
  size_t tracked = h.pipe + h.net;
  h.other = h.stats.allocated_bytes > tracked
                ? h.stats.allocated_bytes - tracked
                : 0;
  return h;
}

}  // namespace

void heap_add(HeapUse use, size_t bytes) {
  IrqSave lock;
  g_heap_bytes[static_cast<size_t>(use)] += bytes;
}

void heap_sub(HeapUse use, size_t bytes) {
  IrqSave lock;
  size_t& v = g_heap_bytes[static_cast<size_t>(use)];
  v = bytes <= v ? v - bytes : 0;
}

size_t commit_limit() {
  size_t total = pmm.total_count();
  size_t reserve = pmm.kernel_reserve_count();
  return (total > reserve ? total - reserve : 0) * PAGE_SIZE;
}

size_t committed() {
  IrqSave lock;
  return g_committed;
}

bool charge_fits(size_t bytes) {
  IrqSave lock;
  size_t limit = commit_limit();
  return g_committed <= limit && bytes <= limit - g_committed;
}

bool try_charge(size_t bytes) {
  IrqSave lock;
  size_t limit = commit_limit();
  if (g_committed > limit || bytes > limit - g_committed) {
    return false;
  }
  g_committed += bytes;
  return true;
}

void release(size_t bytes) {
  IrqSave lock;
  g_committed = bytes < g_committed ? g_committed - bytes : 0;
}

size_t format_summary(char* buf, size_t buflen) {
  Writer w(buf, buflen);
  FrameCensus c = census_frames();

  HeapBytes hb = sample_heap();
  const DaveHeapStats& hs = hb.stats;
  size_t pipe_bytes = hb.pipe;
  size_t net_bytes = hb.net;
  size_t other = hb.other;

  w.put("RamBase: 0x%llx\n",
        static_cast<unsigned long long>(pmm.ram_base_phys()));
  w.put("PageSize: %u\n", static_cast<unsigned>(PAGE_SIZE));
  w.put("Frames: total %llu free %llu\n",
        static_cast<unsigned long long>(c.total),
        static_cast<unsigned long long>(c.free));
  w.put("Kernel: local %llu kB shared %llu kB\n", kb(c.kernel_local),
        kb(c.kernel_shared));
  w.put("Process: local %llu kB shared %llu kB\n", kb(c.user_local),
        kb(c.user_shared));
  w.put("Shm: unmapped %llu kB mapped %llu kB\n", kb(c.shm_unmapped),
        kb(c.shm_mapped));
  w.put("Dma: unmapped %llu kB mapped %llu kB\n", kb(c.dma_unmapped),
        kb(c.dma_mapped));
  w.put("Free: %llu kB\n", kb(c.free));
  w.put("Heap: allocated %llu kB peak %llu kB free %llu kB largest %llu kB\n",
        static_cast<unsigned long long>(hs.allocated_bytes / 1024u),
        static_cast<unsigned long long>(hs.peak_allocated_bytes / 1024u),
        static_cast<unsigned long long>(hs.free_bytes / 1024u),
        static_cast<unsigned long long>(hs.largest_free_block / 1024u));
  w.put("Heap pipes: %llu kB\n", static_cast<unsigned long long>(pipe_bytes / 1024u));
  w.put("Heap network: %llu kB\n", static_cast<unsigned long long>(net_bytes / 1024u));
  w.put("Heap other: %llu kB\n", static_cast<unsigned long long>(other / 1024u));
  w.put("Heap arena: inside Kernel frames (kernel image)\n");
  w.put("Processes:\n");
  w.put("%5s %-16s %10s %10s %8s %10s\n", "PID", "NAME", "LOCAL_kB",
        "SHARED_kB", "ZERO_kB", "TABLES_kB");
  ProcRows rows{&w};
  Process::for_each_alive(proc_row, &rows);
  return w.len();
}

size_t format_meminfo(char* buf, size_t buflen) {
  Writer w(buf, buflen);
  FrameCensus c = census_frames();
  TableTotal tables;
  Process::for_each_alive(sum_tables, &tables);
  HeapBytes hb = sample_heap();

  auto kbytes = [](size_t bytes) {
    return static_cast<unsigned long long>(bytes / 1024u);
  };
  w.put("MemTotal:       %llu kB\n", kb(c.total));
  w.put("MemFree:        %llu kB\n", kb(c.free));
  /* No reclaim: nothing is cached or swapped, so available is just free. */
  w.put("MemAvailable:   %llu kB\n", kb(c.free));
  w.put("Buffers:        0 kB\n");
  w.put("Cached:         0 kB\n");
  w.put("Shmem:          %llu kB\n",
        kb(c.shm_unmapped + c.shm_mapped));
  w.put("AnonPages:      %llu kB\n",
        kb(c.user_local + c.user_shared));
  w.put("PageTables:     %llu kB\n", kb(tables.pages));
  w.put("SwapTotal:      0 kB\n");
  w.put("SwapFree:       0 kB\n");
  w.put("CommitLimit:    %llu kB\n",
        static_cast<unsigned long long>(commit_limit() / 1024u));
  w.put("Committed_AS:   %llu kB\n",
        static_cast<unsigned long long>(committed() / 1024u));
  w.put("KernelLocal:    %llu kB\n", kb(c.kernel_local));
  w.put("KernelShared:   %llu kB\n", kb(c.kernel_shared));
  w.put("KHeapAllocated: %llu kB\n", kbytes(hb.stats.allocated_bytes));
  w.put("KHeapPeak:      %llu kB\n", kbytes(hb.stats.peak_allocated_bytes));
  w.put("KHeapFree:      %llu kB\n", kbytes(hb.stats.free_bytes));
  w.put("KHeapPipes:     %llu kB\n", kbytes(hb.pipe));
  w.put("KHeapNet:       %llu kB\n", kbytes(hb.net));
  w.put("KHeapOther:     %llu kB\n", kbytes(hb.other));
  return w.len();
}

size_t map_size() {
  return pmm.span_count();
}

size_t map_read(size_t offset, void* out, size_t len) {
  size_t span = pmm.span_count();
  if (out == nullptr || offset >= span) {
    return 0;
  }
  size_t n = len < span - offset ? len : span - offset;
  auto* dst = static_cast<uint8_t*>(out);
  IrqSave lock;
  for (size_t i = 0; i < n; i++) {
    size_t idx = offset + i;
    PageUse use = pmm.use_at(idx);
    if (use == PageUse::Unreleased || use == PageUse::PoolFree) {
      use = PageUse::Free;
    }
    uint8_t b = static_cast<uint8_t>(use);
    if (pmm.refs_at(idx) > 1) {
      b |= kMapShared;
    }
    dst[i] = b;
  }
  return n;
}

void self_check() {
  FrameCensus c = census_frames();
  size_t sum = c.free + c.kernel_local + c.kernel_shared + c.user_local +
               c.user_shared + c.shm_unmapped + c.shm_mapped + c.dma_unmapped +
               c.dma_mapped;
  contract_assert(sum == c.total);
  contract_assert(c.free == pmm.free_count());

  /* The map must agree with the census, byte for byte. */
  uint8_t buf[512];
  size_t free_seen = 0;
  size_t span = map_size();
  for (size_t off = 0; off < span;) {
    size_t got = map_read(off, buf, sizeof(buf));
    if (got == 0) {
      break;
    }
    for (size_t i = 0; i < got; i++) {
      if ((buf[i] & kMapUseMask) == static_cast<uint8_t>(PageUse::Free)) {
        free_seen++;
      }
    }
    off += got;
  }
  contract_assert(free_seen == c.free);

  {
    IrqSave lock;
    size_t tracked = g_heap_bytes[static_cast<size_t>(HeapUse::Pipe)] +
                     g_heap_bytes[static_cast<size_t>(HeapUse::Net)];
    DaveHeapStats hs{};
    __davecc_heap_get_stats(&hs);
    contract_assert(tracked <= hs.allocated_bytes);
  }
  printf("memacct ok: frames %llu free %llu\n",
         static_cast<unsigned long long>(c.total),
         static_cast<unsigned long long>(c.free));
}

}  // namespace memacct
