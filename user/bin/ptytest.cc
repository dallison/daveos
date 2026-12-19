/*
 * /bin/ptytest — self-check for the pseudo terminal driver.
 *
 *   ptytest
 *
 * Opens /dev/ptmx and its slave, then checks: slave naming, canonical echo
 * and line delivery (ICRNL, ECHO, VERASE), output processing (ONLCR), raw
 * mode, VMIN/VTIME, window size, FIONREAD, a control-character signal to the
 * foreground group (VINTR delivers SIGINT), end of file after the master
 * closes, and that a pipe is not a terminal. Prints one line per check and
 * exits 0 only if every check passed.
 */
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

int g_failures = 0;
volatile sig_atomic_t g_sig_hits = 0;

void on_test_sig(int) { g_sig_hits = g_sig_hits + 1; }

void check(bool ok, const char* what) {
  std::printf("ptytest: %s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) {
    g_failures++;
  }
}

/* True if |fd| has data ready now (no blocking). */
bool readable_now(int fd) {
  pollfd p{fd, POLLIN, 0};
  return poll(&p, 1, 0) == 1 && (p.revents & POLLIN) != 0;
}

/* Take every byte already waiting on |fd|. Writes to the pty are processed
 * synchronously, so echo and output are already there; this never blocks, so
 * a wrong byte count shows up as a failed check instead of a hang. */
std::string take(int fd) {
  std::string got;
  char buf[256];
  while (readable_now(fd)) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n <= 0) {
      break;
    }
    got.append(buf, static_cast<size_t>(n));
  }
  return got;
}

bool write_all(int fd, const char* s, size_t n) {
  return write(fd, s, n) == static_cast<ssize_t>(n);
}

}  // namespace

