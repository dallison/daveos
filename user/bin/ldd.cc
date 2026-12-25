/*
 * /bin/ldd — print the shared libraries a dynamically linked program needs.
 *
 *   ldd FILE...
 *
 * Reads PT_INTERP and the DT_NEEDED entries of each ELF file. Each name is
 * resolved the way ld-daveos resolves it: /lib, /bin, /usr/lib, then the
 * Debian multiarch directories. A name
 * containing '/' is used as a path. Libraries are listed once, and the
 * dependencies of each library are listed indented below it. A file with no
 * PT_DYNAMIC (a static executable) prints "not a dynamic executable".
 *
 * Exit status is 0 when every dependency resolves and loads, 1 otherwise.
 */
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <print>
#include <set>
#include <string>
#include <vector>

namespace {

/* ELF64 little-endian layout: only what the dependency walk needs. */
constexpr size_t kEiClass = 4;
constexpr size_t kEiData = 5;
constexpr uint8_t kElfClass64 = 2;
constexpr uint8_t kElfDataLsb = 1;
constexpr uint32_t kPtLoad = 1;
constexpr uint32_t kPtDynamic = 2;
constexpr uint32_t kPtInterp = 3;
constexpr int64_t kDtNull = 0;
constexpr int64_t kDtNeeded = 1;
constexpr int64_t kDtStrtab = 5;

/* Names ld-daveos treats as the interpreter; they are never a DT_NEEDED. */
constexpr const char* kLoaderName = "ld-daveos.so";
constexpr const char* kLinuxLoaderName = "ld-linux-aarch64.so.1";
constexpr int kMaxDepth = 32;

struct Segment {
  uint64_t vaddr;
  uint64_t offset;
  uint64_t filesz;
};

struct Image {
  std::vector<uint8_t> bytes;
  std::string interp;
  bool dynamic = false;
  std::vector<std::string> needed;
};

std::optional<uint64_t> read_le(const std::vector<uint8_t>& b, uint64_t off,
                                size_t size) {
  if (off > b.size() || b.size() - off < size) {
    return std::nullopt;
  }
  uint64_t v = 0;
  for (size_t i = 0; i < size; i++) {
    v |= static_cast<uint64_t>(b[off + i]) << (8 * i);
  }
  return v;
}

bool read_whole_file(const char* path, std::vector<uint8_t>* out) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    return false;
  }
  out->clear();
  uint8_t chunk[8192];
  for (;;) {
    ssize_t n = read(fd, chunk, sizeof(chunk));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      close(fd);
      return false;
    }
    if (n == 0) {
      break;
    }
    out->insert(out->end(), chunk, chunk + n);
  }
  close(fd);
  return true;
}

/* NUL-terminated string at file offset |off|; nullopt if none before EOF. */
std::optional<std::string> read_cstr(const std::vector<uint8_t>& b,
                                     uint64_t off) {
  std::string s;
  for (uint64_t i = off; i < b.size(); i++) {
    if (b[i] == '\0') {
      return s;
    }
    s.push_back(static_cast<char>(b[i]));
  }
  return std::nullopt;
}

/* Translate a load-time address to a file offset through PT_LOAD segments. */
std::optional<uint64_t> va_to_offset(const std::vector<Segment>& loads,
                                     uint64_t va) {
  for (const Segment& s : loads) {
    if (va >= s.vaddr && va - s.vaddr < s.filesz) {
      return va - s.vaddr + s.offset;
    }
  }
  return std::nullopt;
}

/* Parses |img| (already read). False if it is not a 64-bit LE ELF file. */
bool parse_image(Image* img, std::string* err) {
  const std::vector<uint8_t>& b = img->bytes;
  if (b.size() < 64 || std::memcmp(b.data(), "\x7f" "ELF", 4) != 0) {
    *err = "not an ELF file";
    return false;
  }
  if (b[kEiClass] != kElfClass64 || b[kEiData] != kElfDataLsb) {
    *err = "unsupported ELF class or byte order";
    return false;
  }
  auto phoff = read_le(b, 32, 8);
  auto phentsize = read_le(b, 54, 2);
  auto phnum = read_le(b, 56, 2);
  if (!phoff || !phentsize || !phnum || *phentsize < 56) {
    *err = "truncated ELF header";
    return false;
  }

  std::vector<Segment> loads;
  std::optional<Segment> dyn;
  std::optional<Segment> interp;
  for (uint64_t k = 0; k < *phnum; k++) {
    uint64_t ph = *phoff + k * *phentsize;
    auto type = read_le(b, ph, 4);
    auto off = read_le(b, ph + 8, 8);
    auto vaddr = read_le(b, ph + 16, 8);
    auto filesz = read_le(b, ph + 32, 8);
    if (!type || !off || !vaddr || !filesz) {
      *err = "truncated program header";
      return false;
    }
    Segment seg{*vaddr, *off, *filesz};
    if (*type == kPtLoad) {
      loads.push_back(seg);
    } else if (*type == kPtDynamic) {
      dyn = seg;
    } else if (*type == kPtInterp) {
      interp = seg;
    }
  }

  if (interp) {
    auto s = read_cstr(b, interp->offset);
    if (s) {
      img->interp = *s;
    }
  }
  if (!dyn) {
    return true; /* static: no dependencies, not a dynamic executable */
  }
  img->dynamic = true;

  /* The dynamic section is an array of (tag, value); DT_STRTAB is an address. */
  std::optional<uint64_t> strtab;
  std::vector<uint64_t> needed_offsets;
  for (uint64_t off = dyn->offset; off + 16 <= dyn->offset + dyn->filesz;
       off += 16) {
    auto tag = read_le(b, off, 8);
    auto val = read_le(b, off + 8, 8);
    if (!tag || !val) {
      break;
    }
    if (static_cast<int64_t>(*tag) == kDtNull) {
      break;
    }
    if (static_cast<int64_t>(*tag) == kDtNeeded) {
      needed_offsets.push_back(*val);
    } else if (static_cast<int64_t>(*tag) == kDtStrtab) {
      strtab = *val;
    }
  }
  if (!needed_offsets.empty()) {
    if (!strtab) {
      *err = "DT_NEEDED without DT_STRTAB";
      return false;
    }
    auto base = va_to_offset(loads, *strtab);
    if (!base) {
      *err = "DT_STRTAB outside the loaded segments";
      return false;
    }
    for (uint64_t name_off : needed_offsets) {
      auto name = read_cstr(b, *base + name_off);
      if (!name) {
        *err = "unterminated DT_NEEDED name";
        return false;
      }
      img->needed.push_back(*name);
    }
  }
  return true;
}

