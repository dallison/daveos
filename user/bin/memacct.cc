/*
 * /bin/memacct — physical memory accounting (TODO 140).
 *
 *   memacct        summary: frames, heap, and pages per process
 *   memacct -m     map: every physical frame, as runs of one state
 *
 * Reads /proc/memacct (summary) and /proc/memmap (one byte per frame).
 * A state is free, kernel, process, or shm. Local means one reference;
 * shared means more than one (COW, MAP_SHARED, or a shm mapping).
 */
#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>

namespace {

constexpr unsigned long long kPageSize = 4096;
constexpr unsigned char kMapShared = 0x80;
constexpr unsigned char kMapUseMask = 0x0f;

const char* state_name(unsigned char b) {
  bool shared = (b & kMapShared) != 0;
  switch (b & kMapUseMask) {
    case 0:
      return "free";
    case 1:
      return shared ? "kernel shared" : "kernel local";
    case 2:
      return shared ? "process shared" : "process local";
    case 3:
      return shared ? "shm mapped" : "shm unmapped";
    case 4:
      return shared ? "dma mapped" : "dma unmapped";
    case 5:
      return shared ? "secret mapped" : "secret";
    case 6:
      return "hole";
  }
  return "?";
}

bool read_file(const char* path, std::string* out) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    return false;
  }
  char buf[4096];
  ssize_t n = 0;
  while ((n = read(fd, buf, sizeof(buf))) > 0) {
    out->append(buf, static_cast<size_t>(n));
  }
  close(fd);
  return n == 0;
}

/* RamBase: 0x... from the /proc/memacct summary. */
bool ram_base(const std::string& summary, unsigned long long* base) {
  constexpr std::string_view kKey = "RamBase: 0x";
  size_t at = summary.find(kKey);
  if (at == std::string::npos) {
    return false;
  }
  *base = std::strtoull(summary.c_str() + at + kKey.size(), nullptr, 16);
  return true;
}

void usage() {
  std::println(stderr, "usage: memacct [-m]");
}

void emit_run(unsigned long long base, unsigned long long start,
              unsigned long long end, unsigned char state) {
  unsigned long long pa0 = base + start * kPageSize;
  unsigned long long pa1 = base + end * kPageSize;
  std::println("{:#012x}-{:#012x} {:>8} pages  {}", pa0, pa1, end - start,
               state_name(state));
}

int show_map(unsigned long long base) {
  int fd = open("/proc/memmap", O_RDONLY);
  if (fd < 0) {
    std::println(stderr, "memacct: cannot open /proc/memmap");
    return 1;
  }
  std::array<unsigned long long, 256> totals{};
  unsigned char buf[kPageSize];
  unsigned long long idx = 0;
  bool have_run = false;
  unsigned char run_state = 0;
  unsigned long long run_start = 0;
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0) {
      std::println(stderr, "memacct: read /proc/memmap failed");
      close(fd);
      return 1;
    }
    if (n == 0) {
      break;
    }
    for (ssize_t i = 0; i < n; i++, idx++) {
      unsigned char b = buf[i];
      totals[b]++;
      if (!have_run) {
        have_run = true;
        run_state = b;
        run_start = idx;
      } else if (b != run_state) {
        emit_run(base, run_start, idx, run_state);
        run_state = b;
        run_start = idx;
      }
    }
  }
  if (have_run) {
    emit_run(base, run_start, idx, run_state);
  }
  close(fd);

  std::println("");
  std::println("frames: {} ({} kB)", idx, idx * kPageSize / 1024);
  for (unsigned s = 0; s < 256; s++) {
    if (totals[s] == 0) {
      continue;
    }
    std::println("  {:<16} {:>8} pages ({} kB)",
                 state_name(static_cast<unsigned char>(s)), totals[s],
                 totals[s] * kPageSize / 1024);
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  bool map = false;
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-m") {
      map = true;
    } else if (a == "-h" || a == "--help") {
      usage();
      return 0;
    } else {
      usage();
      return 2;
    }
  }

  std::string summary;
  if (!read_file("/proc/memacct", &summary)) {
    std::println(stderr, "memacct: cannot read /proc/memacct");
    return 1;
  }
  if (!map) {
    std::print("{}", summary);
    return 0;
  }
  unsigned long long base = 0;
  if (!ram_base(summary, &base)) {
    std::println(stderr, "memacct: no RamBase in /proc/memacct");
    return 1;
  }
  return show_map(base);
}
