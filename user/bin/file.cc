/*
 * /bin/file — determine the type of each FILE.
 *
 *   file [-bhiL] FILE...
 *
 *   -b  brief: print only the description, not "FILE: "
 *   -i  print the MIME type instead of the description
 *   -h  do not follow symbolic links (default)
 *   -L  follow symbolic links
 *
 * Recognizes directories, symbolic links, devices, FIFOs, sockets, empty
 * files, ELF objects (with interpreter), common compressed/archive/image/PDF
 * formats, #! scripts, and ASCII or UTF-8 text. Anything else is "data".
 * FILE "-" reads standard input.
 */
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

/* ELF constants (the libc elf.h does not provide all of these). */
constexpr size_t kEiClass = 4;
constexpr size_t kEiData = 5;
constexpr int kElfClass32 = 1;
constexpr int kElfClass64 = 2;
constexpr int kElfDataLsb = 1;
constexpr int kElfDataMsb = 2;
constexpr uint64_t kEtRel = 1;
constexpr uint64_t kEtExec = 2;
constexpr uint64_t kEtDyn = 3;
constexpr uint64_t kEtCore = 4;
constexpr uint64_t kPtInterp = 3;

/* Enough to find ustar at 257, ELF program headers, and classify text. */
constexpr size_t kSampleMax = 65536;

struct Verdict {
  std::string desc;
  std::string mime;
};

struct Options {
  bool brief = false;
  bool mime = false;
  bool follow = false;
  std::vector<const char*> files;
};

using Bytes = std::span<const unsigned char>;

void usage() {
  std::println(stderr, "usage: file [-bhiL] FILE...");
}

std::optional<Options> parse(int argc, char** argv) {
  Options o;
  int i = 1;
  for (; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "--") {
      i++;
      break;
    }
    if (a == "-" || a.size() < 2 || a[0] != '-') {
      break;
    }
    if (a == "-h" || a == "--help") {
      usage();
      std::exit(0);
    }
    for (size_t j = 1; j < a.size(); j++) {
      switch (a[j]) {
        case 'b':
          o.brief = true;
          break;
        case 'i':
          o.mime = true;
          break;
        case 'L':
          o.follow = true;
          break;
        case 'h':
          o.follow = false;
          break;
        default:
          std::println(stderr, "file: invalid option -- '{}'", a[j]);
          usage();
          return std::nullopt;
      }
    }
  }
  for (; i < argc; i++) {
    o.files.push_back(argv[i]);
  }
  if (o.files.empty()) {
    usage();
    return std::nullopt;
  }
  return o;
}

/* Read up to |max| bytes. |truncated| is set if more data may follow. */
bool read_sample(int fd, std::vector<unsigned char>& out, size_t max,
                 bool& truncated) {
  out.clear();
  out.resize(max);
  size_t got = 0;
  while (got < max) {
    ssize_t n = ::read(fd, out.data() + got, max - got);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      break;
    }
    got += static_cast<size_t>(n);
  }
  out.resize(got);
  truncated = got == max;
  return true;
}

bool starts_with_bytes(Bytes b, std::string_view magic, size_t off = 0) {
  if (b.size() < off + magic.size()) {
    return false;
  }
  return std::memcmp(b.data() + off, magic.data(), magic.size()) == 0;
}

/* Little or big endian integer at |off| of |n| bytes; nullopt if out of range. */
std::optional<uint64_t> read_uint(Bytes b, size_t off, size_t n, bool be) {
  if (off + n > b.size()) {
    return std::nullopt;
  }
  uint64_t v = 0;
  for (size_t k = 0; k < n; k++) {
    unsigned char c = b[off + (be ? k : n - 1 - k)];
    v = (v << 8) | c;
  }
  return v;
}

const char* elf_machine_name(uint64_t m) {
  switch (m) {
    case 3:
      return "Intel 80386";
    case 8:
      return "MIPS";
    case 20:
      return "PowerPC";
    case 21:
      return "PowerPC64";
    case 40:
      return "ARM";
    case 62:
      return "x86-64";
    case 183:
      return "ARM aarch64";
    case 243:
      return "RISC-V";
    default:
      return nullptr;
  }
}