int main() {
  int master = posix_openpt(O_RDWR | O_NOCTTY);
  check(master >= 0, "posix_openpt(/dev/ptmx)");
  if (master < 0) {
    return 1;
  }
  check(grantpt(master) == 0 && unlockpt(master) == 0, "grantpt and unlockpt");
  const char* name = ptsname(master);
  check(name != nullptr && std::strncmp(name, "/dev/pts/", 9) == 0,
        "ptsname names /dev/pts/N");
  int slave = open(name, O_RDWR | O_NOCTTY);
  check(slave >= 0, "open the slave");
  if (slave < 0) {
    return 1;
  }
  const char* tname = ttyname(slave);
  check(tname != nullptr && std::strcmp(tname, name) == 0,
        "ttyname of the slave matches ptsname");

  termios t{};
  check(tcgetattr(slave, &t) == 0 && (t.c_lflag & ICANON) != 0 &&
            (t.c_lflag & ECHO) != 0,
        "default termios is canonical with echo");

  /* Canonical input: CR becomes NL, the line is echoed with CR LF, and the
   * slave sees the whole line once it is complete. */
  check(write_all(master, "hi\r", 3), "master writes a line");
  std::string echo = take(master);
  check(echo == "hi\r\n", "echo of the line is CR LF terminated");
  std::string line = take(slave);
  check(line == "hi\n", "slave reads the completed line");

  /* VERASE (DEL) removes the character before it. */
  check(write_all(master, "ab\177c\n", 5), "master writes a line with erase");
  std::string erased = take(slave);
  check(erased == "ac\n", "erase removes the character before DEL");
  (void)take(master); /* drain the echo: a BS SP BS c CR LF */

  /* Output processing: a newline from the slave reaches the master as CR LF. */
  check(write_all(slave, "out\n", 4), "slave writes output");
  check(take(master) == "out\r\n", "ONLCR expands the output newline");

  /* A partial canonical line is not visible to the slave yet. */
  check(write_all(master, "par", 3), "master writes a partial line");
  check(!readable_now(slave), "slave sees nothing before the newline");
  check(write_all(master, "tial\n", 5), "master completes the line");
  check(take(slave) == "partial\n", "slave reads the full line");
  (void)take(master);

  /* Raw mode: bytes are available to the slave without a newline. */
  cfmakeraw(&t);
  check(tcsetattr(slave, TCSANOW, &t) == 0, "tcsetattr raw");
  check(write_all(master, "xy", 2), "master writes raw bytes");
  check(take(slave) == "xy", "raw slave read needs no newline");
  check(!readable_now(master), "raw mode does not echo");
  check(tcgetattr(slave, &t) == 0 && (t.c_lflag & ICANON) == 0,
        "tcgetattr reports the raw mode");

  /* Window size is kept by the pair and visible from either end. */
  winsize ws{};
  ws.ws_row = 30;
  ws.ws_col = 100;
  check(ioctl(slave, TIOCSWINSZ, &ws) == 0, "TIOCSWINSZ on the slave");
  winsize got{};
  check(ioctl(master, TIOCGWINSZ, &got) == 0 && got.ws_row == 30 &&
            got.ws_col == 100,
        "TIOCGWINSZ on the master sees the new size");

  /* FIONREAD counts the bytes waiting for the slave. */
  check(write_all(master, "abc", 3), "master writes three bytes");
  int avail = -1;
  check(ioctl(slave, FIONREAD, &avail) == 0 && avail == 3,
        "FIONREAD reports three bytes");
  (void)take(slave);

  /* A pipe is not a terminal. */
  int fds[2];
  check(pipe(fds) == 0 && tcgetattr(fds[0], &t) != 0 && errno == ENOTTY,
        "tcgetattr on a pipe fails with ENOTTY");
  close(fds[0]);
  close(fds[1]);

  /* Control-character signal: the child is the session leader and the
   * foreground group, so ^C (VINTR) interrupts its blocked read. */
  int ready[2];
  (void)pipe(ready);
  pid_t child = fork();
  if (child == 0) {
    close(ready[0]);
    close(master);
    if (setsid() < 0) {
      _exit(2);
    }
    int cs = open(name, O_RDWR | O_NOCTTY);
    if (cs < 0 || ioctl(cs, TIOCSCTTY, 0) != 0) {
      _exit(3);
    }
    termios ct{};
    if (tcgetattr(cs, &ct) == 0) {
      ct.c_lflag |= ISIG | ICANON;
      (void)tcsetattr(cs, TCSANOW, &ct);
    }
    (void)write(ready[1], "r", 1);
    close(ready[1]);
    char b[8];
    (void)read(cs, b, sizeof(b));
    _exit(0);
  }
  close(ready[1]);
  char r = 0;
  (void)read(ready[0], &r, 1);
  close(ready[0]);
  usleep(20000); /* let child park in PtyEnd::read */
  /* Raw mode turned ISIG off on our slave; the child set its own termios on
   * the same pair, so the pair is canonical with ISIG now. */
  check(write_all(master, "\003", 1), "master sends ^C");
  int status = 0;
  pid_t waited = waitpid(child, &status, 0);
  check(waited == child && WIFSIGNALED(status) && WTERMSIG(status) == 2,
        "^C delivered SIGINT to blocked pty read");
  (void)take(master); /* drain ^C echo */

  /* Caught signal without SA_RESTART on blocked pty read: returns -1/EINTR,
   * leaves user buffer untouched, and detaches waiter for subsequent reads. */
  {
    int rpipe[2];
    (void)pipe(rpipe);
    pid_t c = fork();
    if (c == 0) {
      close(rpipe[0]);
      g_sig_hits = 0;
      struct sigaction sa{};
      sa.sa_handler = on_test_sig;
      sigemptyset(&sa.sa_mask);
      sa.sa_flags = 0;
      if (sigaction(SIGUSR1, &sa, nullptr) != 0) {
        _exit(10);
      }
      (void)write(rpipe[1], "r", 1);
      close(rpipe[1]);
      unsigned char buf[8];
      std::memset(buf, 0x5a, sizeof(buf));
      errno = 0;
      ssize_t n = read(slave, buf, sizeof(buf));
      if (n != -1 || errno != EINTR || g_sig_hits != 1 || buf[0] != 0x5a) {
        _exit(11);
      }
      ssize_t n2 = read(slave, buf, sizeof(buf));
      if (n2 != 3 || std::memcmp(buf, "ok\n", 3) != 0) {
        _exit(12);
      }
      _exit(0);
    }
    close(rpipe[1]);
    char ch = 0;
    (void)read(rpipe[0], &ch, 1);
    close(rpipe[0]);
    usleep(20000);
    kill(c, SIGUSR1);
    usleep(20000);
    (void)write_all(master, "ok\n", 3);
    (void)take(master);
    int st = 0;
    check(waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "EINTR on blocked pty read preserves buf and detaches waiter");
  }

  /* Caught signal WITH SA_RESTART on blocked pty read restarts cleanly. */
  {
    int rpipe[2];
    (void)pipe(rpipe);
    pid_t c = fork();
    if (c == 0) {
      close(rpipe[0]);
      g_sig_hits = 0;
      struct sigaction sa{};
      sa.sa_handler = on_test_sig;
      sigemptyset(&sa.sa_mask);
      sa.sa_flags = SA_RESTART;
      if (sigaction(SIGUSR1, &sa, nullptr) != 0) {
        _exit(10);
      }
      (void)write(rpipe[1], "r", 1);
      close(rpipe[1]);
      char buf[8]{};
      ssize_t n = read(slave, buf, sizeof(buf));
      if (n != 3 || g_sig_hits != 1 || std::memcmp(buf, "go\n", 3) != 0) {
        _exit(11);
      }
      _exit(0);
    }
    close(rpipe[1]);
    char ch = 0;
    (void)read(rpipe[0], &ch, 1);
    close(rpipe[0]);
    usleep(20000);
    kill(c, SIGUSR1);
    usleep(20000);
    (void)write_all(master, "go\n", 3);
    (void)take(master);
    int st = 0;
    check(waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "SA_RESTART restarts blocked pty read with original fd");
  }

  /* Job-control stop (SIGTSTP) detaches blocked pty reader while stopped, and
   * SIGCONT restarts its read transparently (ERESTARTSYS). */
  {
    int rpipe[2];
    (void)pipe(rpipe);
    pid_t c = fork();
    if (c == 0) {
      close(rpipe[0]);
      (void)write(rpipe[1], "r", 1);
      close(rpipe[1]);
      char buf[8]{};
      ssize_t n = read(slave, buf, sizeof(buf));
      if (n != 3 || std::memcmp(buf, "fg\n", 3) != 0) {
        _exit(11);
      }
      _exit(0);
    }
    close(rpipe[1]);
    char ch = 0;
    (void)read(rpipe[0], &ch, 1);
    close(rpipe[0]);
    usleep(20000);
    kill(c, SIGTSTP);
    int st = 0;
    bool stopped = waitpid(c, &st, WUNTRACED) == c && WIFSTOPPED(st);
    /* While c is stopped, slave_read must be free for another reader. */
    (void)write_all(master, "sh\n", 3);
    (void)take(master);
    bool parent_read_ok = (take(slave) == "sh\n");
    kill(c, SIGCONT);
    usleep(20000);
    (void)write_all(master, "fg\n", 3);
    (void)take(master);
    check(stopped && parent_read_ok && waitpid(c, &st, 0) == c &&
              WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "SIGTSTP detaches pty reader and SIGCONT restarts read");
  }

  /* Pipe read EINTR + SA_RESTART, poll EINTR, and waitpid EINTR. */
  {
    int pfd[2];
    int rpipe[2];
    (void)pipe(pfd);
    (void)pipe(rpipe);
    pid_t c = fork();
    if (c == 0) {
      close(pfd[1]);
      close(rpipe[0]);
      g_sig_hits = 0;
      struct sigaction sa{};
      sa.sa_handler = on_test_sig;
      sigemptyset(&sa.sa_mask);
      sa.sa_flags = 0;
      (void)sigaction(SIGUSR1, &sa, nullptr);
      (void)write(rpipe[1], "r", 1);
      unsigned char buf[8];
      std::memset(buf, 0x5a, sizeof(buf));
      errno = 0;
      ssize_t n = read(pfd[0], buf, sizeof(buf));
      if (n != -1 || errno != EINTR || g_sig_hits != 1 || buf[0] != 0x5a) {
        _exit(21);
      }
      ssize_t n2 = read(pfd[0], buf, 2);
      if (n2 != 2 || std::memcmp(buf, "pi", 2) != 0) {
        _exit(22);
      }
      /* Now enable SA_RESTART: pipe read restarts, poll still returns EINTR. */
      sa.sa_flags = SA_RESTART;
      (void)sigaction(SIGUSR1, &sa, nullptr);
      (void)write(rpipe[1], "s", 1);
      ssize_t n3 = read(pfd[0], buf, 2);
      if (n3 != 2 || g_sig_hits != 2 || std::memcmp(buf, "re", 2) != 0) {
        _exit(23);
      }
      (void)write(rpipe[1], "p", 1);
      close(rpipe[1]);
      pollfd p{pfd[0], POLLIN, 0};
      errno = 0;
      int pr = poll(&p, 1, 5000);
      if (pr != -1 || errno != EINTR || g_sig_hits != 3) {
        _exit(24);
      }
      _exit(0);
    }
    close(pfd[0]);
    close(rpipe[1]);
    char step = 0;
    (void)read(rpipe[0], &step, 1);
    usleep(20000);
    kill(c, SIGUSR1);
    usleep(20000);
    (void)write_all(pfd[1], "pi", 2);

    (void)read(rpipe[0], &step, 1);
    usleep(20000);
    kill(c, SIGUSR1);
    usleep(20000);
    (void)write_all(pfd[1], "re", 2);

    (void)read(rpipe[0], &step, 1);
    close(rpipe[0]);
    usleep(20000);
    kill(c, SIGUSR1);

    int st = 0;
    check(waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "pipe read EINTR/SA_RESTART and poll EINTR");
    close(pfd[1]);
  }

  /* Blocked waitpid interrupted by caught signal returns -1/EINTR and detaches
   * wait_thread so a subsequent waitpid reaps the child. */
  {
    g_sig_hits = 0;
    struct sigaction sa{}, old_sa{};
    sa.sa_handler = on_test_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)sigaction(SIGUSR1, &sa, &old_sa);
    pid_t self_pid = getpid();
    pid_t sleeper = fork();
    if (sleeper == 0) {
      usleep(30000);
      kill(self_pid, SIGUSR1);
      usleep(40000);
      _exit(42);
    }
    int st = 0;
    errno = 0;
    pid_t w1 = waitpid(sleeper, &st, 0);
    bool intr_ok = (w1 == -1 && errno == EINTR && g_sig_hits == 1);
    pid_t w2 = waitpid(sleeper, &st, 0);
    (void)sigaction(SIGUSR1, &old_sa, nullptr);
    check(intr_ok && w2 == sleeper && WIFEXITED(st) && WEXITSTATUS(st) == 42,
          "waitpid EINTR detaches waiter and subsequent waitpid reaps");
  }

  /* Non-canonical VMIN/VTIME. cfmakeraw is VMIN 1 VTIME 0. */
  {
    termios raw{};
    check(tcgetattr(slave, &raw) == 0, "tcgetattr before VMIN");
    cfmakeraw(&raw);
    raw.c_cc[VMIN] = 3;
    raw.c_cc[VTIME] = 0;
    check(tcsetattr(slave, TCSANOW, &raw) == 0, "tcsetattr VMIN 3 VTIME 0");
    check(write_all(master, "ab", 2), "master writes two of three bytes");
    check(!readable_now(slave), "poll waits until VMIN bytes are queued");
    check(write_all(master, "c", 1), "master writes the third byte");
    check(take(slave) == "abc", "read returns once VMIN is met");

    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    check(tcsetattr(slave, TCSANOW, &raw) == 0, "tcsetattr VMIN 0 VTIME 0");
    char kept = 0x5a;
    alarm(2);
    ssize_t zero_n = read(slave, &kept, 1);
    alarm(0);
    check(zero_n == 0 && kept == 0x5a,
          "VMIN 0 VTIME 0 returns 0 without consuming the buffer");
    check(write_all(master, "Z", 1), "master writes a byte after the empty read");
    check(take(slave) == "Z", "a queued byte is still returned");

    int fl = fcntl(slave, F_GETFL);
    check(fl >= 0 && fcntl(slave, F_SETFL, fl | O_NONBLOCK) == 0,
          "slave O_NONBLOCK");
    raw.c_cc[VMIN] = 4;
    raw.c_cc[VTIME] = 5;
    check(tcsetattr(slave, TCSANOW, &raw) == 0, "tcsetattr VMIN 4 under O_NONBLOCK");
    check(write_all(master, "x", 1), "master writes one byte under VMIN");
    char nb[4];
    errno = 0;
    ssize_t nb_n = read(slave, nb, sizeof(nb));
    check(nb_n == 1 && nb[0] == 'x', "O_NONBLOCK returns the queued byte");
    errno = 0;
    nb_n = read(slave, nb, sizeof(nb));
    check(nb_n < 0 && errno == EAGAIN, "O_NONBLOCK with no byte is EAGAIN");
    if (fl >= 0) {
      (void)fcntl(slave, F_SETFL, fl);
    }

    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 2;
    check(tcsetattr(slave, TCSANOW, &raw) == 0, "tcsetattr VMIN 0 VTIME 2");
    pid_t timed = fork();
    if (timed == 0) {
      alarm(2);
      char b = 0x5a;
      ssize_t nr = read(slave, &b, 1);
      _exit(nr == 0 && b == 0x5a ? 0 : 1);
    }
    int tst = 0;
    check(timed > 0 && waitpid(timed, &tst, 0) == timed && WIFEXITED(tst) &&
              WEXITSTATUS(tst) == 0,
          "VMIN 0 VTIME 2 returns 0 when nothing arrives");

    raw.c_cc[VMIN] = 2;
    raw.c_cc[VTIME] = 2;
    check(tcsetattr(slave, TCSANOW, &raw) == 0, "tcsetattr VMIN 2 VTIME 2");
    timed = fork();
    if (timed == 0) {
      alarm(2);
      char buf[4];
      ssize_t nr = read(slave, buf, sizeof(buf));
      _exit(nr == 1 && buf[0] == 'Q' ? 0 : 1);
    }
    usleep(30000);
    check(write_all(master, "Q", 1), "one byte starts the inter-byte timer");
    tst = 0;
    check(timed > 0 && waitpid(timed, &tst, 0) == timed && WIFEXITED(tst) &&
              WEXITSTATUS(tst) == 0,
          "VMIN 2 VTIME 2 returns the partial byte");
  }

  /* Closing the master hangs up the slave: buffered input is still read
   * first, then reads end. */
  close(master);
  (void)take(slave);
  char tail[4];
  check(read(slave, tail, sizeof(tail)) == 0, "slave read is EOF after hangup");
  close(slave);

  std::printf("ptytest: %s (%d failure%s)\n", g_failures == 0 ? "PASS" : "FAILED",
              g_failures, g_failures == 1 ? "" : "s");
  return g_failures == 0 ? 0 : 1;
}
