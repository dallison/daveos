#include "tombstone.h"

#include "board.h"
#include "cpu.h"
#include "directmap.h"
#include "fault.h"
#include "fs.h"
#include "klog.h"
#include "pmm.h"
#include "physmem.h"
#include "process.h"
#include "thread.h"
#include "timer.h"
#include "trapframe.h"
#include "uart.h"
#include "uts.h"
#include "vfs.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace {

constexpr size_t kTombstoneCap = 128 * 1024;
constexpr const char* kTombstonePath = "/var/crash/tombstone";
constexpr const char* kTombstonePrevPath = "/var/crash/tombstone.prev";

char g_buf[kTombstoneCap];
size_t g_len = 0;
bool g_truncated = false;
volatile uint32_t g_panicking = 0;
uint32_t g_panic_cpu = 0xffffffffu;
bool g_writing = false;
KRefPtr<Vnode> g_tombstone_vn;
bool g_prepared = false;

void append_bytes(const char* data, size_t n) {
  if (data == nullptr || n == 0 || g_truncated) {
    return;
  }
  if (g_len >= kTombstoneCap) {
    g_truncated = true;
    return;
  }
  size_t room = kTombstoneCap - g_len;
  if (n > room) {
    n = room;
    g_truncated = true;
  }
  memcpy(g_buf + g_len, data, n);
  g_len += n;
}

void append(const char* s) {
  if (s != nullptr) {
    append_bytes(s, strlen(s));
  }
}

void appendf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

void appendf(const char* fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  if (n < 0) {
    return;
  }
  size_t len = static_cast<size_t>(n);
  if (len >= sizeof(line)) {
    len = sizeof(line) - 1;
  }
  append_bytes(line, len);
}

const char* thread_state_name(uint8_t state) {
  switch (state) {
    case THREAD_UNUSED:
      return "unused";
    case THREAD_READY:
      return "ready";
    case THREAD_RUNNING:
      return "running";
    case THREAD_SLEEPING:
      return "sleeping";
    case THREAD_WAITING:
      return "waiting";
    case THREAD_DEAD:
      return "dead";
    default:
      return "?";
  }
}

const char* proc_state_name(ProcState state) {
  switch (state) {
    case PROC_LIVE:
      return "live";
    case PROC_ZOMBIE:
      return "zombie";
    case PROC_STOPPED:
      return "stopped";
    default:
      return "?";
  }
}

bool mapped_range(uint64_t va, size_t n) {
  if (n == 0) {
    n = 1;
  }
  uintptr_t start = static_cast<uintptr_t>(va);
  uintptr_t end = start + n - 1u;
  if (end < start || !PhysMem::contains_virt(start) ||
      !PhysMem::contains_virt(end)) {
    return false;
  }
  /* contains_virt is true for hidden guard pages; those leaves fault. */
  uintptr_t page = start & ~uintptr_t{PAGE_SIZE - 1u};
  uintptr_t last = end & ~uintptr_t{PAGE_SIZE - 1u};
  for (;;) {
    if (directmap.is_hidden(virt_to_phys(page))) {
      return false;
    }
    if (page == last) {
      break;
    }
    page += PAGE_SIZE;
  }
  return true;
}

void dump_hex(const char* label, uint64_t va, size_t n) {
  appendf("%s %016llx (%lu bytes)\n", label,
          static_cast<unsigned long long>(va), static_cast<unsigned long>(n));
  if (!mapped_range(va, n)) {
    append("  (unmapped)\n");
    return;
  }
  const auto* p = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(va));
  for (size_t off = 0; off < n; off += 16) {
    appendf("  %016llx ", static_cast<unsigned long long>(va + off));
    size_t row = n - off;
    if (row > 16) {
      row = 16;
    }
    for (size_t i = 0; i < 16; i++) {
      if (i < row) {
        appendf("%02x ", p[off + i]);
      } else {
        append("   ");
      }
    }
    append(" |");
    for (size_t i = 0; i < row; i++) {
      unsigned char c = p[off + i];
      appendf("%c", (c >= 32 && c < 127) ? static_cast<char>(c) : '.');
    }
    append("|\n");
  }
}

void dump_append(void* /*ctx*/, const char* s) { append(s); }

