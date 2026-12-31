// SPDX-License-Identifier: Apache-2.0
// /bin/davewm entry: signals + compositor run loop.

#include "adastra_notify.h"
#include "compositor.h"
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>

namespace {

std::atomic<bool> g_spawn_req{false};
std::atomic<bool> g_inject_keys{false};

void on_sigusr1(int) { g_spawn_req.store(true); }
void on_sigusr2(int) { g_inject_keys.store(true); }

}  // namespace

int main() {
  signal(SIGUSR1, on_sigusr1);
  signal(SIGUSR2, on_sigusr2);

  /* QEMU serial boots autostart davewm with no framebuffer. Stay up so
   * Capcom does not treat the missing device as a crash. */
  if (access("/dev/fb0", F_OK) != 0) {
    if (errno != ENOENT) {
      davewm::log_fmt("davewm: access /dev/fb0 failed: errno {}", errno);
      return 1;
    }
    davewm::log_line("davewm: no /dev/fb0; waiting");
    adastra_notify_ready();
    for (;;) {
      pause();
    }
  }

  auto comp = davewm::Compositor::create();
  if (!comp) {
    davewm::log_fmt("davewm: init failed: {}", comp.error().message);
    return 1;
  }
  comp->run(g_spawn_req, g_inject_keys);
  return 1;
}