/* ELF objects: class, byte order, type, machine, and PT_INTERP. */
/* |fd| (or -1) lets the interpreter string be read past the sample. */
std::optional<Verdict> describe_elf(Bytes b, int fd) {
  if (!starts_with_bytes(b, "\x7f""ELF") || b.size() < 20) {
    return std::nullopt;
  }
  int cls = b[kEiClass];
  int data = b[kEiData];
  if ((cls != kElfClass32 && cls != kElfClass64) ||
      (data != kElfDataLsb && data != kElfDataMsb)) {
    return std::nullopt;
  }
  bool be = data == kElfDataMsb;
  bool is64 = cls == kElfClass64;
  uint64_t etype = *read_uint(b, 16, 2, be);
  uint64_t machine = *read_uint(b, 18, 2, be);

  /* Program headers: find PT_INTERP. */
  std::optional<std::string> interp;
  std::optional<uint64_t> phoff =
      read_uint(b, is64 ? 32 : 28, is64 ? 8 : 4, be);
  std::optional<uint64_t> phentsize =
      read_uint(b, is64 ? 54 : 42, 2, be);
  std::optional<uint64_t> phnum = read_uint(b, is64 ? 56 : 44, 2, be);
  if (phoff && phentsize && phnum && *phentsize >= (is64 ? 56u : 32u)) {
    for (uint64_t k = 0; k < *phnum; k++) {
      size_t base = static_cast<size_t>(*phoff + k * *phentsize);
      auto ptype = read_uint(b, base, 4, be);
      if (!ptype || *ptype != kPtInterp) {
        continue;
      }
      std::optional<uint64_t> off =
          read_uint(b, base + (is64 ? 8 : 4), is64 ? 8 : 4, be);
      std::optional<uint64_t> size =
          read_uint(b, base + (is64 ? 32 : 16), is64 ? 8 : 4, be);
      if (!off || !size || *size == 0 || *size > 4096) {
        continue;
      }
      std::string text(static_cast<size_t>(*size), '\0');
      if (*off + *size <= b.size()) {
        std::memcpy(text.data(), b.data() + *off, text.size());
      } else if (fd < 0 ||
                 pread(fd, text.data(), text.size(),
                       static_cast<off_t>(*off)) !=
                     static_cast<ssize_t>(text.size())) {
        continue;
      }
      while (!text.empty() && text.back() == '\0') {
        text.pop_back();
      }
      interp = text;
      break;
    }
  }

  std::string desc = "ELF " + std::to_string(is64 ? 64 : 32) + "-bit " +
                     (be ? "MSB " : "LSB ");
  std::string mime;
  switch (etype) {
    case kEtRel:
      desc += "relocatable";
      mime = "application/x-object";
      break;
    case kEtExec:
      desc += "executable";
      mime = "application/x-executable";
      break;
    case kEtDyn:
      if (interp) {
        desc += "pie executable";
        mime = "application/x-pie-executable";
      } else {
        desc += "shared object";
        mime = "application/x-sharedlib";
      }
      break;
    case kEtCore:
      desc += "core file";
      mime = "application/x-coredump";
      break;
    default:
      desc += "unknown type";
      mime = "application/octet-stream";
      break;
  }
  if (const char* mn = elf_machine_name(machine)) {
    desc += std::string(", ") + mn;
  } else {
    desc += ", machine " + std::to_string(machine);
  }
  desc += ", version 1 (SYSV)";
  if (interp) {
    desc += ", dynamically linked, interpreter " + *interp;
  } else if (etype == kEtExec || etype == kEtDyn) {
    desc += ", statically linked";
  }
  return Verdict{desc, mime + "; charset=binary"};
}

enum class TextKind { None, Ascii, Utf8 };

bool is_allowed_control(unsigned char c) {
  return c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\b' ||
         c == 0x1b;
}

/* ASCII if every byte is printable or allowed control; UTF-8 if the bytes
 * also form valid UTF-8. A multibyte sequence cut off by the sample size
 * still counts. */
