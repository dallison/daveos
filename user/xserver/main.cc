// SPDX-License-Identifier: Apache-2.0
// /bin/xserver: X11 server hosted by davewm.

#include "server.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>

namespace {

void on_signal(int) { xserver::request_stop(); }

}  // namespace

int main(int argc, char** argv) {
  bool rootful = false;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-rootful") == 0) {
      rootful = true;
    }
  }
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  signal(SIGPIPE, SIG_IGN);

  auto server = xserver::XServer::create(rootful);
  if (!server) {
    fprintf(stderr, "%s\n", server.error().message.c_str());
    return 1;
  }
  return (*server)->run();
}
