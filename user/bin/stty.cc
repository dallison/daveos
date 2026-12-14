/*
 * /bin/stty — show or change terminal settings.
 *
 *   stty [-a]
 *   stty sane | raw
 *   stty [-]echo [-]icanon [-]isig [-]ixon [-]icrnl [-]opost [-]onlcr
 *   stty erase|intr|kill|eof|quit CHAR
 */
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <cstring>
#include <print>
#include <string>
#include <string_view>

namespace {

class Stty {
 public:
  static void usage() {
    std::println(stderr, "usage: stty [-a]");
    std::println(stderr, "       stty sane | raw");
    std::println(stderr, "       stty 115200 | 9600 | …");
    std::println(stderr, "       stty [-]flag ...");
    std::println(stderr, "       stty erase|intr|kill|eof|quit CHAR");
  }

  int run(int argc, char** argv) const {
    if (argc == 2 && (std::strcmp(argv[1], "-h") == 0 ||
                      std::strcmp(argv[1], "--help") == 0)) {
      usage();
      return 0;
    }
    int fd = STDIN_FILENO;
    if (!isatty(fd)) {
      std::println(stderr, "stty: stdin is not a terminal");
      return 1;
    }
    struct termios t{};
    if (tcgetattr(fd, &t) != 0) {
      std::println(stderr, "stty: cannot read terminal settings");
      return 1;
    }
    if (argc <= 1) {
      show(fd, t, false);
      return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "-a") == 0) {
      show(fd, t, true);
      return 0;
    }
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "sane") {
        sane(&t);
        continue;
      }
      if (a == "raw") {
        cfmakeraw(&t);
        continue;
      }
      if (a == "erase" || a == "intr" || a == "kill" || a == "eof" ||
          a == "quit") {
        if (i + 1 >= argc) {
          usage();
          return 1;
        }
        int cc = cc_index(a);
        t.c_cc[cc] = decode_char(argv[++i]);
        continue;
      }
      if (!a.empty() && a[0] >= '1' && a[0] <= '9') {
        speed_t baud = 0;
        for (char c : a) {
          if (c < '0' || c > '9') {
            std::println(stderr, "stty: unknown setting '{}'", a);
            return 1;
          }
          baud = baud * 10 + static_cast<speed_t>(c - '0');
        }
        if (cfsetspeed(&t, baud) != 0) {
          std::println(stderr, "stty: cannot set baud {}", baud);
          return 1;
        }
        continue;
      }
      bool off = a.starts_with("-");
      std::string_view name = off ? a.substr(1) : a;
      if (!set_flag(&t, name, !off)) {
        std::println(stderr, "stty: unknown setting '{}'", a);
        return 1;
      }
    }
    if (tcsetattr(fd, TCSANOW, &t) != 0) {
      std::println(stderr, "stty: cannot set terminal settings");
      return 1;
    }
    return 0;
  }

 private:
  static void show(int fd, const struct termios& t, bool all) {
    struct winsize ws{};
    if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col != 0) {
      std::println("rows {}; columns {}", ws.ws_row, ws.ws_col);
    }
    std::print("lflags:");
    flag(t.c_lflag, ECHO, "echo");
    flag(t.c_lflag, ICANON, "icanon");
    flag(t.c_lflag, ISIG, "isig");
    flag(t.c_lflag, IEXTEN, "iexten");
    std::println("");
    std::print("iflags:");
    flag(t.c_iflag, ICRNL, "icrnl");
    flag(t.c_iflag, IXON, "ixon");
    flag(t.c_iflag, IGNCR, "igncr");
    flag(t.c_iflag, INLCR, "inlcr");
    std::println("");
    std::print("oflags:");
    flag(t.c_oflag, OPOST, "opost");
    flag(t.c_oflag, ONLCR, "onlcr");
    std::println("");
    std::println("speed {} baud", cfgetospeed(&t));
    if (all) {
      std::println("erase={} intr={} kill={} eof={} quit={}",
                   show_cc(t.c_cc[VERASE]), show_cc(t.c_cc[VINTR]),
                   show_cc(t.c_cc[VKILL]), show_cc(t.c_cc[VEOF]),
                   show_cc(t.c_cc[VQUIT]));
    }
  }

  static void flag(tcflag_t word, tcflag_t bit, const char* name) {
    std::print(" {}{}", (word & bit) != 0 ? "" : "-", name);
  }

  static std::string show_cc(cc_t c) {
    if (c == 0x7f) {
      return "^?";
    }
    if (c < 32) {
      std::string s = "^";
      s.push_back(static_cast<char>(c + '@'));
      return s;
    }
    return std::string(1, static_cast<char>(c));
  }

  static void sane(struct termios* t) {
    t->c_iflag = ICRNL | IXON;
    t->c_oflag = OPOST | ONLCR;
    t->c_cflag = CS8 | CREAD;
    t->c_lflag = ECHO | ICANON | ISIG | ECHOE | ECHOK | IEXTEN;
    t->c_cc[VINTR] = 3;
    t->c_cc[VQUIT] = 28;
    t->c_cc[VERASE] = 0x7f;
    t->c_cc[VKILL] = 21;
    t->c_cc[VEOF] = 4;
    t->c_cc[VMIN] = 1;
    t->c_cc[VTIME] = 0;
  }

  static int cc_index(std::string_view name) {
    if (name == "erase") {
      return VERASE;
    }
    if (name == "intr") {
      return VINTR;
    }
    if (name == "kill") {
      return VKILL;
    }
    if (name == "eof") {
      return VEOF;
    }
    return VQUIT;
  }

  static cc_t decode_char(std::string_view s) {
    if (s.size() == 2 && s[0] == '^') {
      if (s[1] == '?') {
        return 0x7f;
      }
      char c = s[1];
      if (c >= 'a' && c <= 'z') {
        c = static_cast<char>(c - 'a' + 'A');
      }
      return static_cast<cc_t>(c - '@');
    }
    return s.empty() ? 0 : static_cast<cc_t>(s[0]);
  }

  static bool set_flag(struct termios* t, std::string_view name, bool on) {
    struct Item {
      std::string_view name;
      tcflag_t* word;
      tcflag_t bit;
    };
    Item items[] = {
        {"echo", &t->c_lflag, ECHO},   {"icanon", &t->c_lflag, ICANON},
        {"isig", &t->c_lflag, ISIG},   {"iexten", &t->c_lflag, IEXTEN},
        {"ixon", &t->c_iflag, IXON},   {"icrnl", &t->c_iflag, ICRNL},
        {"opost", &t->c_oflag, OPOST}, {"onlcr", &t->c_oflag, ONLCR},
    };
    for (Item& it : items) {
      if (it.name != name) {
        continue;
      }
      if (on) {
        *it.word |= it.bit;
      } else {
        *it.word &= ~it.bit;
      }
      return true;
    }
    return false;
  }
};

}  // namespace

int main(int argc, char** argv) { return Stty{}.run(argc, argv); }
