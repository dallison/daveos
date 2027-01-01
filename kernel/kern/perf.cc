#include "perf.h"

#include "board.h"
#include "cpu.h"
#include "pgtable.h"
#include "physmem.h"
#include "pmm.h"
#include "process.h"
#include "thread.h"
#include "timer.h"
#include "trapframe.h"
#include "vmm.h"
#include "safety.h"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

namespace {

constexpr uint32_t kMaxFrames = 16;
constexpr uint32_t kMaxSamples = 1024;
constexpr uint32_t kDefaultHz = 100;
constexpr uint32_t kMaxHz = 1000;
constexpr size_t kTextCap = 256 * 1024;
constexpr size_t kCommCap = 16;

class Comm {
 public:
  void assign(std::string_view src) {
    size_t n = 0;
    for (char c : src) {
      if (n + 1 >= kCommCap) {
        break;
      }
      if (c == '\0') {
        break;
      }
      buf_[n++] = (c == ' ' || c == '\t' || c == '\n') ? '_' : c;
    }
    if (n == 0) {
      buf_[0] = '-';
      n = 1;
    }
    buf_[n] = '\0';
  }

  [[nodiscard]] std::string_view view() const { return buf_.data(); }

 private:
  std::array<char, kCommCap> buf_{};
};

class Sample {
 public:
  uint64_t ns = 0;
  uint32_t cpu = 0;
  uint32_t pid = 0;
  uint32_t tid = 0;
  bool user = false;
  uint64_t pc = 0;
  Comm comm{};

  void add_frame(uint64_t addr) {
    if (nframes_ < kMaxFrames) {
      frames_[nframes_++] = addr;
    }
  }

  [[nodiscard]] std::span<const uint64_t> frames() const {
    return std::span<const uint64_t>{frames_.data(), nframes_};
  }

  [[nodiscard]] bool frames_full() const { return nframes_ >= kMaxFrames; }

 private:
  std::array<uint64_t, kMaxFrames> frames_{};
  uint8_t nframes_ = 0;
};

class UserPages {
 public:
  explicit UserPages(Process* proc) : proc_(proc) {}

  /* IRQ-safe: copy only from pages that are already mapped and EL0-readable. */
  [[nodiscard]] bool copy_present(std::span<std::byte> dst, uintptr_t src) const {
    if (proc_ == nullptr || dst.empty() || proc_->as.root == nullptr) {
      return false;
    }
    if (src < USER_VA_MIN || src >= USER_VA_MAX || src + dst.size() < src ||
        src + dst.size() > USER_VA_MAX) {
      return false;
    }
    size_t done = 0;
    while (done < dst.size()) {
      Pgtable::Leaf leaf;
      if (!Pgtable::lookup(proc_->as.root, src, &leaf) || !leaf.el0_read) {
        return false;
      }
      if (pmm.is_secret(leaf.pa)) {
        return false;
      }
      size_t page_off = static_cast<size_t>(src & (PAGE_SIZE - 1u));
      size_t chunk = PAGE_SIZE - page_off;
      if (chunk > dst.size() - done) {
        chunk = dst.size() - done;
      }
      FramePin pin(reinterpret_cast<void*>(phys_to_virt(leaf.pa)));
      if (pin.get() == nullptr) {
        return false;
      }
      const auto* kpage = static_cast<const std::byte*>(pin.get()) + page_off;
      std::memcpy(dst.data() + done, kpage, chunk);
      done += chunk;
      src += chunk;
    }
    return true;
  }

  [[nodiscard]] bool pc_ok(uint64_t pc) const {
    if (proc_ == nullptr || proc_->as.root == nullptr || pc < USER_VA_MIN ||
        pc >= USER_VA_MAX) {
      return false;
    }
    Pgtable::Leaf leaf;
    return Pgtable::lookup(proc_->as.root, static_cast<uintptr_t>(pc), &leaf) &&
           leaf.el0_read;
  }

 private:
  Process* proc_ = nullptr;
};

class StackWalker {
 public:
  static void walk_user(Process* proc, uint64_t fp, Sample& sample) {
    UserPages pages{proc};
    for (uint32_t i = 0; i < kMaxFrames && user_frame_ok(fp) &&
                         !sample.frames_full();
         i++) {
      std::array<uint64_t, 2> frame{};
      auto bytes = std::as_writable_bytes(std::span{frame});
      if (!pages.copy_present(bytes, static_cast<uintptr_t>(fp))) {
        break;
      }
      if (!pages.pc_ok(frame[1])) {
        break;
      }
      sample.add_frame(frame[1]);
      if (frame[0] <= fp) {
        break;
      }
      fp = frame[0];
    }
  }

  static void walk_kernel(uint64_t fp, Sample& sample) {
    for (uint32_t i = 0; i < kMaxFrames && kernel_frame_ok(fp) &&
                         !sample.frames_full();
         i++) {
      const auto* frame = reinterpret_cast<const uint64_t*>(fp);
      if (!kernel_pc_ok(frame[1])) {
        break;
      }
      sample.add_frame(frame[1]);
      if (frame[0] <= fp) {
        break;
      }
      fp = frame[0];
    }
  }

