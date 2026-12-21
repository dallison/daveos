/*
 * /bin/getconf — print a system configuration value.
 *
 *   getconf NAME
 *   getconf NAME path
 *
 * NAME is a sysconf variable (PAGE_SIZE, CLK_TCK, ...). With a path, the
 * path variables PATH_MAX, NAME_MAX, PIPE_BUF, LINK_MAX, and FILESIZEBITS
 * are the DaveOS limits. An undefined value prints "undefined".
 */
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <print>
#include <string>
#include <string_view>

namespace {

struct ScName {
  const char* name;
  int id;
};

constexpr ScName k_sc[] = {
    {"ARG_MAX", _SC_ARG_MAX},
    {"CHILD_MAX", _SC_CHILD_MAX},
    {"CLK_TCK", _SC_CLK_TCK},
    {"NGROUPS_MAX", _SC_NGROUPS_MAX},
    {"OPEN_MAX", _SC_OPEN_MAX},
    {"STREAM_MAX", _SC_STREAM_MAX},
    {"TZNAME_MAX", _SC_TZNAME_MAX},
    {"JOB_CONTROL", _SC_JOB_CONTROL},
    {"SAVED_IDS", _SC_SAVED_IDS},
    {"VERSION", _SC_VERSION},
    {"PAGESIZE", _SC_PAGESIZE},
    {"PAGE_SIZE", _SC_PAGESIZE},
    {"BC_BASE_MAX", _SC_BC_BASE_MAX},
    {"BC_DIM_MAX", _SC_BC_DIM_MAX},
    {"BC_SCALE_MAX", _SC_BC_SCALE_MAX},
    {"BC_STRING_MAX", _SC_BC_STRING_MAX},
    {"COLL_WEIGHTS_MAX", _SC_COLL_WEIGHTS_MAX},
    {"EXPR_NEST_MAX", _SC_EXPR_NEST_MAX},
    {"LINE_MAX", _SC_LINE_MAX},
    {"RE_DUP_MAX", _SC_RE_DUP_MAX},
    {"2_VERSION", _SC_2_VERSION},
    {"THREADS", _SC_THREADS},
    {"PRIORITY_SCHEDULING", _SC_PRIORITY_SCHEDULING},
    {"TIMERS", _SC_TIMERS},
    {"MAPPED_FILES", _SC_MAPPED_FILES},
    {"MEMORY_PROTECTION", _SC_MEMORY_PROTECTION},
    {"SHARED_MEMORY_OBJECTS", _SC_SHARED_MEMORY_OBJECTS},
    {"POLL", _SC_POLL},
    {"SELECT", _SC_SELECT},
    {"MONOTONIC_CLOCK", _SC_MONOTONIC_CLOCK},
    {"SHELL", _SC_SHELL},
    {"REGEXP", _SC_REGEXP},
    {"XOPEN_SHM", _SC_XOPEN_SHM},
    {"RTSIG_MAX", _SC_RTSIG_MAX},
    {"SIGQUEUE_MAX", _SC_SIGQUEUE_MAX},
    {"TIMER_MAX", _SC_TIMER_MAX},
    {"IOV_MAX", _SC_IOV_MAX},
    {"NPROCESSORS_CONF", _SC_NPROCESSORS_CONF},
    {"NPROCESSORS_ONLN", _SC_NPROCESSORS_ONLN},
    {"PHYS_PAGES", _SC_PHYS_PAGES},
    {"AVPHYS_PAGES", _SC_AVPHYS_PAGES},
    {"ATEXIT_MAX", _SC_ATEXIT_MAX},
    {"GETPW_R_SIZE_MAX", _SC_GETPW_R_SIZE_MAX},
    {"GETGR_R_SIZE_MAX", _SC_GETGR_R_SIZE_MAX},
    {"LOGIN_NAME_MAX", _SC_LOGIN_NAME_MAX},
    {"TTY_NAME_MAX", _SC_TTY_NAME_MAX},
    {"HOST_NAME_MAX", _SC_HOST_NAME_MAX},
    {"THREAD_THREADS_MAX", _SC_THREAD_THREADS_MAX},
    {"XOPEN_VERSION", _SC_XOPEN_VERSION},
    {"XOPEN_UNIX", _SC_XOPEN_UNIX},
    {"REALTIME_SIGNALS", _SC_REALTIME_SIGNALS},
    {"ASYNCHRONOUS_IO", _SC_ASYNCHRONOUS_IO},
    {"PRIORITIZED_IO", _SC_PRIORITIZED_IO},
    {"SYNCHRONIZED_IO", _SC_SYNCHRONIZED_IO},
    {"FSYNC", _SC_FSYNC},
    {"MEMLOCK", _SC_MEMLOCK},
    {"MEMLOCK_RANGE", _SC_MEMLOCK_RANGE},
    {"MESSAGE_PASSING", _SC_MESSAGE_PASSING},
    {"SEMAPHORES", _SC_SEMAPHORES},
    {"SPAWN", _SC_SPAWN},
    {"TIMEOUTS", _SC_TIMEOUTS},
    {"BARRIERS", _SC_BARRIERS},
    {"SPIN_LOCKS", _SC_SPIN_LOCKS},
};

struct PcName {
  const char* name;
  long value;
};

constexpr PcName k_pc[] = {
    {"PATH_MAX", 4096},
    {"NAME_MAX", 255},
    {"PIPE_BUF", 4096},
    {"LINK_MAX", 127},
    {"FILESIZEBITS", 64},
};

class Getconf {
 public:
  static void usage() {
    std::println(stderr, "usage: getconf NAME [path]");
  }

  int run(int argc, char** argv) const {
    if (argc == 2 && (std::strcmp(argv[1], "-h") == 0 ||
                      std::strcmp(argv[1], "--help") == 0)) {
      usage();
      return 0;
    }
    if (argc != 2 && argc != 3) {
      usage();
      return 1;
    }
    std::string_view name = argv[1];
    const char* path = argc == 3 ? argv[2] : nullptr;
    if (path != nullptr) {
      for (const PcName& e : k_pc) {
        if (name == e.name) {
          struct stat st{};
          if (stat(path, &st) != 0) {
            std::println(stderr, "getconf: {}: cannot stat", path);
            return 1;
          }
          std::println("{}", e.value);
          return 0;
        }
      }
    }
    for (const ScName& e : k_sc) {
      if (name != e.name) {
        continue;
      }
      errno = 0;
      long v = sysconf(e.id);
      if (v == -1) {
        std::println("undefined");
        return 1;
      }
      std::println("{}", v);
      return 0;
    }
    std::println(stderr, "getconf: {}: unrecognized", name);
    return 1;
  }
};

}  // namespace

int main(int argc, char** argv) { return Getconf{}.run(argc, argv); }