void dump_appendf(void* /*ctx*/, const char* fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  if (n < 0) {
    return;
  }
  size_t len = static_cast<size_t>(n);
  if (len >= sizeof(line)) {
    len = sizeof(line) - 1;
  }
  append_bytes(line, len);
}

bool dump_mapped(void* /*ctx*/, uint64_t va, size_t n) {
  return mapped_range(va, n);
}

void dump_trap(const TrapFrame* tf, uint64_t syndrome, uint64_t far,
               uint64_t sp) {
  fault_dump_trap(tf, syndrome, far, sp, nullptr, dump_append, dump_appendf,
                  dump_mapped);
}

void dump_cpu(uint64_t sp, bool overflow, uint64_t overflow_sp) {
  CpuLocal* cpu = this_cpu();
  appendf("cpu %u  panicking_cpu %u\n",
          cpu != nullptr ? cpu->index : 0xffffffffu, g_panic_cpu);
  appendf("overflow %u  overflow_sp %016llx  sp %016llx\n", overflow ? 1u : 0u,
          static_cast<unsigned long long>(overflow_sp),
          static_cast<unsigned long long>(sp));
  if (cpu != nullptr) {
    appendf("kstack_lo %016llx  kstack_hi %016llx  panic_sp %016llx\n",
            static_cast<unsigned long long>(cpu->kstack_lo),
            static_cast<unsigned long long>(cpu->kstack_hi),
            static_cast<unsigned long long>(cpu->panic_sp));
    appendf("bkl_depth %u  irq_from_el0 %u  online %u\n", cpu->bkl_depth,
            cpu->irq_from_el0, cpu->online);
  }
  appendf("user_sp %016llx\n",
          static_cast<unsigned long long>(cpu_get_user_sp()));
}

void dump_current() {
  Thread* t = scheduler.current;
  Process* p = Process::current;
  if (t != nullptr) {
    appendf("current thread id=%u tid=%u name=%s state=%s prio=%u "
            "kstack=%p size=%u proc=%u\n",
            t->id, t->tid, t->name != nullptr ? t->name : "?",
            thread_state_name(t->state), t->priority, t->kstack, t->kstack_size,
            t->proc != nullptr ? t->proc->id : 0u);
  } else {
    append("current thread: (none)\n");
  }
  if (p != nullptr) {
    appendf("current process pid=%u name=%s state=%s exe=%s\n", p->id, p->name,
            proc_state_name(p->state),
            p->exe_path_.empty() ? "-" : p->exe_path_.c_str());
    if (!p->cmdline_.empty()) {
      append("cmdline: ");
      for (char c : p->cmdline_) {
        appendf("%c", c == '\0' ? ' ' : c);
      }
      append("\n");
    }
  } else {
    append("current process: (none)\n");
  }
}

void dump_processes() {
  append("processes:\n");
  uint32_t last = Process::last_pid();
  size_t slots = Process::pid_slots();
  if (last == 0) {
    last = static_cast<uint32_t>(slots);
  }
  for (uint32_t pid = 1; pid <= last && pid <= slots; pid++) {
    Process* p = Process::find(pid);
    if (p == nullptr) {
      continue;
    }
    appendf("  pid=%u state=%s name=%s threads=%u exe=%s\n", p->id,
            proc_state_name(p->state), p->name, p->live_threads,
            p->exe_path_.empty() ? "-" : p->exe_path_.c_str());
  }
}

void dump_threads() {
  append("threads:\n");
  const size_t slots = scheduler.slot_count();
  for (size_t i = 0; i < slots; i++) {
    Thread* t = scheduler.thread_slot(i);
    if (t == nullptr || t->state == THREAD_UNUSED) {
      continue;
    }
    appendf("  id=%u tid=%u state=%s prio=%u name=%s pid=%u kstack=%p "
            "on_cpu=%u\n",
            t->id, t->tid, thread_state_name(t->state), t->priority,
            t->name != nullptr ? t->name : "?",
            t->proc != nullptr ? t->proc->id : 0u, t->kstack, t->on_cpu);
  }
}

