// SPDX-License-Identifier: Apache-2.0
// Rootless/rootful X11 server that presents through davewm.

#pragma once

#include "davewm_client.h"
#include "types.h"
#include "unique_fd.h"

#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace xserver {

struct Error {
  std::string message;
};

template <class T>
using Result = std::expected<T, Error>;

void request_stop();

class XServer {
 public:
  [[nodiscard]] static Result<std::unique_ptr<XServer>> create(bool rootful);

  XServer(const XServer&) = delete;
  XServer& operator=(const XServer&) = delete;

  // Runs until SIGINT/SIGTERM or a fatal poll error.
  int run();

 private:
  explicit XServer(bool rootful);

  [[nodiscard]] bool init();
  void seed_atoms();
  [[nodiscard]] uint32_t intern_atom(const std::string& name, bool only_if_exists);
  [[nodiscard]] const char* atom_name(uint32_t atom) const;

  [[nodiscard]] Window* window(uint32_t id);
  [[nodiscard]] const Window* window(uint32_t id) const;
  [[nodiscard]] Surface* drawable(uint32_t id);
  [[nodiscard]] Window* top_level_of(uint32_t id);
  [[nodiscard]] Window* window_from_davewm(uint32_t id);
  [[nodiscard]] Client* client_for_window(uint32_t wid);
  [[nodiscard]] Client* client_by_idbase(uint32_t id);

  void send_event(Client* c, const uint8_t ev[32]);
  void send_reply(Client* c, std::vector<uint8_t> body);
  void send_error(Client* c, uint8_t code, uint32_t bad, uint8_t opcode);
  void send_expose(Window* w);
  void send_map_notify(Window* w);
  void send_configure_notify(Window* w);
  void send_key(Window* w, uint32_t hid, uint32_t mods, bool pressed);
  void send_button(Window* w, int x, int y, uint32_t button, bool pressed);
  void send_motion(Window* w, int x, int y);
  [[nodiscard]] bool send_setup(Client* c);

  void map_window(Window* w);
  void unmap_window(Window* w);
  void destroy_window(uint32_t id);
  void close_client(Client* c);
  [[nodiscard]] bool attach_davewm(Window* w, const char* title, bool popup);

  void mark_dirty(Window* top);
  void composite_into(Window* dst, Window* src, int ox, int oy);
  void refresh_tree(Window* top);
  void present_window(Window* w);
  void flush_presents();

  void handle_wm_event(const davewm::Event& ev);
  void handle_request(Client* c, std::span<const uint8_t> req);
  [[nodiscard]] bool read_more(Client* c);
  [[nodiscard]] bool process_client(Client* c);
  [[nodiscard]] bool drain_client(Client* c);
  void accept_clients(int listen_fd);

  [[nodiscard]] UniqueFd listen_x(const char* path);
  [[nodiscard]] UniqueFd listen_abstract(const char* path);

  bool rootful_ = false;
  int screen_w_ = 800;
  int screen_h_ = 600;
  davewm::Client wm_;
  std::vector<std::unique_ptr<Client>> clients_;
  std::unordered_map<uint32_t, Window> windows_;
  std::unordered_map<uint32_t, Pixmap> pixmaps_;
  std::unordered_map<uint32_t, Gc> gcs_;
  std::vector<std::pair<uint32_t, std::string>> atoms_;
  uint32_t next_atom_ = 1;
  uint32_t focus_ = kRoot;
  uint32_t hid_mods_ = 0;
  uint16_t buttons_ = 0;
  uint32_t pointer_win_ = kRoot;
  int pointer_x_ = 0;
  int pointer_y_ = 0;
  uint32_t sel_owner_[256]{};
  uint32_t next_client_ = 0;
  std::unordered_set<uint32_t> dirty_;
  UniqueFd listen_fd_;
  UniqueFd abstract_fd_;
};

}  // namespace xserver
