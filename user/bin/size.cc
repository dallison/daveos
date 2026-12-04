/*
 * /bin/size — print the section sizes of ELF files.
 *
 *   size [-A] [-d|-o|-x] [FILE...]
 *
 * With no FILE, size reads a.out. The default (Berkeley) format sums
 * allocated sections: executable or read-only bytes are text, writable
 * contents are data, and SHT_NOBITS is bss. -A lists every section
 * (System V). -d, -o, and -x select the radix of the size columns.
 * A file that is not ELF, or that has no section headers, is an error.
 */
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <print>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kShtNobits = 8;
constexpr uint64_t kShfWrite = 0x1;
constexpr uint64_t kShfAlloc = 0x2;
constexpr uint64_t kShfExecinstr = 0x4;

enum class Radix { Dec, Oct, Hex };

struct Options {
  bool sysv = false;
  Radix radix = Radix::Dec;
  std::vector<const char*> files;
};

struct Section {
  std::string name;
  uint32_t type = 0;
  uint64_t flags = 0;
  uint64_t addr = 0;
  uint64_t size = 0;
};

struct Totals {
  uint64_t text = 0;
  uint64_t data = 0;
  uint64_t bss = 0;
};

void usage() {
  std::println(stderr, "usage: size [-A] [-d|-o|-x] [FILE...]");
}

uint64_t read_uint(const unsigned char* p, size_t n, bool be) {
  uint64_t v = 0;
  if (be) {
    for (size_t i = 0; i < n; i++) {
      v = (v << 8) | p[i];
    }
  } else {
    for (size_t i = 0; i < n; i++) {
      v |= static_cast<uint64_t>(p[i]) << (8 * i);
    }
  }
  return v;
}

