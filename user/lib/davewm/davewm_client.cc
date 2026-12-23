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

bool for_us(uint32_t window_id, uint32_t mine) {
  return mine != 0 && window_id == mine;
}

bool decode_event(const davewm::phaser::ServerMessage& msg, uint32_t mine,
                  Event* out) {
  out->kind = Event::Kind::None;
  if (msg.has_key() && for_us(msg.key().window_id(), mine)) {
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
  if (msg.has_button() && for_us(msg.button().window_id(), mine)) {
    out->kind = Event::Kind::Button;
    out->window_id = msg.button().window_id();
    out->x = msg.button().x();
    out->y = msg.button().y();
    out->button = msg.button().button();
    out->pressed = msg.button().pressed();
    return true;
  }
  if (msg.has_motion() && for_us(msg.motion().window_id(), mine)) {
    out->kind = Event::Kind::Motion;
    out->window_id = msg.motion().window_id();
    out->x = msg.motion().x();
    out->y = msg.motion().y();
    return true;
  }
  if (msg.has_focus() && for_us(msg.focus().window_id(), mine)) {
    out->kind = Event::Kind::Focus;
    out->window_id = msg.focus().window_id();
    out->focused = msg.focus().focused();
    return true;
  }
  if (msg.has_close() && for_us(msg.close().window_id(), mine)) {
    out->kind = Event::Kind::Close;
    out->window_id = msg.close().window_id();
    return true;
  }
  if (msg.has_resized() && for_us(msg.resized().window_id(), mine)) {
    out->kind = Event::Kind::Resized;
    out->window_id = msg.resized().window_id();
    out->width = msg.resized().width();
    out->height = msg.resized().height();
    return true;
  }
  if (msg.has_configure() && for_us(msg.configure().id(), mine)) {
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
  if (msg.has_damage_done() && for_us(msg.damage_done().window_id(), mine)) {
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
};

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
    if (decode_event(view, bus.window_id, &ev)) {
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
  if (buf_ != nullptr && buf_bytes_ > 0) {
    munmap(buf_, buf_bytes_);
  }
  if (shm_fd_ >= 0) {
    close(shm_fd_);
  }
  if (!shm_path_.empty()) {
    shm_unlink(shm_path_.c_str());
  }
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
                               int32_t x, int32_t y) {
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
  if (!send_request(*bus_, msg)) {
    return 0;
  }
  Rpc rpc;
  if (!wait_rpc(*bus_, &rpc, false, true) || !rpc.window || !rpc.error.empty() ||
      rpc.id == 0) {
    return 0;
  }
  bus_->window_id = rpc.id;
  return rpc.id;
}

bool Client::destroy_window(uint32_t id) {
  davewm::phaser::ClientMessage msg;
  msg.mutable_destroy_window()->set_id(id);
  return send_request(*bus_, msg);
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
  if (!send_request(*bus_, msg)) {
    return false;
  }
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
  return send_request(*bus_, msg);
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
  return send_request(*bus_, msg);
}

bool Client::next_event(Event* out, bool wait) {
  if (out == nullptr || !bus_) {
    return false;
  }
  if (!bus_->queued.empty()) {
    *out = std::move(bus_->queued.front());
    bus_->queued.erase(bus_->queued.begin());
    return true;
  }
  if (wait) {
    pollfd pfd{bus_->events.GetFileDescriptor(), POLLIN, 0};
    const int pr = ::poll(&pfd, 1, -1);
    if (pr < 0) {
      return false;
    }
  }
  Rpc ignored;
  if (!pump(*bus_, &ignored, false, false)) {
    if (!bus_->queued.empty()) {
      *out = std::move(bus_->queued.front());
      bus_->queued.erase(bus_->queued.begin());
      return true;
    }
    return false;
  }
  return false;
}

}  // namespace davewm
