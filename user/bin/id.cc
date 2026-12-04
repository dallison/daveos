/*
 * /bin/id — print user and group identity.
 *
 *   id [-n] [-u|-g|-G] [user]
 */
#include <grp.h>
#include <pwd.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Id {
 public:
  static void usage() {
    std::println(stderr, "usage: id [-n] [-u|-g|-G] [user]");
  }

  int run(int argc, char** argv) const {
    bool names = false;
    char which = 0;
    const char* user = nullptr;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        return 0;
      }
      if (a.starts_with("-") && a.size() > 1 && a != "--help") {
        for (char c : a.substr(1)) {
          if (c == 'n') {
            names = true;
            continue;
          }
          if (c == 'u' || c == 'g' || c == 'G') {
            if (which != 0) {
              usage();
              return 1;
            }
            which = c;
            continue;
          }
          usage();
          return 1;
        }
        continue;
      }
      if (a.starts_with("-")) {
        usage();
        return 1;
      }
      if (user != nullptr) {
        usage();
        return 1;
      }
      user = argv[i];
    }

    uid_t uid = 0;
    gid_t gid = 0;
    std::vector<gid_t> groups;
    if (user == nullptr) {
      uid = geteuid();
      gid = getegid();
      gid_t buf[64];
      int ng = getgroups(static_cast<int>(std::size(buf)), buf);
      if (ng < 0) {
        std::println(stderr, "id: getgroups failed");
        return 1;
      }
      groups.assign(buf, buf + ng);
      bool have = false;
      for (gid_t g : groups) {
        if (g == gid) {
          have = true;
        }
      }
      if (!have) {
        groups.push_back(gid);
      }
    } else {
      passwd* pw = getpwnam(user);
      if (pw == nullptr) {
        std::println(stderr, "id: {}: no such user", user);
        return 1;
      }
      uid = pw->pw_uid;
      gid = pw->pw_gid;
      groups.push_back(gid);
    }

    if (which == 'u') {
      std::println("{}", names ? name_of_user(uid) : std::to_string(uid));
      return 0;
    }
    if (which == 'g') {
      std::println("{}", names ? name_of_group(gid) : std::to_string(gid));
      return 0;
    }
    if (which == 'G') {
      for (size_t i = 0; i < groups.size(); i++) {
        if (i != 0) {
          std::print(" ");
        }
        std::print("{}", names ? name_of_group(groups[i])
                               : std::to_string(groups[i]));
      }
      std::println("");
      return 0;
    }

    std::print("uid={}({}) gid={}({}) groups=", uid, name_of_user(uid), gid,
               name_of_group(gid));
    for (size_t i = 0; i < groups.size(); i++) {
      if (i != 0) {
        std::print(",");
      }
      std::print("{}({})", groups[i], name_of_group(groups[i]));
    }
    std::println("");
    return 0;
  }

 private:
  static std::string name_of_user(uid_t uid) {
    if (passwd* pw = getpwuid(uid); pw != nullptr && pw->pw_name != nullptr) {
      return pw->pw_name;
    }
    return std::to_string(uid);
  }

  static std::string name_of_group(gid_t gid) {
    if (group* gr = getgrgid(gid); gr != nullptr && gr->gr_name != nullptr) {
      return gr->gr_name;
    }
    return std::to_string(gid);
  }
};

}  // namespace

int main(int argc, char** argv) { return Id{}.run(argc, argv); }
