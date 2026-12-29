/*
 * Device nodes whose driver is a user process. ServiceDevice is the
 * LoadedDevice an application opens; it forwards ioctls to the live
 * ServiceEndpoint. The supervisor holds a ServiceBindingDevice, which
 * reserves the node, and the driver holds a ServiceEndpointDevice.
 */
#include "subspace/service_endpoint.h"

#include "board.h"
#include "dev/hw_grant.h"
#include "dev_registry.h"
#include "file.h"
#include "gpio_abi.h"
#include "kmod_api.h"
#include "ns.h"
#include "process.h"
#include "uaccess.h"

#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <string_view>

namespace {

struct ServiceClass {
  uint32_t id;
  const char* name;
  const char* path;
  uint32_t rdev;
  uint32_t mode;
  uint32_t transport; /* unless the supervisor chooses */
  uint32_t max_payload; /* of a read or write; 0 for neither */
  std::span<const ServiceIoctl> ioctls;
  HwGrantManifest grants;
};

using davesvc::phaser::ServiceReply;
using davesvc::phaser::ServiceRequest;

template <class T>
T load(const void* in) {
  T value;
  memcpy(&value, in, sizeof(value));
  return value;
}

template <size_t N>
void copy_string(char (&dst)[N], std::string_view src) {
  const size_t n = src.size() < N - 1 ? src.size() : N - 1;
  memcpy(dst, src.data(), n);
  dst[n] = '\0';
}

constexpr ServiceIoctl kGpioIoctls[] = {
    {DAVEOS_GPIO_GET_CHIPINFO, 0, sizeof(DaveosGpioChipInfo),
     [](const void*, ServiceRequest& msg) {
       msg.mutable_gpio_get_chip_info()->set_reserved(0);
     },
     [](const ServiceReply& msg, void* out) {
       if (!msg.has_gpio_chip_info()) {
         return false;
       }
       const auto& chip = msg.gpio_chip_info();
       DaveosGpioChipInfo info{};
       copy_string(info.name, chip.name());
       copy_string(info.label, chip.label());
       info.lines = chip.lines();
       info.flags = chip.flags();
       memcpy(out, &info, sizeof(info));
       return true;
     }},
    {DAVEOS_GPIO_SET_CONFIG, sizeof(DaveosGpioConfig), 0,
     [](const void* in, ServiceRequest& msg) {
       const auto cfg = load<DaveosGpioConfig>(in);
       auto* m = msg.mutable_gpio_set_config();
       m->set_offset(cfg.offset);
       m->set_flags(cfg.flags);
     },
     nullptr},
    {DAVEOS_GPIO_GET_VALUES, sizeof(DaveosGpioValues),
     sizeof(DaveosGpioValues),
     [](const void* in, ServiceRequest& msg) {
       msg.mutable_gpio_get_values()->set_mask(load<DaveosGpioValues>(in).mask);
     },
     [](const ServiceReply& msg, void* out) {
       if (!msg.has_gpio_values()) {
         return false;
       }
       const auto& m = msg.gpio_values();
       const DaveosGpioValues v{m.mask(), m.bits()};
       memcpy(out, &v, sizeof(v));
       return true;
     }},
    {DAVEOS_GPIO_SET_VALUES, sizeof(DaveosGpioValues), 0,
     [](const void* in, ServiceRequest& msg) {
       const auto v = load<DaveosGpioValues>(in);
       auto* m = msg.mutable_gpio_set_values();
       m->set_mask(v.mask);
       m->set_bits(v.bits);
     },
     nullptr},
};

static_assert(sizeof(DaveosGpioChipInfo) <= ServiceEndpoint::kMaxArg);

#if defined(BOARD_GPIO_BASE_PHYS)
constexpr HwMmioGrant kGpioMmio[] = {
    {BOARD_GPIO_BASE_PHYS, 0x1000, /*mappable=*/true, /*readonly=*/false},
};
constexpr HwGrantManifest kGpioGrants{kGpioMmio, 1, nullptr, 0,
                                      /*allow_dma=*/false};
#else
constexpr HwGrantManifest kGpioGrants{};
#endif

#if BOARD_VIRTIO_MMIO_COUNT > 0
constexpr HwMmioGrant kBenchMmio[] = {
    /* Sub-page mediated slot (0x200 bytes): never mapped raw. */
    {BOARD_VIRTIO_MMIO_BASE_PHYS, BOARD_VIRTIO_MMIO_SIZE, /*mappable=*/false,
     /*readonly=*/true},
    /* Full-page dedicated read-only MMIO for mapping/revocation tests. */
    {BOARD_VIRTIO_MMIO_BASE_PHYS, 0x1000, /*mappable=*/true, /*readonly=*/true},
    /* Last slot, mediated read/write: the shape a userspace virtio driver
     * gets for its registers (Phase D), on a slot the kernel does not use. */
    {BOARD_VIRTIO_MMIO_BASE_PHYS +
         (BOARD_VIRTIO_MMIO_COUNT - 1u) * BOARD_VIRTIO_MMIO_SIZE,
     BOARD_VIRTIO_MMIO_SIZE, /*mappable=*/false, /*readonly=*/false},
};
constexpr HwIrqGrant kBenchIrqs[] = {
    {BOARD_IRQ_VIRTIO_BASE},
};
constexpr HwGrantManifest kBenchGrants{kBenchMmio, 3, kBenchIrqs, 1,
                                       /*allow_dma=*/true};
#else
constexpr HwGrantManifest kBenchGrants{nullptr, 0, nullptr, 0,
                                       /*allow_dma=*/true};
#endif

constexpr ServiceClass kClasses[] = {
    {DAVEOS_SERVICE_CLASS_GPIO, "gpiochip0", "/dev/gpiochip0",
     DAVEOS_GPIO_RDEV(0), 0666, DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 0,
     kGpioIoctls, kGpioGrants},
    {DAVEOS_SERVICE_CLASS_BENCH, "svcbench", DAVEOS_SVCBENCH_PATH,
     DAVEOS_SVCBENCH_RDEV, 0600, DAVEOS_SERVICE_TRANSPORT_SUBSPACE,
     DAVEOS_SVCBENCH_MAX, {}, kBenchGrants},
};

/* Never reused, so a reply can not match a later service or binding. */
uint64_t g_generation;
uint64_t g_object_id;

/* The live endpoint of one binding, shared with the registered prototype. */
class ServiceSlot {
 public:
  ServiceSlot(const ServiceClass& cls, uint32_t transport)
      : cls_(cls), transport_(transport) {}

