/*
 * /bin/groups — print the groups a user is in.
 *
 *   groups [USER]
 */
#include <grp.h>
#include <pwd.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <vector>

namespace {

class Groups {
 public:
  static void usage() { std::println(stderr, "usage: groups [USER]"); }

  int run(int argc, char** argv) const {
    const char* user = nullptr;
    for (int i = 1; i < argc; i++) {
      if (std::strcmp(argv[i], "-h") == 0 ||
          std::strcmp(argv[i], "--help") == 0) {
        usage();
        return 0;
      }
      if (user != nullptr) {
        usage();
        return 1;
      }
      user = argv[i];
    }

    gid_t groups[64];
    int ng = 0;
    if (user == nullptr) {
      ng = getgroups(static_cast<int>(std::size(groups)), groups);
      if (ng < 0) {
        std::println(stderr, "groups: getgroups failed");
        return 1;
      }
      /* Ensure primary gid is listed. */
      gid_t egid = getegid();
      bool have = false;
      for (int i = 0; i < ng; i++) {
        if (groups[i] == egid) {
          have = true;
          break;
        }
      }
      if (!have && ng < static_cast<int>(std::size(groups))) {
        groups[ng++] = egid;
      }
    } else {
      passwd* pw = getpwnam(user);
      if (pw == nullptr) {
        std::println(stderr, "groups: {}: no such user", user);
        return 1;
      }
      groups[0] = pw->pw_gid;
      ng = 1;
    }

    if (user != nullptr) {
      std::print("{} : ", user);
    }
    for (int i = 0; i < ng; i++) {
      group* gr = getgrgid(groups[i]);
      if (i) {
        std::print(" ");
      }
      if (gr != nullptr && gr->gr_name != nullptr) {
        std::print("{}", gr->gr_name);
      } else {
        std::print("{}", static_cast<unsigned>(groups[i]));
      }
    }
    std::println("");
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) { return Groups{}.run(argc, argv); }
