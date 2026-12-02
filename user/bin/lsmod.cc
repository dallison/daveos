/*
 * /sbin/lsmod — list loaded kernel modules from /proc/modules.
 */
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <print>
#include <string>
#include <vector>

namespace {

struct Mod {
  std::string name;
  std::string size;
  std::string refs;
  std::string state;
};

bool parse_modules(std::vector<Mod>* out) {
  int fd = open("/proc/modules", O_RDONLY);
  if (fd < 0) {
    std::fprintf(stderr, "lsmod: cannot open /proc/modules\n");
    return false;
  }
  char buf[2048];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n < 0) {
    std::fprintf(stderr, "lsmod: read failed\n");
    return false;
  }
  buf[n] = '\0';

  char* p = buf;
  while (*p != '\0') {
    char* line = p;
    while (*p != '\0' && *p != '\n') {
      p++;
    }
    if (*p == '\n') {
      *p++ = '\0';
    }
    if (line[0] == '\0') {
      continue;
    }
    Mod m;
    char* tok = line;
    char* save = nullptr;
    /* Manual split on spaces: name size refs state [addr] */
    char* fields[5]{};
    int nf = 0;
    for (char* s = tok; *s != '\0' && nf < 5;) {
      while (*s == ' ' || *s == '\t') {
        s++;
      }
      if (*s == '\0') {
        break;
      }
      fields[nf++] = s;
      while (*s != '\0' && *s != ' ' && *s != '\t') {
        s++;
      }
      if (*s != '\0') {
        *s++ = '\0';
      }
    }
    (void)save;
    if (nf < 4) {
      continue;
    }
    m.name = fields[0];
    m.size = fields[1];
    m.refs = fields[2];
    m.state = fields[3];
    out->push_back(std::move(m));
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  (void)argv;
  if (argc > 1) {
    std::println("usage: lsmod");
    return 1;
  }
  std::vector<Mod> mods;
  if (!parse_modules(&mods)) {
    return 1;
  }
  std::println("{:<20} {:>8} {:>4} {}", "Module", "Size", "Used", "State");
  for (const Mod& m : mods) {
    std::println("{:<20} {:>8} {:>4} {}", m.name, m.size, m.refs, m.state);
  }
  return 0;
}