void dump_klog() {
  append("kernel log:\n");
  uint64_t cursor = 0;
  uint64_t end = 0;
  klog.snapshot(&cursor, &end);
  while (cursor < end && g_len < kTombstoneCap) {
    char chunk[256];
    size_t n = klog.read_from(chunk, sizeof(chunk), &cursor, end);
    if (n == 0) {
      break;
    }
    append_bytes(chunk, n);
  }
  if (g_len > 0 && g_buf[g_len - 1] != '\n') {
    append("\n");
  }
}

void build_tombstone(const char* reason, const TrapFrame* tf, uint64_t syndrome,
                     uint64_t far, uint64_t sp, bool overflow,
                     uint64_t overflow_sp) {
  g_len = 0;
  g_truncated = false;
  append("DaveOS kernel tombstone\n");
  appendf("reason: %s\n", reason != nullptr ? reason : "kernel crash");
  appendf("release: %s %s %s\n", Uts::sysname(), Uts::release(),
          Uts::version());
  appendf("machine: %s  node: %s\n", Uts::machine(), Uts::nodename());
  appendf("monotonic_ns: %llu  realtime_ns: %llu\n",
          static_cast<unsigned long long>(timer.monotonic_ns()),
          static_cast<unsigned long long>(timer.realtime_ns()));
  appendf("pmm free: %u / %u pages\n", static_cast<unsigned>(pmm.free_count()),
          static_cast<unsigned>(pmm.total_count()));
  dump_cpu(sp, overflow, overflow_sp);
  dump_current();
  append("\n--- fault ---\n");
  dump_trap(tf, syndrome, far, sp);
  if (sp != 0) {
    uint64_t start = sp >= 256 ? sp - 256 : sp;
    uint64_t end = sp + 64;
    CpuLocal* cpu = this_cpu();
    if (cpu != nullptr && cpu->kstack_lo != 0 && cpu->kstack_hi != 0 &&
        sp >= cpu->kstack_lo && sp < cpu->kstack_hi) {
      if (start < cpu->kstack_lo) {
        start = cpu->kstack_lo;
      }
      if (end > cpu->kstack_hi) {
        end = cpu->kstack_hi;
      }
    } else if (cpu != nullptr && cpu->panic_sp != 0) {
      uint64_t plo = cpu->panic_sp - THREAD_PANIC_STACK_SIZE;
      if (start < plo) {
        start = plo;
      }
      if (end > cpu->panic_sp) {
        end = cpu->panic_sp;
      }
    }
    if (end > start) {
      dump_hex("stack", start, static_cast<size_t>(end - start));
    }
  }
  if (far != 0 && mapped_range(far, 1)) {
    uint64_t start = far >= 64 ? far - 64 : far;
    dump_hex("far", start, 128);
  }
  uint64_t pc = fault_trap_pc(tf);
  if (pc != 0 && mapped_range(pc, 4)) {
    uint64_t start = pc >= 32 ? pc - 32 : pc;
    dump_hex("pc", start, 64);
  }
  append("\n");
  dump_processes();
  append("\n");
  dump_threads();
  append("\n");
  dump_klog();
  if (g_truncated) {
    const char* mark = "\n[tombstone truncated]\n";
    size_t n = strlen(mark);
    if (n < kTombstoneCap) {
      memcpy(g_buf + kTombstoneCap - n, mark, n);
      g_len = kTombstoneCap;
    }
  }
}

KRefPtr<Vnode> ensure_tombstone_vnode() {
  if (g_tombstone_vn) {
    return g_tombstone_vn;
  }
  if (!vfs.root()) {
    return {};
  }
  if (!vfs.lookup("/var")) {
    (void)vfs.mkdir("/var", nullptr, 0755);
  }
  if (!vfs.lookup("/var/crash")) {
    (void)vfs.mkdir("/var/crash", nullptr, 0755);
  }
  KRefPtr<Vnode> vn = vfs.lookup(kTombstonePath);
  if (!vn) {
    auto created = vfs.create_file(kTombstonePath, nullptr, 0644);
    if (!created) {
      return {};
    }
    vn = *created;
  }
  g_tombstone_vn = vn;
  return vn;
}

