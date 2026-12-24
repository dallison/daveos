// SPDX-License-Identifier: Apache-2.0

#include "server.h"

#include "log.h"
#include "protocol.h"

#include <algorithm>
#include <utility>

namespace davewm {

Result<Server> Server::open() {
  auto created = subspace::Client::Create("davewm");
  if (!created) {
    return fail("subspace client: {}", created.status().message());
  }
  Server s;
  s.client_ = std::move(*created.value());
  const subspace::PublisherOptions opts = bus_options();
  auto events = s.client_.CreatePublisher(kEventsChannel, opts);
  if (!events) {
    return fail("events channel: {}", events.status().message());
  }
  auto anchor = s.client_.CreatePublisher(kRequestsChannel, opts);
  if (!anchor) {
    return fail("requests channel: {}", anchor.status().message());
  }
  subspace::SubscriberOptions sub_opts;
  sub_opts.SetReliable(true);
  auto requests = s.client_.CreateSubscriber(kRequestsChannel, sub_opts);
  if (!requests) {
    return fail("requests subscriber: {}", requests.status().message());
  }
  s.events_ = std::move(events.value());
  s.requests_anchor_ = std::move(anchor.value());
  s.requests_ = std::move(requests.value());
  s.open_ = true;
  log_line("davewm: subspace bus ready");
  return s;
}

int Server::request_fd() const { return requests_.GetFileDescriptor(); }

bool Server::publish(const davewm::phaser::ServerMessage& msg) {
  if (!open_) {
    return false;
  }
  return publish_native(events_, msg);
}

void handle_client_message(const davewm::phaser::ClientMessage& msg,
                           std::vector<Window>& windows, uint32_t& next_id,
                           std::optional<size_t>& focus, uint32_t screen_w,
                           uint32_t screen_h, bool& need_full_paint,
                           std::vector<WindowDamage>& damage, Server& bus) {
  if (msg.has_hello()) {
    davewm::phaser::ServerMessage reply;
    auto* hr = reply.mutable_hello_reply();
    hr->set_version(kProtoVersion);
    hr->set_screen_width(screen_w);
    hr->set_screen_height(screen_h);
    hr->set_client_id(msg.hello().client_id());
    (void)bus.publish(reply);
    return;
  }

  if (msg.has_create_window()) {
    const auto& cw = msg.create_window();
    Window w;
    w.id = next_id++;
    w.client_id = cw.client_id();
    w.title = std::string(cw.title());
    w.w = cw.width() ? cw.width() : 640;
    w.h = cw.height() ? cw.height() : 400;
    if (cw.x() >= 0 && cw.y() >= 0) {
      w.x = cw.x();
      w.y = cw.y();
    } else {
      constexpr int kCascade = 48;
      const int base_x = 40;
      const int base_y = kMenuH + 24;
      const int max_x = std::max(
          base_x, static_cast<int>(screen_w) - static_cast<int>(w.w) - 24);
      const int max_y = std::max(
          base_y, static_cast<int>(screen_h) - kDockH - kTitleH -
                      static_cast<int>(w.h) - 24);
      int x = base_x;
      int y = base_y;
      if (!windows.empty()) {
        x = windows.back().x + kCascade;
        y = windows.back().y + kCascade;
        if (y > max_y) {
          y = base_y;
        }
        if (x > max_x) {
          x = base_x;
        }
      }
      // Avoid landing directly on top of an existing visible window.
      for (int tries = 0; tries < 16; tries++) {
        bool clash = false;
        for (const Window& existing : windows) {
          if (!existing.minimized && existing.x == x && existing.y == y) {
            clash = true;
            break;
          }
        }
        if (!clash) {
          break;
        }
        x += kCascade;
        y += kCascade;
        if (y > max_y) {
          y = base_y;
        }
        if (x > max_x) {
          x = base_x;
        }
      }
      w.x = x;
      w.y = y;
    }
    w.saved_x = w.x;
    w.saved_y = w.y;
    w.saved_w = w.w;
    w.saved_h = w.h;
    if (cw.fullscreen()) {
      w.fullscreen = true;
      w.x = 0;
      w.y = 0;
      w.w = screen_w;
      w.h = screen_h;
    }
    w.popup = cw.popup();
    w.undecorated = cw.undecorated() || cw.popup();
    windows.push_back(std::move(w));
    if (!windows.back().popup) {
      size_t i = windows.size() - 1;
      while (i > 0 && windows[i - 1].popup) {
        std::swap(windows[i], windows[i - 1]);
        --i;
      }
    }
    focus = windows.size() - 1;
    if (!windows.back().popup) {
      for (size_t i = 0; i < windows.size(); i++) {
        if (!windows[i].popup && windows[i].id == next_id - 1) {
          focus = i;
          break;
        }
      }
    }
    davewm::phaser::ServerMessage reply;
    auto* id = reply.mutable_window_id();
    id->set_id(next_id - 1);
    id->set_client_id(cw.client_id());
    (void)bus.publish(reply);
    need_full_paint = true;
    return;
  }
  if (msg.has_destroy_window()) {
    const uint32_t id = msg.destroy_window().id();
    for (size_t i = 0; i < windows.size(); i++) {
      if (windows[i].id == id) {
        davewm::phaser::ServerMessage close_msg;
        close_msg.mutable_close()->set_window_id(id);
        (void)bus.publish(close_msg);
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
      if (!w.map_buffer(std::string(sb.shm_path()), sb.width(), sb.height(),
                        sb.stride())) {
        log_fmt("davewm: map_buffer failed id={} path={}", w.id,
                sb.shm_path());
      }
      if (!w.fullscreen && sb.width() > 0 && sb.height() > 0) {
        w.w = sb.width();
        w.h = sb.height();
      }
      need_full_paint = true;
      break;
    }
    return;
  }
  if (msg.has_configure()) {
    const auto& cfg = msg.configure();
    for (Window& w : windows) {
      if (w.id != cfg.id()) {
        continue;
      }
      if (cfg.fullscreen()) {
        if (!w.fullscreen) {
          w.saved_x = w.x;
          w.saved_y = w.y;
          w.saved_w = w.w;
          w.saved_h = w.h;
        }
        w.fullscreen = true;
        w.x = 0;
        w.y = 0;
        w.w = screen_w;
        w.h = screen_h;
      } else if (w.fullscreen) {
        w.fullscreen = false;
        w.x = w.saved_x;
        w.y = w.saved_y;
        w.w = w.saved_w ? w.saved_w : w.w;
        w.h = w.saved_h ? w.saved_h : w.h;
      } else {
        if (cfg.width() > 0) {
          w.w = cfg.width();
        }
        if (cfg.height() > 0) {
          w.h = cfg.height();
        }
        if (cfg.x() >= 0 && cfg.y() >= 0) {
          w.x = cfg.x();
          w.y = cfg.y();
        }
      }
      davewm::phaser::ServerMessage reply;
      auto* r = reply.mutable_resized();
      r->set_window_id(w.id);
      r->set_width(w.w);
      r->set_height(w.h);
      (void)bus.publish(reply);
      need_full_paint = true;
      break;
    }
    return;
  }
  (void)damage;
}

}  // namespace davewm
