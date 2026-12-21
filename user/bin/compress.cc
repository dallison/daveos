/*
 * Compression tools sharing one binary:
 *
 *   zstd / unzstd / zstdcat     .zst
 *   xz / unxz / xzcat           .xz
 *   bzip2 / bunzip2 / bzcat     .bz2
 *   lz4 / unlz4 / lz4cat        .lz4
 *   brotli                      .br
 *
 * No files, or "-", reads stdin and writes stdout. Compressing a file
 * writes the matching suffix and removes the original unless -k.
 */
#include "codec.h"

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

enum class Mode { Compress, Decompress, Cat };

struct Tool {
  codec::Kind kind = codec::Kind::None;
  Mode mode = Mode::Compress;
  const char* suffix = "";
};

struct Options {
  Mode mode = Mode::Compress;
  bool stdout_only = false;
  bool force = false;
  bool keep = false;
  std::vector<const char*> files;
};

const char* base_name(const char* path) {
  if (path == nullptr || path[0] == '\0') {
    return "zstd";
  }
  const char* slash = std::strrchr(path, '/');
  return slash != nullptr ? slash + 1 : path;
}

Tool tool_from_name(const char* name) {
  if (std::strcmp(name, "unzstd") == 0) {
    return {codec::Kind::Zstd, Mode::Decompress, ".zst"};
  }
  if (std::strcmp(name, "zstdcat") == 0) {
    return {codec::Kind::Zstd, Mode::Cat, ".zst"};
  }
  if (std::strcmp(name, "zstd") == 0) {
    return {codec::Kind::Zstd, Mode::Compress, ".zst"};
  }
  if (std::strcmp(name, "unxz") == 0) {
    return {codec::Kind::Xz, Mode::Decompress, ".xz"};
  }
  if (std::strcmp(name, "xzcat") == 0) {
    return {codec::Kind::Xz, Mode::Cat, ".xz"};
  }
  if (std::strcmp(name, "xz") == 0) {
    return {codec::Kind::Xz, Mode::Compress, ".xz"};
  }
  if (std::strcmp(name, "bunzip2") == 0) {
    return {codec::Kind::Bzip2, Mode::Decompress, ".bz2"};
  }
  if (std::strcmp(name, "bzcat") == 0) {
    return {codec::Kind::Bzip2, Mode::Cat, ".bz2"};
  }
  if (std::strcmp(name, "bzip2") == 0) {
    return {codec::Kind::Bzip2, Mode::Compress, ".bz2"};
  }
  if (std::strcmp(name, "unlz4") == 0) {
    return {codec::Kind::Lz4, Mode::Decompress, ".lz4"};
  }
  if (std::strcmp(name, "lz4cat") == 0) {
    return {codec::Kind::Lz4, Mode::Cat, ".lz4"};
  }
  if (std::strcmp(name, "lz4") == 0) {
    return {codec::Kind::Lz4, Mode::Compress, ".lz4"};
  }
  if (std::strcmp(name, "unbrotli") == 0) {
    return {codec::Kind::Brotli, Mode::Decompress, ".br"};
  }
  return {codec::Kind::Brotli, Mode::Compress, ".br"};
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

bool ends_with(std::string_view name, std::string_view suffix) {
  return name.size() >= suffix.size() &&
         name.substr(name.size() - suffix.size()) == suffix;
}

int process_bytes(const Options& opt, const Tool& tool, const char* prog,
                  std::string_view label, const std::vector<uint8_t>& in,
                  int out_fd) {
  std::vector<uint8_t> produced;
  bool ok = opt.mode == Mode::Compress
                ? codec::compress(tool.kind, in.data(), in.size(), &produced)
                : codec::decompress(tool.kind, in.data(), in.size(), &produced);
  if (!ok) {
    std::println(stderr, "{}: {}: {} failed", prog, label,
                 opt.mode == Mode::Compress ? "compress" : "decompress");
    return 1;
  }
  if (!write_all(out_fd, produced.data(), produced.size())) {
    std::println(stderr, "{}: write failed", prog);
    return 1;
  }
  return 0;
}

int process_file(const Options& opt, const Tool& tool, const char* prog,
                 const char* path) {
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
    return process_bytes(opt, tool, prog, label, in, STDOUT_FILENO);
  }

  if (opt.mode == Mode::Compress && ends_with(path, tool.suffix) && !opt.force) {
    std::println(stderr, "{}: {} already has {} suffix -- unchanged", prog, path,
                 tool.suffix);
    return 1;
  }
  if (opt.mode == Mode::Decompress && !ends_with(path, tool.suffix) &&
      !opt.force) {
    std::println(stderr, "{}: {}: unknown suffix -- ignored", prog, path);
    return 1;
  }

  std::string out_path =
      opt.mode == Mode::Compress
          ? std::string(path) + tool.suffix
          : std::string(std::string_view(path).substr(
                0, std::string_view(path).size() - std::strlen(tool.suffix)));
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
  int rc = process_bytes(opt, tool, prog, label, in, out_fd);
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
  Tool tool = tool_from_name(prog);
  Options opt;
  opt.mode = tool.mode;
  if (tool.mode == Mode::Cat) {
    opt.stdout_only = true;
  }
  if (std::strcmp(prog, "brotli") == 0) {
    /* brotli uses -d like gzip; default remains compress. */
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
      if (process_file(stream, tool, prog, path) != 0) {
        status = 1;
      }
      continue;
    }
    if (process_file(opt, tool, prog, path) != 0) {
      status = 1;
    }
  }
  return status;
}
