/*
 * /bin/gzip — gzip compress and decompress (RFC 1952).
 *
 *   gzip [-cdfk] [file...]
 *   gunzip [-cfk] [file...]
 *   zcat [file...]
 *
 * No files, or "-", reads stdin and writes stdout. gzip writes file.gz and
 * removes the original unless -k. gunzip strips a .gz suffix. zcat is
 * gunzip -c. Compressed output is refused on a terminal unless -f.
 */
#include "deflate.h"
#include "inflate.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

enum class Mode { Compress, Decompress, Cat };

struct Options {
  Mode mode = Mode::Compress;
  bool stdout_only = false;
  bool force = false;
  bool keep = false;
  std::vector<const char*> files;
};

const char* base_name(const char* path) {
  if (path == nullptr || path[0] == '\0') {
    return "gzip";
  }
  const char* slash = std::strrchr(path, '/');
  return slash != nullptr ? slash + 1 : path;
}

void usage(const char* prog) {
  std::println(stderr, "usage: {} [-cdfk] [file...]", prog);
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

bool ends_with_gz(std::string_view name) {
  return name.size() >= 3 && name.substr(name.size() - 3) == ".gz";
}

std::string compressed_name(std::string_view path) {
  return std::string(path) + ".gz";
}

std::string decompressed_name(std::string_view path) {
  if (ends_with_gz(path)) {
    return std::string(path.substr(0, path.size() - 3));
  }
  return std::string(path);
}

bool inflate_members(const std::vector<uint8_t>& in, std::vector<uint8_t>* out) {
  out->clear();
  size_t pos = 0;
  if (in.empty()) {
    return false;
  }
  while (pos < in.size()) {
    size_t consumed = 0;
    auto member = inflate::gzip(in.data() + pos, in.size() - pos, &consumed);
    if (!member.ok || consumed == 0) {
      return false;
    }
    out->insert(out->end(), member.data.begin(), member.data.end());
    pos += consumed;
  }
  return true;
}

int process_bytes(const Options& opt, const char* prog, std::string_view label,
                  const std::vector<uint8_t>& in, int out_fd) {
  std::vector<uint8_t> produced;
  if (opt.mode == Mode::Compress) {
    if (!deflate::gzip(in.data(), in.size(), &produced)) {
      std::println(stderr, "{}: {}: compress failed", prog, label);
      return 1;
    }
  } else if (!inflate_members(in, &produced)) {
    std::println(stderr, "{}: {}: not in gzip format", prog, label);
    return 1;
  }
  if (!write_all(out_fd, produced.data(), produced.size())) {
    std::println(stderr, "{}: write failed", prog);
    return 1;
  }
  return 0;
}

int process_file(const Options& opt, const char* prog, const char* path) {
  const bool to_stdout = opt.stdout_only || opt.mode == Mode::Cat;
  int in_fd = 0;
  bool close_in = false;
  std::string_view label = path;
  if (std::strcmp(path, "-") != 0) {
    in_fd = open(path, O_RDONLY);
    if (in_fd < 0) {
      std::println(stderr, "{}: cannot open {}", prog, path);
      return 1;
    }
    close_in = true;
  } else {
    label = "stdin";
  }

  std::vector<uint8_t> in;
  if (!read_all(in_fd, &in)) {
    std::println(stderr, "{}: {}: read failed", prog, label);
    if (close_in) {
      close(in_fd);
    }
    return 1;
  }
  if (close_in) {
    close(in_fd);
  }

  if (to_stdout) {
    if (opt.mode == Mode::Compress && !opt.force && isatty(STDOUT_FILENO)) {
      std::println(stderr,
                   "{}: compressed data not written to a terminal; use -c or -f",
                   prog);
      return 1;
    }
    return process_bytes(opt, prog, label, in, STDOUT_FILENO);
  }

  if (opt.mode == Mode::Compress && ends_with_gz(path) && !opt.force) {
    std::println(stderr, "{}: {} already has .gz suffix -- unchanged", prog,
                 path);
    return 1;
  }
  if (opt.mode == Mode::Decompress && !ends_with_gz(path) && !opt.force) {
    std::println(stderr, "{}: {}: unknown suffix -- ignored", prog, path);
    return 1;
  }

  std::string out_path = opt.mode == Mode::Compress ? compressed_name(path)
                                                    : decompressed_name(path);
  struct stat st {};
  if (!opt.force && stat(out_path.c_str(), &st) == 0) {
    std::println(stderr, "{}: {} already exists -- unchanged", prog, out_path);
    return 1;
  }

  int out_fd = open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (out_fd < 0) {
    std::println(stderr, "{}: cannot create {}", prog, out_path);
    return 1;
  }
  int rc = process_bytes(opt, prog, label, in, out_fd);
  close(out_fd);
  if (rc != 0) {
    unlink(out_path.c_str());
    return rc;
  }
  if (!opt.keep) {
    unlink(path);
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const char* prog = base_name(argv[0]);
  Options opt;
  if (std::strcmp(prog, "gunzip") == 0) {
    opt.mode = Mode::Decompress;
  } else if (std::strcmp(prog, "zcat") == 0) {
    opt.mode = Mode::Cat;
    opt.stdout_only = true;
  }

  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-h" || a == "--help") {
      usage(prog);
      return 0;
    }
    if (a == "--") {
      for (int j = i + 1; j < argc; j++) {
        opt.files.push_back(argv[j]);
      }
      break;
    }
    if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
      for (size_t k = 1; k < a.size(); k++) {
        switch (a[k]) {
          case 'c':
            opt.stdout_only = true;
            break;
          case 'd':
            opt.mode = Mode::Decompress;
            break;
          case 'f':
            opt.force = true;
            break;
          case 'k':
            opt.keep = true;
            break;
          default:
            usage(prog);
            return 1;
        }
      }
      continue;
    }
    if (a == "--stdout") {
      opt.stdout_only = true;
      continue;
    }
    if (a == "--decompress" || a == "--uncompress") {
      opt.mode = Mode::Decompress;
      continue;
    }
    if (a == "--force") {
      opt.force = true;
      continue;
    }
    if (a == "--keep") {
      opt.keep = true;
      continue;
    }
    opt.files.push_back(argv[i]);
  }

  if (opt.files.empty()) {
    if (opt.mode == Mode::Compress && !opt.force && isatty(STDOUT_FILENO)) {
      std::println(stderr,
                   "{}: compressed data not written to a terminal; use -c or -f",
                   prog);
      return 1;
    }
    if (opt.mode != Mode::Compress && !opt.force && isatty(STDIN_FILENO)) {
      std::println(stderr,
                   "{}: compressed data not read from a terminal; use -f",
                   prog);
      return 1;
    }
    opt.stdout_only = true;
    opt.files.push_back("-");
  }

  int status = 0;
  for (const char* path : opt.files) {
    if (std::strcmp(path, "-") == 0) {
      Options stream = opt;
      stream.stdout_only = true;
      if (process_file(stream, prog, path) != 0) {
        status = 1;
      }
      continue;
    }
    if (process_file(opt, prog, path) != 0) {
      status = 1;
    }
  }
  return status;
}
