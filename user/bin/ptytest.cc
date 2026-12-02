/*
 * /bin/ptytest — self-check for the pseudo terminal driver.
 *
 *   ptytest
 *
 * Opens /dev/ptmx and its slave, then checks: slave naming, canonical echo
 * and line delivery (ICRNL, ECHO, VERASE), output processing (ONLCR), raw
 * mode, window size, FIONREAD, a control-character signal to the foreground
 * group (VINTR delivers SIGINT), end of file after the master closes, and
 * that a pipe is not a terminal. Prints one line per check and exits 0 only
 * if every check passed.
 */
#include <fcntl.h>
#include <poll.h>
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
    char b[8];
    (void)read(cs, b, sizeof(b));
    /* The SIGINT from ^C takes its default action (terminate) at the next
     * return to user mode. Sleep here so that happens before a clean exit. */
    sleep(1);
    _exit(0);
  }
  close(ready[1]);
  char r = 0;
  (void)read(ready[0], &r, 1);
  close(ready[0]);
  /* Raw mode turned ISIG off on our slave; the child set its own termios on
   * the same pair, so the pair is canonical with ISIG now. */
  check(write_all(master, "\003", 1), "master sends ^C");
  int status = 0;
  pid_t waited = waitpid(child, &status, 0);
  check(waited == child && WIFSIGNALED(status) && WTERMSIG(status) == 2,
        "^C delivered SIGINT to the foreground group");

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
