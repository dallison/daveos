// SPDX-License-Identifier: Apache-2.0

#include "session.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/ioctl.h>

#ifndef TIOCFOCUS
#define TIOCFOCUS 0x5422
#endif
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <string>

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

Result<Session> Session::start_login_session(int cols, int rows,
                                             std::string_view user) {
  if (user.empty()) {
    return fail("missing DAVEWM_USER");
  }
  UniqueFd master(::posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK));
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

  // Byte-at-a-time for the shell (it echoes itself), but keep ISIG so
  // ^C/^\/^Z become signals. Configure through the master — do not open the
  // slave here or the pair is marked hung-up before login attaches.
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

  std::string user_str(user);
  pid_t pid = ::fork();
  if (pid < 0) {
    return fail_errno("fork");
  }
  if (pid == 0) {
    master.reset();
    if (::setsid() < 0) {
      _exit(127);
    }
    int slave = ::open(slave_name, O_RDWR);
    if (slave < 0) {
      _exit(127);
    }
    if (::dup2(slave, STDIN_FILENO) < 0 || ::dup2(slave, STDOUT_FILENO) < 0 ||
        ::dup2(slave, STDERR_FILENO) < 0) {
      _exit(127);
    }
    if (slave > STDERR_FILENO) {
      ::close(slave);
    }
    (void)::ioctl(STDIN_FILENO, TIOCSCTTY, 0);
    ::setenv("TERM", "xterm-256color", 1);
    char* argv[] = {const_cast<char*>("/sbin/login"),
                    const_cast<char*>("-f"),
                    const_cast<char*>(user_str.c_str()), nullptr};
    ::execv(argv[0], argv);
    _exit(127);
  }

  Session s;
  s.master_ = std::move(master);
  s.child_ = pid;
  return s;
}

bool Session::set_winsize(int cols, int rows) {
  if (!master_ || cols < 1 || rows < 1) {
    return false;
  }
  winsize ws{};
  ws.ws_col = static_cast<unsigned short>(cols);
  ws.ws_row = static_cast<unsigned short>(rows);
  return ::ioctl(master_.get(), TIOCSWINSZ, &ws) == 0;
}

bool Session::set_keyboard_focus(bool focused) {
  if (!master_) {
    return false;
  }
  return ::ioctl(master_.get(), TIOCFOCUS, focused ? 1 : 0) == 0;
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
