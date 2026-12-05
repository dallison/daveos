// SPDX-License-Identifier: Apache-2.0
// /bin/dave-terminal: a text terminal as a davewm client window.

#include "app.h"
#include "log.h"

int main() {
  dave_terminal::App app;
  if (auto st = app.init(); !st) {
    dave_terminal::log_fmt("dave-terminal: {}", st.error().message);
    return 1;
  }
  return app.run();
}