bool read_at(int fd, unsigned char* dst, size_t n, uint64_t off) {
  size_t got = 0;
  while (got < n) {
    ssize_t r = pread(fd, dst + got, n - got, static_cast<off_t>(off + got));
    if (r < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (r == 0) {
      return false;
    }
    got += static_cast<size_t>(r);
  }
  return true;
}

std::string section_name(int fd, uint64_t strtab, uint64_t strsz,
                         uint32_t name_off) {
  if (static_cast<uint64_t>(name_off) >= strsz) {
    return "";
  }
  char buf[128];
  uint64_t off = strtab + name_off;
  size_t n = 0;
  while (n + 1 < sizeof(buf) && static_cast<uint64_t>(name_off) + n < strsz) {
    unsigned char c = 0;
    if (!read_at(fd, &c, 1, off + n)) {
      break;
    }
    if (c == 0) {
      break;
    }
    buf[n++] = static_cast<char>(c);
  }
  buf[n] = '\0';
  return buf;
}

bool load_sections(int fd, std::vector<Section>* out, std::string* err) {
  unsigned char eh[64];
  if (!read_at(fd, eh, sizeof(eh), 0) || eh[0] != 0x7f || eh[1] != 'E' ||
      eh[2] != 'L' || eh[3] != 'F') {
    *err = "not an ELF file";
    return false;
  }
  const bool is64 = eh[4] == 2;
  const bool be = eh[5] == 2;
  if ((eh[4] != 1 && eh[4] != 2) || (eh[5] != 1 && eh[5] != 2)) {
    *err = "unsupported ELF class or endianness";
    return false;
  }
  const uint64_t shoff = read_uint(eh + (is64 ? 40 : 32), is64 ? 8 : 4, be);
  const uint64_t shentsize = read_uint(eh + (is64 ? 58 : 46), 2, be);
  uint64_t shnum = read_uint(eh + (is64 ? 60 : 48), 2, be);
  uint64_t shstrndx = read_uint(eh + (is64 ? 62 : 50), 2, be);
  const size_t need = is64 ? 64 : 40;
  if (shoff == 0 || shentsize < need) {
    *err = "no section headers";
    return false;
  }
  std::vector<uint32_t> name_off;
  auto read_hdr = [&](uint64_t index, Section* sec, uint32_t* name) -> bool {
    unsigned char raw[64];
    if (shentsize > sizeof(raw) ||
        !read_at(fd, raw, static_cast<size_t>(shentsize),
                 shoff + index * shentsize)) {
      return false;
    }
    *name = static_cast<uint32_t>(read_uint(raw, 4, be));
    if (is64) {
      sec->type = static_cast<uint32_t>(read_uint(raw + 4, 4, be));
      sec->flags = read_uint(raw + 8, 8, be);
      sec->addr = read_uint(raw + 16, 8, be);
      sec->size = read_uint(raw + 32, 8, be);
    } else {
      sec->type = static_cast<uint32_t>(read_uint(raw + 4, 4, be));
      sec->flags = read_uint(raw + 8, 4, be);
      sec->addr = read_uint(raw + 12, 4, be);
      sec->size = read_uint(raw + 20, 4, be);
    }
    return true;
  };

  if (shnum == 0) {
    Section z;
    uint32_t ignore = 0;
    if (!read_hdr(0, &z, &ignore)) {
      *err = "cannot read section headers";
      return false;
    }
    shnum = z.size;
  }
  if (shnum == 0 || shnum > 100000) {
    *err = "no section headers";
    return false;
  }
  out->resize(static_cast<size_t>(shnum));
  name_off.resize(static_cast<size_t>(shnum));
  for (uint64_t i = 0; i < shnum; i++) {
    if (!read_hdr(i, &(*out)[static_cast<size_t>(i)],
                  &name_off[static_cast<size_t>(i)])) {
      *err = "cannot read section headers";
      return false;
    }
  }
  if (shstrndx == 0 || shstrndx >= shnum) {
    return true;
  }
  const Section& str = (*out)[static_cast<size_t>(shstrndx)];
  /* String table file offset is sh_offset, which we did not keep. Re-read it. */
  unsigned char raw[64];
  if (shentsize > sizeof(raw) ||
      !read_at(fd, raw, static_cast<size_t>(shentsize),
               shoff + shstrndx * shentsize)) {
    return true;
  }
  const uint64_t stroff = is64 ? read_uint(raw + 24, 8, be) : read_uint(raw + 16, 4, be);
  const uint64_t strsz = str.size;
  for (uint64_t i = 0; i < shnum; i++) {
    (*out)[static_cast<size_t>(i)].name =
        section_name(fd, stroff, strsz, name_off[static_cast<size_t>(i)]);
  }
  return true;
}

Totals berkeley(const std::vector<Section>& secs) {
  Totals t;
  for (const Section& s : secs) {
    if ((s.flags & kShfAlloc) == 0) {
      continue;
    }
    if ((s.flags & kShfExecinstr) != 0 || (s.flags & kShfWrite) == 0) {
      t.text += s.size;
    } else if (s.type != kShtNobits) {
      t.data += s.size;
    } else {
      t.bss += s.size;
    }
  }
  return t;
}

std::string num(uint64_t v, Radix r) {
  char buf[32];
  switch (r) {
    case Radix::Oct:
      std::snprintf(buf, sizeof(buf), "%llo", static_cast<unsigned long long>(v));
      break;
    case Radix::Hex:
      std::snprintf(buf, sizeof(buf), "%llx", static_cast<unsigned long long>(v));
      break;
    case Radix::Dec:
      std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
      break;
  }
  return buf;
}

void print_berkeley(const char* path, const Totals& t, Radix radix) {
  const uint64_t dec = t.text + t.data + t.bss;
  std::println("{:>7} {:>7} {:>7} {:>7} {:>7x} {}", num(t.text, radix),
               num(t.data, radix), num(t.bss, radix), num(dec, Radix::Dec), dec,
               path);
}

void print_sysv(const char* path, const std::vector<Section>& secs, Radix radix) {
  std::println("{}  :", path);
  std::println("{:<16} {:>10} {:>18}", "section", "size", "addr");
  uint64_t total = 0;
  for (const Section& s : secs) {
    if (s.name.empty() && s.size == 0 && s.addr == 0) {
      continue;
    }
    const std::string& name = s.name.empty() ? std::string("(none)") : s.name;
    std::println("{:<16} {:>10} {:>18}", name, num(s.size, radix),
                 "0x" + num(s.addr, Radix::Hex));
    total += s.size;
  }
  std::println("{:<16} {:>10}", "Total", num(total, radix));
}

bool size_file(const char* path, const Options& opt) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    std::println(stderr, "size: {}: {}", path, std::strerror(errno));
    return false;
  }
  std::vector<Section> secs;
  std::string err;
  const bool ok = load_sections(fd, &secs, &err);
  close(fd);
  if (!ok) {
    std::println(stderr, "size: {}: {}", path, err);
    return false;
  }
  if (opt.sysv) {
    print_sysv(path, secs, opt.radix);
  } else {
    print_berkeley(path, berkeley(secs), opt.radix);
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--") {
      for (int j = i + 1; j < argc; j++) {
        opt.files.push_back(argv[j]);
      }
      break;
    }
    if (a == "-A") {
      opt.sysv = true;
    } else if (a == "-d") {
      opt.radix = Radix::Dec;
    } else if (a == "-o") {
      opt.radix = Radix::Oct;
    } else if (a == "-x") {
      opt.radix = Radix::Hex;
    } else if (!a.empty() && a[0] == '-') {
      usage();
      return 1;
    } else {
      opt.files.push_back(argv[i]);
    }
  }
  if (opt.files.empty()) {
    opt.files.push_back("a.out");
  }
  if (!opt.sysv) {
    std::println("{:>7} {:>7} {:>7} {:>7} {:>7} {}", "text", "data", "bss", "dec",
                 "hex", "filename");
  }
  int rc = 0;
  for (const char* path : opt.files) {
    if (!size_file(path, opt)) {
      rc = 1;
    }
  }
  return rc;
}