bool load_image(const char* path, Image* img, std::string* err) {
  if (!read_whole_file(path, &img->bytes)) {
    *err = std::strerror(errno);
    return false;
  }
  return parse_image(img, err);
}

std::string base_name(const std::string& name) {
  auto slash = name.rfind('/');
  return slash == std::string::npos ? name : name.substr(slash + 1);
}

/* Same Linux SONAME map ld-daveos applies before searching. */
std::string linux_compat_soname(const std::string& name) {
  const std::string base = base_name(name);
  if (base == "libc.so.6") {
    return "libcdaveos.so";
  }
  if (base == "libm.so.6") {
    return "libm.so";
  }
  if (base == "libpthread.so.0") {
    return "libpthread.so";
  }
  if (base == "libdl.so.2") {
    return "libdl.so";
  }
  if (base == "librt.so.1") {
    return "librt.so";
  }
  return name;
}

/* ld-daveos search order: /lib, /bin, /usr/lib, then Debian multiarch. */
std::optional<std::string> resolve(const std::string& name) {
  const std::string mapped = linux_compat_soname(name);
  if (mapped.find('/') != std::string::npos) {
    struct stat st;
    if (stat(mapped.c_str(), &st) == 0) {
      return mapped;
    }
    return std::nullopt;
  }
  for (const char* dir : {"/lib", "/bin", "/usr/lib", "/lib/aarch64-linux-gnu",
                          "/usr/lib/aarch64-linux-gnu"}) {
    std::string path = std::string(dir) + "/" + mapped;
    struct stat st;
    if (stat(path.c_str(), &st) == 0) {
      return path;
    }
  }
  return std::nullopt;
}

struct Walk {
  std::set<std::string> seen;
  bool failed = false;
};

void print_needed(const Image& img, int depth, Walk& w) {
  std::string indent(static_cast<size_t>(depth) + 1, '\t');
  for (const std::string& name : img.needed) {
    if (name == kLoaderName || base_name(name) == kLinuxLoaderName) {
      continue;
    }
    std::optional<std::string> path = resolve(name);
    if (!path) {
      std::println("{}{} => not found", indent, name);
      w.failed = true;
      continue;
    }
    if (!w.seen.insert(name).second) {
      continue; /* already listed once */
    }
    std::println("{}{} => {}", indent, name, *path);
    Image dep;
    std::string err;
    if (!load_image(path->c_str(), &dep, &err)) {
      std::println("{}\t{}: {}", indent, *path, err);
      w.failed = true;
      continue;
    }
    if (depth + 1 >= kMaxDepth) {
      std::println("{}\tdependency depth limit reached", indent);
      w.failed = true;
      continue;
    }
    print_needed(dep, depth + 1, w);
  }
}

bool report(const char* file, bool header) {
  Image img;
  std::string err;
  if (!load_image(file, &img, &err)) {
    std::fprintf(stderr, "ldd: %s: %s\n", file, err.c_str());
    return false;
  }
  if (header) {
    std::println("{}:", file);
  }
  if (!img.dynamic) {
    std::println("\tnot a dynamic executable");
    return false;
  }
  if (!img.interp.empty()) {
    std::println("\t{}", img.interp);
  }
  Walk w;
  print_needed(img, 0, w);
  return !w.failed;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<const char*> files;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--") == 0) {
      for (int j = i + 1; j < argc; j++) {
        files.push_back(argv[j]);
      }
      break;
    }
    if (argv[i][0] == '-' && argv[i][1] != '\0') {
      std::fprintf(stderr, "usage: ldd FILE...\nldd: unknown option %s\n",
                   argv[i]);
      return 2;
    }
    files.push_back(argv[i]);
  }
  if (files.empty()) {
    std::fprintf(stderr, "usage: ldd FILE...\n");
    return 2;
  }
  int status = 0;
  for (const char* f : files) {
    if (!report(f, files.size() > 1)) {
      status = 1;
    }
  }
  return status;
}
