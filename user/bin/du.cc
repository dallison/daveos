/*
 * /bin/du — estimate file space usage.
 *
 *   du [-ahs] [path...]
 *
 * Default: list each subdirectory under the arguments (1K-blocks).
 * -a also lists files; -s prints only a total per argument; -h human.
 */
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

bool g_all = false;
bool g_summarize = false;
bool g_human = false;

void usage() { std::println(stderr, "usage: du [-ahs] [path...]"); }

std::string human(unsigned long long bytes) {
  const unsigned long long base = 1024ull;
  const char* units = "BKMGTPE";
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

void print_size(unsigned long long bytes, const char* path) {
  if (g_human) {
    std::println("{}\t{}", human(bytes), path);
  } else {
    unsigned long long blocks = (bytes + 1023ull) / 1024ull;
    std::println("{}\t{}", blocks, path);
  }
}

std::string join_path(std::string_view dir, const char* name) {
  if (dir.empty() || dir == ".") {
    return name;
  }
  if (dir.back() == '/') {
    return std::string(dir) + name;
  }
  return std::format("{}/{}", dir, name);
}

/*
 * |depth| 0 = argument root (caller prints). Deeper nodes print when
 * appropriate for -a / default directory listing.
 */
unsigned long long walk(const std::string& path, int depth) {
  struct stat st{};
  if (lstat(path.c_str(), &st) != 0) {
    std::println(stderr, "du: cannot access '{}'", path);
    return 0;
  }

  if (!S_ISDIR(st.st_mode)) {
    unsigned long long n = static_cast<unsigned long long>(st.st_size);
    if (depth > 0 && g_all && !g_summarize) {
      print_size(n, path.c_str());
    }
    return n;
  }

  unsigned long long total = static_cast<unsigned long long>(st.st_size);
  DIR* dir = opendir(path.c_str());
  if (dir == nullptr) {
    std::println(stderr, "du: cannot open directory '{}'", path);
    return total;
  }
  while (dirent* de = readdir(dir)) {
    if (std::strcmp(de->d_name, ".") == 0 ||
        std::strcmp(de->d_name, "..") == 0) {
      continue;
    }
    total += walk(join_path(path, de->d_name), depth + 1);
  }
  closedir(dir);
  if (depth > 0 && !g_summarize) {
    print_size(total, path.c_str());
  }
  return total;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<const char*> paths;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "-a") == 0) {
      g_all = true;
      continue;
    }
    if (std::strcmp(argv[i], "-s") == 0) {
      g_summarize = true;
      continue;
    }
    if (std::strcmp(argv[i], "-h") == 0) {
      g_human = true;
      continue;
    }
    if (std::strcmp(argv[i], "--help") == 0) {
      usage();
      return 0;
    }
    if (argv[i][0] == '-') {
      for (const char* p = argv[i] + 1; *p != '\0'; p++) {
        if (*p == 'a') {
          g_all = true;
        } else if (*p == 's') {
          g_summarize = true;
        } else if (*p == 'h') {
          g_human = true;
        } else {
          std::println(stderr, "du: unknown option -{}", *p);
          usage();
          return 1;
        }
      }
      continue;
    }
    paths.push_back(argv[i]);
  }
  if (paths.empty()) {
    paths.push_back(".");
  }

  for (const char* p : paths) {
    unsigned long long n = walk(p, 0);
    print_size(n, p);
  }
  return 0;
}
