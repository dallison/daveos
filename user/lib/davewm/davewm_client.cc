#include "davewm_client.h"

#include "proto/davewm.phaser.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <string_view>
#include <vector>

namespace davewm {
namespace {

constexpr uint32_t kProtoVersion = 1;
constexpr size_t kMaxMsg = 65536;

bool write_all(int fd, const char* p, size_t n) {
  while (n > 0) {
    ssize_t w = ::write(fd, p, n);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (w == 0) {
      return false;
    }
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

bool read_all(int fd, char* p, size_t n) {
  while (n > 0) {
    ssize_t r = ::read(fd, p, n);
    if (r < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (r == 0) {
      return false;
    }
    p += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

template <typename Msg>
bool send_frame(int fd, const Msg& msg) {
  /* SerializeToArray writes protobuf wire — size is SerializedSize(), not
   * ByteSizeLong()/ZeroCopySize() (native Phaser buffer size). */
  const size_t n = msg.SerializedSize();
  if (n == 0 || n > kMaxMsg) {
    return false;
  }
  std::vector<char> buf(n);
  if (!msg.SerializeToArray(buf.data(), buf.size())) {
    return false;
  }
  uint32_t len = static_cast<uint32_t>(n);
  char hdr[4] = {static_cast<char>(len & 0xff),
                 static_cast<char>((len >> 8) & 0xff),
                 static_cast<char>((len >> 16) & 0xff),
                 static_cast<char>((len >> 24) & 0xff)};
  return write_all(fd, hdr, 4) && write_all(fd, buf.data(), buf.size());
}

bool recv_frame(int fd, std::string* out) {
  char hdr[4];
  if (!read_all(fd, hdr, 4)) {
    return false;
  }
  uint32_t len = static_cast<uint8_t>(hdr[0]) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(hdr[1])) << 8) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(hdr[2])) << 16) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(hdr[3])) << 24);
  if (len == 0 || len > kMaxMsg) {
    return false;
  }
  out->assign(len, '\0');
  return read_all(fd, out->data(), len);
}

}  // namespace

bool make_shm_buffer(const char* name, size_t bytes, int* fd_out,
                     uint8_t** map_out) {
  if (name == nullptr || fd_out == nullptr || map_out == nullptr || bytes == 0) {
    return false;
  }
  (void)shm_unlink(name);
  int fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
  if (fd < 0) {
    return false;
  }
  if (ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
    close(fd);
    shm_unlink(name);
    return false;
  }
  void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) {
    close(fd);
    shm_unlink(name);
    return false;
  }
  memset(p, 0, bytes);
  *fd_out = fd;
  *map_out = static_cast<uint8_t*>(p);
  return true;
}

Client::~Client() {
  if (buf_ != nullptr && buf_bytes_ > 0) {
    munmap(buf_, buf_bytes_);
  }
  if (shm_fd_ >= 0) {
    close(shm_fd_);
  }
  if (!shm_path_.empty()) {
    shm_unlink(shm_path_.c_str());
  }
  if (fd_ >= 0) {
    close(fd_);
  }
}

bool Client::send_bytes(const char* data, size_t n) {
  return write_all(fd_, data, n);
}

bool Client::recv_bytes(std::string* out) { return recv_frame(fd_, out); }

bool Client::connect(const char* client_name) {
  const char* path = getenv("DAVEWM_SOCKET");
  if (path == nullptr || path[0] == '\0') {
    path = "/run/davewm.sock";
  }
  int s = socket(AF_UNIX, SOCK_STREAM, 0);
  if (s < 0) {
    return false;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
  if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(s);
    return false;
  }
  fd_ = s;

  davewm::phaser::ClientMessage msg;
  auto* h = msg.mutable_hello();
  h->set_version(kProtoVersion);
  if (client_name != nullptr) {
    h->set_client_name(client_name);
  }
  if (!send_frame(fd_, msg)) {
    return false;
  }
  std::string raw;
  if (!recv_frame(fd_, &raw)) {
    return false;
  }
  davewm::phaser::ServerMessage reply;
  if (!reply.ParseFromArray(raw.data(), raw.size()) || !reply.has_hello_reply()) {
    return false;
  }
  const auto& hr = reply.hello_reply();
  if (!hr.error().empty()) {
    return false;
  }
  screen_w_ = hr.screen_width();
  screen_h_ = hr.screen_height();
  return true;
}