  void ref() { ref_++; }
  void put() {
    if (--ref_ == 0) {
      delete this;
    }
  }

  [[nodiscard]] const ServiceClass& cls() const { return cls_; }
  [[nodiscard]] uint32_t transport() const { return transport_; }
  [[nodiscard]] KRefPtr<ServiceEndpoint> live() const {
    return endpoint_ && !endpoint_->dead() ? endpoint_
                                           : KRefPtr<ServiceEndpoint>();
  }
  void set(KRefPtr<ServiceEndpoint> ep) { endpoint_ = std::move(ep); }
  [[nodiscard]] KRefPtr<ServiceEndpoint> take() { return std::move(endpoint_); }

 private:
  ~ServiceSlot() = default;
  friend class KRefPtr<ServiceSlot>;

  const ServiceClass& cls_;
  const uint32_t transport_;
  KRefPtr<ServiceEndpoint> endpoint_;
  int ref_ = 1;
};

class ServiceDevice final : public LoadedDevice {
 public:
  explicit ServiceDevice(KRefPtr<ServiceSlot> slot)
      : LoadedDevice(slot->cls().rdev, slot->cls().name, 0),
        slot_(std::move(slot)) {}

  ~ServiceDevice() override {
    if (object_) {
      endpoint_->release(object_.release());
    }
  }

