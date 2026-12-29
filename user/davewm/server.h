// SPDX-License-Identifier: Apache-2.0
// Subspace bus between davewm and its windows.

#pragma once

#include "phaser_bus.h"
#include "result.h"
#include "window.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace davewm {

class Server {
 public:
  [[nodiscard]] static Result<Server> open();

  [[nodiscard]] int request_fd() const;

  [[nodiscard]] bool publish(const davewm::phaser::ServerMessage& msg);
  // Report the screen position of the content, excluding the native frame.
  void send_configure(const Window& w);
  void send_focus(uint32_t id, bool focused);

  // Invoke |fn| for each queued client request. The message views the
  // slot, so |fn| must finish with it before returning.
  template <typename Fn>
  void drain_requests(Fn&& fn) {
    if (!open_) {
      return;
    }
    for (;;) {
      auto incoming = requests_.ReadMessage();
      if (!incoming) {
        return;
      }
      if (incoming->length == 0 || incoming->buffer == nullptr) {
        return;
      }
      auto view = davewm::phaser::ClientMessage::CreateReadonly(
          incoming->buffer, incoming->length);
      fn(view);
    }
  }

 private:
  subspace::Client client_;
  subspace::Publisher events_;
  subspace::Publisher requests_anchor_;
  subspace::Subscriber requests_;
  bool open_ = false;
};

[[nodiscard]] std::optional<size_t> visible_focus(const std::vector<Window>& windows);

// One client damage rectangle. A zero width or height means the whole buffer.
struct WindowDamage {
  uint32_t id = 0;
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

void handle_client_message(const davewm::phaser::ClientMessage& msg,
                           std::vector<Window>& windows, uint32_t& next_id,
                           std::optional<size_t>& focus, uint32_t screen_w,
                           uint32_t screen_h, bool& need_full_paint,
                           std::vector<WindowDamage>& damage, Server& bus);

}  // namespace davewm
