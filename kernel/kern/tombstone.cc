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

#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>

namespace {

constexpr size_t kTombstoneCap = 128 * 1024;
constexpr std::string_view kTombstonePath = "/var/crash/tombstone";
constexpr std::string_view kTombstonePrevPath = "/var/crash/tombstone.prev";
constexpr std::string_view kHeader = "DaveOS kernel tombstone";
constexpr std::string_view kTruncMark = "\n[tombstone truncated]\n";

class TombstoneBuf {
 public:
  void reset() {
    len_ = 0;
    truncated_ = false;
  }

  void append(std::string_view text) {
    if (text.empty() || truncated_) {
      return;
    }
    if (len_ >= kTombstoneCap) {
      truncated_ = true;
      return;
    }
    size_t n = text.size();
    size_t room = kTombstoneCap - len_;
    if (n > room) {
      n = room;
      truncated_ = true;
    }
    std::memcpy(buf_.data() + len_, text.data(), n);
    len_ += n;
  }

  void appendf(const char* fmt, ...) __attribute__((format(printf, 2, 3)));

  void vappendf(const char* fmt, va_list ap) {
    char line[512];
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    if (n < 0) {
      return;
    }
    size_t len = static_cast<size_t>(n);
    if (len >= sizeof(line)) {
      len = sizeof(line) - 1;
    }
    append(std::string_view{line, len});
  }

  void finish_truncated() {
    if (!truncated_ || kTruncMark.size() >= kTombstoneCap) {
      return;
    }
    std::memcpy(buf_.data() + kTombstoneCap - kTruncMark.size(),
                kTruncMark.data(), kTruncMark.size());
    len_ = kTombstoneCap;
  }

  [[nodiscard]] bool truncated() const { return truncated_; }
  [[nodiscard]] size_t size() const { return len_; }
  [[nodiscard]] bool empty() const { return len_ == 0; }
  [[nodiscard]] char back() const { return buf_[len_ - 1]; }
  [[nodiscard]] std::span<const char> view() const {
    return std::span<const char>{buf_.data(), len_};
  }
  [[nodiscard]] const char* data() const { return buf_.data(); }

 private:
  std::array<char, kTombstoneCap> buf_{};
  size_t len_ = 0;
  bool truncated_ = false;
};

void TombstoneBuf::appendf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vappendf(fmt, ap);
  va_end(ap);
}

class MappedMemory {
 public:
  [[nodiscard]] static bool range(uint64_t va, size_t n) {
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
};

class CrashDump {
 public:
  explicit CrashDump(TombstoneBuf& buf) : buf_(buf) {}

  void build(const char* reason, const TrapFrame* tf, uint64_t syndrome,
             uint64_t far, uint64_t sp, bool overflow, uint64_t overflow_sp,
             uint32_t panic_cpu) {
    buf_.reset();
    buf_.append("DaveOS kernel tombstone\n");
    buf_.appendf("reason: %s\n",
                 reason != nullptr && reason[0] != '\0' ? reason
                                                        : "kernel crash");
    buf_.appendf("release: %s %s %s\n", Uts::sysname(), Uts::release(),
                 Uts::version());
    buf_.appendf("machine: %s  node: %s\n", Uts::machine(), Uts::nodename());
    buf_.appendf("monotonic_ns: %llu  realtime_ns: %llu\n",
                 static_cast<unsigned long long>(timer.monotonic_ns()),
                 static_cast<unsigned long long>(timer.realtime_ns()));
    buf_.appendf("pmm free: %u / %u pages\n",
                 static_cast<unsigned>(pmm.free_count()),
                 static_cast<unsigned>(pmm.total_count()));
    dump_cpu(sp, overflow, overflow_sp, panic_cpu);
    dump_current();
    buf_.append("\n--- fault ---\n");
    dump_trap(tf, syndrome, far, sp);
    dump_nearby(tf, far, sp);
    buf_.append("\n");
    dump_processes();
    buf_.append("\n");
    dump_threads();
    buf_.append("\n");
    dump_klog();
    buf_.finish_truncated();
  }

