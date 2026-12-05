// SPDX-License-Identifier: Apache-2.0
// Unix listen socket and connected Phaser clients.

#pragma once

#include "protocol.h"
#include "result.h"
#include "unique_fd.h"
#include "window.h"

#include "proto/davewm.phaser.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace davewm {

struct Client {
  UniqueFd fd;
  bool helloed = false;

  [[nodiscard]] int raw_fd() const { return fd.get(); }
};

class Server {
 public:
  [[nodiscard]] static Result<Server> listen_at(const char* path = kSockPath);

  [[nodiscard]] int listen_fd() const { return listen_.get(); }
  [[nodiscard]] std::vector<Client>& clients() { return clients_; }
  [[nodiscard]] const std::vector<Client>& clients() const { return clients_; }

  // Accept every pending connection (nonblocking listen).
  void accept_pending();

  // Remove client with |fd| and return destroyed window ids for the caller.
  void drop_client(int fd, std::vector<Window>& windows,
                   std::optional<size_t>& focus);

 private:
  UniqueFd listen_;
  std::vector<Client> clients_;
};

// Handle one ClientMessage; may append to |windows| / update |focus|.
void handle_client_message(Client& c, const davewm::phaser::ClientMessage& msg,
                           std::vector<Window>& windows, uint32_t& next_id,
                           std::optional<size_t>& focus, uint32_t screen_w,
                           uint32_t screen_h, bool& need_full_paint,
                           std::vector<uint32_t>& damage_ids);

}  // namespace davewm
