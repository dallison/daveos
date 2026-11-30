/*
 * /bin/tar — tape archiver (ustar subset).
 *
 *   tar -c[-v] [-f archive] path...
 *   tar -x[-v] [-f archive]
 *   tar -t[-v] [-f archive]
 */
#include "line_io.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr size_t kBlock = 512;

struct UstarHeader {
  char name[100];
  char mode[8];
  char uid[8];
  char gid[8];
  char size[12];
  char mtime[12];
  char chksum[8];
  char typeflag;
  char linkname[100];
  char magic[6];
  char version[2];
  char uname[32];
  char gname[32];
  char devmajor[8];
  char devminor[8];
  char prefix[155];
  char pad[12];
};

static_assert(sizeof(UstarHeader) == kBlock);

class Tar {
 public:
  enum class Mode { Create, Extract, List };

  struct Options {
    Mode mode = Mode::List;
    bool verbose = false;
    const char* archive = nullptr; /* null => stdin/stdout */
    std::vector<const char*> paths;
  };

  static void usage() {
    std::println(stderr, "usage: tar -c[-v] [-f archive] path...");
    std::println(stderr, "       tar -x[-v] [-f archive]");
    std::println(stderr, "       tar -t[-v] [-f archive]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    bool mode_set = false;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-f") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        o.archive = argv[++i];
        continue;
      }
      if (a.starts_with("-") && a.size() > 1) {
        for (char c : a.substr(1)) {
          switch (c) {
            case 'c':
              o.mode = Mode::Create;
              mode_set = true;
              break;
            case 'x':
              o.mode = Mode::Extract;
              mode_set = true;
              break;
            case 't':
              o.mode = Mode::List;
              mode_set = true;
              break;
            case 'v':
              o.verbose = true;
              break;
            case 'f':
              if (i + 1 >= argc) {
                usage();
                return std::nullopt;
              }
              o.archive = argv[++i];
              break;
            default:
              std::println(stderr, "tar: invalid option -- '{}'", c);
              return std::nullopt;
          }
        }
        continue;
      }
      o.paths.push_back(argv[i]);
    }
    if (!mode_set) {
      usage();
      return std::nullopt;
    }
    if (o.mode == Mode::Create && o.paths.empty()) {
      usage();
      return std::nullopt;
    }
    return o;
  }

  static void put_octal(char* dst, size_t n, unsigned long long v) {
    std::memset(dst, '0', n - 1);
    dst[n - 1] = '\0';
    for (size_t i = n - 1; i-- > 0;) {
      dst[i] = static_cast<char>('0' + (v & 7ull));
      v >>= 3;
      if (v == 0) {
        break;
      }
    }
  }

  static unsigned long long get_octal(const char* src, size_t n) {
    unsigned long long v = 0;
    for (size_t i = 0; i < n && src[i]; i++) {
      char c = src[i];
      if (c == ' ' || c == '\0') {
        continue;
      }
      if (c < '0' || c > '7') {
        break;
      }
      v = (v << 3) + static_cast<unsigned long long>(c - '0');
    }
    return v;
  }

  static void checksum(UstarHeader* h) {
    std::memset(h->chksum, ' ', sizeof(h->chksum));
    unsigned sum = 0;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(h);
    for (size_t i = 0; i < kBlock; i++) {
      sum += p[i];
    }
    put_octal(h->chksum, 7, sum);
    h->chksum[6] = '\0';
    h->chksum[7] = ' ';
  }

  static bool write_block(int fd, const void* data) {
    return binutil::write_all(
        fd, std::string_view(static_cast<const char*>(data), kBlock));
  }

  static bool read_block(int fd, void* data) {
    char* p = static_cast<char*>(data);
    size_t got = 0;
    while (got < kBlock) {
      ssize_t n = ::read(fd, p + got, kBlock - got);
      if (n < 0) {
        return false;
      }
      if (n == 0) {
        if (got == 0) {
          std::memset(data, 0, kBlock);
          return true;
        }
        return false;
      }
      got += static_cast<size_t>(n);
    }
    return true;
  }

  static bool add_file(int out, const std::string& path, bool verbose) {
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0) {
      std::println(stderr, "tar: cannot stat '{}'", path);
      return false;
    }
    UstarHeader h{};
    std::memset(&h, 0, sizeof(h));
    std::string_view name = path;
    if (name.size() > 100) {
      std::println(stderr, "tar: name too long '{}'", path);
      return false;
    }
    std::memcpy(h.name, name.data(), name.size());
    put_octal(h.mode, sizeof(h.mode), st.st_mode & 07777);
    put_octal(h.uid, sizeof(h.uid), st.st_uid);
    put_octal(h.gid, sizeof(h.gid), st.st_gid);
    put_octal(h.mtime, sizeof(h.mtime),
              static_cast<unsigned long long>(st.st_mtime));
    std::memcpy(h.magic, "ustar", 5);
    h.magic[5] = '\0';
    h.version[0] = '0';
    h.version[1] = '0';

    if (S_ISLNK(st.st_mode)) {
      h.typeflag = '2';
      put_octal(h.size, sizeof(h.size), 0);
      char link[100]{};
      ssize_t n = ::readlink(path.c_str(), link, sizeof(link) - 1);
      if (n < 0) {
        return false;
      }
      std::memcpy(h.linkname, link, static_cast<size_t>(n));
      checksum(&h);
      if (verbose) {
        std::println("{}", path);
      }
      return write_block(out, &h);
    }
    if (S_ISDIR(st.st_mode)) {
      h.typeflag = '5';
      put_octal(h.size, sizeof(h.size), 0);
      checksum(&h);
      if (verbose) {
        std::println("{}", path);
      }
      if (!write_block(out, &h)) {
        return false;
      }
      DIR* d = opendir(path.c_str());
      if (d == nullptr) {
        return false;
      }
      bool ok = true;
      while (dirent* ent = readdir(d)) {
        if (binutil::is_dot_entry(ent->d_name)) {
          continue;
        }
        auto child = binutil::join_path(path, ent->d_name);
        if (!add_file(out, child, verbose)) {
          ok = false;
          break;
        }
      }
      closedir(d);
      return ok;
    }
    if (!S_ISREG(st.st_mode)) {
      std::println(stderr, "tar: skipping special file '{}'", path);
      return true;
    }
    h.typeflag = '0';
    put_octal(h.size, sizeof(h.size),
              static_cast<unsigned long long>(st.st_size));
    checksum(&h);
    if (verbose) {
      std::println("{}", path);
    }
    if (!write_block(out, &h)) {
      return false;
    }
    int in = open(path.c_str(), O_RDONLY);
    if (in < 0) {
      return false;
    }
    unsigned long long left = static_cast<unsigned long long>(st.st_size);
    char buf[kBlock];
    while (left > 0) {
      std::memset(buf, 0, sizeof(buf));
      size_t chunk = left > kBlock ? kBlock : static_cast<size_t>(left);
      ssize_t n = ::read(in, buf, chunk);
      if (n < 0 || static_cast<size_t>(n) != chunk) {
        close(in);
        return false;
      }
      if (!write_block(out, buf)) {
        close(in);
        return false;
      }
      left -= chunk;
    }
    close(in);
    return true;
  }

  static int mkdir_parents(std::string path) {
    for (size_t i = 1; i < path.size(); i++) {
      if (path[i] != '/') {
        continue;
      }
      path[i] = '\0';
      struct stat st{};
      if (stat(path.c_str(), &st) != 0) {
        if (::mkdir(path.c_str(), 0755) != 0) {
          return 1;
        }
      }
      path[i] = '/';
    }
    return 0;
  }

  int create(const Options& opt) const {
    int out = 1;
    if (opt.archive != nullptr && std::strcmp(opt.archive, "-") != 0) {
      out = open(opt.archive, O_WRONLY | O_CREAT | O_TRUNC, 0666);
      if (out < 0) {
        std::println(stderr, "tar: cannot create '{}'", opt.archive);
        return 1;
      }
    }
    int status = 0;
    for (const char* path : opt.paths) {
      if (!add_file(out, path, opt.verbose)) {
        status = 1;
      }
    }
    char zeros[kBlock * 2]{};
    if (!binutil::write_all(out, std::string_view(zeros, sizeof(zeros)))) {
      status = 1;
    }
    if (out > 1) {
      close(out);
    }
    return status;
  }

  int extract_or_list(const Options& opt, bool extract) const {
    int in = 0;
    if (opt.archive != nullptr && std::strcmp(opt.archive, "-") != 0) {
      in = open(opt.archive, O_RDONLY);
      if (in < 0) {
        std::println(stderr, "tar: cannot open '{}'", opt.archive);
        return 1;
      }
    }
    int status = 0;
    for (;;) {
      UstarHeader h{};
      if (!read_block(in, &h)) {
        status = 1;
        break;
      }
      bool empty = true;
      const char* raw = reinterpret_cast<const char*>(&h);
      for (size_t i = 0; i < kBlock; i++) {
        if (raw[i] != '\0') {
          empty = false;
          break;
        }
      }
      if (empty) {
        break;
      }
      std::string name(h.name, strnlen(h.name, sizeof(h.name)));
      if (h.prefix[0] != '\0') {
        std::string prefix(h.prefix, strnlen(h.prefix, sizeof(h.prefix)));
        name = prefix + "/" + name;
      }
      unsigned long long size = get_octal(h.size, sizeof(h.size));
      unsigned long long mode = get_octal(h.mode, sizeof(h.mode));
      if (opt.verbose || !extract) {
        std::println("{}", name);
      }
      if (extract) {
        (void)mkdir_parents(name);
        if (h.typeflag == '5' || (!name.empty() && name.back() == '/')) {
          if (::mkdir(name.c_str(), static_cast<mode_t>(mode)) != 0) {
            struct stat st{};
            if (stat(name.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
              status = 1;
            }
          }
        } else if (h.typeflag == '2') {
          std::string link(h.linkname,
                           strnlen(h.linkname, sizeof(h.linkname)));
          (void)unlink(name.c_str());
          if (symlink(link.c_str(), name.c_str()) != 0) {
            status = 1;
          }
        } else {
          int out = open(name.c_str(), O_WRONLY | O_CREAT | O_TRUNC,
                         static_cast<mode_t>(mode));
          if (out < 0) {
            status = 1;
          } else {
            unsigned long long left = size;
            char buf[kBlock];
            while (left > 0) {
              if (!read_block(in, buf)) {
                status = 1;
                break;
              }
              size_t chunk =
                  left > kBlock ? kBlock : static_cast<size_t>(left);
              if (!binutil::write_all(
                      out, std::string_view(buf, chunk))) {
                status = 1;
                break;
              }
              left -= chunk;
            }
            close(out);
            size = 0; /* consumed */
          }
        }
      }
      /* Skip unread file data. */
      if (size > 0 && h.typeflag != '5' && h.typeflag != '2') {
        unsigned long long blocks = (size + kBlock - 1) / kBlock;
        char buf[kBlock];
        for (unsigned long long i = 0; i < blocks; i++) {
          if (!read_block(in, buf)) {
            status = 1;
            break;
          }
        }
      }
    }
    if (in > 0) {
      close(in);
    }
    return status;
  }

  int run(const Options& opt) const {
    switch (opt.mode) {
      case Mode::Create:
        return create(opt);
      case Mode::Extract:
        return extract_or_list(opt, true);
      case Mode::List:
        return extract_or_list(opt, false);
    }
    return 1;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Tar::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Tar{}.run(*opt);
}
