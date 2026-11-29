/*
 * /bin/ln — create hard or symbolic links.
 *
 *   ln [-s] target link_name
 *   ln [-s] target... directory
 *
 * Without -s, creates a hard link (link(2)). With -s, creates a
 * symbolic link (symlink(2)); the target is stored as given and need
 * not exist.
 */
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>

namespace {

void usage() {
  std::println(stderr, "usage: ln [-s] target link_name");
  std::println(stderr, "       ln [-s] target... directory");
}

bool is_dir(const char* path) {
  struct stat st{};
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

std::string join_path(std::string_view dir, const char* name) {
  if (dir.empty() || dir.back() == '/') {
    return std::string(dir) + name;
  }
  return std::format("{}/{}", dir, name);
}

const char* base_name(const char* path) {
  const char* slash = std::strrchr(path, '/');
  if (slash == nullptr || slash[1] == '\0') {
    return path;
  }
  return slash + 1;
}

int make_link(bool symbolic, const char* target, const char* linkpath) {
  int rc = symbolic ? symlink(target, linkpath) : link(target, linkpath);
  if (rc != 0) {
    std::string msg = std::format("ln: {}", linkpath);
    std::perror(msg.c_str());
    return 1;
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  bool symbolic = false;
  int argi = 1;
  while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
    const char* opt = argv[argi] + 1;
    if (opt[0] == '-' && opt[1] == '\0') {
      argi++;
      break;
    }
    if (opt[0] == '-' && opt[1] != '\0') {
      std::println(stderr, "ln: unrecognized option '{}'", argv[argi]);
      usage();
      return 1;
    }
    for (; *opt != '\0'; opt++) {
      switch (*opt) {
        case 's':
          symbolic = true;
          break;
        case 'h':
          usage();
          return 0;
        default:
          std::println(stderr, "ln: invalid option -- '{}'", *opt);
          usage();
          return 1;
      }
    }
    argi++;
  }

  int n = argc - argi;
  if (n < 2) {
    usage();
    return 1;
  }

  if (n == 2) {
    return make_link(symbolic, argv[argi], argv[argi + 1]);
  }

  const char* dir = argv[argc - 1];
  if (!is_dir(dir)) {
    std::println(stderr, "ln: '{}': not a directory", dir);
    return 1;
  }
  int status = 0;
  for (int i = argi; i < argc - 1; i++) {
    std::string dest = join_path(dir, base_name(argv[i]));
    status |= make_link(symbolic, argv[i], dest.c_str());
  }
  return status != 0 ? 1 : 0;
}
