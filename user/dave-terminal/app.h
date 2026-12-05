// SPDX-License-Identifier: Apache-2.0
// davewm client window + pty session poll loop.

#pragma once

#include "result.h"
#include "session.h"
#include "terminal.h"

#include "davewm_client.h"

#include <cstdint>
#include <optional>

namespace dave_terminal {

// davewm::Client is not movable (deleted copy, no move), so App is constructed
// in place via init() rather than returned from a factory.
class App {
 public:
  App() = default;

  [[nodiscard]] Status init();
  // Blocks until the window closes or the pty ends.
  int run();

 private:
  davewm::Client wm_;
  uint32_t wid_ = 0;
  std::optional<Session> session_;
  std::optional<Terminal> term_;
};

}  // namespace dave_terminal