uint32_t Client::create_window(const char* title, uint32_t w, uint32_t h,
                               int32_t x, int32_t y) {
  davewm::phaser::ClientMessage msg;
  auto* cw = msg.mutable_create_window();
  if (title != nullptr) {
    cw->set_title(title);
  }
  cw->set_width(w);
  cw->set_height(h);
  cw->set_x(x);
  cw->set_y(y);
  if (!send_frame(fd_, msg)) {
    return 0;
  }
  std::string raw;
  if (!recv_frame(fd_, &raw)) {
    return 0;
  }
  davewm::phaser::ServerMessage reply;
  if (!reply.ParseFromArray(raw.data(), raw.size()) || !reply.has_window_id()) {
    return 0;
  }
  if (!reply.window_id().error().empty()) {
    return 0;
  }
  return reply.window_id().id();
}

bool Client::destroy_window(uint32_t id) {
  davewm::phaser::ClientMessage msg;
  msg.mutable_destroy_window()->set_id(id);
  return send_frame(fd_, msg);
}

bool Client::set_buffer(uint32_t id, const char* shm_path, uint32_t w,
                        uint32_t h, uint32_t stride) {
  davewm::phaser::ClientMessage msg;
  auto* sb = msg.mutable_set_buffer();
  sb->set_id(id);
  sb->set_shm_path(shm_path);
  sb->set_width(w);
  sb->set_height(h);
  sb->set_stride(stride);
  sb->set_format(1);
  if (!send_frame(fd_, msg)) {
    return false;
  }
  // Remap whenever size/path changes (resize rebuilds the shm object).
  if (buf_ != nullptr && buf_bytes_ > 0) {
    munmap(buf_, buf_bytes_);
    buf_ = nullptr;
    buf_bytes_ = 0;
  }
  if (shm_fd_ >= 0) {
    close(shm_fd_);
    shm_fd_ = -1;
  }
  size_t bytes = static_cast<size_t>(stride) * h;
  int fd = shm_open(shm_path, O_RDWR, 0);
  if (fd < 0) {
    return false;
  }
  void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) {
    close(fd);
    return false;
  }
  shm_fd_ = fd;
  buf_ = static_cast<uint8_t*>(p);
  buf_bytes_ = bytes;
  buf_stride_ = stride;
  buf_w_ = w;
  buf_h_ = h;
  shm_path_ = shm_path;
  return true;
}

bool Client::resize_buffer(uint32_t w, uint32_t h, uint32_t stride) {
  if (shm_fd_ < 0 || shm_path_.empty() || w == 0 || h == 0 || stride == 0) {
    return false;
  }
  const size_t bytes = static_cast<size_t>(stride) * h;
  if (buf_ != nullptr && buf_bytes_ > 0) {
    munmap(buf_, buf_bytes_);
    buf_ = nullptr;
    buf_bytes_ = 0;
  }
  // Truncate before remapping. The compositor still holds its old map until
  // attach_buffer(); growing is safe. Shrinking while it holds a larger map
  // is brief — attach_buffer remaps it to the new size right after draw.
  if (ftruncate(shm_fd_, static_cast<off_t>(bytes)) != 0) {
    return false;
  }
  void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd_, 0);
  if (p == MAP_FAILED) {
    return false;
  }
  memset(p, 0, bytes);
  buf_ = static_cast<uint8_t*>(p);
  buf_bytes_ = bytes;
  buf_stride_ = stride;
  buf_w_ = w;
  buf_h_ = h;
  return true;
}

bool Client::attach_buffer(uint32_t id) {
  if (shm_path_.empty() || buf_ == nullptr || buf_w_ == 0 || buf_h_ == 0) {
    return false;
  }
  davewm::phaser::ClientMessage msg;
  auto* sb = msg.mutable_set_buffer();
  sb->set_id(id);
  sb->set_shm_path(shm_path_);
  sb->set_width(buf_w_);
  sb->set_height(buf_h_);
  sb->set_stride(buf_stride_);
  sb->set_format(1);
  return send_frame(fd_, msg);
}

