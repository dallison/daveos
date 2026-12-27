// SPDX-License-Identifier: Apache-2.0
// A client window with optional mapped shm pixel buffer.

#pragma once

#include "unique_fd.h"

#include <cstdint>
#include <string>
#include <vector>

namespace davewm {

constexpr int kTitleH = 32;
constexpr int kDockH = 72;       // bottom icon bar
constexpr int kDockIcon = 56;    // start / terminal / window / task icon size
constexpr uint32_t kIconGeneric = 0;
constexpr uint32_t kIconTerminal = 1;
constexpr uint32_t kMaxIconDim = 32;
constexpr int kDockPad = 14;
constexpr int kStartMenuW = 200;
constexpr int kStartMenuRowH = 36;
constexpr int kStartMenuRows = 2;  // Shut Down, Restart
constexpr int kCloseSize = 20;
constexpr int kTitleBtnGap = 6;
constexpr int kResizeHandle = 14;
constexpr uint32_t kMinWinW = 320;
constexpr uint32_t kMinWinH = 160;
// Legacy name: default window Y used to clear the old top menu.
constexpr int kMenuH = 8;

enum class HitRegion { None, Menu, Title, Close, Minimize, Resize, Content };

class Window {
 public:
  Window() = default;
  ~Window();

  Window(Window&& other) noexcept;
  Window& operator=(Window&& other) noexcept;
  Window(const Window&) = delete;
  Window& operator=(const Window&) = delete;

  void clear_buffer();
  [[nodiscard]] bool map_buffer(const std::string& shm_path, uint32_t width,
                                uint32_t height, uint32_t stride);

  [[nodiscard]] HitRegion hit_test(int px, int py) const;
  [[nodiscard]] bool contains(int px, int py) const;

  uint32_t id = 0;
  uint32_t client_id = 0;
  std::string title;
  int32_t x = 40;
  int32_t y = 40;
  uint32_t w = 640;
  uint32_t h = 400;
  bool minimized = false;
  bool fullscreen = false;
  bool undecorated = false;
  bool popup = false;
  uint32_t icon_kind = kIconGeneric;
  uint32_t icon_w = 0;
  uint32_t icon_h = 0;
  // Custom XRGB8888 dock icon. Empty means use icon_kind.
  std::vector<uint32_t> icon_pixels;
  int32_t saved_x = 40;
  int32_t saved_y = 40;
  uint32_t saved_w = 640;
  uint32_t saved_h = 400;
  [[nodiscard]] int title_h() const {
    return (fullscreen || undecorated || popup) ? 0 : kTitleH;
  }
  [[nodiscard]] int outer_h() const {
    return title_h() + static_cast<int>(h);
  }
  uint8_t* pixels = nullptr;
  size_t bytes = 0;
  uint32_t stride = 0;
  uint32_t buf_w = 0;
  uint32_t buf_h = 0;
  std::string shm_path;

 private:
  UniqueFd shm_fd_;
};

}  // namespace davewm