 private:
  [[nodiscard]] static std::string_view thread_state_name(uint8_t state) {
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

  [[nodiscard]] static std::string_view proc_state_name(ProcState state) {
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

  void dump_hex(const char* label, uint64_t va, size_t n) {
    buf_.appendf("%s %016llx (%lu bytes)\n", label,
                 static_cast<unsigned long long>(va),
                 static_cast<unsigned long>(n));
    if (!MappedMemory::range(va, n)) {
      buf_.append("  (unmapped)\n");
      return;
    }
    const auto* p =
        reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(va));
    for (size_t off = 0; off < n; off += 16) {
      buf_.appendf("  %016llx ", static_cast<unsigned long long>(va + off));
      size_t row = n - off;
      if (row > 16) {
        row = 16;
      }
      for (size_t i = 0; i < 16; i++) {
        if (i < row) {
          buf_.appendf("%02x ", p[off + i]);
        } else {
          buf_.append("   ");
        }
      }
      buf_.append(" |");
      for (size_t i = 0; i < row; i++) {
        unsigned char c = p[off + i];
        buf_.appendf("%c", (c >= 32 && c < 127) ? static_cast<char>(c) : '.');
      }
      buf_.append("|\n");
    }
  }

  static void dump_append(void* ctx, const char* s) {
    static_cast<CrashDump*>(ctx)->buf_.append(s != nullptr ? s : "");
  }

  static void dump_appendf(void* ctx, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    static_cast<CrashDump*>(ctx)->buf_.vappendf(fmt, ap);
    va_end(ap);
  }

  static bool dump_mapped(void* /*ctx*/, uint64_t va, size_t n) {
    return MappedMemory::range(va, n);
  }

  void dump_trap(const TrapFrame* tf, uint64_t syndrome, uint64_t far,
                 uint64_t sp) {
    fault_dump_trap(tf, syndrome, far, sp, this, dump_append, dump_appendf,
                    dump_mapped);
  }

  void dump_cpu(uint64_t sp, bool overflow, uint64_t overflow_sp,
                uint32_t panic_cpu) {
    CpuLocal* cpu = this_cpu();
    buf_.appendf("cpu %u  panicking_cpu %u\n",
                 cpu != nullptr ? cpu->index : 0xffffffffu, panic_cpu);
    buf_.appendf("overflow %u  overflow_sp %016llx  sp %016llx\n",
                 overflow ? 1u : 0u,
                 static_cast<unsigned long long>(overflow_sp),
                 static_cast<unsigned long long>(sp));
    if (cpu != nullptr) {
      buf_.appendf("kstack_lo %016llx  kstack_hi %016llx  panic_sp %016llx\n",
                   static_cast<unsigned long long>(cpu->kstack_lo),
                   static_cast<unsigned long long>(cpu->kstack_hi),
                   static_cast<unsigned long long>(cpu->panic_sp));
      buf_.appendf("bkl_depth %u  irq_from_el0 %u  online %u\n", cpu->bkl_depth,
                   cpu->irq_from_el0, cpu->online);
    }
    buf_.appendf("user_sp %016llx\n",
                 static_cast<unsigned long long>(cpu_get_user_sp()));
  }

  void dump_current() {
    Thread* t = scheduler.current;
    Process* p = Process::current;
    if (t != nullptr) {
      buf_.appendf("current thread id=%u tid=%u name=%s state=%s prio=%u "
                   "kstack=%p size=%u proc=%u\n",
                   t->id, t->tid, t->name != nullptr ? t->name : "?",
                   thread_state_name(t->state).data(), t->priority, t->kstack,
                   t->kstack_size, t->proc != nullptr ? t->proc->id : 0u);
    } else {
      buf_.append("current thread: (none)\n");
    }
    if (p != nullptr) {
      buf_.appendf("current process pid=%u name=%s state=%s exe=%s\n", p->id,
                   p->name, proc_state_name(p->state).data(),
                   p->exe_path_.empty() ? "-" : p->exe_path_.c_str());
      if (!p->cmdline_.empty()) {
        buf_.append("cmdline: ");
        for (char c : p->cmdline_) {
          buf_.appendf("%c", c == '\0' ? ' ' : c);
        }
        buf_.append("\n");
      }
    } else {
      buf_.append("current process: (none)\n");
    }
  }

  void dump_processes() {
    buf_.append("processes:\n");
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
      buf_.appendf("  pid=%u state=%s name=%s threads=%u exe=%s\n", p->id,
                   proc_state_name(p->state).data(), p->name, p->live_threads,
                   p->exe_path_.empty() ? "-" : p->exe_path_.c_str());
    }
  }