bool write_vnode(Vnode* vn, const char* data, size_t len) {
  if (vn == nullptr || data == nullptr) {
    return false;
  }
  if (Filesystem* fs = vn->fs(); fs != nullptr && vn->fs_id() != 0) {
    if (len > 0xffffffffu) {
      return false;
    }
    if (auto st = fs->truncate(vn->fs_id(), static_cast<uint32_t>(len)); !st) {
      /* Some filesystems grow on write; keep going. */
    }
    auto wrote = fs->write_kernel(vn->fs_id(), 0, data, len);
    if (!wrote || *wrote != len) {
      return false;
    }
    (void)fs->sync();
    (void)vfs.sync();
    return true;
  }
  if (auto st = vn->resize(len); !st) {
    return false;
  }
  auto wrote = vn->kernel_write(0, data, len);
  if (!wrote || *wrote != len) {
    return false;
  }
  (void)vfs.sync();
  return true;
}

bool persist_buffer() {
  KRefPtr<Vnode> vn = ensure_tombstone_vnode();
  if (!vn) {
    return false;
  }
  return write_vnode(vn.get(), g_buf, g_len);
}

void begin_panic() {
  cpu_disable_irqs();
  if (g_panicking != 0) {
    return;
  }
  g_panicking = 1;
  CpuLocal* cpu = this_cpu();
  g_panic_cpu = cpu != nullptr ? cpu->index : 0;
  cpu_memory_barrier();
}

void emit_and_persist(const char* uart_note) {
  bool ok = persist_buffer();
  if (ok) {
    printf("tombstone: wrote %s (%lu bytes)\n", kTombstonePath,
           static_cast<unsigned long>(g_len));
  } else {
    printf("tombstone: write failed\n");
  }
  if (uart_note != nullptr) {
    uart.puts(uart_note);
  }
}

}  // namespace

bool kernel_panicking() { return g_panicking != 0; }

uint32_t kernel_panic_cpu() { return g_panic_cpu; }

void tombstone_prepare() {
  if (!vfs.root()) {
    return;
  }
  if (!vfs.lookup("/var")) {
    (void)vfs.mkdir("/var", nullptr, 0755);
  }
  if (!vfs.lookup("/var/crash")) {
    (void)vfs.mkdir("/var/crash", nullptr, 0755);
  }
  KRefPtr<Vnode> existing = vfs.lookup(kTombstonePath);
  if (existing) {
    auto sz = existing->byte_size();
    if (sz && *sz > 0) {
      (void)vfs.unlink(kTombstonePrevPath);
      (void)vfs.rename(kTombstonePath, kTombstonePrevPath);
    }
  }
  g_tombstone_vn = {};
  (void)ensure_tombstone_vnode();
  (void)vfs.sync();
  g_prepared = static_cast<bool>(g_tombstone_vn);
  if (g_prepared) {
    printf("tombstone: ready %s\n", kTombstonePath);
  }
}

void tombstone_kernel_crash(const char* reason, const TrapFrame* tf,
                            uint64_t syndrome, uint64_t far, uint64_t sp,
                            bool overflow, uint64_t overflow_sp) {
  if (g_writing) {
    return;
  }
  g_writing = true;
  begin_panic();
  build_tombstone(reason, tf, syndrome, far, sp, overflow, overflow_sp);
  emit_and_persist(nullptr);
}

void tombstone_kernel_panic(const char* reason) {
  if (g_writing) {
    return;
  }
  g_writing = true;
  begin_panic();
  uint64_t sp = cpu_get_sp();
  build_tombstone(reason, nullptr, 0, 0, sp, false, 0);
  emit_and_persist(nullptr);
}

void tombstone_self_check() {
  tombstone_prepare();
  build_tombstone("self-check", nullptr, 0, 0, 0, false, 0);
  if (!persist_buffer()) {
    printf("tombstone: self-check write failed\n");
    return;
  }
  KRefPtr<Vnode> vn = vfs.lookup(kTombstonePath);
  if (!vn) {
    printf("tombstone: self-check missing file\n");
    return;
  }
  char head[64];
  auto n = vn->kernel_read(0, head, sizeof(head) - 1);
  if (!n || *n == 0) {
    printf("tombstone: self-check read failed\n");
    return;
  }
  head[*n] = '\0';
  if (strstr(head, "DaveOS kernel tombstone") == nullptr) {
    printf("tombstone: self-check bad header\n");
    return;
  }
  printf("tombstone: ok\n");
}
