// Single owner of the USB topology. Class drivers never see an HCD device
// handle, endpoint address or setup packet.
#include "service.h"
#include "usb_bus_config.h"

#include <errno.h>
#include <memory>
#include <new>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace usb::bus {
namespace {

constexpr unsigned kMaxDevices = 16, kMaxHubPorts = 8, kMaxDepth = 5;
constexpr unsigned kAttempts = 3;
constexpr int kScanMs = 200;

struct Device;

struct Port {
  Device* child = nullptr;
  unsigned failures = 0;
  uint64_t resetting = 0;
  bool recovering = false;
};

struct Interface {
  Function function;
  uint64_t token = 0;
  bool needs_reset = false;
  unsigned failures = 0;
};

struct Device {
  uint64_t handle = 0, tt = 0;
  uint32_t route = 0;
  uint8_t root = 0, speed = 0, depth = 0, tt_port = 0;
  Interface interfaces[kMaxEndpoints]{};
  uint8_t ports = 0, status_ep = 0;
  uint64_t powered = 0, reconcile = 0;
  Port children[kMaxHubPorts]{};
};

struct Client {
  Peer peer;
  uint64_t generation = 0, last_id = 0;
  bool storage;

  Client(int fd, uint32_t cls)
      : peer(fd, cls), storage(cls == DAVEOS_SERVICE_CLASS_USB_STORAGE) {}
};

class Bus {
 public:
  explicit Bus(daveos::service::Endpoint& ep)
      : fd_(ep.fd()), hcd_(ep.fd(), DAVEOS_SERVICE_CLASS_USB_XHCI),
        hid_(ep.fd(), DAVEOS_SERVICE_CLASS_USB_HID),
        storage_(ep.fd(), DAVEOS_SERVICE_CLASS_USB_STORAGE) {}

  int run();

 private:
  int fd_;
  Peer hcd_;
  Client hid_, storage_;
  uint64_t generation_ = 0, deadline_ = 0;
  uint32_t incarnation_ = 0;
  bool failed_ = false;
  // Both snapshots live with the heap-allocated bus, not on a driver stack.
  Message request_, command_;
  Device devices_[kMaxDevices]{};
  Port roots_[256]{};
  unsigned ports_ = 0, root_ = 1, hub_ = 0, downstream_ = 1;
  uint64_t next_scan_ = 0;

  void refresh_controller();
  void refresh_client(Client& client);
  void begin(Op op, uint64_t device = 0);
  int call();
  int control(Device& d, uint8_t type, uint8_t request, uint16_t value,
              uint16_t index, uint16_t length = 0);
  bool configure(Device& d);
  bool configure_hub(Device& d);
  Device* available();
  void enumerate(Port& port, Device* hub, uint8_t number, uint8_t speed);
  void drop(Port& port);
  void scan();
  void scan_root(uint8_t number);
  bool scan_child(Device& hub, uint8_t number);