bool Client::damage(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h) {
  davewm::phaser::ClientMessage msg;
  auto* d = msg.mutable_damage();
  d->set_id(id);
  d->set_x(x);
  d->set_y(y);
  d->set_width(w);
  d->set_height(h);
  return send_frame(fd_, msg);
}

bool Client::damage_all(uint32_t id) {
  return damage(id, 0, 0, static_cast<int32_t>(buf_w_),
                static_cast<int32_t>(buf_h_));
}

bool Client::set_clipboard(const std::string& text) {
  constexpr size_t kMaxClipboard = 32 * 1024;
  davewm::phaser::ClientMessage msg;
  if (text.size() > kMaxClipboard) {
    msg.mutable_set_clipboard()->set_text(
        std::string_view(text.data(), kMaxClipboard));
  } else {
    msg.mutable_set_clipboard()->set_text(text);
  }
  return send_frame(fd_, msg);
}

bool Client::next_event(Event* out, bool wait) {
  if (out == nullptr || fd_ < 0) {
    return false;
  }
  for (;;) {
    pollfd pfd{fd_, POLLIN, 0};
    int pr = poll(&pfd, 1, wait ? -1 : 0);
    if (pr < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (pr == 0) {
      return false;
    }
    std::string raw;
    if (!recv_frame(fd_, &raw)) {
      return false;
    }
    davewm::phaser::ServerMessage msg;
    if (!msg.ParseFromArray(raw.data(), raw.size())) {
      continue;
    }
    out->kind = Event::Kind::None;
    if (msg.has_key()) {
      out->kind = Event::Kind::Key;
      out->window_id = msg.key().window_id();
      out->mods = msg.key().mods();
      out->code = msg.key().code();
      out->utf8.assign(msg.key().utf8().data(), msg.key().utf8().size());
      /* Fall back to |code| when utf8 did not survive the wire. */
      if (out->utf8.empty() && out->code != 0) {
        char ch = static_cast<char>(out->code & 0xff);
        out->utf8.assign(&ch, 1);
      }
      return true;
    }
    if (msg.has_button()) {
      out->kind = Event::Kind::Button;
      out->window_id = msg.button().window_id();
      out->x = msg.button().x();
      out->y = msg.button().y();
      out->button = msg.button().button();
      out->pressed = msg.button().pressed();
      return true;
    }
    if (msg.has_motion()) {
      out->kind = Event::Kind::Motion;
      out->window_id = msg.motion().window_id();
      out->x = msg.motion().x();
      out->y = msg.motion().y();
      return true;
    }
    if (msg.has_focus()) {
      out->kind = Event::Kind::Focus;
      out->window_id = msg.focus().window_id();
      out->focused = msg.focus().focused();
      return true;
    }
    if (msg.has_close()) {
      out->kind = Event::Kind::Close;
      out->window_id = msg.close().window_id();
      return true;
    }
    if (msg.has_resized()) {
      out->kind = Event::Kind::Resized;
      out->window_id = msg.resized().window_id();
      out->width = msg.resized().width();
      out->height = msg.resized().height();
      return true;
    }
    if (msg.has_configure()) {
      out->kind = Event::Kind::Configure;
      out->window_id = msg.configure().id();
      out->x = msg.configure().x();
      out->y = msg.configure().y();
      out->width = msg.configure().width();
      out->height = msg.configure().height();
      return true;
    }
    if (msg.has_error()) {
      out->kind = Event::Kind::Error;
      out->message = std::string(msg.error().message());
      return true;
    }
    if (msg.has_clipboard()) {
      out->kind = Event::Kind::Clipboard;
      const auto text = msg.clipboard().text();
      out->message.assign(text.data(), text.size());
      return true;
    }
    // Ignore other server messages (hello_reply/window_id) on this path.
  }
}

}  // namespace davewm
