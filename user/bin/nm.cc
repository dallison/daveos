/*
 * /bin/nm — print a simplified symbol dump from an ELF file.
 *
 *   nm [-ADgnpru] [FILE...]
 *
 * Each line is an address, a type letter, and a name. The default table is
 * .symtab; a stripped file falls back to .dynsym. -D always reads .dynsym.
 * -g keeps global and weak symbols, -u keeps undefined symbols, -n sorts by
 * address, -p leaves the table order, and -r reverses the sort. -A prefixes
 * every line with the file name. With no FILE, nm reads a.out.
 *
 * Type letters follow the usual nm mapping: T text, D data, B bss, R
 * read-only, A absolute, C common, U undefined, W/V weak, and the matching
 * lowercase letter for a local symbol.
 */
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr uint32_t kShtNobits = 8;
constexpr uint32_t kShtSymtab = 2;
constexpr uint32_t kShtDynsym = 11;
constexpr uint64_t kShfWrite = 0x1;
constexpr uint64_t kShfAlloc = 0x2;
constexpr uint64_t kShfExecinstr = 0x4;
constexpr uint16_t kShnUndef = 0;
constexpr uint16_t kShnAbs = 0xfff1;
constexpr uint16_t kShnCommon = 0xfff2;
constexpr uint8_t kStbLocal = 0;
constexpr uint8_t kStbWeak = 2;
constexpr uint8_t kSttSection = 3;
constexpr uint8_t kSttFile = 4;
constexpr uint8_t kSttCommon = 5;

enum class Sort { Name, Address, None };

struct Options {
  bool prefix = false;
  bool dynamic = false;
  bool globals = false;
  bool undefined = false;
  bool reverse = false;
  Sort sort = Sort::Name;
  std::vector<const char*> files;
};

struct Section {
  uint32_t type = 0;
  uint64_t flags = 0;
  uint64_t offset = 0;
  uint64_t size = 0;
  uint32_t link = 0;
  uint64_t entsize = 0;
};

struct Symbol {
  uint64_t value = 0;
  char type = '?';
  std::string name;
  bool defined = false;
  bool global = false;
};

struct Image {
  bool is64 = true;
  std::vector<Section> sections;
  std::vector<Symbol> symbols;
};

