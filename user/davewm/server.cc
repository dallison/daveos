// SPDX-License-Identifier: Apache-2.0

#include "server.h"

#include "log.h"
#include "protocol.h"

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>

namespace davewm {

Result<Server> Server::listen_at(const char* path) {
  (void)mkdir("/run", 0755);
  (void)unlink(path);
  UniqueFd fd(::socket(AF_UNIX, SOCK_STREAM, 0));
  if (!fd) {
    return fail_errno("socket");
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
  if (bind(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      listen(fd.get(), 32) != 0) {
    return fail_errno("bind/listen");
  }
  (void)fcntl(fd.get(), F_SETFL, O_NONBLOCK);
  (void)fcntl(fd.get(), F_SETFD, FD_CLOEXEC);
  Server s;
  s.listen_ = std::move(fd);
  return s;
}

void Server::accept_pending() {
  for (;;) {
    int cfd = accept(listen_.get(), nullptr, nullptr);
    if (cfd < 0) {
      break;
    }
    (void)fcntl(cfd, F_SETFD, FD_CLOEXEC);
    clients_.push_back(Client{UniqueFd(cfd), false});
    log_fmt("davewm: accept client fd={}", cfd);
  }
}

void Server::drop_client(int fd, std::vector<Window>& windows,
                         std::optional<size_t>& focus) {
  for (int i = static_cast<int>(windows.size()) - 1; i >= 0; i--) {
    if (windows[static_cast<size_t>(i)].client_fd == fd) {
      windows.erase(windows.begin() + i);
      if (focus && *focus == static_cast<size_t>(i)) {
        focus = windows.empty()
                    ? std::nullopt
                    : std::optional<size_t>(windows.size() - 1);
      } else if (focus && *focus > static_cast<size_t>(i)) {
        --*focus;
      }
    }
  }
  for (size_t i = 0; i < clients_.size(); i++) {
    if (clients_[i].raw_fd() == fd) {
      clients_.erase(clients_.begin() + static_cast<long>(i));
      break;
    }
  }
}

void handle_client_message(Client& c, const davewm::phaser::ClientMessage& msg,
                           std::vector<Window>& windows, uint32_t& next_id,
                           std::optional<size_t>& focus, uint32_t screen_w,
                           uint32_t screen_h, bool& need_full_paint,
                           std::vector<uint32_t>& damage_ids) {
  if (msg.has_hello()) {
    davewm::phaser::ServerMessage reply;
    auto* hr = reply.mutable_hello_reply();
    hr->set_version(kProtoVersion);
    hr->set_screen_width(screen_w);
    hr->set_screen_height(screen_h);
    (void)send_frame(c.raw_fd(), reply);
    c.helloed = true;
    return;
  }
  if (!c.helloed) {
    return;
  }

  if (msg.has_create_window()) {
    const auto& cw = msg.create_window();
    Window w;
    w.id = next_id++;
    w.client_fd = c.raw_fd();
    w.title = std::string(cw.title());
    w.w = cw.width() ? cw.width() : 640;
    w.h = cw.height() ? cw.height() : 400;
    w.x = cw.x() >= 0 ? cw.x() : 40 + static_cast<int>(w.id % 8) * 24;
    w.y = cw.y() >= 0 ? cw.y() : kMenuH + 20 + static_cast<int>(w.id % 8) * 24;
    windows.push_back(std::move(w));
    focus = windows.size() - 1;
    davewm::phaser::ServerMessage reply;
    reply.mutable_window_id()->set_id(windows.back().id);
    (void)send_frame(c.raw_fd(), reply);
    need_full_paint = true;
    return;
  }
  if (msg.has_destroy_window()) {
    const uint32_t id = msg.destroy_window().id();
    for (size_t i = 0; i < windows.size(); i++) {
      if (windows[i].id == id) {
        davewm::phaser::ServerMessage close_msg;
        close_msg.mutable_close()->set_window_id(id);
        (void)send_frame(windows[i].client_fd, close_msg);
        windows.erase(windows.begin() + static_cast<long>(i));
        if (focus && *focus == i) {
          focus = windows.empty()
                      ? std::nullopt
                      : std::optional<size_t>(windows.size() - 1);
        } else if (focus && *focus > i) {
          --*focus;
        }
        need_full_paint = true;
        break;
      }
    }
    return;
  }
  if (msg.has_set_buffer()) {
    const auto& sb = msg.set_buffer();
    for (Window& w : windows) {
      if (w.id != sb.id()) {
        continue;
      }
      (void)w.map_buffer(std::string(sb.shm_path()), sb.width(), sb.height(),
                         sb.stride());
      break;
    }
    return;
  }
  if (msg.has_damage()) {
    damage_ids.push_back(msg.damage().id());
  }
}

}  // namespace davewm
