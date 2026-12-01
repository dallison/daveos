/*
 * /bin/init — pid 1. Starts AdAstra (stagezero, capcom, flight_director)
 * then reaps children. FlightDirector autostarts subsystems from /etc/flight
 * (network, telnetd, getty, …).
 */
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>

namespace {

void console_stdio() {
  int fd = open("/dev/console", O_RDWR);
  if (fd < 0) {
    return;
  }
  (void)dup2(fd, STDIN_FILENO);
  (void)dup2(fd, STDOUT_FILENO);
  (void)dup2(fd, STDERR_FILENO);
  if (fd > STDERR_FILENO) {
    close(fd);
  }
}

pid_t spawn(const char* path, char* const argv[]) {
  pid_t pid = fork();
  if (pid < 0) {
    std::printf("init: fork failed for %s\n", path);
    return -1;
  }
  if (pid == 0) {
    execv(path, argv);
    std::printf("init: exec %s failed\n", path);
    _exit(127);
  }
  return pid;
}

}  // namespace

int main() {
  (void)signal(SIGINT, SIG_IGN);
  (void)signal(SIGQUIT, SIG_IGN);
  (void)signal(SIGTSTP, SIG_IGN);
  (void)signal(SIGPIPE, SIG_IGN);

  console_stdio();
  (void)mkdir("/tmp", 0755);
  (void)mkdir("/run", 0755);
  (void)mkdir("/var", 0755);
  (void)mkdir("/var/log", 0755);

  std::printf("init: starting AdAstra (stagezero → capcom → flight_director)\n");

  char* stagezero_argv[] = {
      const_cast<char*>("/bin/stagezero"),
      const_cast<char*>("--port=6522"),
      const_cast<char*>("--logdir=/var/log"),
      const_cast<char*>("--log_level=info"),
      nullptr,
  };
  std::printf("init: exec /bin/stagezero...\n");
  if (spawn("/bin/stagezero", stagezero_argv) < 0) {
    return 1;
  }
  std::printf("init: stagezero forked; waiting for listen\n");
  /* Large ELF exec (read+map+ld) can take several seconds; avoid overlapping
   * execs that each buffer ~30 MiB on the kernel heap. */
  sleep(5);

  char* capcom_argv[] = {
      const_cast<char*>("/bin/capcom"),
      const_cast<char*>("--port=6523"),
      const_cast<char*>("--local_stagezero_port=6522"),
      const_cast<char*>("--log_level=info"),
      nullptr,
  };
  std::printf("init: exec /bin/capcom...\n");
  if (spawn("/bin/capcom", capcom_argv) < 0) {
    return 1;
  }
  std::printf("init: capcom forked; waiting\n");
  sleep(5);

  char* flight_argv[] = {
      const_cast<char*>("/bin/flight_director"),
      const_cast<char*>("--port=6524"),
      const_cast<char*>("--capcom_port=6523"),
      const_cast<char*>("--capcom_address=127.0.0.1"),
      const_cast<char*>("--config_root_dir=/etc/flight"),
      const_cast<char*>("--log_level=info"),
      nullptr,
  };
  std::printf("init: exec /bin/flight_director...\n");
  if (spawn("/bin/flight_director", flight_argv) < 0) {
    return 1;
  }
  std::printf("init: flight_director forked; reaping\n");

  /* Pid 1: reap orphans forever. Autostarted getty is restarted by Capcom. */
  for (;;) {
    int status = 0;
    pid_t pid = waitpid(-1, &status, 0);
    if (pid < 0) {
      sleep(1);
    }
  }
}
