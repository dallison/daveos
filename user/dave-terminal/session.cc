// SPDX-License-Identifier: Apache-2.0

#include "session.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <cstdlib>

namespace dave_terminal {

bool write_all(int fd, const char* buf, size_t n) {
  while (n > 0) {
    ssize_t w = ::write(fd, buf, n);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    buf += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

bool write_all(int fd, std::string_view s) {
  return write_all(fd, s.data(), s.size());
}

Result<Session> Session::start_getty(int cols, int rows) {
  UniqueFd master(::posix_openpt(O_RDWR | O_NOCTTY));
  char slave_name[32];
  if (!master || ::grantpt(master.get()) < 0 ||
      ::unlockpt(master.get()) < 0 ||
      ::ptsname_r(master.get(), slave_name, sizeof(slave_name)) != 0) {
    return fail("pty setup failed");
  }
  winsize ws{};
  ws.ws_col = static_cast<unsigned short>(cols);
  ws.ws_row = static_cast<unsigned short>(rows);
  (void)::ioctl(master.get(), TIOCSWINSZ, &ws);

  // Byte-at-a-time for login/sh (they echo themselves), but keep ISIG so
  // ^C/^\/^Z become signals for the foreground process group. cfmakeraw
  // would clear ISIG and deliver ^C as a literal byte. Configure through
  // the master — opening and closing the slave here would mark the pair
  // hung-up, so the master would read EOF before getty ever attaches.
  termios t{};
  if (::tcgetattr(master.get(), &t) == 0) {
    t.c_lflag &= static_cast<tcflag_t>(
        ~(ECHO | ECHOCTL | ECHONL | ICANON | IEXTEN));
    t.c_lflag |= ISIG;
    t.c_oflag |= OPOST | ONLCR;
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    (void)::tcsetattr(master.get(), TCSANOW, &t);
  }

  pid_t pid = ::fork();
  if (pid < 0) {
    return fail_errno("fork");
  }
  if (pid == 0) {
    master.reset();
    ::setenv("TERM", "ansi", 1);
    char* argv[] = {const_cast<char*>("/sbin/getty"), slave_name, nullptr};
    ::execv(argv[0], argv);
    _exit(127);
  }

  Session s;
  s.master_ = std::move(master);
  s.child_ = pid;
  return s;
}

Session::Session(Session&& other) noexcept
    : master_(std::move(other.master_)), child_(other.child_) {
  other.child_ = -1;
}

Session& Session::operator=(Session&& other) noexcept {
  if (this != &other) {
    master_.reset();
    if (child_ > 0) {
      int status = 0;
      (void)::waitpid(child_, &status, 0);
    }
    master_ = std::move(other.master_);
    child_ = other.child_;
    other.child_ = -1;
  }
  return *this;
}

Session::~Session() {
  master_.reset();
  if (child_ > 0) {
    int status = 0;
    (void)::waitpid(child_, &status, 0);
    child_ = -1;
  }
}

}  // namespace dave_terminal
