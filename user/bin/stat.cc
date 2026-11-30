/*
 * /bin/stat — display file status.
 *
 *   stat [-L] file...
 */
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Stat {
 public:
  struct Options {
    bool follow = false;
    std::vector<const char*> files;
  };

  static void usage() { std::println(stderr, "usage: stat [-L] file..."); }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-L") {
        o.follow = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "stat: invalid option '{}'", a);
        return std::nullopt;
      }
      o.files.push_back(argv[i]);
    }
    if (o.files.empty()) {
      usage();
      return std::nullopt;
    }
    return o;
  }

  static const char* file_type(mode_t mode) {
    if (S_ISREG(mode)) {
      return "regular file";
    }
    if (S_ISDIR(mode)) {
      return "directory";
    }
    if (S_ISLNK(mode)) {
      return "symbolic link";
    }
    if (S_ISCHR(mode)) {
      return "character special file";
    }
    if (S_ISBLK(mode)) {
      return "block special file";
    }
    if (S_ISFIFO(mode)) {
      return "fifo";
    }
    if (S_ISSOCK(mode)) {
      return "socket";
    }
    return "unknown";
  }

  static std::string mode_str(mode_t mode) {
    char buf[11];
    buf[0] = S_ISDIR(mode)    ? 'd'
             : S_ISLNK(mode)  ? 'l'
             : S_ISCHR(mode)  ? 'c'
             : S_ISBLK(mode)  ? 'b'
             : S_ISFIFO(mode) ? 'p'
             : S_ISSOCK(mode) ? 's'
                              : '-';
    buf[1] = (mode & S_IRUSR) ? 'r' : '-';
    buf[2] = (mode & S_IWUSR) ? 'w' : '-';
    buf[3] = (mode & S_IXUSR) ? 'x' : '-';
    buf[4] = (mode & S_IRGRP) ? 'r' : '-';
    buf[5] = (mode & S_IWGRP) ? 'w' : '-';
    buf[6] = (mode & S_IXGRP) ? 'x' : '-';
    buf[7] = (mode & S_IROTH) ? 'r' : '-';
    buf[8] = (mode & S_IWOTH) ? 'w' : '-';
    buf[9] = (mode & S_IXOTH) ? 'x' : '-';
    buf[10] = '\0';
    return buf;
  }

  static std::string time_str(time_t t) {
    char buf[64];
    struct tm tm{};
    if (gmtime_r(&t, &tm) == nullptr) {
      return "?";
    }
    if (strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm) == 0) {
      return "?";
    }
    return buf;
  }

  int run(const Options& opt) const {
    int status = 0;
    for (const char* path : opt.files) {
      struct stat st{};
      int rc = opt.follow ? ::stat(path, &st) : ::lstat(path, &st);
      if (rc != 0) {
        std::println(stderr, "stat: cannot stat '{}'", path);
        status = 1;
        continue;
      }
      std::println("  File: {}", path);
      std::println("  Size: {:<15} Blocks: {:<10} IO Block: {}  {}",
                   static_cast<unsigned long long>(st.st_size),
                   static_cast<unsigned long long>(st.st_blocks),
                   static_cast<unsigned long>(st.st_blksize),
                   file_type(st.st_mode));
      std::println("Device: {:x}h/{}d  Inode: {}  Links: {}",
                   static_cast<unsigned long>(st.st_dev),
                   static_cast<unsigned long>(st.st_dev),
                   static_cast<unsigned long long>(st.st_ino),
                   static_cast<unsigned long>(st.st_nlink));
      std::println("Access: ({:04o}/{})  Uid: {}  Gid: {}",
                   static_cast<unsigned>(st.st_mode & 07777),
                   mode_str(st.st_mode), static_cast<unsigned>(st.st_uid),
                   static_cast<unsigned>(st.st_gid));
      std::println("Access: {}", time_str(st.st_atime));
      std::println("Modify: {}", time_str(st.st_mtime));
      std::println("Change: {}", time_str(st.st_ctime));
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Stat::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Stat{}.run(*opt);
}