void usage() {
  std::println(stderr, "usage: nm [-ADgnpru] [FILE...]");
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

std::string read_cstr(int fd, uint64_t table, uint64_t table_size,
                      uint32_t name_off) {
  if (static_cast<uint64_t>(name_off) >= table_size) {
    return "";
  }
  std::string s;
  uint64_t off = table + name_off;
  for (uint64_t i = 0; static_cast<uint64_t>(name_off) + i < table_size; i++) {
    unsigned char c = 0;
    if (!read_at(fd, &c, 1, off + i)) {
      break;
    }
    if (c == 0) {
      break;
    }
    s.push_back(static_cast<char>(c));
    if (s.size() > 4096) {
      break;
    }
  }
  return s;
}

char lower_if_local(char c, uint8_t bind) {
  if (bind == kStbLocal && c >= 'A' && c <= 'Z') {
    return static_cast<char>(c - 'A' + 'a');
  }
  return c;
}

char type_letter(uint8_t bind, uint8_t type, uint16_t shndx,
                 const Section* sec) {
  if (shndx == kShnUndef) {
    return bind == kStbWeak ? 'w' : 'U';
  }
  char c = '?';
  if (bind == kStbWeak) {
    c = (type == 1) ? 'V' : 'W';
  } else if (shndx == kShnAbs) {
    c = 'A';
  } else if (shndx == kShnCommon || type == kSttCommon) {
    c = 'C';
  } else if (sec != nullptr) {
    if (sec->type == kShtNobits) {
      c = 'B';
    } else if ((sec->flags & kShfExecinstr) != 0) {
      c = 'T';
    } else if ((sec->flags & kShfWrite) != 0 &&
               (sec->flags & kShfAlloc) != 0) {
      c = 'D';
    } else if ((sec->flags & kShfAlloc) != 0) {
      c = 'R';
    } else {
      c = 'N';
    }
  }
  return lower_if_local(c, bind);
}

bool load_sections(int fd, bool is64, bool be, uint64_t shoff,
                   uint64_t shentsize, uint64_t shnum,
                   std::vector<Section>* out) {
  const size_t need = is64 ? 64 : 40;
  if (shentsize < need || shentsize > 256) {
    return false;
  }
  out->resize(static_cast<size_t>(shnum));
  for (uint64_t i = 0; i < shnum; i++) {
    unsigned char raw[256];
    if (!read_at(fd, raw, static_cast<size_t>(shentsize),
                 shoff + i * shentsize)) {
      return false;
    }
    Section& sec = (*out)[static_cast<size_t>(i)];
    sec.type = static_cast<uint32_t>(read_uint(raw + 4, 4, be));
    if (is64) {
      sec.flags = read_uint(raw + 8, 8, be);
      sec.offset = read_uint(raw + 24, 8, be);
      sec.size = read_uint(raw + 32, 8, be);
      sec.link = static_cast<uint32_t>(read_uint(raw + 40, 4, be));
      sec.entsize = read_uint(raw + 56, 8, be);
    } else {
      sec.flags = read_uint(raw + 8, 4, be);
      sec.offset = read_uint(raw + 16, 4, be);
      sec.size = read_uint(raw + 20, 4, be);
      sec.link = static_cast<uint32_t>(read_uint(raw + 24, 4, be));
      sec.entsize = read_uint(raw + 36, 4, be);
    }
  }
  return true;
}

bool load_symbols(int fd, bool is64, bool be, const std::vector<Section>& secs,
                  uint32_t want_type, std::vector<Symbol>* out) {
  const Section* table = nullptr;
  for (const Section& sec : secs) {
    if (sec.type == want_type) {
      table = &sec;
      break;
    }
  }
  if (table == nullptr) {
    return false;
  }
  if (table->link >= secs.size()) {
    return false;
  }
  const Section& strtab = secs[table->link];
  const uint64_t entsize = table->entsize != 0 ? table->entsize : (is64 ? 24 : 16);
  const size_t need = is64 ? 24 : 16;
  if (entsize < need || entsize > 64 || table->size < entsize) {
    return table->size == 0;
  }
  const uint64_t count = table->size / entsize;
  if (count > 1000000) {
    return false;
  }
  for (uint64_t i = 1; i < count; i++) {
    unsigned char raw[64];
    if (!read_at(fd, raw, static_cast<size_t>(entsize),
                 table->offset + i * entsize)) {
      return false;
    }
    uint32_t name_off = 0;
    uint8_t info = 0;
    uint16_t shndx = 0;
    uint64_t value = 0;
    if (is64) {
      name_off = static_cast<uint32_t>(read_uint(raw, 4, be));
      info = raw[4];
      shndx = static_cast<uint16_t>(read_uint(raw + 6, 2, be));
      value = read_uint(raw + 8, 8, be);
    } else {
      name_off = static_cast<uint32_t>(read_uint(raw, 4, be));
      value = read_uint(raw + 4, 4, be);
      info = raw[12];
      shndx = static_cast<uint16_t>(read_uint(raw + 14, 2, be));
    }
    const uint8_t bind = static_cast<uint8_t>(info >> 4);
    const uint8_t type = static_cast<uint8_t>(info & 0xf);
    if (type == kSttFile || type == kSttSection) {
      continue;
    }
    std::string name = read_cstr(fd, strtab.offset, strtab.size, name_off);
    if (name.empty()) {
      continue;
    }
    const Section* sec = nullptr;
    if (shndx != kShnUndef && shndx != kShnAbs && shndx != kShnCommon &&
        shndx < secs.size()) {
      sec = &secs[shndx];
    }
    Symbol sym;
    sym.value = value;
    sym.type = type_letter(bind, type, shndx, sec);
    sym.name = std::move(name);
    sym.defined = shndx != kShnUndef;
    sym.global = bind != kStbLocal;
    out->push_back(std::move(sym));
  }
  return true;
}

bool load_image(int fd, bool dynamic, Image* img, std::string* err) {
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
  const size_t need = is64 ? 64 : 40;
  if (shoff == 0 || shentsize < need) {
    *err = "no section headers";
    return false;
  }
  if (shnum == 0) {
    unsigned char raw[256];
    if (shentsize > sizeof(raw) ||
        !read_at(fd, raw, static_cast<size_t>(shentsize), shoff)) {
      *err = "cannot read section headers";
      return false;
    }
    shnum = is64 ? read_uint(raw + 32, 8, be) : read_uint(raw + 20, 4, be);
  }
  if (shnum == 0 || shnum > 100000) {
    *err = "no section headers";
    return false;
  }
  img->is64 = is64;
  if (!load_sections(fd, is64, be, shoff, shentsize, shnum, &img->sections)) {
    *err = "cannot read section headers";
    return false;
  }
  const uint32_t primary = dynamic ? kShtDynsym : kShtSymtab;
  if (!load_symbols(fd, is64, be, img->sections, primary, &img->symbols)) {
    if (dynamic ||
        !load_symbols(fd, is64, be, img->sections, kShtDynsym, &img->symbols)) {
      *err = dynamic ? "no dynamic symbols" : "no symbols";
      return false;
    }
  }
  return true;
}

void sort_symbols(std::vector<Symbol>* syms, const Options& opt) {
  if (opt.sort == Sort::None) {
    if (opt.reverse) {
      std::reverse(syms->begin(), syms->end());
    }
    return;
  }
  std::sort(syms->begin(), syms->end(), [&](const Symbol& a, const Symbol& b) {
    if (opt.sort == Sort::Address) {
      if (a.defined != b.defined) {
        return !a.defined;
      }
      if (a.value != b.value) {
        return a.value < b.value;
      }
    }
    if (a.name != b.name) {
      return a.name < b.name;
    }
    return a.value < b.value;
  });
  if (opt.reverse) {
    std::reverse(syms->begin(), syms->end());
  }
}

void print_symbol(const char* path, const Symbol& sym, bool is64,
                  bool prefix) {
  const int width = is64 ? 16 : 8;
  if (prefix) {
    std::print("{}:", path);
  }
  if (sym.defined) {
    std::println("{:0{}x} {} {}", sym.value, width, sym.type, sym.name);
  } else {
    std::println("{:{}} {} {}", "", width, sym.type, sym.name);
  }
}

bool nm_file(const char* path, const Options& opt, bool header) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    std::println(stderr, "nm: {}: {}", path, std::strerror(errno));
    return false;
  }
  Image img;
  std::string err;
  const bool ok = load_image(fd, opt.dynamic, &img, &err);
  close(fd);
  if (!ok) {
    std::println(stderr, "nm: {}: {}", path, err);
    return false;
  }
  std::vector<Symbol> shown;
  for (Symbol& sym : img.symbols) {
    if (opt.globals && !sym.global) {
      continue;
    }
    if (opt.undefined && sym.defined) {
      continue;
    }
    shown.push_back(std::move(sym));
  }
  sort_symbols(&shown, opt);
  if (header) {
    std::println("\n{}:", path);
  }
  for (const Symbol& sym : shown) {
    print_symbol(path, sym, img.is64, opt.prefix);
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "--") {
      for (int j = i + 1; j < argc; j++) {
        opt.files.push_back(argv[j]);
      }
      break;
    }
    if (a == "--help") {
      usage();
      return 0;
    }
    if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
      for (size_t k = 1; k < a.size(); k++) {
        switch (a[k]) {
          case 'A':
          case 'o':
            opt.prefix = true;
            break;
          case 'D':
            opt.dynamic = true;
            break;
          case 'g':
            opt.globals = true;
            break;
          case 'n':
          case 'v':
            opt.sort = Sort::Address;
            break;
          case 'p':
            opt.sort = Sort::None;
            break;
          case 'r':
            opt.reverse = true;
            break;
          case 'u':
            opt.undefined = true;
            break;
          default:
            usage();
            return 1;
        }
      }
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
  const bool header = opt.files.size() > 1 && !opt.prefix;
  int rc = 0;
  for (const char* path : opt.files) {
    if (!nm_file(path, opt, header)) {
      rc = 1;
    }
  }
  return rc;
}
