#pragma once

/* Supervisor side of kernel/abi/service_protocol.h. */

#include "service_protocol.h"

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace daveos::service {

/* Where a driver finds its endpoint. */
constexpr int kEndpointFd = 3;

/* DaveOS's raw syscall() returns -errno and leaves errno alone. */
inline int fd_result(long rc) {
  if (rc < 0) {
    errno = static_cast<int>(-rc);
    return -1;
  }
  return static_cast<int>(rc);
}

/* Reserve a device class. Returns the binding fd, or -1 with errno set. */
inline int bind(uint32_t service_class,
                uint32_t transport = DAVEOS_SERVICE_TRANSPORT_DEFAULT) {
  return fd_result(syscall(DAVEOS_SYS_SERVICE_BIND,
                           static_cast<long>(service_class),
                           static_cast<long>(transport)));
}

/* Start a new generation. Returns an endpoint fd, or -1 with errno set. */
inline int make_endpoint(int binding) {
  return fd_result(syscall(
      SYS_ioctl, binding, static_cast<long>(DAVEOS_SERVICE_IOC_ENDPOINT), 0L));
}

/* Names the descriptor AdAstra waits on when a config says notify: true. */
constexpr char kNotifyEnv[] = "STAGEZERO_NOTIFY_FD";

/* Tell AdAstra, if it is waiting, that this driver now serves its class.
 * drvd hands the descriptor to every restart, and AdAstra reads it only
 * once, so a later write may find the pipe closed. */
inline void notify_ready() {
  const char* text = getenv(kNotifyEnv);
  if (text == nullptr) {
    return;
  }
  const int fd = atoi(text);
  if (fd > kEndpointFd) {
    signal(SIGPIPE, SIG_IGN);
    const int64_t value = 1;
    (void)write(fd, &value, sizeof(value));
    close(fd);
  }
  unsetenv(kNotifyEnv);
}

}  // namespace daveos::service
