#pragma once

// Tiny Phaser-backed client for /bin/davewm.
#include <cstdint>
#include <memory>
#include <string>

namespace davewm {

// Built-in dock task icons. Apps that want their own art call set_icon().
enum class IconKind : uint32_t {
  Generic = 0,
  Terminal = 1,
};

struct Event {
  enum class Kind {
    None,
    Key,
    Button,
    Motion,
    Focus,
    Close,
    Resized,
    Configure,
    Error,
    Clipboard,
    DamageDone,
  };
  Kind kind = Kind::None;
  uint32_t window_id = 0;
  uint32_t mods = 0;
  std::string utf8;
  uint32_t code = 0;  // single byte when utf8 is empty
  uint32_t hid = 0;   // USB HID usage; 0 is a translated text key
  int32_t x = 0;
  int32_t y = 0;
  uint32_t button = 0;
  bool pressed = false;
  bool focused = false;
  uint32_t width = 0;
  uint32_t height = 0;
  std::string message;
};

class Client {
 public:
  Client() = default;
  ~Client();

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // Subscribe to davewm's event channel and say Hello.
  bool connect(const char* client_name = "app");

  uint32_t screen_width() const { return screen_w_; }
  uint32_t screen_height() const { return screen_h_; }
  int fd() const;

  // Create a window; returns id or 0 on failure.
  uint32_t create_window(const char* title, uint32_t w, uint32_t h,
                         int32_t x = -1, int32_t y = -1,
                         bool fullscreen = false, bool undecorated = false,
                         bool popup = false,
                         IconKind icon = IconKind::Generic);

  bool destroy_window(uint32_t id);

  // Attach an XRGB8888 shm buffer (path like "/davewm-123"). Maps locally too.
  bool set_buffer(uint32_t id, const char* shm_path, uint32_t w, uint32_t h,
                  uint32_t stride);

  // Grow/shrink the already-attached shm locally (same path/fd). Does not
  // notify the compositor — draw first, then attach_buffer().
  bool resize_buffer(uint32_t w, uint32_t h, uint32_t stride);
  bool resize_buffer(uint32_t id, uint32_t w, uint32_t h, uint32_t stride);

  // Tell the compositor to (re)map the current shm at the current size.
  bool attach_buffer(uint32_t id);

  uint8_t* buffer() { return buf_; }
  uint8_t* buffer(uint32_t id);
  uint32_t buffer_stride() const { return buf_stride_; }
  uint32_t buffer_stride(uint32_t id) const;
  uint32_t buffer_width() const { return buf_w_; }
  uint32_t buffer_width(uint32_t id) const;
  uint32_t buffer_height() const { return buf_h_; }
  uint32_t buffer_height(uint32_t id) const;
  const std::string& shm_path() const { return shm_path_; }

  bool damage(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h);
  bool damage_all(uint32_t id);

  // Restore a built-in dock icon, or replace it with |w|×|h| XRGB8888
  // pixels (at most 32×32). |pixels| is row-major.
  bool set_icon_kind(uint32_t id, IconKind kind);
  bool set_icon(uint32_t id, const uint32_t* pixels, uint32_t w, uint32_t h);

  // Publish text for every davewm client. davewm echoes it back as a
  // Clipboard event, including to this client.
  bool set_clipboard(const std::string& text);

  // Non-blocking unless wait is true. Returns false when no event is ready
  // (wait=false) or the event channel has hung up. Broadcasts for other
  // clients are skipped; wait=true keeps polling until a window event.
  bool next_event(Event* out, bool wait);

 private:
  struct Bus;
  void sync_current(uint32_t id);

  std::unique_ptr<Bus> bus_;
  uint32_t screen_w_ = 0;
  uint32_t screen_h_ = 0;
  uint32_t current_id_ = 0;
  int shm_fd_ = -1;
  uint8_t* buf_ = nullptr;
  size_t buf_bytes_ = 0;
  uint32_t buf_stride_ = 0;
  uint32_t buf_w_ = 0;
  uint32_t buf_h_ = 0;
  std::string shm_path_;
};

// Create a named shared buffer under /dev/shm. |name| is like "/davewm-1".
bool make_shm_buffer(const char* name, size_t bytes, int* fd_out,
                     uint8_t** map_out);

}  // namespace davewm
