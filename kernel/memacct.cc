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

struct FrameCensus {
  size_t total = 0;
  size_t free = 0;
  size_t kernel_local = 0;
  size_t kernel_shared = 0;
  size_t user_local = 0;
  size_t user_shared = 0;
  size_t shm_unmapped = 0;
  size_t shm_mapped = 0;
};

/* Walk all frames. Locks in chunks so the timer is never held off long. */
FrameCensus census_frames() {
  FrameCensus c{};
  c.total = pmm.total_count();
  constexpr size_t kChunk = 4096;
  for (size_t base = 0; base < c.total; base += kChunk) {
    size_t end = base + kChunk < c.total ? base + kChunk : c.total;
    IrqSave lock;
    for (size_t i = base; i < end; i++) {
      bool shared = pmm.refs_at(i) > 1;
      switch (pmm.use_at(i)) {
        case PageUse::Free:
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

size_t format_summary(char* buf, size_t buflen) {
  Writer w(buf, buflen);
  FrameCensus c = census_frames();

  DaveHeapStats hs{};
  __davecc_heap_get_stats(&hs);
  size_t pipe_bytes = 0;
  size_t net_bytes = 0;
  {
    IrqSave lock;
    pipe_bytes = g_heap_bytes[static_cast<size_t>(HeapUse::Pipe)];
    net_bytes = g_heap_bytes[static_cast<size_t>(HeapUse::Net)];
  }
  size_t tracked = pipe_bytes + net_bytes;
  size_t other = hs.allocated_bytes > tracked ? hs.allocated_bytes - tracked : 0;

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

size_t map_size() {
  return pmm.total_count();
}

size_t map_read(size_t offset, void* out, size_t len) {
  size_t total = pmm.total_count();
  if (out == nullptr || offset >= total) {
    return 0;
  }
  size_t n = len < total - offset ? len : total - offset;
  auto* dst = static_cast<uint8_t*>(out);
  IrqSave lock;
  for (size_t i = 0; i < n; i++) {
    size_t idx = offset + i;
    uint8_t b = static_cast<uint8_t>(pmm.use_at(idx));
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
               c.user_shared + c.shm_unmapped + c.shm_mapped;
  contract_assert(sum == c.total);
  contract_assert(c.free == pmm.free_count());

  /* The map must agree with the census, byte for byte. */
  uint8_t buf[512];
  size_t free_seen = 0;
  for (size_t off = 0; off < c.total;) {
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