  [[nodiscard]] static bool kernel_pc_ok(uint64_t pc) {
    return pc >= KERNEL_VA_BASE && PhysMem::contains_virt(pc);
  }

 private:
  [[nodiscard]] static bool user_frame_ok(uint64_t fp) {
    return fp != 0 && (fp & 0xfu) == 0 && fp >= USER_VA_MIN && fp + 16 > fp &&
           fp + 16 <= USER_VA_MAX;
  }

  [[nodiscard]] static bool kernel_frame_ok(uint64_t fp) {
    return fp != 0 && (fp & 0xfu) == 0 && PhysMem::contains_virt(fp) &&
           PhysMem::contains_virt(fp + 15u);
  }
};

class TextBuf {
 public:
  void clear() {
    used_ = 0;
    buf_[0] = '\0';
  }

  void append(std::string_view text) {
    if (used_ + 1 >= kTextCap) {
      return;
    }
    size_t n = text.size();
    if (used_ + n >= kTextCap) {
      n = kTextCap - used_ - 1;
    }
    if (n > 0) {
      std::memcpy(buf_.data() + used_, text.data(), n);
      used_ += n;
      buf_[used_] = '\0';
    }
  }

  template <class T>
  void append_num(T value, int base = 10) {
    char tmp[32];
    auto [ptr, ec] = std::to_chars(tmp, tmp + sizeof(tmp), value, base);
    if (ec == std::errc{}) {
      append(std::string_view{tmp, static_cast<size_t>(ptr - tmp)});
    }
  }

  [[nodiscard]] size_t size() const { return used_; }

  [[nodiscard]] size_t copy_out(size_t offset, std::span<char> dst) const {
    if (dst.empty() || offset >= used_) {
      return 0;
    }
    size_t n = dst.size();
    if (n > used_ - offset) {
      n = used_ - offset;
    }
    std::memcpy(dst.data(), buf_.data() + offset, n);
    return n;
  }

 private:
  std::array<char, kTextCap> buf_{};
  size_t used_ = 0;
};

struct StartOpts {
  uint32_t pid = 0;
  uint32_t hz = kDefaultHz;
};

class Command {
 public:
  enum class Kind { Stop, Reset, Start };

  Kind kind = Kind::Stop;
  StartOpts start{};

  [[nodiscard]] static std::optional<Command> parse(std::string_view text) {
    text = trim(text);
    if (text == "stop") {
      return Command{.kind = Kind::Stop};
    }
    if (text == "reset") {
      return Command{.kind = Kind::Reset};
    }
    if (text != "start" && !text.starts_with("start ") &&
        !text.starts_with("start\t")) {
      return std::nullopt;
    }
    text.remove_prefix(5);
    StartOpts opts{};
    while (!text.empty()) {
      text = ltrim(text);
      if (text.empty()) {
        break;
      }
      size_t eq = text.find('=');
      if (eq == std::string_view::npos) {
        return std::nullopt;
      }
      std::string_view key = text.substr(0, eq);
      text.remove_prefix(eq + 1);
      size_t end = 0;
      while (end < text.size() && text[end] != ' ' && text[end] != '\t') {
        end++;
      }
      auto value = parse_u32(text.substr(0, end));
      if (!value) {
        return std::nullopt;
      }
      text.remove_prefix(end);
      if (key == "pid") {
        opts.pid = *value;
      } else if (key == "hz") {
        if (*value == 0 || *value > kMaxHz) {
          return std::nullopt;
        }
        opts.hz = *value;
      } else {
        return std::nullopt;
      }
    }
    return Command{.kind = Kind::Start, .start = opts};
  }

 private:
  [[nodiscard]] static std::string_view ltrim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
      text.remove_prefix(1);
    }
    return text;
  }

  [[nodiscard]] static std::string_view trim(std::string_view text) {
    text = ltrim(text);
    while (!text.empty()) {
      char c = text.back();
      if (c != '\n' && c != '\r' && c != ' ' && c != '\t') {
        break;
      }
      text.remove_suffix(1);
    }
    return text;
  }

  [[nodiscard]] static std::optional<uint32_t> parse_u32(std::string_view text) {
    if (text.empty()) {
      return std::nullopt;
    }
    uint32_t value = 0;
    auto [ptr, ec] =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
      return std::nullopt;
    }
    return value;
  }
};