  void dump_threads() {
    buf_.append("threads:\n");
    const size_t slots = scheduler.slot_count();
    for (size_t i = 0; i < slots; i++) {
      Thread* t = scheduler.thread_slot(i);
      if (t == nullptr || t->state == THREAD_UNUSED) {
        continue;
      }
      buf_.appendf("  id=%u tid=%u state=%s prio=%u name=%s pid=%u kstack=%p "
                   "on_cpu=%u\n",
                   t->id, t->tid, thread_state_name(t->state).data(),
                   t->priority, t->name != nullptr ? t->name : "?",
                   t->proc != nullptr ? t->proc->id : 0u, t->kstack, t->on_cpu);
    }
  }

  void dump_klog() {
    buf_.append("kernel log:\n");
    uint64_t cursor = 0;
    uint64_t end = 0;
    klog.snapshot(&cursor, &end);
    while (cursor < end && buf_.size() < kTombstoneCap) {
      char chunk[256];
      size_t n = klog.read_from(chunk, sizeof(chunk), &cursor, end);
      if (n == 0) {
        break;
      }
      buf_.append(std::string_view{chunk, n});
    }
    if (!buf_.empty() && buf_.back() != '\n') {
      buf_.append("\n");
    }
  }

  void dump_nearby(const TrapFrame* tf, uint64_t far, uint64_t sp) {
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
    if (far != 0 && MappedMemory::range(far, 1)) {
      uint64_t start = far >= 64 ? far - 64 : far;
      dump_hex("far", start, 128);
    }
    uint64_t pc = fault_trap_pc(tf);
    if (pc != 0 && MappedMemory::range(pc, 4)) {
      uint64_t start = pc >= 32 ? pc - 32 : pc;
      dump_hex("pc", start, 64);
    }
  }

  TombstoneBuf& buf_;
};

class TombstoneStore {
 public:
  void prepare() {
    if (!vfs.root()) {
      return;
    }
    ensure_dirs();
    KRefPtr<Vnode> existing = vfs.lookup(kTombstonePath.data());
    if (existing) {
      auto sz = existing->byte_size();
      if (sz && *sz > 0) {
        (void)vfs.unlink(kTombstonePrevPath.data());
        (void)vfs.rename(kTombstonePath.data(), kTombstonePrevPath.data());
      }
    }
    vnode_ = {};
    (void)ensure_vnode();
    (void)vfs.sync();
    prepared_ = static_cast<bool>(vnode_);
    if (prepared_) {
      printf("tombstone: ready %s\n", kTombstonePath.data());
    }
  }

  [[nodiscard]] bool persist(const TombstoneBuf& buf) {
    KRefPtr<Vnode> vn = ensure_vnode();
    if (!vn) {
      return false;
    }
    return write_vnode(vn.get(), buf.data(), buf.size());
  }

  [[nodiscard]] bool read_header(std::span<char> head) {
    KRefPtr<Vnode> vn = vfs.lookup(kTombstonePath.data());
    if (!vn || head.size() < 2) {
      return false;
    }
    auto n = vn->kernel_read(0, head.data(), head.size() - 1);
    if (!n || *n == 0) {
      return false;
    }
    head[*n] = '\0';
    return std::string_view{head.data(), *n}.find(kHeader) !=
           std::string_view::npos;
  }

 private:
  static void ensure_dirs() {
    if (!vfs.lookup("/var")) {
      (void)vfs.mkdir("/var", nullptr, 0755);
    }
    if (!vfs.lookup("/var/crash")) {
      (void)vfs.mkdir("/var/crash", nullptr, 0755);
    }
  }

