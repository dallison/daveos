// SPDX-License-Identifier: Apache-2.0

#include "log.h"

#include <fcntl.h>
#include <unistd.h>

namespace dave_terminal {

void log_line(std::string_view s) {
  int fd = open("/tmp/dave-terminal.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (fd >= 0) {
    (void)write(fd, s.data(), s.size());
    (void)write(fd, "\n", 1);
    close(fd);
  }
  (void)write(STDERR_FILENO, s.data(), s.size());
  (void)write(STDERR_FILENO, "\n", 1);
}

}  // namespace dave_terminal
