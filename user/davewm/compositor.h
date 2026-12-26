// SPDX-License-Identifier: Apache-2.0
// Stacking compositor: paint, focus, input routing, client loop.

#pragma once

#include "framebuffer.h"
#include "input.h"
#include "login_ui.h"
#include "result.h"
#include "server.h"
#include "window.h"

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace davewm {

class Compositor : public InputHandler {
 public:
  [[nodiscard]] static Result<Compositor> create();

  // Blocks in the poll loop until fatal error.
  void run(std::atomic<bool>& spawn_req, std::atomic<bool>& inject_keys);

  void on_button(int button, bool pressed) override;
  void on_key(char c) override;
  void on_hid_key(uint16_t usage, bool pressed) override;
  void on_wheel(int delta) override;

 private:
  Compositor(Framebuffer fb, Server server, std::optional<InputDevice> input);

  [[nodiscard]] bool logged_in() const { return !session_user_.empty(); }
  void complete_login(std::string user);
  void spawn_terminal();
  void raise_focus(size_t idx);
  void destroy_at(size_t idx);
  void reap_dead_clients();
  void minimize_at(size_t idx);
  void restore_at(size_t idx);
  [[nodiscard]] std::optional<size_t> find_window_at(int x, int y) const;
  [[nodiscard]] std::optional<size_t> find_visible_focus() const;
  [[nodiscard]] bool fullscreen_covers() const;
  [[nodiscard]] bool send_key_byte(char c);
  [[nodiscard]] bool send_hid_key(uint16_t usage, bool pressed);
  void paint_cursor();
  void erase_cursor();
  [[nodiscard]] bool cursor_overlaps(int x, int y, int w, int h) const;
  void update_pointer();
  [[nodiscard]] CursorKind cursor_for_pointer() const;
  void send_client_button(Window& w, uint32_t button, bool pressed);
  void send_client_motion(Window& w);
  void publish_clipboard(std::string text);
  void send_clipboard();
  [[nodiscard]] bool publish(const davewm::phaser::ServerMessage& msg);
  void send_content_motion();
  void draw_window_into_scene(const Window& w, int clip_x, int clip_y,
                              int clip_w, int clip_h);
  void draw_dock_into_scene();
  void paint_window(uint32_t id);
  void paint_client_rect(const Window& win, int rx, int ry, int rw, int rh);
  // Copy one damage out of the client buffer and tell that client it may
  // draw the next frame. The copy happens before the request slot is freed.
  void apply_damage(const WindowDamage& d);
  void paint_region(int rx, int ry, int rw, int rh);
  void paint_scene();
  void add_dirty(int x, int y, int w, int h);
  void flush_pointer_work();
  void dock_icon_rect(int index, int sw, int sh, int* x, int* y) const;
  void task_icon_rect(size_t win_idx, int sw, int sh, int* x, int* y) const;
  void start_menu_rect(int sw, int sh, int* x, int* y, int* w, int* h) const;
  [[nodiscard]] bool hit_dock_icon(int index, int px, int py, int sw,
                                   int sh) const;
  [[nodiscard]] std::optional<size_t> hit_task_icon(int px, int py, int sw,
                                                    int sh) const;
  void run_power_command(const char* path);

  Framebuffer fb_;
  Server server_;
  std::optional<InputDevice> input_;
  PointerState ptr_{};
  KeyChord chords_{};
  std::vector<Window> windows_;
  uint32_t next_id_ = 1;
  std::optional<size_t> focus_;
  bool need_full_paint_ = false;
  bool has_dirty_ = false;
  int dirty_x_ = 0;
  int dirty_y_ = 0;
  int dirty_w_ = 0;
  int dirty_h_ = 0;
  std::vector<WindowDamage> damage_;
  std::vector<uint32_t> damage_acks_;
  LoginUi login_;
  // Login caret blinks from this timestamp. A key or click restarts it so
  // the bar is visible as the insertion point moves.
  uint64_t login_caret_epoch_ms_ = 0;
  bool login_caret_on_ = true;
  std::string session_user_;
  bool start_menu_open_ = false;
  std::string clipboard_;
};

}  // namespace davewm
