/*
 * /bin/unzip — list or extract a ZIP archive.
 *
 *   unzip [-l] archive.zip [member...]
 *
 * Members use store (method 0) or deflate (method 8). Without member
 * names, every entry is extracted into the current directory.
 */
#include "inflate.h"
#include "zip_fmt.h"

#include <errno.h>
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

void usage() {
  std::println(stderr, "usage: unzip [-l] archive.zip [member...]");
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

int mkdir_parents(std::string path) {
  for (size_t i = 1; i < path.size(); i++) {
    if (path[i] != '/') {
      continue;
    }
    path[i] = '\0';
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) {
      if (mkdir(path.c_str(), 0755) != 0) {
        return 1;
      }
    }
    path[i] = '/';
  }
  return 0;
}

bool wanted(std::string_view name, const std::vector<const char*>& members) {
  if (members.empty()) {
    return true;
  }
  for (const char* m : members) {
    if (name == m) {
      return true;
    }
  }
  return false;
}

bool decode_payload(uint16_t method, const uint8_t* in, size_t n,
                    uint32_t uncomp, std::vector<uint8_t>* out) {
  if (method == zipfmt::kMethodStore) {
    out->assign(in, in + n);
    return out->size() == uncomp;
  }
  if (method == zipfmt::kMethodDeflate) {
    auto r = inflate::raw(in, n);
    if (!r.ok || r.data.size() != uncomp) {
      return false;
    }
    *out = std::move(r.data);
    return true;
  }
  return false;
}

}  // namespace

int main(int argc, char** argv) {
  bool list = false;
  const char* archive = nullptr;
  std::vector<const char*> members;
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-h" || a == "--help") {
      usage();
      return 0;
    }
    if (a == "-l") {
      list = true;
      continue;
    }
    if (archive == nullptr) {
      archive = argv[i];
    } else {
      members.push_back(argv[i]);
    }
  }
  if (archive == nullptr) {
    usage();
    return 1;
  }

  int fd = open(archive, O_RDONLY);
  if (fd < 0) {
    std::println(stderr, "unzip: cannot open {}", archive);
    return 1;
  }
  std::vector<uint8_t> in;
  bool ok = read_all(fd, &in);
  close(fd);
  if (!ok) {
    std::println(stderr, "unzip: read failed");
    return 1;
  }

  size_t eocd = 0;
  if (!zipfmt::find_eocd(in, &eocd)) {
    std::println(stderr, "unzip: {}: not a zip archive", archive);
    return 1;
  }
  uint16_t entries = zipfmt::load_le16(in.data() + eocd + 10);
  uint32_t cd_size = zipfmt::load_le32(in.data() + eocd + 12);
  uint32_t cd_off = zipfmt::load_le32(in.data() + eocd + 16);
  if (static_cast<size_t>(cd_off) + cd_size > in.size()) {
    std::println(stderr, "unzip: {}: truncated central directory", archive);
    return 1;
  }

  if (list) {
    std::println("Archive:  {}", archive);
    std::println("  Length      Name");
  }

  int status = 0;
  size_t pos = cd_off;
  for (uint16_t i = 0; i < entries; i++) {
    if (pos + 46 > in.size() ||
        zipfmt::load_le32(in.data() + pos) != zipfmt::kCentralSig) {
      std::println(stderr, "unzip: {}: bad central directory", archive);
      return 1;
    }
    uint16_t method = zipfmt::load_le16(in.data() + pos + 10);
    uint32_t crc = zipfmt::load_le32(in.data() + pos + 16);
    uint32_t comp = zipfmt::load_le32(in.data() + pos + 20);
    uint32_t uncomp = zipfmt::load_le32(in.data() + pos + 24);
    uint16_t nlen = zipfmt::load_le16(in.data() + pos + 28);
    uint16_t xlen = zipfmt::load_le16(in.data() + pos + 30);
    uint16_t clen = zipfmt::load_le16(in.data() + pos + 32);
    uint32_t local = zipfmt::load_le32(in.data() + pos + 42);
    if (pos + 46u + nlen + xlen + clen > in.size()) {
      std::println(stderr, "unzip: {}: truncated name", archive);
      return 1;
    }
    std::string name(reinterpret_cast<char*>(in.data() + pos + 46), nlen);
    pos += 46u + nlen + xlen + clen;
    if (!wanted(name, members)) {
      continue;
    }
    if (list) {
      std::println("{:8}      {}", uncomp, name);
      continue;
    }
    if (!zipfmt::safe_name(name)) {
      std::println(stderr, "unzip: refusing unsafe name {}", name);
      status = 1;
      continue;
    }
    if (!name.empty() && name.back() == '/') {
      std::string dir = name;
      while (!dir.empty() && dir.back() == '/') {
        dir.pop_back();
      }
      if (mkdir_parents(dir + "/") != 0 ||
          (mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST)) {
        std::println(stderr, "unzip: cannot create {}", name);
        status = 1;
        continue;
      }
      std::println("   creating: {}", name);
      continue;
    }
    if (static_cast<size_t>(local) + 30 > in.size() ||
        zipfmt::load_le32(in.data() + local) != zipfmt::kLocalSig) {
      std::println(stderr, "unzip: {}: bad local header for {}", archive, name);
      status = 1;
      continue;
    }
    uint16_t lnlen = zipfmt::load_le16(in.data() + local + 26);
    uint16_t lxlen = zipfmt::load_le16(in.data() + local + 28);
    size_t data_off = static_cast<size_t>(local) + 30u + lnlen + lxlen;
    if (data_off + comp > in.size()) {
      std::println(stderr, "unzip: {}: truncated {}", archive, name);
      status = 1;
      continue;
    }
    std::vector<uint8_t> plain;
    if (!decode_payload(method, in.data() + data_off, comp, uncomp, &plain) ||
        inflate::detail::crc32(plain.data(), plain.size()) != crc) {
      std::println(stderr, "unzip: {}: {} failed to extract", archive, name);
      status = 1;
      continue;
    }
    if (mkdir_parents(name) != 0) {
      std::println(stderr, "unzip: cannot create parents for {}", name);
      status = 1;
      continue;
    }
    int out = open(name.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
      std::println(stderr, "unzip: cannot create {}", name);
      status = 1;
      continue;
    }
    if (!write_all(out, plain.data(), plain.size())) {
      std::println(stderr, "unzip: write failed for {}", name);
      close(out);
      status = 1;
      continue;
    }
    close(out);
    std::println("  inflating: {}", name);
  }
  return status;
}