  /* DevRegistry calls this while walking its list, so it must not sleep. */
  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override {
    auto endpoint = slot_->live();
    if (!endpoint) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nxio);
    }
    std::unique_ptr<ServiceDevice> inst(
        new (std::nothrow) ServiceDevice(slot_, endpoint, flags));
    if (!inst) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
    }
    auto object = endpoint->add_object(++g_object_id);
    if (!object) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(object.error());
    }
    inst->object_ = std::move(*object);
    return std::unique_ptr<LoadedDevice>(std::move(inst));
  }

  [[nodiscard]] KResult<int64_t> read(uintptr_t buf, size_t len) override {
    return transfer(/*write=*/false, buf, len);
  }
  [[nodiscard]] KResult<int64_t> write(uintptr_t buf, size_t len) override {
    return transfer(/*write=*/true, buf, len);
  }

  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req,
                                       uintptr_t arg) override {
    const ServiceIoctl* op = nullptr;
    for (const ServiceIoctl& candidate : slot_->cls().ioctls) {
      if (candidate.request == req) {
        op = &candidate;
        break;
      }
    }
    if (op == nullptr) {
      return kerr_t<int64_t>(KError::Notsup);
    }
    alignas(8) uint8_t in[ServiceEndpoint::kMaxArg];
    if (op->in_len != 0 && !UAccess::copyin(in, arg, op->in_len)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    /* The endpoint this file was opened on. A restarted service has new
     * state, so an old file reports EIO instead of moving to it. */
    return endpoint_->submit(object_->id, *op, in, arg);
  }

 private:
  ServiceDevice(KRefPtr<ServiceSlot> slot, KRefPtr<ServiceEndpoint> endpoint,
                int flags)
      : LoadedDevice(slot->cls().rdev, slot->cls().name, flags),
        slot_(std::move(slot)),
        endpoint_(std::move(endpoint)) {}

  [[nodiscard]] KResult<int64_t> transfer(bool write, uintptr_t buf,
                                          size_t len) {
    if (slot_->cls().max_payload == 0) {
      /* Matches a module that supplies no read or write operation. */
      return kerr_t<int64_t>(KError::Fault);
    }
    return endpoint_->transfer(object_->id, write, buf, len);
  }

  KRefPtr<ServiceSlot> slot_;
  /* Both null on the registered prototype. */
  KRefPtr<ServiceEndpoint> endpoint_;
  std::unique_ptr<ServiceObject> object_;
};

KResult<int> install_cloexec(std::unique_ptr<Device> dev) {
  auto file = File::adopt_device(std::move(dev), VFS_O_RDWR);
  if (!file) {
    return kerr_t<int>(KError::Nomem);
  }
  return Process::current->fds.share_file(file.get(), /*cloexec=*/true);
}

/* The replies channel's subscriber trigger. An eventfd would need a kernel
 * thread to act on it; this finishes the calls on the driver's own thread. */
class ServiceDoorbellDevice final : public Device {
 public:
  explicit ServiceDoorbellDevice(KRefPtr<ServiceEndpoint> ep)
      : endpoint_(std::move(ep)) {}

  [[nodiscard]] uint32_t mode() const override { return VFS_S_IFCHR | 0600; }
  [[nodiscard]] KResult<int64_t> write(uintptr_t, size_t len) override {
    if (len != sizeof(uint64_t)) {
      return kerr_t<int64_t>(KError::Inval);
    }
    if (!endpoint_->drain_replies()) {
      return kerr_t<int64_t>(KError::Io);
    }
    return static_cast<int64_t>(len);
  }

 private:
  KRefPtr<ServiceEndpoint> endpoint_;
};

class ServiceEndpointDevice final : public Device {
 public:
  explicit ServiceEndpointDevice(KRefPtr<ServiceEndpoint> ep)
      : endpoint_(std::move(ep)) {}

  ~ServiceEndpointDevice() override { endpoint_->shutdown(); }