  bool clear(Device& d, uint8_t address);
  void revoke(Client& client, uint64_t token = 0);
  int claim(Client& client);
  int dispatch(Client& client);
  bool serve(Client& client);
};

void Bus::refresh_controller() {
  const uint64_t current = hcd_.refresh() ? hcd_.generation() : 0;
  if (generation_ == current) return;
  // xhcid owns teardown of the retired generation. Never send even a
  // Release for an old handle to its successor.
  if (generation_) fprintf(stderr, "usbd: controller peer lost\n");
  generation_ = current;
  for (auto& port : roots_) port = Port{};
  for (auto& d : devices_) d = Device{};
  ports_ = hub_ = 0;
  root_ = downstream_ = 1;
  next_scan_ = 0;
}

void Bus::begin(Op op, uint64_t device) {
  // Peer sends exactly the header plus size bytes.
  memset(static_cast<void*>(&command_), 0, offsetof(Message, data));
  command_.version = kVersion;
  command_.op = op;
  command_.device = device;
}

int Bus::call() {
  // Peer::call also checks the generation while waiting. Stop the whole
  // operation if a previous call already discovered the replacement.
  if (failed_ || !generation_ || hcd_.generation() != generation_) return -ENODEV;
  const uint64_t now = now_ms();
  if (now >= deadline_) return -ETIMEDOUT;
  const uint64_t left = deadline_ - now;
  return hcd_.call(command_, left > 2000 ? 2000 : static_cast<int>(left));
}

int Bus::control(Device& d, uint8_t type, uint8_t request, uint16_t value,
                 uint16_t index, uint16_t length) {
  begin(Op::Control, d.handle);
  command_.request_type = type;
  command_.request = request;
  command_.value = value;
  command_.index = index;
  command_.length = length;
  command_.in = type >> 7;
  const int rc = call();
  if (rc) return rc;
  return command_.size == length ? 0 : -EIO;
}

bool Bus::configure_hub(Device& d) {
  if (d.depth >= kMaxDepth || (d.speed != kHigh && d.speed != kFull))
    return false;  // USB 2 hubs only, including the USB 2 companion of a SS hub.
  if (control(d, 0xa0, 6, 0x2900, 0, 9)) return false;
  const uint8_t* desc = command_.data;
  if (desc[0] < 9 || desc[1] != 0x29 || !desc[2]) return false;
  d.ports = desc[2] > kMaxHubPorts ? kMaxHubPorts : desc[2];
  const unsigned delay = 2u * desc[5];
  const uint8_t think = (le16(desc + 3) >> 5) & 3;
  begin(Op::Hub, d.handle);
  command_.count = d.ports;
  command_.think = think;
  if (call()) return false;
  for (unsigned p = 1; p <= d.ports; ++p) {
    if (control(d, 0x23, 3, 8, p)) return false;  // PORT_POWER
  }
  d.powered = now_ms() + (delay < 50 ? 50 : delay);
  return true;
}

bool Bus::configure(Device& d) {
  const uint8_t* data = command_.data;
  uint8_t packet = d.speed == kSuper ? 9 : d.speed == kHigh ? 64 : 8;
  if (d.speed == kFull) {
    if (control(d, 0x80, 6, 0x0100, 0, 8) || data[0] != 18 || data[1] != 1)
      return false;
    packet = data[7];
    if (packet != 8) {
      if (packet != 16 && packet != 32 && packet != 64) return false;
      begin(Op::Evaluate, d.handle);
      command_.max_packet = packet;
      if (call()) return false;
    }
  }
  if (control(d, 0x80, 6, 0x0100, 0, 18) || data[0] != 18 || data[1] != 1 ||
      data[7] != packet || !data[17]) return false;
  const bool tablet = le16(data + 8) == 0x0627 && le16(data + 10) == 1;
  if (control(d, 0x80, 6, 0x0200, 0, 9) || data[0] != 9 || data[1] != 2)
    return false;
  const uint16_t length = le16(data + 2);
  Configuration config;
  if (length < 9 || length > 1024 || control(d, 0x80, 6, 0x0200, 0, length) ||
      !parse_config(data, length, d.speed, tablet, config)) return false;
  if (!config.count) return true;  // Unsupported, leave addressed and unclaimed.
  if (control(d, 0, 9, config.value, 0)) return false;

  for (unsigned i = 0; i < config.count; ++i) {
    const auto& f = config.functions[i];
    if (f.kind == kHub) {
      if (d.ports || !configure_hub(d)) return false;
      d.status_ep = f.in.address;
    } else {
      d.interfaces[i].function = f;
      if (f.kind == kStorage) continue;
      // Boot keyboard, report-protocol mouse (wheel) and tablet. These
      // optional requests may stall on otherwise usable HID devices.
      if (f.kind != kTablet) {
        const int rc = control(d, 0x21, 11, f.kind == kMouse, f.number);
        if (rc && rc != -EPIPE) return false;
      }
      const int rc = control(d, 0x21, 10, 0, f.number);
      if (rc && rc != -EPIPE) return false;
    }
  }
  // Program the whole active set at once, even for composite devices.
  begin(Op::Configure, d.handle);
  for (unsigned i = 0; i < config.count; ++i) {
    const auto& f = config.functions[i];
    command_.eps[command_.count++] = f.in;
    if (f.out.address) command_.eps[command_.count++] = f.out;
  }
  return call() == 0;
}

void Bus::drop(Port& port) {
  Device* d = port.child;
  port = Port{};
  if (!d) return;
  for (auto& child : d->children) drop(child);
  const uint64_t handle = d->handle;
  *d = Device{};  // Invalidate tokens before the HCD can reuse this slot.
  begin(Op::Release, handle);
  const int rc = call();
  if (rc && rc != -ENODEV && hcd_.generation() == generation_) {
    // A slot of uncertain ownership cannot safely be returned to the pool.
    // Retire our bus generation so the controller tears it down as a unit.
    fprintf(stderr, "usbd: cannot release USB slot (%d)\n", rc);
    failed_ = true;
  }
}

Device* Bus::available() {
  for (auto& d : devices_) {
    if (!d.handle) return &d;
  }
  return nullptr;
}

void Bus::enumerate(Port& port, Device* hub, uint8_t number, uint8_t speed) {
  if (speed < kFull || speed > kSuper) {
    ++port.failures;
    return;
  }
  Device* slot = available();
  if (!slot) return;
  Device& d = *slot;
  d.speed = speed;
  d.root = hub ? hub->root : number;
  if (hub) {
    d.depth = hub->depth + 1;
    d.route = hub->route | (uint32_t(number) << (4 * hub->depth));
    d.tt = hub->tt;
    d.tt_port = hub->tt_port;
    if (hub->speed == kHigh && (speed == kLow || speed == kFull)) {
      d.tt = hub->handle;
      d.tt_port = number;
    }
  }
  begin(Op::Address);
  command_.port = d.root;
  command_.speed = d.speed;
  command_.route = d.route;
  command_.tt = d.tt;
  command_.tt_port = d.tt_port;
  const int rc = call();
  if (rc || !command_.device) {
    d = Device{};
    ++port.failures;
    if ((rc == -ETIMEDOUT || !rc) && generation_ == hcd_.generation())
      failed_ = true;  // No handle for a possibly live slot.
    return;
  }
  port.child = &d;
  d.handle = command_.device;
  if (!configure(d)) {
    const unsigned failures = port.failures + 1;
    if (failures == kAttempts)
      fprintf(stderr, "usbd: configuration failed on root port %u route %x\n",
              d.root, d.route);
    deadline_ = now_ms() + 2000;  // Cleanup gets its own bounded timeout.
    drop(port);
    port.failures = failures;
    return;
  }
  port.failures = 0;
}

void Bus::scan_root(uint8_t number) {
  Port& port = roots_[number];
  begin(Op::Port);
  command_.port = number;
  if (call()) {
    if (port.child) drop(port);
    return;
  }
  const bool connected = command_.connected;
  if (command_.changed || !connected) drop(port);
  if (!connected || port.child || port.failures >= kAttempts || !available()) return;
  begin(Op::Reset);
  command_.port = number;
  if (call()) {
    ++port.failures;
    return;
  }
  enumerate(port, nullptr, number, command_.speed);
}

// False holds the scan cursor here while the downstream reset completes.
// No second port enters the default-address state, but class traffic keeps
// flowing throughout the reset and recovery intervals.
bool Bus::scan_child(Device& hub, uint8_t number) {
  Port& port = hub.children[number - 1];
  if (control(hub, 0xa3, 0, 0, number, 4)) {
    if (port.child || port.resetting) drop(port);
    return true;
  }
  const uint16_t status = le16(command_.data);
  const uint16_t change = le16(command_.data + 2);
  for (unsigned i = 0; i < 5; ++i) {
    if ((change & (1u << i)) && control(hub, 0x23, 1, 16 + i, number)) {
      drop(port);
      return true;
    }
  }
  // A change while still connected can be unplug + replug between scans.
  if ((change & 1) || !(status & 1) || (status & 8) || (port.child && !(status & 2))) {
    const bool interrupted = port.resetting != 0;
    drop(port);
    if (interrupted) return true;  // A bouncing port must not pin the cursor.
  }
  if (!(status & 1) || (status & 8) || port.child || port.failures >= kAttempts ||
      !available())
    return true;
  if (!port.resetting) {
    if (control(hub, 0x23, 3, 4, number)) {  // PORT_RESET
      ++port.failures;
      return true;
    }
    port.resetting = now_ms() + 200;
    return false;
  }
  if (!(status & 2) || (status & 16)) {
    if (now_ms() < port.resetting) return false;
    port.resetting = 0;
    port.recovering = false;
    ++port.failures;
    return true;
  }
  if (!port.recovering) {
    port.recovering = true;
    return false;  // USB reset recovery time, 10 ms.
  }
  port.resetting = 0;
  port.recovering = false;
  const uint8_t speed = status & 0x200 ? kLow : status & 0x400 ? kHigh : kFull;
  enumerate(port, &hub, number, speed);
  return true;
}

void Bus::scan() {
  deadline_ = now_ms() + 3000;
  if (!ports_) {
    begin(Op::Ports);
    const int rc = call();
    if (rc || !command_.count) {
      // Only a fresh HCD generation can change permanent grant denial or
      // missing controller hardware. Deferred startup returns EAGAIN.
      next_scan_ = rc == -EPERM || rc == -ENXIO ? UINT64_MAX : now_ms() + 500;
      return;
    }
    ports_ = command_.count;
  }
  // One port per event-loop turn. Recheck both class queues between ports.
  if (root_ <= ports_) {
    scan_root(root_++);
    return;
  }
  while (hub_ < kMaxDevices) {
    Device& hub = devices_[hub_];
    if (downstream_ <= hub.ports && now_ms() >= hub.powered) {
      if (downstream_ == 1 && !hub.children[0].resetting) {
        // Consume the change indication to rearm the status endpoint. Treat
        // it as a hint: always read the port status to acknowledge changes,
        // and periodically reconcile even if an indication was lost.
        begin(Op::Interrupt, hub.handle);
        command_.endpoint = hub.status_ep;
        if (call() == -EAGAIN && now_ms() < hub.reconcile) {
          ++hub_;
          return;
        }
        hub.reconcile = now_ms() + 1000;
      }
      if (scan_child(hub, downstream_)) ++downstream_;
      else next_scan_ = now_ms() + 10;
      return;
    }
    ++hub_;
    downstream_ = 1;
  }
  root_ = 1;
  hub_ = 0;
  next_scan_ = now_ms() + kScanMs;
}

void Bus::revoke(Client& client, uint64_t token) {
  for (auto& d : devices_) {
    for (auto& iface : d.interfaces) {
      if (client.storage == (iface.function.kind == kStorage) &&
          (!token || token == iface.token))
        iface.token = 0;
    }
  }
}

void Bus::refresh_client(Client& client) {
  const uint64_t current = client.peer.refresh() ? client.peer.generation() : 0;
  if (current == client.generation) return;
  revoke(client);
  client.generation = current;
  client.last_id = 0;
}

bool Bus::clear(Device& d, uint8_t address) {
  if (control(d, 0x02, 1, 0, address)) return false;  // CLEAR_FEATURE(HALT)
  begin(Op::Clear, d.handle);
  command_.endpoint = address;
  return call() == 0;
}

int Bus::claim(Client& client) {
  const uint8_t kind = request_.kind;
  if (client.storage ? kind != kStorage : kind != kMouse && kind != kKeyboard)
    return -EINVAL;
  // A malformed CSW can lose BOT framing even when all three USB transfers
  // succeeded. Retire only that incarnation; a repeated request must not
  // reset a replacement device or an already recovered interface.
  if (client.storage && request_.token) revoke(client, request_.token);
  Device* device = nullptr;
  Interface* candidate = nullptr;
  for (auto& d : devices_) {
    for (auto& iface : d.interfaces) {
      const uint8_t actual = iface.function.kind;
      if (actual != kind && !(actual == kTablet && kind == kMouse)) continue;
      if (iface.token) {
        // Only one live peer for this class. Prefer its existing claim even
        // if an earlier slot has since become available.
        request_.token = iface.token;
        request_.kind = actual;
        return 0;
      }
      if (iface.failures >= kAttempts) continue;
      if (!candidate || (candidate->function.kind == kTablet && actual == kMouse)) {
        candidate = &iface;
        device = &d;
      }
    }
  }
  if (!candidate) return -ENXIO;
  const auto& f = candidate->function;
  if (candidate->needs_reset) {
    // A dead storage owner could have left a CBW, data stage or CSW
    // outstanding. HID only needs halt recovery after a failed interrupt.
    if ((client.storage && control(*device, 0x21, 0xff, 0, f.number)) ||
        !clear(*device, f.in.address) ||
        (client.storage && !clear(*device, f.out.address))) {
      ++candidate->failures;
      return -EIO;
    }
    if (client.storage) candidate->failures = 0;
  }
  candidate->needs_reset = client.storage;
  if (incarnation_ == UINT32_MAX) return -EIO;
  candidate->token = (request_.receiver << 32) | ++incarnation_;
  request_.token = candidate->token;
  request_.kind = f.kind;
  return 0;
}

int Bus::dispatch(Client& client) {
  Message& m = request_;
  const uint32_t payload = m.size;
  m.size = 0;
  if (m.op != Op::Transfer && payload) return -EINVAL;
  if (m.op == Op::Claim) return claim(client);
  if (m.op != Op::Check && m.op != (client.storage ? Op::Transfer : Op::Report))
    return -EINVAL;
  if (!m.token) return -ENODEV;
  for (auto& d : devices_) {
    for (auto& iface : d.interfaces) {
      const auto& f = iface.function;
      if (iface.token != m.token || client.storage != (f.kind == kStorage))
        continue;
      if (m.op == Op::Check) return 0;
      if (m.op == Op::Report) {
        begin(Op::Interrupt, d.handle);
        command_.endpoint = f.in.address;
        const int rc = call();
        if (rc == -EAGAIN && command_.status == -EAGAIN) {
          iface.failures = 0;
          return -EAGAIN;
        }
        if (rc || !command_.size || command_.size > f.in.packet) {
          iface.token = 0;
          iface.needs_reset = true;
          ++iface.failures;
          return rc == -ENODEV ? -ENODEV : -EIO;
        }
        iface.failures = 0;
      } else {
        if (m.in > 1 || !m.length || m.length > kMaxData ||
            payload != (m.in ? 0 : m.length)) return -EINVAL;
        begin(Op::Bulk, d.handle);
        command_.endpoint = m.in ? f.in.address : f.out.address;
        command_.in = m.in;
        command_.length = m.length;
        command_.size = payload;
        if (payload) memcpy(command_.data, m.data, payload);
        const int rc = call();
        if (rc || command_.size != (m.in ? m.length : 0)) {
          iface.token = 0;  // Uncertain completion: require BOT reset, no replay.
          return rc == -ENODEV ? -ENODEV : -EIO;
        }
      }
      m.size = command_.size;
      if (m.size) memcpy(m.data, command_.data, m.size);
      return 0;
    }
  }
  return -ENODEV;
}

bool Bus::serve(Client& client) {
  refresh_client(client);
  if (!client.peer.receive(request_)) return false;
  Message& m = request_;
  if (m.op == Op::Cancel) {
    // FIFO, one synchronous caller: the operation may already have completed,
    // or Peer::receive may have discarded an expired request. In neither
    // case may a storage client resume mid-command.
    if (m.id >= client.last_id) {
      client.last_id = m.id;
      revoke(client);
    }
    return true;
  }
  if (m.id <= client.last_id) return true;  // Never submit a duplicate OUT.
  client.last_id = m.id;
  const uint64_t controller = generation_;
  deadline_ = now_ms() + 2000;
  if (m.deadline < deadline_) deadline_ = m.deadline;
  int status = dispatch(client);
  refresh_controller();
  if (controller != generation_) {
    status = m.op == Op::Claim ? -ENXIO : -ENODEV;
    m.size = 0;
    m.token = 0;
  }
  // Peer::reply checks the original sender generation and deadline again.
  // If a completion was lost, force the driver to abandon its local state.
  if (!client.peer.reply(m, status) && m.token &&
      (m.op == Op::Transfer || m.op == Op::Report))
    revoke(client, m.token);
  return true;
}

int Bus::run() {
  daveos::service::notify_ready();
  for (;;) {
    refresh_controller();
    const bool hid_work = serve(hid_);
    const bool disk_work = serve(storage_);
    if (generation_ && now_ms() >= next_scan_) scan();
    if (failed_) return 1;

    // The controller is a synchronous peer, not an unsolicited event source.
    // Receive drains the class triggers. Periodic refresh also notices new
    // neighbors, lost wakes and revocation while idle without busy polling.
    pollfd fds[] = {{fd_, 0, 0}, {hid_.peer.trigger(), POLLIN, 0},
                    {storage_.peer.trigger(), POLLIN, 0}};
    const uint64_t now = now_ms();
    int wait = 100;
    if (hid_work || disk_work || (generation_ && next_scan_ <= now))
      wait = 0;
    else if (generation_ && next_scan_ - now < 100)
      wait = static_cast<int>(next_scan_ - now);
    if (poll(fds, 3, wait) < 0) {
      if (errno == EINTR) continue;
      return 1;
    }
    if (fds[0].revents) return 0;
  }
}

}  // namespace
}  // namespace usb::bus

int main() {
  daveos::service::Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok()) return 1;
  std::unique_ptr<usb::bus::Bus> bus(new (std::nothrow) usb::bus::Bus(ep));
  return bus ? bus->run() : 1;
}
