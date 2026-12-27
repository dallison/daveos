#include "davewm_client.h"

#include "phaser_bus.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <string_view>
#include <utility>
#include <vector>

namespace davewm {
namespace {

constexpr uint32_t kProtoVersion = 1;

struct Rpc {
  bool hello = false;
  bool window = false;
  uint32_t id = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  std::string error;
};

struct WinBuf {
  int fd = -1;
  uint8_t* map = nullptr;
  size_t bytes = 0;
  uint32_t stride = 0;
  uint32_t w = 0;
  uint32_t h = 0;
  std::string path;
};

void unmap_buf(WinBuf* b) {
  if (b == nullptr) {
    return;
  }
  if (b->map != nullptr && b->bytes > 0) {
    munmap(b->map, b->bytes);
  }
  if (b->fd >= 0) {
    close(b->fd);
  }
  *b = WinBuf{};
}

bool owns_window(const std::vector<uint32_t>& windows, uint32_t id) {
  for (uint32_t w : windows) {
    if (w == id) {
      return true;
    }
  }
  return false;
}

bool decode_event(const davewm::phaser::ServerMessage& msg,
                  const std::vector<uint32_t>& windows, Event* out) {
  out->kind = Event::Kind::None;
  if (msg.has_key() && owns_window(windows, msg.key().window_id())) {
    out->kind = Event::Kind::Key;
    out->window_id = msg.key().window_id();
    out->mods = msg.key().mods();
    out->code = msg.key().code();
    out->hid = msg.key().hid();
    out->pressed = msg.key().pressed();
    out->utf8.assign(msg.key().utf8().data(), msg.key().utf8().size());
    if (out->hid == 0 && out->utf8.empty() && out->code != 0) {
      char ch = static_cast<char>(out->code & 0xff);
      out->utf8.assign(&ch, 1);
    }
    return true;
  }
  if (msg.has_button() && owns_window(windows, msg.button().window_id())) {
    out->kind = Event::Kind::Button;
    out->window_id = msg.button().window_id();
    out->x = msg.button().x();
    out->y = msg.button().y();
    out->button = msg.button().button();
    out->pressed = msg.button().pressed();
    return true;
  }
  if (msg.has_motion() && owns_window(windows, msg.motion().window_id())) {
    out->kind = Event::Kind::Motion;
    out->window_id = msg.motion().window_id();
    out->x = msg.motion().x();
    out->y = msg.motion().y();
    return true;
  }
  if (msg.has_focus() && owns_window(windows, msg.focus().window_id())) {
    out->kind = Event::Kind::Focus;
    out->window_id = msg.focus().window_id();
    out->focused = msg.focus().focused();
    return true;
  }
  if (msg.has_close() && owns_window(windows, msg.close().window_id())) {
    out->kind = Event::Kind::Close;
    out->window_id = msg.close().window_id();
    return true;
  }
  if (msg.has_resized() && owns_window(windows, msg.resized().window_id())) {
    out->kind = Event::Kind::Resized;
    out->window_id = msg.resized().window_id();
    out->width = msg.resized().width();
    out->height = msg.resized().height();
    return true;
  }
  if (msg.has_configure() && owns_window(windows, msg.configure().id())) {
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
  if (msg.has_damage_done() &&
      owns_window(windows, msg.damage_done().window_id())) {
    out->kind = Event::Kind::DamageDone;
    out->window_id = msg.damage_done().window_id();
    return true;
  }
  return false;
}

}  // namespace

struct Client::Bus {
  subspace::Client client;
  subspace::Publisher requests;
  subspace::Subscriber events;
  std::vector<Event> queued;
  uint32_t client_id = 0;
  uint32_t window_id = 0;
  std::vector<uint32_t> windows;
  std::vector<std::pair<uint32_t, WinBuf>> buffers;
};

WinBuf* find_buf(Client::Bus& bus, uint32_t id) {
  for (auto& kv : bus.buffers) {
    if (kv.first == id) {
      return &kv.second;
    }
  }
  return nullptr;
}

const WinBuf* find_buf(const Client::Bus& bus, uint32_t id) {
  for (const auto& kv : bus.buffers) {
    if (kv.first == id) {
      return &kv.second;
    }
  }
  return nullptr;
}

void Client::sync_current(uint32_t id) {
  current_id_ = id;
  if (!bus_) {
    return;
  }
  bus_->window_id = id;
  const WinBuf* b = find_buf(*bus_, id);
  if (b == nullptr) {
    shm_fd_ = -1;
    buf_ = nullptr;
    buf_bytes_ = 0;
    buf_stride_ = 0;
    buf_w_ = 0;
    buf_h_ = 0;
    shm_path_.clear();
    return;
  }
  shm_fd_ = b->fd;
  buf_ = b->map;
  buf_bytes_ = b->bytes;
  buf_stride_ = b->stride;
  buf_w_ = b->w;
  buf_h_ = b->h;
  shm_path_ = b->path;
}

bool send_request(Client::Bus& bus, const davewm::phaser::ClientMessage& msg) {
  return publish_native(bus.requests, msg);
}

bool pump(Client::Bus& bus, Rpc* rpc, bool want_hello, bool want_window) {
  for (;;) {
    auto incoming = bus.events.ReadMessage();
    if (!incoming || incoming->length == 0 || incoming->buffer == nullptr) {
      return false;
    }
    auto view = davewm::phaser::ServerMessage::CreateReadonly(incoming->buffer,
                                                             incoming->length);
    if (want_hello && view.has_hello_reply() &&
        view.hello_reply().client_id() == bus.client_id) {
      rpc->hello = true;
      rpc->width = view.hello_reply().screen_width();
      rpc->height = view.hello_reply().screen_height();
      rpc->error = std::string(view.hello_reply().error());
      return true;
    }
    if (want_window && view.has_window_id() &&
        view.window_id().client_id() == bus.client_id) {
      rpc->window = true;
      rpc->id = view.window_id().id();
      rpc->error = std::string(view.window_id().error());
      return true;
    }
    Event ev;
    if (decode_event(view, bus.windows, &ev)) {
      bus.queued.push_back(std::move(ev));
    }
  }
}

bool wait_rpc(Client::Bus& bus, Rpc* rpc, bool want_hello, bool want_window) {
  for (int i = 0; i < 40; i++) {
    if (pump(bus, rpc, want_hello, want_window)) {
      return true;
    }
    pollfd pfd{bus.events.GetFileDescriptor(), POLLIN, 0};
    const int pr = ::poll(&pfd, 1, 50);
    if (pr < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
  }
  return false;
}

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
  if (bus_) {
    for (auto& kv : bus_->buffers) {
      unmap_buf(&kv.second);
    }
    bus_->buffers.clear();
  }
  buf_ = nullptr;
  buf_bytes_ = 0;
  shm_fd_ = -1;
}

int Client::fd() const {
  if (!bus_) {
    return -1;
  }
  return bus_->events.GetFileDescriptor();
}

bool Client::connect(const char* client_name) {
  auto created = subspace::Client::Create(
      client_name != nullptr ? client_name : "app");
  if (!created) {
    return false;
  }
  auto bus = std::make_unique<Bus>();
  bus->client = std::move(*created.value());
  bus->client_id = static_cast<uint32_t>(::getpid());
  subspace::SubscriberOptions sub_opts;
  sub_opts.SetReliable(true);
  auto events = bus->client.CreateSubscriber(kEventsChannel, sub_opts);
  if (!events) {
    return false;
  }
  auto requests = bus->client.CreatePublisher(kRequestsChannel, bus_options());
  if (!requests) {
    return false;
  }
  bus->events = std::move(events.value());
  bus->requests = std::move(requests.value());
  bus_ = std::move(bus);

  davewm::phaser::ClientMessage hello;
  auto* h = hello.mutable_hello();
  h->set_version(kProtoVersion);
  h->set_client_id(bus_->client_id);
  if (client_name != nullptr) {
    h->set_client_name(client_name);
  }
  if (!send_request(*bus_, hello)) {
    bus_.reset();
    return false;
  }
  Rpc rpc;
  if (!wait_rpc(*bus_, &rpc, true, false) || !rpc.hello || !rpc.error.empty()) {
    bus_.reset();
    return false;
  }
  screen_w_ = rpc.width;
  screen_h_ = rpc.height;
  return true;
}

uint32_t Client::create_window(const char* title, uint32_t w, uint32_t h,
                               int32_t x, int32_t y, bool fullscreen,
                               bool undecorated, bool popup, IconKind icon) {
  if (!bus_) {
    return 0;
  }
  davewm::phaser::ClientMessage msg;
  auto* cw = msg.mutable_create_window();
  if (title != nullptr) {
    cw->set_title(title);
  }
  cw->set_width(w);
  cw->set_height(h);
  cw->set_x(x);
  cw->set_y(y);
  cw->set_client_id(bus_->client_id);
  cw->set_fullscreen(fullscreen);
  cw->set_undecorated(undecorated || popup);
  cw->set_popup(popup);
  cw->set_icon_kind(static_cast<uint32_t>(icon));
  if (!send_request(*bus_, msg)) {
    return 0;
  }
  Rpc rpc;
  if (!wait_rpc(*bus_, &rpc, false, true) || !rpc.window || !rpc.error.empty() ||
      rpc.id == 0) {
    return 0;
  }
  bus_->windows.push_back(rpc.id);
  sync_current(rpc.id);
  return rpc.id;
}

bool Client::destroy_window(uint32_t id) {
  davewm::phaser::ClientMessage msg;
  msg.mutable_destroy_window()->set_id(id);
  if (bus_) {
    if (WinBuf* b = find_buf(*bus_, id); b != nullptr) {
      if (!b->path.empty()) {
        shm_unlink(b->path.c_str());
      }
      unmap_buf(b);
    }
    for (size_t i = 0; i < bus_->windows.size(); i++) {
      if (bus_->windows[i] == id) {
        bus_->windows.erase(bus_->windows.begin() + static_cast<long>(i));
        break;
      }
    }
    if (current_id_ == id) {
      const uint32_t next =
          bus_->windows.empty() ? 0 : bus_->windows.back();
      sync_current(next);
    }
  }
  return send_request(*bus_, msg);
}

bool Client::set_buffer(uint32_t id, const char* shm_path, uint32_t w,
                        uint32_t h, uint32_t stride) {
  if (!bus_ || shm_path == nullptr) {
    return false;
  }
  davewm::phaser::ClientMessage msg;
  auto* sb = msg.mutable_set_buffer();
  sb->set_id(id);
  sb->set_shm_path(shm_path);
  sb->set_width(w);
  sb->set_height(h);
  sb->set_stride(stride);
  sb->set_format(1);
  if (!send_request(*bus_, msg)) {
    return false;
  }
  WinBuf* existing = find_buf(*bus_, id);
  if (existing != nullptr) {
    unmap_buf(existing);
  } else {
    bus_->buffers.push_back({id, WinBuf{}});
    existing = find_buf(*bus_, id);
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
  existing->fd = fd;
  existing->map = static_cast<uint8_t*>(p);
  existing->bytes = bytes;
  existing->stride = stride;
  existing->w = w;
  existing->h = h;
  existing->path = shm_path;
  sync_current(id);
  return true;
}

bool Client::resize_buffer(uint32_t w, uint32_t h, uint32_t stride) {
  return resize_buffer(current_id_, w, h, stride);
}

bool Client::resize_buffer(uint32_t id, uint32_t w, uint32_t h,
                           uint32_t stride) {
  if (!bus_ || id == 0) {
    return false;
  }
  WinBuf* b = find_buf(*bus_, id);
  if (b == nullptr || b->fd < 0 || b->path.empty() || w == 0 || h == 0 ||
      stride == 0) {
    return false;
  }
  const size_t bytes = static_cast<size_t>(stride) * h;
  if (b->map != nullptr && b->bytes > 0) {
    munmap(b->map, b->bytes);
    b->map = nullptr;
    b->bytes = 0;
  }
  if (ftruncate(b->fd, static_cast<off_t>(bytes)) != 0) {
    return false;
  }
  void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
  if (p == MAP_FAILED) {
    return false;
  }
  memset(p, 0, bytes);
  b->map = static_cast<uint8_t*>(p);
  b->bytes = bytes;
  b->stride = stride;
  b->w = w;
  b->h = h;
  if (current_id_ == id) {
    sync_current(id);
  }
  return true;
}

bool Client::attach_buffer(uint32_t id) {
  if (!bus_) {
    return false;
  }
  const WinBuf* b = find_buf(*bus_, id);
  if (b == nullptr || b->path.empty() || b->map == nullptr || b->w == 0 ||
      b->h == 0) {
    return false;
  }
  davewm::phaser::ClientMessage msg;
  auto* sb = msg.mutable_set_buffer();
  sb->set_id(id);
  sb->set_shm_path(b->path);
  sb->set_width(b->w);
  sb->set_height(b->h);
  sb->set_stride(b->stride);
  sb->set_format(1);
  return send_request(*bus_, msg);
}

uint8_t* Client::buffer(uint32_t id) {
  if (!bus_) {
    return nullptr;
  }
  WinBuf* b = find_buf(*bus_, id);
  return b != nullptr ? b->map : nullptr;
}

uint32_t Client::buffer_stride(uint32_t id) const {
  if (!bus_) {
    return 0;
  }
  const WinBuf* b = find_buf(*bus_, id);
  return b != nullptr ? b->stride : 0;
}

uint32_t Client::buffer_width(uint32_t id) const {
  if (!bus_) {
    return 0;
  }
  const WinBuf* b = find_buf(*bus_, id);
  return b != nullptr ? b->w : 0;
}

uint32_t Client::buffer_height(uint32_t id) const {
  if (!bus_) {
    return 0;
  }
  const WinBuf* b = find_buf(*bus_, id);
  return b != nullptr ? b->h : 0;
}

bool Client::damage(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h) {
  davewm::phaser::ClientMessage msg;
  auto* d = msg.mutable_damage();
  d->set_id(id);
  d->set_x(x);
  d->set_y(y);
  d->set_width(w);
  d->set_height(h);
  return send_request(*bus_, msg);
}

bool Client::damage_all(uint32_t id) {
  uint32_t w = buf_w_;
  uint32_t h = buf_h_;
  if (bus_) {
    if (const WinBuf* b = find_buf(*bus_, id); b != nullptr) {
      w = b->w;
      h = b->h;
    }
  }
  return damage(id, 0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h));
}

bool Client::set_icon_kind(uint32_t id, IconKind kind) {
  if (!bus_ || id == 0) {
    return false;
  }
  davewm::phaser::ClientMessage msg;
  auto* si = msg.mutable_set_icon();
  si->set_id(id);
  si->set_icon_kind(static_cast<uint32_t>(kind));
  return send_request(*bus_, msg);
}

bool Client::set_icon(uint32_t id, const uint32_t* pixels, uint32_t w,
                      uint32_t h) {
  constexpr uint32_t kMaxIconDim = 32;
  if (!bus_ || id == 0 || pixels == nullptr || w == 0 || h == 0 ||
      w > kMaxIconDim || h > kMaxIconDim) {
    return false;
  }
  davewm::phaser::ClientMessage msg;
  auto* si = msg.mutable_set_icon();
  si->set_id(id);
  si->set_width(w);
  si->set_height(h);
  si->set_pixels(std::string_view(reinterpret_cast<const char*>(pixels),
                                  static_cast<size_t>(w) * h * 4u));
  return send_request(*bus_, msg);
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
  return send_request(*bus_, msg);
}

bool Client::next_event(Event* out, bool wait) {
  if (out == nullptr || !bus_) {
    return false;
  }
  for (;;) {
    if (!bus_->queued.empty()) {
      *out = std::move(bus_->queued.front());
      bus_->queued.erase(bus_->queued.begin());
      return true;
    }
    Rpc ignored;
    // pump returns false when the subscriber has no more messages. Hello
    // and WindowId replies are ignored here because those waits already
    // finished; leftover broadcasts must not look like a hang-up.
    (void)pump(*bus_, &ignored, false, false);
    if (!bus_->queued.empty()) {
      *out = std::move(bus_->queued.front());
      bus_->queued.erase(bus_->queued.begin());
      return true;
    }
    if (!wait) {
      return false;
    }
    pollfd pfd{bus_->events.GetFileDescriptor(), POLLIN, 0};
    const int pr = ::poll(&pfd, 1, -1);
    if (pr < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      return false;
    }
  }
}

}  // namespace davewm
