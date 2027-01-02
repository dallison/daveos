#include "dev/usb_peer.h"

#if DAVEOS_CONFIG_SERVICES

#include "irqsave.h"
#include "process.h"
#include "subspace/service_endpoint.h"
#include "thread.h"
#include "uaccess.h"

#include <atomic>
#include <new>
#include <utility>

namespace UsbPeer {
namespace {
using subspace::PrivateChannel;
constexpr auto kBus = DAVEOS_SERVICE_CLASS_USB_BUS;

struct Pair {
  PrivateChannel to_bus, from_bus;
  std::atomic<int> refs{1};
  void ref() { refs.fetch_add(1, std::memory_order_relaxed); }
  void put() {
    if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
  }

  KStatus init() {
    if (auto st = to_bus.create("usb.bus", DAVEOS_USB_PEER_SLOT); !st) return st;
    if (auto st = from_bus.create("usb.peer", DAVEOS_USB_PEER_SLOT); !st) return st;
    to_bus.trigger()->set_status_flags(VFS_O_NONBLOCK);
    from_bus.trigger()->set_status_flags(VFS_O_NONBLOCK);
    return kok();
  }
};

// The bus has one independent pair per spoke. A class driver must never
// be able to ask for the controller's channel, even with a known generation.
struct Spoke {
  uint32_t cls;
  KRefPtr<ServiceEndpoint> endpoint;
  KRefPtr<Pair> pair;
};
// boot.S does not run dynamic initializers.
constinit Spoke spokes[] = {{DAVEOS_SERVICE_CLASS_USB_XHCI, {}, {}},
                            {DAVEOS_SERVICE_CLASS_USB_HID, {}, {}},
                            {DAVEOS_SERVICE_CLASS_USB_STORAGE, {}, {}}};
KRefPtr<ServiceEndpoint> bus;

Spoke* find(uint32_t cls) {
  for (auto& s : spokes)
    if (s.cls == cls) return &s;
  return nullptr;
}

void update(ServiceEndpoint& ep, bool adding) {
  if (!member(ep.service_class())) return;
  KRefPtr<ServiceEndpoint> old;
  KRefPtr<Pair> retired[sizeof(spokes) / sizeof(spokes[0])];
  size_t n = 0;
  {
    IrqSave irq;
    auto* spoke = find(ep.service_class());
    auto& owner = spoke ? spoke->endpoint : bus;
    if (adding ? (ep.dead() || owner.get() == &ep) : owner.get() != &ep) return;
    old = std::move(owner);
    for (auto& s : spokes)
      if (!spoke || &s == spoke) retired[n++] = std::move(s.pair);
    if (adding) owner = KRefPtr<ServiceEndpoint>::share(&ep);
  }
  for (auto& pair : retired) {
    if (!pair) continue;
    pair->to_bus.wake();
    pair->from_bus.wake();
  }
}
}  // namespace

void online(ServiceEndpoint& ep) { update(ep, true); }
void offline(ServiceEndpoint& ep) { update(ep, false); }

KResult<int64_t> attach(ServiceEndpoint& ep, uintptr_t arg) {
  PollWaitScope unwind;
  DaveosUsbPeer out{};
  if (!UAccess::copyin(&out, arg, sizeof(out))) return kerr_t<int64_t>(KError::Fault);
  const bool is_bus = ep.service_class() == kBus;
  auto* spoke = find(is_bus ? out.target : ep.service_class());
  if (!spoke || out.check_only > 1 || (!is_bus && out.target != kBus))
    return kerr_t<int64_t>(KError::Perm);
  auto& local = is_bus ? bus : spoke->endpoint;
  auto& remote = is_bus ? spoke->endpoint : bus;
  auto live = [&] {
    return local.get() == &ep && !ep.dead() && remote && !remote->dead();
  };
  KRefPtr<Pair> pair;
  {
    IrqSave irq;
    if (!live()) return kerr_t<int64_t>(KError::Again);
    if (spoke->pair && out.local_generation == ep.generation() &&
        out.remote_generation == remote->generation()) return int64_t{0};
    if (out.check_only) return kerr_t<int64_t>(KError::Again);
    out.local_generation = ep.generation();
    out.remote_generation = remote->generation();
    pair = spoke->pair;
  }
  if (!pair) {
    auto fresh = KRefPtr<Pair>::adopt(new (std::nothrow) Pair);
    if (!fresh) return kerr_t<int64_t>(KError::Nomem);
    if (auto st = fresh->init(); !st) return kerr_t<int64_t>(st.error());
    IrqSave irq;
    if (!live() || remote->generation() != out.remote_generation)
      return kerr_t<int64_t>(KError::Again);
    if (!spoke->pair) spoke->pair = std::move(fresh);
    pair = spoke->pair;
  }

  auto& table = Process::current->fds;
  struct Installed { int fd; File* file; } installed[6];
  size_t count = 0;
  KError error = KError::Ok;
  auto share = [&](const KRefPtr<File>& file) -> int32_t {
    if (error != KError::Ok) return -1;
    auto fd = table.share_file(file.get(), /*cloexec=*/true);
    if (!fd) {
      error = fd.error();
      return -1;
    }
    installed[count++] = Installed{*fd, file.get()};
    return *fd;
  };
  auto describe = [&](const PrivateChannel& ch) {
    return DaveosServiceChannel{share(ch.control_file()), share(ch.buffer_file()),
                                share(ch.trigger()), PrivateChannel::kSlots,
                                static_cast<int32_t>(ch.slot_size()), PrivateChannel::kUserId};
  };
  out.rx = describe(is_bus ? pair->to_bus : pair->from_bus);
  out.tx = describe(is_bus ? pair->from_bus : pair->to_bus);
  if (error == KError::Ok && !UAccess::copyout(arg, &out, sizeof(out))) error = KError::Fault;
  if (error == KError::Ok) {
    IrqSave irq;
    if (live() && spoke->pair == pair) return int64_t{1};
    error = KError::Again;
  }
  // Pair pins the files, but a sibling could already have reused an fd.
  while (count) {
    auto& entry = installed[--count];
    if (table.file(entry.fd) == entry.file) (void)table.close(entry.fd);
  }
  return kerr_t<int64_t>(error);
}
}  // namespace UsbPeer
#endif
