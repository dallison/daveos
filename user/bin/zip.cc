/*
 * /bin/zip — create a ZIP archive.
 *
 *   zip [-0r] archive.zip path...
 *
 * Default compression is deflate (method 8). -0 stores members. -r walks
 * directories. Archive names that lack a .zip suffix get one appended.
 */
#include "deflate.h"
#include "inflate.h"
#include "zip_fmt.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Options {
  bool store = false;
  bool recurse = false;
  const char* archive = nullptr;
  std::vector<const char*> paths;
};

void usage() {
  std::println(stderr, "usage: zip [-0r] archive.zip path...");
}

bool read_all(int fd, std::vector<uint8_t>* out) {
  out->clear();
  uint8_t buf[4096];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0) {
      return false;
    }
    if (n == 0) {
      return true;
    }
    out->insert(out->end(), buf, buf + n);
  }
}

bool write_all(int fd, const uint8_t* p, size_t n) {
  size_t off = 0;
  while (off < n) {
    ssize_t w = write(fd, p + off, n - off);
    if (w <= 0) {
      return false;
    }
    off += static_cast<size_t>(w);
  }
  return true;
}

std::string archive_name(const char* path) {
  std::string name(path);
  if (name.size() < 4 || name.substr(name.size() - 4) != ".zip") {
    name += ".zip";
  }
  return name;
}

bool add_path(const Options& opt, const std::string& path,
              std::vector<zipfmt::Entry>* entries) {
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) {
    std::println(stderr, "zip: cannot stat {}", path);
    return false;
  }
  if (S_ISDIR(st.st_mode)) {
    if (!opt.recurse) {
      std::println(stderr, "zip: {} is a directory; use -r", path);
      return false;
    }
    zipfmt::Entry dir;
    dir.name = zipfmt::store_name(path);
    if (dir.name.empty()) {
      return true;
    }
    if (dir.name.back() != '/') {
      dir.name.push_back('/');
    }
    zipfmt::dos_time(st.st_mtime, &dir.time, &dir.date);
    dir.method = zipfmt::kMethodStore;
    entries->push_back(std::move(dir));
    DIR* d = opendir(path.c_str());
    if (d == nullptr) {
      std::println(stderr, "zip: cannot open {}", path);
      return false;
    }
    bool ok = true;
    while (dirent* ent = readdir(d)) {
      if (std::strcmp(ent->d_name, ".") == 0 ||
          std::strcmp(ent->d_name, "..") == 0) {
        continue;
      }
      std::string child = path;
      if (!child.empty() && child.back() != '/') {
        child.push_back('/');
      }
      child += ent->d_name;
      if (!add_path(opt, child, entries)) {
        ok = false;
        break;
      }
    }
    closedir(d);
    return ok;
  }
  if (!S_ISREG(st.st_mode)) {
    std::println(stderr, "zip: skipping special file {}", path);
    return true;
  }
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    std::println(stderr, "zip: cannot open {}", path);
    return false;
  }
  std::vector<uint8_t> data;
  bool ok = read_all(fd, &data);
  close(fd);
  if (!ok) {
    std::println(stderr, "zip: {}: read failed", path);
    return false;
  }
  zipfmt::Entry e;
  e.name = zipfmt::store_name(path);
  if (e.name.empty() || !zipfmt::safe_name(e.name)) {
    std::println(stderr, "zip: refusing unsafe name {}", path);
    return false;
  }
  zipfmt::dos_time(st.st_mtime, &e.time, &e.date);
  e.crc = inflate::detail::crc32(data.data(), data.size());
  e.uncomp_size = static_cast<uint32_t>(data.size());
  if (opt.store) {
    e.method = zipfmt::kMethodStore;
    e.payload = std::move(data);
  } else {
    e.method = zipfmt::kMethodDeflate;
    if (!deflate::raw(data.data(), data.size(), &e.payload)) {
      std::println(stderr, "zip: {}: compress failed", path);
      return false;
    }
  }
  e.comp_size = static_cast<uint32_t>(e.payload.size());
  std::println("  adding: {} ({})", e.name,
               e.method == zipfmt::kMethodStore ? "stored" : "deflated");
  entries->push_back(std::move(e));
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-h" || a == "--help") {
      usage();
      return 0;
    }
    if (a == "--") {
      for (int j = i + 1; j < argc; j++) {
        if (opt.archive == nullptr) {
          opt.archive = argv[j];
        } else {
          opt.paths.push_back(argv[j]);
        }
      }
      break;
    }
    if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
      for (size_t k = 1; k < a.size(); k++) {
        if (a[k] == '0') {
          opt.store = true;
        } else if (a[k] == 'r') {
          opt.recurse = true;
        } else {
          std::println(stderr, "zip: invalid option -- '{}'", a[k]);
          usage();
          return 1;
        }
      }
      continue;
    }
    if (opt.archive == nullptr) {
      opt.archive = argv[i];
    } else {
      opt.paths.push_back(argv[i]);
    }
  }
  if (opt.archive == nullptr || opt.paths.empty()) {
    usage();
    return 1;
  }

  std::vector<zipfmt::Entry> entries;
  int status = 0;
  for (const char* path : opt.paths) {
    if (!add_path(opt, path, &entries)) {
      status = 1;
    }
  }
  if (entries.empty()) {
    std::println(stderr, "zip: no files added");
    return 1;
  }

  std::vector<uint8_t> out;
  for (auto& e : entries) {
    zipfmt::write_local(&out, &e);
  }
  uint32_t cd_off = static_cast<uint32_t>(out.size());
  for (const auto& e : entries) {
    zipfmt::write_central(&out, e);
  }
  uint32_t cd_size = static_cast<uint32_t>(out.size()) - cd_off;
  zipfmt::write_eocd(&out, static_cast<uint16_t>(entries.size()), cd_size,
                     cd_off);

  std::string dest = archive_name(opt.archive);
  int fd = open(dest.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0) {
    std::println(stderr, "zip: cannot create {}", dest);
    return 1;
  }
  if (!write_all(fd, out.data(), out.size())) {
    std::println(stderr, "zip: write failed");
    close(fd);
    unlink(dest.c_str());
    return 1;
  }
  close(fd);
  return status;
}
