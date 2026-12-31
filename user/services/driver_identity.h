#pragma once

#include "etc/driver_ids.h"

#include <grp.h>
#include <sys/prctl.h>
#include <unistd.h>

namespace daveos::service {

// The binding supplies the device authority. Never start a driver with
// inherited groups or fall back to root for an unassigned binding.
[[nodiscard]] inline bool drop_driver_privileges(unsigned binding) {
  const unsigned id = driver_id(binding);
  return id != 0 && setgroups(0, nullptr) == 0 && setgid(id) == 0 &&
         setuid(id) == 0 && prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) == 0;
}

}  // namespace daveos::service