  KRefPtr<Vnode> ensure_vnode() {
    if (vnode_) {
      return vnode_;
    }
    if (!vfs.root()) {
      return {};
    }
    ensure_dirs();
    KRefPtr<Vnode> vn = vfs.lookup(kTombstonePath.data());
    if (!vn) {
      auto created = vfs.create_file(kTombstonePath.data(), nullptr, 0644);
      if (!created) {
        return {};
      }
      vn = *created;
    }
    vnode_ = vn;
    return vn;
  }

  static bool write_vnode(Vnode* vn, const char* data, size_t len) {
    if (vn == nullptr || data == nullptr) {
      return false;
    }
    if (Filesystem* fs = vn->fs(); fs != nullptr && vn->fs_id() != 0) {
      if (len > 0xffffffffu) {
        return false;
      }
      if (auto st = fs->truncate(vn->fs_id(), static_cast<uint32_t>(len));
          !st) {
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

  KRefPtr<Vnode> vnode_{};
  bool prepared_ = false;
};

class Tombstone {
 public:
  void prepare() { store_.prepare(); }

  void crash(const char* reason, const TrapFrame* tf, uint64_t syndrome,
             uint64_t far, uint64_t sp, bool overflow, uint64_t overflow_sp) {
    if (writing_) {
      return;
    }
    writing_ = true;
    begin_panic();
    CrashDump{buf_}.build(reason, tf, syndrome, far, sp, overflow, overflow_sp,
                          panic_cpu());
    emit_and_persist();
  }

  void panic(const char* reason) {
    crash(reason, nullptr, 0, 0, cpu_get_sp(), false, 0);
  }

  void self_check() {
    prepare();
    CrashDump{buf_}.build("self-check", nullptr, 0, 0, 0, false, 0, panic_cpu());
    if (!store_.persist(buf_)) {
      printf("tombstone: self-check write failed\n");
      return;
    }
    std::array<char, 64> head{};
    if (!store_.read_header(head)) {
      if (!vfs.lookup(kTombstonePath.data())) {
        printf("tombstone: self-check missing file\n");
      } else {
        printf("tombstone: self-check read failed\n");
      }
      return;
    }
    printf("tombstone: ok\n");
  }

  [[nodiscard]] bool panicking() const { return panicking_ != 0; }
  [[nodiscard]] uint32_t panic_cpu() const {
    return panic_cpu_plus1_ == 0 ? 0xffffffffu : panic_cpu_plus1_ - 1;
  }

 private:
  void begin_panic() {
    cpu_disable_irqs();
    if (panicking_ != 0) {
      return;
    }
    panicking_ = 1;
    CpuLocal* cpu = this_cpu();
    panic_cpu_plus1_ = (cpu != nullptr ? cpu->index : 0) + 1;
    cpu_memory_barrier();
  }

  void emit_and_persist() {
    if (store_.persist(buf_)) {
      printf("tombstone: wrote %s (%lu bytes)\n", kTombstonePath.data(),
             static_cast<unsigned long>(buf_.size()));
    } else {
      printf("tombstone: write failed\n");
    }
  }

  TombstoneBuf buf_{};
  TombstoneStore store_{};
  volatile uint32_t panicking_ = 0;
  uint32_t panic_cpu_plus1_ = 0;
  bool writing_ = false;
};

Tombstone g_tombstone;

}  // namespace

bool kernel_panicking() { return g_tombstone.panicking(); }

uint32_t kernel_panic_cpu() { return g_tombstone.panic_cpu(); }

void tombstone_prepare() { g_tombstone.prepare(); }

void tombstone_kernel_crash(const char* reason, const TrapFrame* tf,
                            uint64_t syndrome, uint64_t far, uint64_t sp,
                            bool overflow, uint64_t overflow_sp) {
  g_tombstone.crash(reason, tf, syndrome, far, sp, overflow, overflow_sp);
}

void tombstone_kernel_panic(const char* reason) {
  g_tombstone.panic(reason);
}

void tombstone_self_check() { g_tombstone.self_check(); }