  [[nodiscard]] uint32_t mode() const override { return VFS_S_IFCHR | 0600; }

  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req,
                                       uintptr_t arg) override {
    if (req == DAVEOS_SERVICE_IOC_ATTACH) {
      return attach(arg);
    }
    if (req == DAVEOS_SERVICE_IOC_STATS) {
      const DaveosServiceStats stats = endpoint_->stats();
      if (!UAccess::copyout(arg, &stats, sizeof(stats))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    if (req == DAVEOS_SERVICE_IOC_MMIO_MAP) {
      DaveosServiceMmioMap m{};
      if (!UAccess::copyin(&m, arg, sizeof(m))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (auto st = endpoint_->grants().map_mmio(m.grant_id, &m); !st) {
        return kerr_t<int64_t>(st.error());
      }
      if (!UAccess::copyout(arg, &m, sizeof(m))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    if (req == DAVEOS_SERVICE_IOC_MMIO_RW) {
      DaveosServiceMmioRw rw{};
      if (!UAccess::copyin(&rw, arg, sizeof(rw))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (auto st = endpoint_->grants().mmio_rw(&rw); !st) {
        return kerr_t<int64_t>(st.error());
      }
      if (rw.is_write == 0 && !UAccess::copyout(arg, &rw, sizeof(rw))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    if (req == DAVEOS_SERVICE_IOC_IRQ_ATTACH) {
      DaveosServiceIrqAttach ia{};
      if (!UAccess::copyin(&ia, arg, sizeof(ia))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      auto fd = endpoint_->grants().attach_irq(ia.grant_id);
      if (!fd) {
        return kerr_t<int64_t>(fd.error());
      }
      ia.event_fd = *fd;
      if (!UAccess::copyout(arg, &ia, sizeof(ia))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    if (req == DAVEOS_SERVICE_IOC_IRQ_ACK) {
      uint32_t grant_id = 0;
      if (!UAccess::copyin(&grant_id, arg, sizeof(grant_id))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (auto st = endpoint_->grants().ack_irq(grant_id); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{0};
    }
    if (req == DAVEOS_SERVICE_IOC_DMA_ALLOC) {
      DaveosServiceDmaAlloc da{};
      if (!UAccess::copyin(&da, arg, sizeof(da))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (auto st = endpoint_->grants().alloc_dma(&da); !st) {
        return kerr_t<int64_t>(st.error());
      }
      if (!UAccess::copyout(arg, &da, sizeof(da))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    if (req == DAVEOS_SERVICE_IOC_DMA_FREE) {
      DaveosServiceDmaFree df{};
      if (!UAccess::copyin(&df, arg, sizeof(df))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (auto st = endpoint_->grants().free_dma(df); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{0};
    }
    if (req == DAVEOS_SERVICE_IOC_PINMUX_INFO) {
      DaveosServicePinmuxInfo pi{hw_pinmux_reserved()};
      if (!UAccess::copyout(arg, &pi, sizeof(pi))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    if (req == DAVEOS_SERVICE_IOC_PINMUX_CLAIM) {
      DaveosServicePinmuxClaim pc{};
      if (!UAccess::copyin(&pc, arg, sizeof(pc))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (auto st = endpoint_->grants().claim_pinmux(pc.mask); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{0};
    }
    return kerr_t<int64_t>(KError::Inval);
  }

  [[nodiscard]] KResult<int64_t> read(uintptr_t buf, size_t len) override {
    return endpoint_->receive(buf, len);
  }
  [[nodiscard]] KResult<int64_t> write(uintptr_t buf, size_t len) override {
    return endpoint_->reply(buf, len);
  }

  /* Requests are only readable here on a pipe. Shutdown signals the request
   * trigger, so waiting on that is enough for a channel. */
  [[nodiscard]] uint16_t poll(uint16_t events) const override {
    Pipe* pipe = endpoint_->pipe();
    uint16_t ready = 0;
    if (pipe != nullptr) {
      ready = pipe->poll(/*write_end=*/false, events & DAVEOS_POLLIN);
    }
    return endpoint_->dead() ? static_cast<uint16_t>(ready | DAVEOS_POLLHUP)
                             : ready;
  }
  void poll_subscribe(PollWaiter& w) override {
    if (Pipe* pipe = endpoint_->pipe()) {
      pipe->poll_subscribe(w);
    } else {
      trigger()->poll_subscribe(w);
    }
  }
  void poll_unsubscribe(PollWaiter& w) override {
    if (Pipe* pipe = endpoint_->pipe()) {
      pipe->poll_unsubscribe(w);
    } else {
      trigger()->poll_unsubscribe(w);
    }
  }

 private:
  [[nodiscard]] Device* trigger() const {
    return endpoint_->requests().trigger()->device();
  }

  [[nodiscard]] KResult<int64_t> attach(uintptr_t arg) {
    if (attached_) {
      return kerr_t<int64_t>(KError::Busy);
    }
    attached_ = true;
    int fds[7];
    size_t count = 0;
    KError error = KError::Ok;
    auto keep = [&](KResult<int> fd) -> int32_t {
      if (!fd) {
        error = error == KError::Ok ? fd.error() : error;
        return -1;
      }
      fds[count++] = *fd;
      return *fd;
    };
    auto share = [&](const KRefPtr<File>& file) {
      return keep(Process::current->fds.share_file(file.get(),
                                                   /*cloexec=*/true));
    };
    auto describe = [&](const subspace::PrivateChannel& ch) {
      DaveosServiceChannel out{};
      out.ccb_fd = share(ch.control_file());
      out.buffer_fd = share(ch.buffer_file());
      out.trigger_fd = share(ch.trigger());
      out.num_slots = subspace::PrivateChannel::kSlots;
      out.slot_size = static_cast<int32_t>(ch.slot_size());
      out.user_id = subspace::PrivateChannel::kUserId;
      return out;
    };
    DaveosServiceAttach out{};
    out.message_max = static_cast<uint32_t>(endpoint_->message_max());
    if (endpoint_->pipe() != nullptr) {
      out.transport = DAVEOS_SERVICE_TRANSPORT_PIPE;
      out.requests = out.replies = DaveosServiceChannel{-1, -1, -1, 0, 0, 0};
      out.doorbell_fd = -1;
    } else {
      out.transport = DAVEOS_SERVICE_TRANSPORT_SUBSPACE;
      out.requests = describe(endpoint_->requests());
      out.replies = describe(endpoint_->replies());
      std::unique_ptr<Device> bell(new (std::nothrow)
                                       ServiceDoorbellDevice(endpoint_));
      out.doorbell_fd = bell ? keep(install_cloexec(std::move(bell)))
                             : keep(kerr_t<int>(KError::Nomem));
    }
    if (error == KError::Ok && !UAccess::copyout(arg, &out, sizeof(out))) {
      error = KError::Fault;
    }
    if (error == KError::Ok) {
      return int64_t{0};
    }
    while (count > 0) {
      (void)Process::current->fds.close(fds[--count]);
    }
    attached_ = false;
    return kerr_t<int64_t>(error);
  }

  KRefPtr<ServiceEndpoint> endpoint_;
  bool attached_ = false;
};

class ServiceBindingDevice final : public Device {
 public:
  explicit ServiceBindingDevice(KRefPtr<ServiceSlot> slot)
      : slot_(std::move(slot)) {}

  ~ServiceBindingDevice() override {
    DevRegistry::remove(slot_->cls().rdev);
    /* An unsupervised service must not keep serving. */
    if (auto ep = slot_->take()) {
      ep->shutdown();
    }
  }

  [[nodiscard]] uint32_t mode() const override { return VFS_S_IFCHR | 0600; }

  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req, uintptr_t) override {
    if (req != DAVEOS_SERVICE_IOC_ENDPOINT) {
      return kerr_t<int64_t>(KError::Inval);
    }
    if (creating_ || slot_->live()) {
      return kerr_t<int64_t>(KError::Busy);
    }
    /* Creating the channel can sleep. */
    creating_ = true;
    auto fd = make_endpoint();
    creating_ = false;
    if (!fd) {
      return kerr_t<int64_t>(fd.error());
    }
    return static_cast<int64_t>(*fd);
  }

 private:
  [[nodiscard]] KResult<int> make_endpoint() {
    auto ep = ServiceEndpoint::create(++g_generation, slot_->transport(),
                                      slot_->cls().max_payload,
                                      slot_->cls().grants);
    if (!ep) {
      return kerr_t<int>(KError::Nomem);
    }
    std::unique_ptr<Device> dev(new (std::nothrow) ServiceEndpointDevice(ep));
    if (!dev) {
      return kerr_t<int>(KError::Nomem);
    }
    auto fd = install_cloexec(std::move(dev));
    if (fd) {
      slot_->set(std::move(ep));
    }
    return fd;
  }

  KRefPtr<ServiceSlot> slot_;
  bool creating_ = false;
};

}  // namespace

KResult<int> service_bind(uint32_t service_class, uint32_t transport) {
  /* The same authority as loading the driver as a module. */
  if (!Ns::capable(Ns::init_user(), Ns::kCapSysModule)) {
    return kerr_t<int>(KError::Perm);
  }
  const ServiceClass* cls = nullptr;
  for (const ServiceClass& candidate : kClasses) {
    if (candidate.id == service_class) {
      cls = &candidate;
    }
  }
  if (cls == nullptr || transport > DAVEOS_SERVICE_TRANSPORT_PIPE) {
    return kerr_t<int>(KError::Inval);
  }
  if (transport == DAVEOS_SERVICE_TRANSPORT_DEFAULT) {
    transport = cls->transport;
  }
  auto slot = KRefPtr<ServiceSlot>::adopt(new (std::nothrow)
                                              ServiceSlot(*cls, transport));
  if (!slot) {
    return kerr_t<int>(KError::Nomem);
  }
  std::unique_ptr<LoadedDevice> proto(new (std::nothrow) ServiceDevice(slot));
  if (!proto) {
    return kerr_t<int>(KError::Nomem);
  }
  if (auto st = DevRegistry::add(std::move(proto)); !st) {
    return kerr_t<int>(st.error() == KError::Exist ? KError::Busy : st.error());
  }
  /* The binding's destructor removes the registration from here on. */
  std::unique_ptr<Device> binding(new (std::nothrow)
                                      ServiceBindingDevice(slot));
  if (!binding) {
    DevRegistry::remove(cls->rdev);
    return kerr_t<int>(KError::Nomem);
  }
  int mk = daveos_mknod_chr(cls->path, cls->rdev, cls->mode);
  if (mk != 0 && mk != -DAVEOS_EEXIST) {
    /* Usable without a filesystem: the caller can still serve the node. */
    daveos_kmod_log("service: device node was not created\n");
  }
  return install_cloexec(std::move(binding));
}
