// SPDX-License-Identifier: Apache-2.0

#include "server.h"

#include "log.h"
#include "protocol.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

namespace davewm {

namespace {

void apply_icon(Window& w, uint32_t kind, uint32_t width, uint32_t height,
                std::string_view pixels) {
  w.icon_kind = kind == kIconTerminal ? kIconTerminal : kIconGeneric;
  w.icon_pixels.clear();
  w.icon_w = 0;
  w.icon_h = 0;
  if (width == 0 || height == 0 || width > kMaxIconDim ||
      height > kMaxIconDim) {
    return;
  }
  const size_t need = static_cast<size_t>(width) * static_cast<size_t>(height) *
                      4u;
  if (pixels.size() < need) {
    return;
  }
  w.icon_w = width;
  w.icon_h = height;
  w.icon_pixels.resize(static_cast<size_t>(width) * height);
  std::memcpy(w.icon_pixels.data(), pixels.data(), need);
}

struct Rect {
  int x0 = 0;
  int y0 = 0;
  int x1 = 0;
  int y1 = 0;
};

int64_t rect_overlap_area(const Rect& a, const Rect& b) {
  const int ox = std::min(a.x1, b.x1) - std::max(a.x0, b.x0);
  const int oy = std::min(a.y1, b.y1) - std::max(a.y0, b.y0);
  if (ox <= 0 || oy <= 0) {
    return 0;
  }
  return static_cast<int64_t>(ox) * static_cast<int64_t>(oy);
}

std::pair<int, int> choose_window_position(const std::vector<Window>& windows,
                                           uint32_t screen_w, uint32_t screen_h,
                                           int new_w, int new_h) {
  constexpr int kMarginX = 24;
  constexpr int kMarginTop = kMenuH + 16;
  constexpr int kMarginBot = 16;
  constexpr int kGap = 16;
  constexpr int kCascade = 48;

  const int work_x0 = kMarginX;
  const int work_y0 = kMarginTop;
  const int work_x1 = static_cast<int>(screen_w) - kMarginX;
  const int work_y1 = static_cast<int>(screen_h) - kDockH - kMarginBot;
  const int max_x = std::max(work_x0, work_x1 - new_w);
  const int max_y = std::max(work_y0, work_y1 - new_h);

  std::vector<Rect> obstacles;
  std::vector<std::pair<int, int>> origins;
  for (const Window& e : windows) {
    if (e.minimized || e.popup) {
      continue;
    }
    obstacles.push_back(
        {e.x, e.y, e.x + static_cast<int>(e.w), e.y + e.outer_h()});
    origins.push_back({e.x, e.y});
  }
  if (obstacles.empty()) {
    return {work_x0, work_y0};
  }

  std::vector<int> xs = {work_x0, max_x};
  std::vector<int> ys = {work_y0, max_y};
  auto push_x = [&](int v) {
    if (v >= work_x0 && v <= max_x) {
      xs.push_back(v);
    }
  };
  auto push_y = [&](int v) {
    if (v >= work_y0 && v <= max_y) {
      ys.push_back(v);
    }
  };
  for (const Rect& r : obstacles) {
    push_x(r.x1 + kGap);
    push_x(r.x1);
    push_x(r.x0 - kGap - new_w);
    push_x(r.x0 - new_w);
    push_x(r.x0);
    push_y(r.y1 + kGap);
    push_y(r.y1);
    push_y(r.y0 - kGap - new_h);
    push_y(r.y0 - new_h);
    push_y(r.y0);
  }
  std::sort(xs.begin(), xs.end());
  xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
  std::sort(ys.begin(), ys.end());
  ys.erase(std::unique(ys.begin(), ys.end()), ys.end());

  auto overlap_of = [&](int x, int y, int pad) -> int64_t {
    const Rect cand{x - pad, y - pad, x + new_w + pad, y + new_h + pad};
    int64_t total = 0;
    for (const Rect& r : obstacles) {
      total += rect_overlap_area(cand, r);
    }
    return total;
  };
  auto same_origin = [&](int x, int y) -> bool {
    for (const auto& o : origins) {
      if (o.first == x && o.second == y) {
        return true;
      }
    }
    return false;
  };

  // Phase 1: find an empty part of the screen (zero overlap). Prefer a
  // position that also keeps a clean kGap margin from neighbors, ordered
  // top-to-bottom, left-to-right.
  bool found_empty = false;
  bool empty_has_gap = false;
  int best_x = work_x0;
  int best_y = work_y0;
  for (int cy : ys) {
    for (int cx : xs) {
      if (overlap_of(cx, cy, 0) != 0) {
        continue;
      }
      const bool has_gap = (overlap_of(cx, cy, kGap / 2) == 0);
      if (!found_empty || (has_gap && !empty_has_gap)) {
        found_empty = true;
        empty_has_gap = has_gap;
        best_x = cx;
        best_y = cy;
        if (empty_has_gap) {
          return {best_x, best_y};
        }
      }
    }
  }
  if (found_empty) {
    return {best_x, best_y};
  }

  // Phase 2: no empty spot fits. Pick the position with minimum overlap while
  // avoiding landing on the exact same top-left corner as an existing window.
  int64_t min_overlap = std::numeric_limits<int64_t>::max();
  auto consider = [&](int cx, int cy) {
    if (cx < work_x0 || cx > max_x || cy < work_y0 || cy > max_y) {
      return;
    }
    if (same_origin(cx, cy)) {
      return;
    }
    const int64_t ov = overlap_of(cx, cy, 0);
    if (ov < min_overlap) {
      min_overlap = ov;
      best_x = cx;
      best_y = cy;
    }
  };

  for (int cy : ys) {
    for (int cx : xs) {
      consider(cx, cy);
    }
  }
  // Also include cascade steps from the newest visible window so a full-screen
  // obstacle still gets a clean offset titlebar.
  int cx = origins.back().first;
  int cy = origins.back().second;
  for (int tries = 0; tries < 16; tries++) {
    cx += kCascade;
    cy += kCascade;
    if (cx > max_x) {
      cx = work_x0 + ((cx - work_x0) % std::max(1, max_x - work_x0 + 1));
    }
    if (cy > max_y) {
      cy = work_y0 + ((cy - work_y0) % std::max(1, max_y - work_y0 + 1));
    }
    consider(cx, cy);
  }
  return {best_x, best_y};
}

}  // namespace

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

void Server::send_configure(const Window& w) {
  davewm::phaser::ServerMessage msg;
  auto* cfg = msg.mutable_configure();
  cfg->set_id(w.id);
  cfg->set_x(w.x);
  cfg->set_y(w.y + w.title_h());
  cfg->set_width(w.w);
  cfg->set_height(w.h);
  (void)publish(msg);
}

void Server::send_focus(uint32_t id, bool focused) {
  davewm::phaser::ServerMessage msg;
  auto* f = msg.mutable_focus();
  f->set_window_id(id);
  f->set_focused(focused);
  (void)publish(msg);
}

std::optional<size_t> visible_focus(const std::vector<Window>& windows) {
  for (size_t i = windows.size(); i > 0; --i) {
    if (!windows[i - 1].minimized && !windows[i - 1].popup) {
      return i - 1;
    }
  }
  return std::nullopt;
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
    w.popup = cw.popup();
    w.undecorated = cw.undecorated() || cw.popup();
    apply_icon(w, cw.icon_kind(), 0, 0, {});
    if (cw.x() >= 0 && cw.y() >= 0) {
      w.x = cw.x();
      w.y = cw.y();
    } else {
      const auto [px, py] = choose_window_position(
          windows, screen_w, screen_h, static_cast<int>(w.w), w.outer_h());
      w.x = px;
      w.y = py;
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
    log_fmt("davewm: window {} placed at {},{} {}x{}", w.id, w.x, w.y, w.w,
            w.outer_h());
    windows.push_back(std::move(w));
    size_t placed = windows.size() - 1;
    if (!windows.back().popup) {
      if (focus) {
        bus.send_focus(windows[*focus].id, false);
      }
      while (placed > 0 && windows[placed - 1].popup) {
        std::swap(windows[placed], windows[placed - 1]);
        --placed;
      }
      focus = placed;
    }
    davewm::phaser::ServerMessage reply;
    auto* id = reply.mutable_window_id();
    id->set_id(next_id - 1);
    id->set_client_id(cw.client_id());
    (void)bus.publish(reply);
    bus.send_configure(windows[placed]);
    if (!windows[placed].popup) {
      bus.send_focus(windows[placed].id, true);
    }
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
          focus = visible_focus(windows);
          if (focus) {
            bus.send_focus(windows[*focus].id, true);
          }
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
  if (msg.has_set_icon()) {
    const auto& si = msg.set_icon();
    for (Window& w : windows) {
      if (w.id != si.id()) {
        continue;
      }
      apply_icon(w, si.icon_kind(), si.width(), si.height(), si.pixels());
      need_full_paint = true;
      break;
    }
    return;
  }
  (void)damage;
}

}  // namespace davewm