class Recorder {
 public:
  void sample(const TrapFrame* tf) {
    if (!recording_ || tf == nullptr) {
      return;
    }
    CpuLocal* cpu = this_cpu();
    if (cpu == nullptr) {
      return;
    }
    uint64_t now = timer.monotonic_ns();
    uint32_t idx = cpu->index;
    if (idx < kMaxCpus && last_ns_[idx] != 0 &&
        now - last_ns_[idx] < period_ns_) {
      return;
    }

    Thread* thread = scheduler.current;
    Process* proc = thread != nullptr ? thread->proc : nullptr;
    uint32_t pid = proc != nullptr ? proc->id : 0;
    if (pid_filter_ != 0 && pid != pid_filter_) {
      return;
    }
    if (count_ >= kMaxSamples) {
      lost_++;
      formatted_ = false;
      return;
    }
    if (idx < kMaxCpus) {
      last_ns_[idx] = now;
    }

    Sample& s = samples_[count_++];
    s = Sample{};
    s.ns = now;
    s.cpu = idx;
    s.pid = pid;
    s.tid = thread != nullptr ? (thread->tid != 0 ? thread->tid : thread->id) : 0;
    s.user = trap_from_el0(tf) != 0;
    s.pc = tf->elr;
    if (proc != nullptr) {
      s.comm.assign(proc->name);
    } else if (thread != nullptr && thread->name != nullptr) {
      s.comm.assign(thread->name);
    } else {
      s.comm.assign({});
    }

    UserPages pages{proc};
    if (tf->x[30] != 0 && tf->x[30] != tf->elr && !s.frames_full()) {
      bool ok = s.user ? pages.pc_ok(tf->x[30])
                       : StackWalker::kernel_pc_ok(tf->x[30]);
      if (ok) {
        s.add_frame(tf->x[30]);
      }
    }
    if (s.user) {
      StackWalker::walk_user(proc, tf->x[29], s);
    } else {
      StackWalker::walk_kernel(tf->x[29], s);
    }
    formatted_ = false;
  }

  [[nodiscard]] bool command(std::string_view text) {
    auto cmd = Command::parse(text);
    if (!cmd) {
      return false;
    }
    switch (cmd->kind) {
      case Command::Kind::Stop:
        recording_ = false;
        formatted_ = false;
        return true;
      case Command::Kind::Reset:
        reset();
        return true;
      case Command::Kind::Start:
        start(cmd->start);
        return true;
    }
    return false;
  }

  [[nodiscard]] size_t size() {
    ensure_text();
    return text_.size();
  }

  [[nodiscard]] size_t read(size_t offset, std::span<char> dst) {
    ensure_text();
    return text_.copy_out(offset, dst);
  }

 private:
  void reset() {
    recording_ = false;
    count_ = 0;
    lost_ = 0;
    pid_filter_ = 0;
    hz_ = kDefaultHz;
    period_ns_ = 1000000000ull / kDefaultHz;
    last_ns_.fill(0);
    formatted_ = false;
  }

  void start(StartOpts opts) {
    count_ = 0;
    lost_ = 0;
    pid_filter_ = opts.pid;
    hz_ = opts.hz;
    period_ns_ = 1000000000ull / opts.hz;
    last_ns_.fill(0);
    recording_ = true;
    formatted_ = false;
  }

  void ensure_text() {
    if (formatted_) {
      return;
    }
    text_.clear();
    text_.append("# daveos-perf 1\nrecording ");
    text_.append_num(recording_ ? 1u : 0u);
    text_.append("\nhz ");
    text_.append_num(hz_ != 0 ? hz_ : kDefaultHz);
    text_.append("\npid ");
    text_.append_num(pid_filter_);
    text_.append("\nsamples ");
    text_.append_num(count_);
    text_.append("\nlost ");
    text_.append_num(lost_);
    text_.append("\n");

    for (uint32_t i = 0; i < count_; i++) {
      const Sample& s = samples_[i];
      text_.append("sample ");
      text_.append_num(s.ns);
      text_.append(" ");
      text_.append_num(s.cpu);
      text_.append(" ");
      text_.append_num(s.pid);
      text_.append(" ");
      text_.append_num(s.tid);
      text_.append(" ");
      text_.append_num(s.user ? 1u : 0u);
      text_.append(" ");
      text_.append(s.comm.view());
      text_.append(" ");
      text_.append_num(s.pc, 16);
      for (uint64_t frame : s.frames()) {
        text_.append(" ");
        text_.append_num(frame, 16);
      }
      text_.append("\n");
    }
    formatted_ = true;
  }

  std::array<Sample, kMaxSamples> samples_{};
  uint32_t count_ = 0;
  uint32_t lost_ = 0;
  bool recording_ = false;
  uint32_t pid_filter_ = 0;
  uint32_t hz_ = 0;
  uint64_t period_ns_ = 0;
  std::array<uint64_t, kMaxCpus> last_ns_{};
  TextBuf text_{};
  bool formatted_ = false;
};

Recorder g_recorder;

}  // namespace

void Perf::sample(const TrapFrame* tf) { g_recorder.sample(tf); }

bool Perf::command(const char* data, size_t len) {
  if (data == nullptr) {
    return false;
  }
  return g_recorder.command(std::string_view{data, len});
}

size_t Perf::size() { return g_recorder.size(); }

size_t Perf::read(size_t offset, void* buf, size_t len) {
  if (buf == nullptr || len == 0) {
    return 0;
  }
  return g_recorder.read(offset, std::span<char>{static_cast<char*>(buf), len});
}
