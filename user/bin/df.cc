/*
 * /bin/df — report filesystem disk space usage.
 *
 *   df [-h|-H] [-i] [path...]
 *
 * With no paths, lists every mount from getmounts(). Sizes are in 1K
 * blocks unless -h (1024) / -H (1000) human units. -i shows inodes.
 */
#include <davecc_daveos_syscalls.h>

#include <cstdio>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <vector>

namespace {

bool g_human = false;
bool g_si = false;
bool g_inodes = false;

void usage() {
  std::println(stderr, "usage: df [-h|-H] [-i] [path...]");
}

std::string human(unsigned long long bytes, bool si) {
  const unsigned long long base = si ? 1000ull : 1024ull;
  const char* units = si ? "BKMGTPE" : "BKMGTPE";
  double v = static_cast<double>(bytes);
  int u = 0;
  while (v >= static_cast<double>(base) && u < 6) {
    v /= static_cast<double>(base);
    u++;
  }
  if (u == 0) {
    return std::format("{}{}", bytes, units[u]);
  }
  if (v >= 10.0) {
    return std::format("{}{}", static_cast<unsigned long long>(v + 0.5),
                       units[u]);
  }
  unsigned long long tenths =
      static_cast<unsigned long long>(v * 10.0 + 0.5);
  return std::format("{}.{}{}", tenths / 10, tenths % 10, units[u]);
}

unsigned long long pct(unsigned long long used, unsigned long long total) {
  if (total == 0) {
    return 0;
  }
  return (used * 100ull + total - 1) / total;
}

void print_header() {
  if (g_inodes) {
    std::println("{:<16} {:>10} {:>10} {:>10} {:>5} {}", "Filesystem",
                 "Inodes", "IUsed", "IFree", "IUse%", "Mounted on");
  } else if (g_human || g_si) {
    std::println("{:<16} {:>10} {:>10} {:>10} {:>5} {}", "Filesystem", "Size",
                 "Used", "Avail", "Use%", "Mounted on");
  } else {
    std::println("{:<16} {:>10} {:>10} {:>10} {:>5} {}", "Filesystem",
                 "1K-blocks", "Used", "Available", "Use%", "Mounted on");
  }
}

void print_row(const char* source, const char* target,
               const struct daveos_statfs& st) {
  if (g_inodes) {
    unsigned long long used =
        st.files > st.ffree ? st.files - st.ffree : 0;
    std::println("{:<16} {:>10} {:>10} {:>10} {:>4}% {}", source, st.files,
                 used, st.ffree, pct(used, st.files), target);
    return;
  }
  unsigned long long total_b = st.blocks * st.bsize;
  unsigned long long avail_b = st.bavail * st.bsize;
  unsigned long long free_b = st.bfree * st.bsize;
  unsigned long long used_b = total_b > free_b ? total_b - free_b : 0;
  if (g_human || g_si) {
    std::println("{:<16} {:>10} {:>10} {:>10} {:>4}% {}", source,
                 human(total_b, g_si), human(used_b, g_si),
                 human(avail_b, g_si), pct(used_b, total_b), target);
    return;
  }
  unsigned long long total_k = total_b / 1024ull;
  unsigned long long used_k = used_b / 1024ull;
  unsigned long long avail_k = avail_b / 1024ull;
  std::println("{:<16} {:>10} {:>10} {:>10} {:>4}% {}", source, total_k,
               used_k, avail_k, pct(used_k, total_k), target);
}

int show_path(const char* path, const char* source_label) {
  struct daveos_statfs st{};
  if (::daveos_statfs(path, &st) != 0) {
    std::println(stderr, "df: {}: failed", path);
    return 1;
  }
  print_row(source_label != nullptr ? source_label : path, path, st);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<const char*> paths;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "-h") == 0) {
      g_human = true;
      continue;
    }
    if (std::strcmp(argv[i], "-H") == 0) {
      g_si = true;
      continue;
    }
    if (std::strcmp(argv[i], "-i") == 0) {
      g_inodes = true;
      continue;
    }
    if (std::strcmp(argv[i], "--help") == 0) {
      usage();
      return 0;
    }
    if (argv[i][0] == '-') {
      std::println(stderr, "df: unknown option {}", argv[i]);
      usage();
      return 1;
    }
    paths.push_back(argv[i]);
  }

  print_header();
  int status = 0;
  if (paths.empty()) {
    daveos_mount_info rows[16];
    int n = daveos_getmounts(rows, 16);
    if (n < 0) {
      std::println(stderr, "df: getmounts failed");
      return 1;
    }
    for (int i = 0; i < n; i++) {
      struct daveos_statfs st{};
      if (::daveos_statfs(rows[i].target, &st) != 0) {
        /* Pseudo-fs without capacity still appears in the table. */
        std::memset(&st, 0, sizeof(st));
        std::snprintf(st.fstype, sizeof(st.fstype), "%s", rows[i].fstype);
        st.bsize = 1024;
      }
      print_row(rows[i].source, rows[i].target, st);
    }
    return 0;
  }
  for (const char* p : paths) {
    if (show_path(p, p) != 0) {
      status = 1;
    }
  }
  return status;
}
