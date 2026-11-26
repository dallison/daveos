/*
 * /bin/ls — portable DaveOS userland (C++).
 *
 * Usage: ls [-aAdFl1] [path...]
 */
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <vector>

namespace {

bool g_long = false;
bool g_all = false;
bool g_almost = false;
bool g_dir_as_file = false;
bool g_classify = false;

std::string mode_string(mode_t mode) {
  char out[11];
  if (S_ISDIR(mode)) {
    out[0] = 'd';
  } else if (S_ISLNK(mode)) {
    out[0] = 'l';
  } else if (S_ISCHR(mode)) {
    out[0] = 'c';
  } else if (S_ISBLK(mode)) {
    out[0] = 'b';
  } else if (S_ISFIFO(mode)) {
    out[0] = 'p';
  } else if (S_ISSOCK(mode)) {
    out[0] = 's';
  } else {
    out[0] = '-';
  }
  out[1] = (mode & S_IRUSR) ? 'r' : '-';
  out[2] = (mode & S_IWUSR) ? 'w' : '-';
  out[3] = (mode & S_IXUSR) ? 'x' : '-';
  out[4] = (mode & S_IRGRP) ? 'r' : '-';
  out[5] = (mode & S_IWGRP) ? 'w' : '-';
  out[6] = (mode & S_IXGRP) ? 'x' : '-';
  out[7] = (mode & S_IROTH) ? 'r' : '-';
  out[8] = (mode & S_IWOTH) ? 'w' : '-';
  out[9] = (mode & S_IXOTH) ? 'x' : '-';
  out[10] = '\0';
  return out;
}

char classify_char(mode_t mode) {
  if (S_ISDIR(mode)) {
    return '/';
  }
  if (S_ISLNK(mode)) {
    return '@';
  }
  if (S_ISFIFO(mode)) {
    return '|';
  }
  if (S_ISSOCK(mode)) {
    return '=';
  }
  if ((mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0) {
    return '*';
  }
  return '\0';
}

std::string join_path(const std::string& dir, const char* name) {
  if (dir.empty() || dir.back() == '/') {
    return dir + name;
  }
  return std::format("{}/{}", dir, name);
}

bool show_name(const char* name) {
  if (name[0] != '.') {
    return true;
  }
  if (g_all) {
    return true;
  }
  if (g_almost) {
    return !(name[0] == '.' &&
             (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')));
  }
  return false;
}

std::string display_name(const char* name, mode_t mode) {
  if (!g_classify) {
    return name;
  }
  char c = classify_char(mode);
  if (c == '\0') {
    return name;
  }
  return std::format("{}{}", name, c);
}

void print_long(const char* display, const struct stat& st) {
  std::println("{} {:3} 0 0 {:8} {} {}", mode_string(st.st_mode),
               static_cast<unsigned long long>(st.st_nlink),
               static_cast<unsigned long long>(st.st_size),
               static_cast<unsigned long long>(st.st_mtime),
               display_name(display, st.st_mode));
}

void print_short(const char* name, mode_t mode) {
  std::println("{}", display_name(name, mode));
}

struct Ent {
  std::string name;
  struct stat st{};
};

int list_dir(const std::string& path) {
  DIR* dir = opendir(path.c_str());
  if (dir == nullptr) {
    std::println("ls: cannot open directory '{}'", path);
    return 1;
  }

  std::vector<Ent> ents;
  int status = 0;
  for (;;) {
    struct dirent* dent = readdir(dir);
    if (dent == nullptr) {
      break;
    }
    if (!show_name(dent->d_name)) {
      continue;
    }
    Ent e;
    e.name = dent->d_name;
    if (g_long || g_classify) {
      std::string full = join_path(path, dent->d_name);
      if (lstat(full.c_str(), &e.st) != 0) {
        std::println("ls: cannot access '{}'", full);
        status = 1;
        std::memset(&e.st, 0, sizeof(e.st));
      }
    }
    ents.push_back(std::move(e));
  }
  closedir(dir);

  std::sort(ents.begin(), ents.end(),
            [](const Ent& a, const Ent& b) { return a.name < b.name; });
  for (const Ent& e : ents) {
    if (g_long) {
      print_long(e.name.c_str(), e.st);
    } else {
      print_short(e.name.c_str(), e.st.st_mode);
    }
  }
  return status;
}

int list_one(const std::string& path, bool print_header) {
  struct stat st{};
  if (lstat(path.c_str(), &st) != 0) {
    std::println("ls: cannot access '{}'", path);
    return 1;
  }

  if (!S_ISDIR(st.st_mode) || g_dir_as_file) {
    if (g_long) {
      print_long(path.c_str(), st);
    } else {
      print_short(path.c_str(), st.st_mode);
    }
    return 0;
  }

  if (print_header) {
    std::println("{}:", path);
  }
  return list_dir(path);
}

void usage() { std::println("usage: ls [-aAdFl1] [file...]"); }

}  // namespace

int main(int argc, char** argv) {
  int argi = 1;
  while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
    const char* opt = argv[argi] + 1;
    if (opt[0] == '-' && opt[1] == '\0') {
      argi++;
      break;
    }
    if (opt[0] == '-' && opt[1] != '\0') {
      std::println("ls: unrecognized option");
      usage();
      return 1;
    }
    for (; *opt != '\0'; opt++) {
      switch (*opt) {
        case 'l':
          g_long = true;
          break;
        case '1':
          g_long = false;
          break;
        case 'a':
          g_all = true;
          g_almost = false;
          break;
        case 'A':
          g_almost = true;
          break;
        case 'd':
          g_dir_as_file = true;
          break;
        case 'F':
          g_classify = true;
          break;
        case 'h':
          usage();
          return 0;
        default:
          std::println("ls: invalid option -- {}", *opt);
          usage();
          return 1;
      }
    }
    argi++;
  }

  int status = 0;
  int npaths = argc - argi;
  if (npaths <= 0) {
    status |= list_one(".", false);
  } else {
    for (int i = argi; i < argc; i++) {
      if (npaths > 1 && i > argi) {
        std::println();
      }
      status |= list_one(argv[i], npaths > 1);
    }
  }
  return status != 0 ? 1 : 0;
}