TextKind classify_text(Bytes b, bool truncated) {
  bool ascii = true;
  for (unsigned char c : b) {
    if (c >= 0x80) {
      ascii = false;
    } else if ((c < 0x20 || c == 0x7f) && !is_allowed_control(c)) {
      return TextKind::None;
    }
  }
  if (ascii) {
    return TextKind::Ascii;
  }
  size_t i = 0;
  while (i < b.size()) {
    unsigned char c = b[i];
    size_t len = 0;
    if (c < 0x80) {
      len = 1;
    } else if ((c & 0xe0) == 0xc0 && c >= 0xc2) {
      len = 2;
    } else if ((c & 0xf0) == 0xe0) {
      len = 3;
    } else if ((c & 0xf8) == 0xf0 && c <= 0xf4) {
      len = 4;
    } else {
      return TextKind::None;
    }
    if (i + len > b.size()) {
      return truncated ? TextKind::Utf8 : TextKind::None;
    }
    for (size_t k = 1; k < len; k++) {
      if ((b[i + k] & 0xc0) != 0x80) {
        return TextKind::None;
      }
    }
    i += len;
  }
  return TextKind::Utf8;
}

std::string_view basename_of(std::string_view path) {
  auto slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

/* "#!" scripts: name the interpreter, then add the text kind. */
std::optional<Verdict> describe_script(Bytes b, TextKind kind) {
  if (!starts_with_bytes(b, "#!")) {
    return std::nullopt;
  }
  size_t end = 2;
  while (end < b.size() && b[end] != '\n' && end - 2 < 256) {
    end++;
  }
  std::string_view line(reinterpret_cast<const char*>(b.data()) + 2, end - 2);
  while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
    line.remove_prefix(1);
  }
  std::string_view interp = line.substr(0, line.find_first_of(" \t\r"));
  std::string_view name = basename_of(interp);
  if (name == "env") {
    auto rest = line.substr(interp.size());
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
      rest.remove_prefix(1);
    }
    auto next = rest.substr(0, rest.find_first_of(" \t\r"));
    if (!next.empty()) {
      name = basename_of(next);
    }
  }

  std::string what;
  std::string mime;
  if (name == "sh" || name == "dash" || name == "ash") {
    what = "POSIX shell script";
    mime = "text/x-shellscript";
  } else if (name == "bash") {
    what = "Bourne-Again shell script";
    mime = "text/x-shellscript";
  } else if (name.starts_with("python")) {
    what = "Python script";
    mime = "text/x-python";
  } else if (name.starts_with("perl")) {
    what = "Perl script";
    mime = "text/x-perl";
  } else if (name == "awk") {
    what = "awk script";
    mime = "text/plain";
  } else {
    what = "a " + std::string(interp) + " script";
    mime = "text/plain";
  }
  const char* charset = kind == TextKind::Utf8 ? "utf-8" : "us-ascii";
  return Verdict{what + (kind == TextKind::Utf8 ? ", UTF-8 Unicode text executable"
                                                : ", ASCII text executable"),
                 mime + "; charset=" + charset};
}

/* Classify content of a regular file (or stdin) from its first bytes. */
Verdict describe_bytes(Bytes b, bool truncated, int fd) {
  if (b.empty()) {
    return {"empty", "inode/x-empty; charset=binary"};
  }
  if (auto v = describe_elf(b, fd)) {
    return *v;
  }
  struct Magic {
    std::string_view bytes;
    size_t offset;
    const char* desc;
    const char* mime;
  };
  static const Magic kMagic[] = {
      {"\x1f\x8b", 0, "gzip compressed data", "application/gzip"},
      {"PK\x03\x04", 0, "Zip archive data", "application/zip"},
      {"\x89PNG\r\n\x1a\n", 0, "PNG image data", "image/png"},
      {"\xff\xd8\xff", 0, "JPEG image data", "image/jpeg"},
      {"GIF87a", 0, "GIF image data", "image/gif"},
      {"GIF89a", 0, "GIF image data", "image/gif"},
      {"%PDF-", 0, "PDF document", "application/pdf"},
      {std::string_view("\xfd" "7zXZ\0", 6), 0, "XZ compressed data",
       "application/x-xz"},
      {"ustar", 257, "POSIX tar archive", "application/x-tar"},
  };
  for (const auto& m : kMagic) {
    if (starts_with_bytes(b, m.bytes, m.offset)) {
      return {m.desc, std::string(m.mime) + "; charset=binary"};
    }
  }
  if (b.size() >= 4 && starts_with_bytes(b, "BZh") && b[3] >= '1' && b[3] <= '9') {
    return {"bzip2 compressed data", "application/x-bzip2; charset=binary"};
  }

  TextKind kind = classify_text(b, truncated);
  if (auto v = describe_script(b, kind); v && kind != TextKind::None) {
    return *v;
  }
  if (kind == TextKind::None) {
    return {"data", "application/octet-stream; charset=binary"};
  }
  bool has_eol = std::memchr(b.data(), '\n', b.size()) != nullptr ||
                 std::memchr(b.data(), '\r', b.size()) != nullptr;
  std::string desc = kind == TextKind::Utf8 ? "UTF-8 Unicode text" : "ASCII text";
  if (!has_eol) {
    desc += ", with no line terminators";
  }
  return {desc, std::string("text/plain; charset=") +
                    (kind == TextKind::Utf8 ? "utf-8" : "us-ascii")};
}

