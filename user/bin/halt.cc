/*
 * /sbin/halt — power off the machine (PSCI SYSTEM_OFF; exits QEMU).
 *
 *   halt
 *   poweroff   (argv[0] alias)
 *   reboot     (argv[0] alias → PSCI SYSTEM_RESET)
 *
 * Requires root (euid 0); use `sudo halt` when logged in as a normal user.
 */
#include <davecc_daveos_syscalls.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

namespace {

const char* base_name(const char* path) {
  if (path == nullptr || path[0] == '\0') {
    return "halt";
  }
  const char* slash = std::strrchr(path, '/');
  return slash != nullptr ? slash + 1 : path;
}

}  // namespace

int main(int argc, char** argv) {
  (void)argc;
  const char* name = base_name(argv[0]);
  int cmd = DAVEOS_LINUX_REBOOT_CMD_POWER_OFF;
  if (std::strcmp(name, "reboot") == 0) {
    cmd = DAVEOS_LINUX_REBOOT_CMD_RESTART;
  } else if (std::strcmp(name, "halt") == 0) {
    cmd = DAVEOS_LINUX_REBOOT_CMD_HALT;
  }

  if (geteuid() != 0) {
    std::fprintf(stderr, "%s: must be root (try: sudo %s)\n", name, name);
    return 1;
  }

  if (reboot(DAVEOS_LINUX_REBOOT_MAGIC1, DAVEOS_LINUX_REBOOT_MAGIC2, cmd) !=
      0) {
    std::perror(name);
    return 1;
  }
  /* Not reached on success. */
  return 1;
}