/* Read a file's content and describe it. Returns nullopt if unreadable. */
/* |seekable| is false for stdin, which may be a pipe. */
std::optional<Verdict> describe_fd(int fd, bool seekable) {
  std::vector<unsigned char> sample;
  bool truncated = false;
  if (!read_sample(fd, sample, kSampleMax, truncated)) {
    return std::nullopt;
  }
  return describe_bytes(Bytes(sample), truncated, seekable ? fd : -1);
}

/* Describe a path or "-". Returns false if the path could not be examined. */
bool report(const char* name, const Options& o) {
  Verdict v;
  if (std::strcmp(name, "-") == 0) {
    auto d = describe_fd(0, false);
    if (!d) {
      std::println(stderr, "file: /dev/stdin: read error: {}", std::strerror(errno));
      return false;
    }
    v = *d;
    name = "/dev/stdin";
  } else {
    struct stat st{};
    int rc = o.follow ? stat(name, &st) : lstat(name, &st);
    if (rc != 0) {
      std::println("{}: cannot open ({})", name, std::strerror(errno));
      return false;
    }
    if (S_ISLNK(st.st_mode)) {
      char target[4096];
      ssize_t n = readlink(name, target, sizeof(target) - 1);
      if (n < 0) {
        v = {"symbolic link", "inode/symlink; charset=binary"};
      } else {
        target[n] = '\0';
        v = {std::string("symbolic link to ") + target, "inode/symlink; charset=binary"};
      }
    } else if (S_ISDIR(st.st_mode)) {
      v = {"directory", "inode/directory; charset=binary"};
    } else if (S_ISCHR(st.st_mode)) {
      v = {"character special", "inode/chardevice; charset=binary"};
    } else if (S_ISBLK(st.st_mode)) {
      v = {"block special", "inode/blockdevice; charset=binary"};
    } else if (S_ISFIFO(st.st_mode)) {
      v = {"fifo (named pipe)", "inode/fifo; charset=binary"};
    } else if (S_ISSOCK(st.st_mode)) {
      v = {"socket", "inode/socket; charset=binary"};
    } else if (S_ISREG(st.st_mode)) {
      if (st.st_size == 0) {
        v = {"empty", "inode/x-empty; charset=binary"};
      } else {
        int fd = open(name, O_RDONLY);
        if (fd < 0) {
          std::println("{}: cannot open ({})", name, std::strerror(errno));
          return false;
        }
        auto d = describe_fd(fd, true);
        close(fd);
        if (!d) {
          std::println("{}: cannot read ({})", name, std::strerror(errno));
          return false;
        }
        v = *d;
      }
    } else {
      v = {"data", "application/octet-stream; charset=binary"};
    }
  }
  const std::string& text = o.mime ? v.mime : v.desc;
  if (o.brief) {
    std::println("{}", text);
  } else {
    std::println("{}: {}", name, text);
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  auto opt = parse(argc, argv);
  if (!opt) {
    return 1;
  }
  int status = 0;
  for (const char* f : opt->files) {
    if (!report(f, *opt)) {
      status = 1;
    }
  }
  return status;
}
