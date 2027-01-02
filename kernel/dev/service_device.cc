/*
 * Device nodes whose driver is a user process. ServiceDevice is the
 * LoadedDevice an application opens; it forwards ioctls to the live
 * ServiceEndpoint. The supervisor holds a ServiceBindingDevice, which
 * reserves the node, and the driver holds a ServiceEndpointDevice.
 */
#include "subspace/service_endpoint.h"

#include "blkopen.h"
#include "board.h"
#include "dev/hw_grant.h"
#include "dev/service_net.h"
#include "dev/service_peer.h"
#include "net_peer_abi.h"
#include "dev/service_ramfb.h"
#include "dev/service_transport.h"
#include "dev/service_blk.h"
#include "dev/service_usb.h"
#include "dev/usb_peer.h"
#if DAVEOS_CONFIG_USB_XHCI
#include "dev/service_xhci.h"
#include "xhci_grant.h"
#endif
#include "dev/service_wifi.h"
#include "dev_registry.h"
#include "file.h"
#include "fs.h"
#include "gpio_abi.h"
#include "input.h"
#include "net.h"
#include "pcm_abi.h"
#include "kmod_api.h"
#include "landlock.h"
#include "loop.h"
#include "ns.h"
#include "poll.h"
#include "irqsave.h"
#include "poll_wait.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "uaccess.h"
#include "udp.h"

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

constexpr ServiceIoctl kPcmIoctls[] = {
    {DAVEOS_PCM_GET_PARAMS, 0, sizeof(DaveOsPcmParams),
     [](const void*, ServiceRequest& msg) {
       msg.mutable_driver_io()->set_op(DAVEOS_PCM_GET_PARAMS);
     },
     [](const ServiceReply& rep, void* out) {
       if (!rep.has_driver_io()) return false;
       DaveOsPcmParams p{rep.driver_io().arg0(),
                         static_cast<uint16_t>(rep.driver_io().arg1()),
                         static_cast<uint16_t>(rep.driver_io().arg2())};
       memcpy(out, &p, sizeof(p));
       return true;
     }},
    {DAVEOS_PCM_SET_PARAMS, sizeof(DaveOsPcmParams), sizeof(DaveOsPcmParams),
     [](const void* in, ServiceRequest& msg) {
       const auto p = load<DaveOsPcmParams>(in);
       auto* m = msg.mutable_driver_io();
       m->set_op(DAVEOS_PCM_SET_PARAMS);
       m->set_arg0(p.rate);
       m->set_arg1(p.channels);
       m->set_arg2(p.format);
     },
     [](const ServiceReply& rep, void* out) {
       if (!rep.has_driver_io()) return false;
       DaveOsPcmParams p{rep.driver_io().arg0(),
                         static_cast<uint16_t>(rep.driver_io().arg1()),
                         static_cast<uint16_t>(rep.driver_io().arg2())};
       memcpy(out, &p, sizeof(p));
       return true;
     }},
};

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

#if BOARD_VIRTIO_MMIO_COUNT > 0
/* One mediated RW grant (and IRQ) per virtio-mmio slot; the grant index is
 * the slot index a virtionetd driver probes. */
#define NIC_VIRTIO_SLOT(i)                                                     \
  {BOARD_VIRTIO_MMIO_BASE_PHYS + (i) * BOARD_VIRTIO_MMIO_SIZE,                \
   BOARD_VIRTIO_MMIO_SIZE, /*mappable=*/false, /*readonly=*/false}
constexpr HwMmioGrant kNicMmio[] = {
    NIC_VIRTIO_SLOT(0),  NIC_VIRTIO_SLOT(1),  NIC_VIRTIO_SLOT(2),
    NIC_VIRTIO_SLOT(3),  NIC_VIRTIO_SLOT(4),  NIC_VIRTIO_SLOT(5),
    NIC_VIRTIO_SLOT(6),  NIC_VIRTIO_SLOT(7),  NIC_VIRTIO_SLOT(8),
    NIC_VIRTIO_SLOT(9),  NIC_VIRTIO_SLOT(10), NIC_VIRTIO_SLOT(11),
    NIC_VIRTIO_SLOT(12), NIC_VIRTIO_SLOT(13), NIC_VIRTIO_SLOT(14),
    NIC_VIRTIO_SLOT(15), NIC_VIRTIO_SLOT(16), NIC_VIRTIO_SLOT(17),
    NIC_VIRTIO_SLOT(18), NIC_VIRTIO_SLOT(19), NIC_VIRTIO_SLOT(20),
    NIC_VIRTIO_SLOT(21), NIC_VIRTIO_SLOT(22), NIC_VIRTIO_SLOT(23),
    NIC_VIRTIO_SLOT(24), NIC_VIRTIO_SLOT(25), NIC_VIRTIO_SLOT(26),
    NIC_VIRTIO_SLOT(27), NIC_VIRTIO_SLOT(28), NIC_VIRTIO_SLOT(29),
    NIC_VIRTIO_SLOT(30), NIC_VIRTIO_SLOT(31),
};
#undef NIC_VIRTIO_SLOT
#define NIC_VIRTIO_IRQ(i) {BOARD_IRQ_VIRTIO_BASE + (i)}
constexpr HwIrqGrant kNicIrqs[] = {
    NIC_VIRTIO_IRQ(0),  NIC_VIRTIO_IRQ(1),  NIC_VIRTIO_IRQ(2),
    NIC_VIRTIO_IRQ(3),  NIC_VIRTIO_IRQ(4),  NIC_VIRTIO_IRQ(5),
    NIC_VIRTIO_IRQ(6),  NIC_VIRTIO_IRQ(7),  NIC_VIRTIO_IRQ(8),
    NIC_VIRTIO_IRQ(9),  NIC_VIRTIO_IRQ(10), NIC_VIRTIO_IRQ(11),
    NIC_VIRTIO_IRQ(12), NIC_VIRTIO_IRQ(13), NIC_VIRTIO_IRQ(14),
    NIC_VIRTIO_IRQ(15), NIC_VIRTIO_IRQ(16), NIC_VIRTIO_IRQ(17),
    NIC_VIRTIO_IRQ(18), NIC_VIRTIO_IRQ(19), NIC_VIRTIO_IRQ(20),
    NIC_VIRTIO_IRQ(21), NIC_VIRTIO_IRQ(22), NIC_VIRTIO_IRQ(23),
    NIC_VIRTIO_IRQ(24), NIC_VIRTIO_IRQ(25), NIC_VIRTIO_IRQ(26),
    NIC_VIRTIO_IRQ(27), NIC_VIRTIO_IRQ(28), NIC_VIRTIO_IRQ(29),
    NIC_VIRTIO_IRQ(30), NIC_VIRTIO_IRQ(31),
};
#undef NIC_VIRTIO_IRQ
constexpr size_t kNicSlots =
    BOARD_VIRTIO_MMIO_COUNT < 32u ? BOARD_VIRTIO_MMIO_COUNT : 32u;
constexpr HwGrantManifest kNicGrants{kNicMmio, kNicSlots, kNicIrqs, kNicSlots,
                                     true, service_nic_quiesce, /*virtio_id=*/1};
constexpr HwGrantManifest kBlkGrants{kNicMmio, kNicSlots, kNicIrqs, kNicSlots,
                                     true, service_nic_quiesce, /*virtio_id=*/2};
constexpr HwGrantManifest kSndGrants{kNicMmio, kNicSlots, kNicIrqs, kNicSlots,
                                     true, service_nic_quiesce, /*virtio_id=*/25};
constexpr HwGrantManifest kInputGrants{kNicMmio, kNicSlots, kNicIrqs, kNicSlots,
                                       true, service_nic_quiesce, /*virtio_id=*/18};
#elif defined(BOARD_GENET_BASE_PHYS)
/* GENET register + descriptor-SRAM window (BCM2711 DT reg size 0x8000),
 * mediated only: descriptor and ring registers are never mapped raw. */
constexpr HwMmioGrant kNicMmio[] = {
    {BOARD_GENET_BASE_PHYS, 0x8000, /*mappable=*/false, /*readonly=*/false},
};
constexpr HwIrqGrant kNicIrqs[] = {{BOARD_IRQ_GENET}};
constexpr HwGrantManifest kNicGrants{kNicMmio, 1, kNicIrqs, 1,
                                     /*allow_dma=*/true, service_nic_quiesce};
constexpr HwGrantManifest kBlkGrants{};
constexpr HwGrantManifest kSndGrants{};
#else
constexpr HwGrantManifest kNicGrants{nullptr, 0, nullptr, 0,
                                     /*allow_dma=*/true};
constexpr HwGrantManifest kBlkGrants{};
constexpr HwGrantManifest kSndGrants{};
#endif

constexpr ServiceClass kClasses[] = {
    {DAVEOS_SERVICE_CLASS_GPIO, "gpiochip0", "/dev/gpiochip0",
     DAVEOS_GPIO_RDEV(0), 0666, DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 0,
     kGpioIoctls, kGpioGrants},
    {DAVEOS_SERVICE_CLASS_BENCH, "svcbench", DAVEOS_SVCBENCH_PATH,
     DAVEOS_SVCBENCH_RDEV, 0600, DAVEOS_SERVICE_TRANSPORT_SUBSPACE,
     DAVEOS_SVCBENCH_MAX, {}, kBenchGrants},
    {DAVEOS_SERVICE_CLASS_NET, "net", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 65536, {}, {}},
    {DAVEOS_SERVICE_CLASS_NETNIC, "netnic", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 0, {}, kNicGrants},
    {DAVEOS_SERVICE_CLASS_FS, "fs", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 65536, {}, {}},
    {DAVEOS_SERVICE_CLASS_EXT4, "ext4", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 65536, {}, {}},
    {DAVEOS_SERVICE_CLASS_RAMFB, "ramfb", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 65536, {}, {}},
#if DAVEOS_CONFIG_USB_XHCI
    {DAVEOS_SERVICE_CLASS_USB_XHCI, "usb-xhci", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 0, {}, {}},
    {DAVEOS_SERVICE_CLASS_USB_BUS, "usb-bus", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 0, {}, {}},
    {DAVEOS_SERVICE_CLASS_USB_HID, "usb-hid", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 0, {}, {}},
    {DAVEOS_SERVICE_CLASS_USB_STORAGE, "usb-storage", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 65536, {}, {}},
#endif
    {DAVEOS_SERVICE_CLASS_VIRTIO_BLK, "virtio-blk", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 65536, {}, kBlkGrants},
    {DAVEOS_SERVICE_CLASS_VIRTIO_SND, "pcm0", "/dev/pcm0", DAVEOS_PCM0_RDEV,
     0666, DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 65536, kPcmIoctls, kSndGrants},
#if DAVEOS_CONFIG_LOOP
    {DAVEOS_SERVICE_CLASS_LOOP, "loop", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, DAVEOS_BLK_MAX_IO, {}, {}},
#endif
#if BOARD_VIRTIO_MMIO_COUNT > 0
    {DAVEOS_SERVICE_CLASS_VIRTIO_INPUT, "virtio-input", nullptr, 0, 0,
     DAVEOS_SERVICE_TRANSPORT_SUBSPACE, 0, {}, kInputGrants},
#endif
};

/* Never reused, so a reply can not match a later service or binding. */
uint64_t g_generation;
uint64_t g_object_id;

/* The live endpoint of one binding, shared with the registered prototype. */
class ServiceSlot {
 public:
  ServiceSlot(const ServiceClass& cls, uint32_t transport, uint32_t instance,
              const HwGrantManifest& grants)
      : cls_(cls), transport_(transport), instance_(instance), grants_(grants) {}

  void ref() { ref_++; }
  void put() {
    if (--ref_ == 0) {
      delete this;
    }
  }

  [[nodiscard]] const ServiceClass& cls() const { return cls_; }
  [[nodiscard]] uint32_t transport() const { return transport_; }
  [[nodiscard]] uint32_t instance() const { return instance_; }
  [[nodiscard]] const HwGrantManifest& grants() const { return grants_; }
  [[nodiscard]] KRefPtr<ServiceSlot>& reservation() const;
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
  const uint32_t instance_;
  const HwGrantManifest grants_;
  KRefPtr<ServiceEndpoint> endpoint_;
  int ref_ = 1;
};

/* Classes without a fixed character node reserve their class at bind time.
 * Devices they announce later belong to the specific endpoint generation. */
Mutex g_slot_lock;
KRefPtr<ServiceSlot> g_slots[DAVEOS_SERVICE_CLASS_USB_HID + 1];
KRefPtr<ServiceSlot> g_nic_slots[DAVEOS_NETNIC_MAX];

KRefPtr<ServiceSlot>& ServiceSlot::reservation() const {
  return cls_.id == DAVEOS_SERVICE_CLASS_NETNIC ? g_nic_slots[instance_] : g_slots[cls_.id];
}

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
    if (endpoint_->is_net()) {
      if (Ns::current_net() != Ns::init_net()) {
        return kerr_t<int64_t>(KError::Perm);
      }
      /* A NET doorbell also completes ordinary socket RPCs. */
      service_net_drain(*endpoint_);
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
    switch (req) {
      case DAVEOS_SERVICE_IOC_ATTACH:
        return attach(arg);
      case DAVEOS_SERVICE_IOC_USB_PEER:
        if (!attached_ || !UsbPeer::member(endpoint_->service_class()))
          return kerr_t<int64_t>(KError::Perm);
        return UsbPeer::attach(*endpoint_, arg);
#if DAVEOS_CONFIG_USB_XHCI
      case DAVEOS_SERVICE_IOC_XHCI_CLAIM:
      case DAVEOS_SERVICE_IOC_XHCI_DMA:
        if (!attached_ || endpoint_->service_class() != DAVEOS_SERVICE_CLASS_USB_XHCI)
          return kerr_t<int64_t>(KError::Perm);
        if (endpoint_->dead()) return kerr_t<int64_t>(KError::Io);
        return service_xhci_ioctl(*endpoint_, req, arg);
#endif
      case DAVEOS_SERVICE_IOC_INPUT_EVENT: {
        if (!attached_ || (endpoint_->service_class() != DAVEOS_SERVICE_CLASS_VIRTIO_INPUT &&
                           endpoint_->service_class() != DAVEOS_SERVICE_CLASS_USB_HID))
          return kerr_t<int64_t>(KError::Inval);
        DaveosServiceInput event{};
        if (!UAccess::copyin(&event, arg, sizeof(event)))
          return kerr_t<int64_t>(KError::Fault);
        if (endpoint_->dead()) return kerr_t<int64_t>(KError::Io);
        if (auto st = Input::submit(*endpoint_, event); !st)
          return kerr_t<int64_t>(st.error());
        return int64_t{0};
      }
      case DAVEOS_SERVICE_IOC_BLK_ANNOUNCE:
        if (!attached_ ||
            endpoint_->service_class() != DAVEOS_SERVICE_CLASS_VIRTIO_BLK) {
          return kerr_t<int64_t>(KError::Inval);
        }
        if (endpoint_->dead()) return kerr_t<int64_t>(KError::Io);
        return service_blk_ioctl(*endpoint_, req, arg);
      case DAVEOS_SERVICE_IOC_NET_PEER:
        if (!attached_ || !(endpoint_->is_net() || endpoint_->is_nic()) ||
            Ns::current_net() != Ns::init_net()) return kerr_t<int64_t>(KError::Perm);
        return service_peer_attach(*endpoint_, arg);
      case DAVEOS_SERVICE_IOC_NET_START:
      case DAVEOS_SERVICE_IOC_NET_DELIVER:
      case DAVEOS_SERVICE_IOC_NET_LINKS:
      case DAVEOS_SERVICE_IOC_NET_ACCOUNT:
      case DAVEOS_SERVICE_IOC_NET_SAVE: {
        if (!endpoint_->is_net() || !attached_) {
          return kerr_t<int64_t>(KError::Inval);
        }
        if (Ns::current_net() != Ns::init_net()) {
          return kerr_t<int64_t>(KError::Perm);
        }
        if (endpoint_->dead()) {
          return kerr_t<int64_t>(KError::Io);
        }
        if (req == DAVEOS_SERVICE_IOC_NET_START) {
          if (arg != 0) {
            return kerr_t<int64_t>(KError::Inval);
          }
          if (auto st = service_net_start(*endpoint_); !st) {
            return kerr_t<int64_t>(st.error());
          }
          return int64_t{0};
        }
        if (req == DAVEOS_SERVICE_IOC_NET_DELIVER) {
          ServiceEndpoint::Delivery receipt{arg};
          if (!endpoint_->drain_replies(&receipt)) {
            return kerr_t<int64_t>(KError::Io);
          }
          return int64_t{receipt.copied};
        }
        if (req == DAVEOS_SERVICE_IOC_NET_LINKS) {
          if (auto st = service_net_links(*endpoint_, arg); !st)
            return kerr_t<int64_t>(st.error());
        } else if (req == DAVEOS_SERVICE_IOC_NET_ACCOUNT) {
          DaveosNetCounts counts{};
          if (!UAccess::copyin(&counts, arg, sizeof(counts))) return kerr_t<int64_t>(KError::Fault);
          if (auto st = service_net_account(*endpoint_, counts); !st)
            return kerr_t<int64_t>(st.error());
        } else {
          DaveosNetLink link{};
          if (!UAccess::copyin(&link, arg, sizeof(link))) return kerr_t<int64_t>(KError::Fault);
          if (auto st = service_net_save(*endpoint_, link); !st)
            return kerr_t<int64_t>(st.error());
        }
        return int64_t{0};
      }
      case DAVEOS_SERVICE_IOC_MOUNT_FD: {
        uint64_t id;
        if (!UAccess::copyin(&id, arg, sizeof(id))) {
          return kerr_t<int64_t>(KError::Fault);
        }
        auto fd = endpoint_->claim_mount_fd(id);
        if (!fd) {
          return kerr_t<int64_t>(fd.error());
        }
        return static_cast<int64_t>(*fd);
      }
      case DAVEOS_SERVICE_IOC_STATS: {
        const DaveosServiceStats stats = endpoint_->stats();
        if (!UAccess::copyout(arg, &stats, sizeof(stats))) {
          return kerr_t<int64_t>(KError::Fault);
        }
        return int64_t{0};
      }
      case DAVEOS_SERVICE_IOC_MMIO_MAP: {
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
      case DAVEOS_SERVICE_IOC_MMIO_RW: {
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
      case DAVEOS_SERVICE_IOC_IRQ_ATTACH: {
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
      case DAVEOS_SERVICE_IOC_IRQ_ACK: {
        uint32_t grant_id = 0;
        if (!UAccess::copyin(&grant_id, arg, sizeof(grant_id))) {
          return kerr_t<int64_t>(KError::Fault);
        }
        if (auto st = endpoint_->grants().ack_irq(grant_id); !st) {
          return kerr_t<int64_t>(st.error());
        }
        return int64_t{0};
      }
      case DAVEOS_SERVICE_IOC_DMA_ALLOC: {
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
      case DAVEOS_SERVICE_IOC_DMA_FREE: {
        DaveosServiceDmaFree df{};
        if (!UAccess::copyin(&df, arg, sizeof(df))) {
          return kerr_t<int64_t>(KError::Fault);
        }
        if (auto st = endpoint_->grants().free_dma(df); !st) {
          return kerr_t<int64_t>(st.error());
        }
        return int64_t{0};
      }
      case DAVEOS_SERVICE_IOC_PINMUX_INFO: {
        DaveosServicePinmuxInfo pi{hw_pinmux_reserved()};
        if (!UAccess::copyout(arg, &pi, sizeof(pi))) {
          return kerr_t<int64_t>(KError::Fault);
        }
        return int64_t{0};
      }
      case DAVEOS_SERVICE_IOC_PINMUX_CLAIM: {
        if (endpoint_->service_class() != DAVEOS_SERVICE_CLASS_GPIO &&
            endpoint_->service_class() != DAVEOS_SERVICE_CLASS_BENCH) {
          return kerr_t<int64_t>(KError::Perm);
        }
        DaveosServicePinmuxClaim pc{};
        if (!UAccess::copyin(&pc, arg, sizeof(pc))) {
          return kerr_t<int64_t>(KError::Fault);
        }
        if (auto st = endpoint_->grants().claim_pinmux(pc.mask); !st) {
          return kerr_t<int64_t>(st.error());
        }
        return int64_t{0};
      }
#if DAVEOS_SERVICE_WIFI
      case DAVEOS_SERVICE_IOC_SDIO:
        if (!attached_) return kerr_t<int64_t>(KError::Perm);
        return service_wifi_sdio(*endpoint_, arg);
#endif
      case DAVEOS_SERVICE_IOC_NIC_ANNOUNCE: {
        if (!attached_ || Ns::current_net() != Ns::init_net())
          return kerr_t<int64_t>(KError::Perm);
        DaveosServiceNicAnnounce an{};
        if (!UAccess::copyin(&an, arg, sizeof(an))) {
          return kerr_t<int64_t>(KError::Fault);
        }
        if (auto st = service_nic_announce(*endpoint_, an); !st) {
          return kerr_t<int64_t>(st.error());
        }
        return int64_t{0};
      }
      case DAVEOS_SERVICE_IOC_NIC_DMA_ADDR: {
        DaveosServiceNicDmaAddr da{};
        if (!UAccess::copyin(&da, arg, sizeof(da))) {
          return kerr_t<int64_t>(KError::Fault);
        }
        if (auto st = service_nic_dma_addr(*endpoint_, da); !st) {
          return kerr_t<int64_t>(st.error());
        }
        return int64_t{0};
      }
      default:
        if (req >= 0x5340u && req < 0x5360u) {
          const bool fb = req < 0x5350u;
          const auto cls = fb ? DAVEOS_SERVICE_CLASS_RAMFB
                              : DAVEOS_SERVICE_CLASS_USB_STORAGE;
          if (!attached_ || endpoint_->service_class() != cls) {
            return kerr_t<int64_t>(KError::Inval);
          }
          if (endpoint_->dead()) return kerr_t<int64_t>(KError::Io);
          return fb ? service_ramfb_ioctl(*endpoint_, req, arg)
                    : service_usb_ioctl(*endpoint_, req, arg);
        }
        return kerr_t<int64_t>(KError::Inval);
    }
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
    if (endpoint_->is_net() || endpoint_->is_nic()) {
      if (Ns::current_net() != Ns::init_net()) {
        return kerr_t<int64_t>(KError::Perm);
      }
      if (endpoint_->dead()) {
        return kerr_t<int64_t>(KError::Io);
      }
    }
    if (attached_ || attaching_) {
      return kerr_t<int64_t>(KError::Busy);
    }
    attaching_ = true;
    int fds[13];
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
    out.instance = endpoint_->instance();
    const DaveosServiceChannel no_channel{-1, -1, -1, 0, 0, 0};
    if (endpoint_->pipe() != nullptr) {
      out.transport = DAVEOS_SERVICE_TRANSPORT_PIPE;
      out.requests = out.replies = no_channel;
      out.rx_frames = out.tx_frames = no_channel;
      out.doorbell_fd = -1;
    } else {
      out.transport = DAVEOS_SERVICE_TRANSPORT_SUBSPACE;
      out.requests = describe(endpoint_->requests());
      out.replies = describe(endpoint_->replies());
      out.rx_frames = endpoint_->has_frames() ? describe(endpoint_->rx_frames())
                                              : no_channel;
      out.tx_frames = endpoint_->has_frames() ? describe(endpoint_->tx_frames())
                                              : no_channel;
      std::unique_ptr<Device> bell(new (std::nothrow)
                                       ServiceDoorbellDevice(endpoint_));
      out.doorbell_fd = bell ? keep(install_cloexec(std::move(bell)))
                             : keep(kerr_t<int>(KError::Nomem));
    }
    if (error == KError::Ok && !UAccess::copyout(arg, &out, sizeof(out))) {
      error = KError::Fault;
    }
    if (error == KError::Ok) {
      attached_ = true;
      attaching_ = false;
      Process::current->service_driver = true;
      UsbPeer::online(*endpoint_);
      return int64_t{0};
    }
    while (count > 0) {
      (void)Process::current->fds.close(fds[--count]);
    }
    attaching_ = false;
    return kerr_t<int64_t>(error);
  }

  KRefPtr<ServiceEndpoint> endpoint_;
  bool attaching_ = false;
  bool attached_ = false;
};

class ServiceBindingDevice final : public Device {
 public:
  explicit ServiceBindingDevice(KRefPtr<ServiceSlot> slot)
      : slot_(std::move(slot)) {}

  ~ServiceBindingDevice() override {
    /* Keep the reservation until the old driver has lost its hardware. */
    if (auto ep = slot_->take()) ep->shutdown();
    if (slot_->cls().path == nullptr) {
      MutexGuard g(g_slot_lock);
      auto& current = slot_->reservation();
      if (current.get() == slot_.get()) current.reset();
    } else {
      DevRegistry::remove(slot_->cls().rdev);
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
    if ((slot_->cls().id == DAVEOS_SERVICE_CLASS_NET ||
         slot_->cls().id == DAVEOS_SERVICE_CLASS_NETNIC) &&
        Ns::current_net() != Ns::init_net()) {
      return kerr_t<int>(KError::Perm);
    }
    size_t payload = slot_->cls().max_payload;
    if (UsbPeer::member(slot_->cls().id)) {
      if (auto previous = slot_->take()) previous->shutdown();
    } else if (slot_->cls().id == DAVEOS_SERVICE_CLASS_NETNIC) {
      if (auto previous = slot_->take()) previous->shutdown();
      if (service_wifi_slot(slot_->instance())) payload = sizeof(DaveosWifiJoin);
    }
    auto ep = ServiceEndpoint::create(
        ++g_generation, slot_->transport(), payload,
        slot_->grants(), slot_->cls().id, slot_->instance());
    if (!ep) {
      return kerr_t<int>(KError::Nomem);
    }
    if (ep->service_class() == DAVEOS_SERVICE_CLASS_VIRTIO_INPUT ||
        ep->service_class() == DAVEOS_SERVICE_CLASS_USB_HID)
      ep->set_driver_shutdown_hook(Input::release);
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
  const uint32_t instance = service_class >> 16;
  service_class &= 0xffffu;
  if (instance >= DAVEOS_NETNIC_MAX ||
      (instance && service_class != DAVEOS_SERVICE_CLASS_NETNIC))
    return kerr_t<int>(KError::Inval);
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
  if ((cls->id == DAVEOS_SERVICE_CLASS_NET || cls->id == DAVEOS_SERVICE_CLASS_NETNIC) &&
      Ns::current_net() != Ns::init_net()) {
    return kerr_t<int>(KError::Perm);
  }
  /* These services require shared slots, including the NET and NIC frame paths. */
  if ((cls->id == DAVEOS_SERVICE_CLASS_NET ||
       cls->id == DAVEOS_SERVICE_CLASS_RAMFB ||
       UsbPeer::member(cls->id) ||
       cls->id == DAVEOS_SERVICE_CLASS_LOOP ||
       cls->id == DAVEOS_SERVICE_CLASS_VIRTIO_INPUT ||
       cls->id == DAVEOS_SERVICE_CLASS_VIRTIO_BLK ||
       cls->id == DAVEOS_SERVICE_CLASS_NETNIC) &&
      transport != DAVEOS_SERVICE_TRANSPORT_SUBSPACE) {
    return kerr_t<int>(KError::Inval);
  }
  HwGrantManifest grants = cls->grants;
  if (cls->id == DAVEOS_SERVICE_CLASS_NETNIC) {
    if (service_wifi_slot(instance)) {
      grants = HwGrantManifest{};  // No GENET, MMIO, IRQ or general DMA grant.
    } else if (grants.virtio_id ? !grants.select_virtio(instance)
                                : (instance != 0 || !grants.mmio_count)) {
      return kerr_t<int>(KError::Nxio);
    }
  }
  auto slot = KRefPtr<ServiceSlot>::adopt(new (std::nothrow)
      ServiceSlot(*cls, transport, instance, grants));
  if (!slot) {
    return kerr_t<int>(KError::Nomem);
  }
  if (cls->path == nullptr) {
    auto& global = slot->reservation();
    {
      MutexGuard g(g_slot_lock);
      if (global) {
        return kerr_t<int>(KError::Busy);
      }
      global = slot;
    }
    std::unique_ptr<Device> binding(new (std::nothrow)
                                        ServiceBindingDevice(slot));
    if (!binding) {
      MutexGuard g(g_slot_lock);
      if (global.get() == slot.get()) {
        global.reset();
      }
      return kerr_t<int>(KError::Nomem);
    }
    return install_cloexec(std::move(binding));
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

namespace {

KError errno_to_kerror(int64_t neg_err) {
  switch (-neg_err) {
    case DAVEOS_EAGAIN:
      return KError::Again;
    case DAVEOS_EINVAL:
      return KError::Inval;
    case DAVEOS_ENOTSUP:
      return KError::Notsup;
    case DAVEOS_ENOTDIR:
      return KError::NotDir;
    case DAVEOS_EISDIR:
      return KError::IsDir;
    case DAVEOS_EBUSY:
      return KError::Busy;
    case DAVEOS_ENOMEM:
      return KError::Nomem;
    case DAVEOS_EACCES:
      return KError::Acces;
    case DAVEOS_EPERM:
      return KError::Perm;
    case DAVEOS_ENOENT:
      return KError::NotFound;
    case DAVEOS_EEXIST:
      return KError::Exist;
    case DAVEOS_EFAULT:
      return KError::Fault;
    case DAVEOS_EINTR:
      return KError::Intr;
    case DAVEOS_EPIPE:
    case DAVEOS_ECONNRESET:
      return KError::ConnReset;
    case DAVEOS_ECONNREFUSED:
      return KError::ConnRefused;
    case DAVEOS_EBADF:
      return KError::Badf;
    case DAVEOS_ETIMEDOUT:
      return KError::TimedOut;
    default:
      return KError::Io;
  }
}

void encode_net_addr(const InetAddr& a, davesvc::phaser::NetAddr& out) {
  out.set_family(static_cast<uint32_t>(a.family));
  out.set_port(a.port);
  out.set_ipv4(a.addr);
  if (a.family == DAVEOS_AF_INET6) {
    out.set_ipv6(std::string_view(reinterpret_cast<const char*>(a.addr6),
                                  sizeof(a.addr6)));
  }
}

void decode_net_addr(const davesvc::phaser::NetAddr& in, InetAddr& out) {
  out = InetAddr{};
  out.family = static_cast<int>(in.family());
  out.port = static_cast<uint16_t>(in.port());
  out.addr = in.ipv4();
  if (out.family == DAVEOS_AF_INET6 && in.ipv6().size() == 16) {
    memcpy(out.addr6, in.ipv6().data(), 16);
  }
}

struct SockOpenArg {
  int domain;
  int type;
  int protocol;
  uint64_t netns;
};

struct SockSendToArg {
  bool has_dest;
  InetAddr dest;
  uint32_t resolve_ms;
};

struct SockRecvFromArg {
  uint32_t size;
  bool want_src;
};

struct SockAcceptedOut {
  uint64_t new_object_id;
  InetAddr peer;
};

const ServiceIoctl kSockOpenOp{
    0, sizeof(SockOpenArg), 0,
    [](const void* in, ServiceRequest& msg) {
      const auto a = load<SockOpenArg>(in);
      auto* m = msg.mutable_sock_open();
      m->set_domain(static_cast<uint32_t>(a.domain));
      m->set_type(static_cast<uint32_t>(a.type));
      m->set_protocol(static_cast<uint32_t>(a.protocol));
      m->set_netns(a.netns);
    },
    nullptr};

const ServiceIoctl kSockBindOp{
    0, sizeof(InetAddr), 0,
    [](const void* in, ServiceRequest& msg) {
      const auto a = load<InetAddr>(in);
      encode_net_addr(a, *msg.mutable_sock_bind()->mutable_addr());
    },
    nullptr};

const ServiceIoctl kSockListenOp{
    0, sizeof(int), 0,
    [](const void* in, ServiceRequest& msg) {
      msg.mutable_sock_listen()->set_backlog(
          static_cast<uint32_t>(load<int>(in)));
    },
    nullptr};

const ServiceIoctl kSockAcceptOp{
    0, sizeof(uint32_t), sizeof(SockAcceptedOut),
    [](const void* in, ServiceRequest& msg) {
      msg.mutable_sock_accept()->set_flags(load<uint32_t>(in));
    },
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_sock_accepted()) {
        return false;
      }
      SockAcceptedOut r{};
      r.new_object_id = msg.sock_accepted().new_object_id();
      decode_net_addr(msg.sock_accepted().peer(), r.peer);
      memcpy(out, &r, sizeof(r));
      return true;
    }};

const ServiceIoctl kSockConnectOp{
    0, sizeof(InetAddr), 0,
    [](const void* in, ServiceRequest& msg) {
      const auto a = load<InetAddr>(in);
      encode_net_addr(a, *msg.mutable_sock_connect()->mutable_addr());
    },
    nullptr};

const ServiceIoctl kSockShutdownOp{
    0, sizeof(int), 0,
    [](const void* in, ServiceRequest& msg) {
      msg.mutable_sock_shutdown()->set_how(
          static_cast<uint32_t>(load<int>(in)));
    },
    nullptr};

void encode_sendto(const void* in, ServiceRequest& msg) {
  const auto a = load<SockSendToArg>(in);
  auto* m = msg.mutable_sock_sendto();
  m->set_has_dest(a.has_dest);
  m->set_resolve_ms(a.resolve_ms);
  if (a.has_dest) encode_net_addr(a.dest, *m->mutable_dest());
}

const ServiceIoctl kSockSendToOp{
    0, sizeof(SockSendToArg), sizeof(uint32_t), encode_sendto,
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_written()) {
        return false;
      }
      uint32_t count = msg.written().count();
      memcpy(out, &count, sizeof(count));
      return true;
    }};

struct InterfaceArg {
  bool set;
  char name[16];
};

const ServiceIoctl kInterfaceOp{
    0, sizeof(InterfaceArg), 16,
    [](const void* in, ServiceRequest& msg) {
      auto a = load<InterfaceArg>(in);
      auto* m = msg.mutable_sock_option();
      m->set_option(DAVEOS_SO_BINDTODEVICE);
      m->set_set(a.set);
      if (a.set) m->set_device(std::string_view(a.name));
    },
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_sock_option_result()) return false;
      auto name = msg.sock_option_result().device();
      if (name.size() >= 16) return false;
      if (!name.empty()) memcpy(out, name.data(), name.size());
      static_cast<char*>(out)[name.size()] = 0;
      return true;
    }};

const ServiceIoctl kSockRecvFromOp{
    0, sizeof(SockRecvFromArg), sizeof(InetAddr),
    [](const void* in, ServiceRequest& msg) {
      const auto a = load<SockRecvFromArg>(in);
      auto* m = msg.mutable_sock_recvfrom();
      m->set_size(a.size);
      m->set_want_src(a.want_src);
    },
    [](const ServiceReply& msg, void* out) {
      InetAddr src{};
      if (msg.has_sock_recv_result()) {
        decode_net_addr(msg.sock_recv_result().src(), src);
      }
      memcpy(out, &src, sizeof(src));
      return true;
    }};

const ServiceIoctl kSockGetNameOp{
    0, sizeof(bool), sizeof(InetAddr),
    [](const void* in, ServiceRequest& msg) {
      msg.mutable_sock_getname()->set_peer(load<bool>(in));
    },
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_sock_name()) {
        return false;
      }
      InetAddr a{};
      decode_net_addr(msg.sock_name(), a);
      memcpy(out, &a, sizeof(a));
      return true;
    }};

struct SockOptionArg {
  uint32_t option;
  int value;
  bool set;
};

const ServiceIoctl kSockOptionOp{
    0, sizeof(SockOptionArg), sizeof(int),
    [](const void* in, ServiceRequest& msg) {
      const auto a = load<SockOptionArg>(in);
      auto* m = msg.mutable_sock_option();
      m->set_option(a.option);
      m->set_value(a.value);
      m->set_set(a.set);
    },
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_sock_option_result()) return false;
      int value = msg.sock_option_result().value();
      memcpy(out, &value, sizeof(value));
      return value >= 0;
    }};

const ServiceIoctl kSockPollOp{
    0, sizeof(uint32_t), sizeof(uint32_t),
    [](const void* in, ServiceRequest& msg) {
      msg.mutable_sock_poll()->set_events(load<uint32_t>(in));
    },
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_sock_poll_result()) {
        return false;
      }
      uint32_t rev = msg.sock_poll_result().revents();
      memcpy(out, &rev, sizeof(rev));
      return true;
    }};

/* Wait for the reply to a request that |st| says was sent. */
KResult<int64_t> finish_rpc(KResult<int64_t> st, bool* sent = nullptr) {
  const bool parked = !st && st.error() == KError::IoBlock;
  if (sent != nullptr) {
    *sent = parked;
  }
  if (!parked) {
    return st;
  }
  int64_t r = thread_wait_io();
  if (r < 0) {
    return kerr_t<int64_t>(errno_to_kerror(r));
  }
  return r;
}

KResult<int64_t> run_rpc(ServiceEndpoint& ep, uint64_t object_id,
                         const ServiceIoctl& op, const void* in,
                         void* kernel_out = nullptr,
                         const void* tx_kbuf = nullptr, size_t tx_len = 0,
                         uintptr_t rx_user_buf = 0, size_t rx_max = 0,
                         bool* sent = nullptr) {
  PollWaitScope unwind; /* callers hold references across the reply */
  return finish_rpc(ep.submit_kernel(object_id, op, in, kernel_out, tx_kbuf,
                                     tx_len, rx_user_buf, rx_max),
                    sent);
}

class InetSocketProxy final : public InetSocketBackend {
 public:
  InetSocketProxy(KRefPtr<ServiceEndpoint> ep,
                  std::unique_ptr<ServiceObject> obj, int domain, int type,
                  KRefPtr<NetNamespace> net = {})
      : ep_(std::move(ep)),
        obj_(std::move(obj)),
        domain_(domain),
        type_(type),
        net_(std::move(net)) {}

  ~InetSocketProxy() override {
    if (ep_ && obj_) {
      ep_->release(obj_.release());
    }
  }

  [[nodiscard]] int sock_type() const override { return type_; }
  [[nodiscard]] uint32_t mode() const override { return VFS_S_IFSOCK | 0600; }

  [[nodiscard]] KStatus bind(const InetAddr& addr) override {
    if (net_ && !inet_is_any(addr) && !Ns::can_route(net_.get(), addr))
      return kerr(KError::Acces);
    auto r = run_rpc(*ep_, obj_->id, kSockBindOp, &addr);
    return r ? kok() : kerr(r.error());
  }

  [[nodiscard]] KStatus listen(int backlog) override {
    auto r = run_rpc(*ep_, obj_->id, kSockListenOp, &backlog);
    return r ? kok() : kerr(r.error());
  }

  [[nodiscard]] KResult<std::unique_ptr<InetSocketBackend>> accept_inet()
      override {
    uint32_t flags = 0;
    SockAcceptedOut out{};
    auto child_obj = ep_->add_object(0);
    if (!child_obj) {
      return kerr_t<std::unique_ptr<InetSocketBackend>>(child_obj.error());
    }
    auto r = until_ready([&](bool* sent) {
      return run_rpc(*ep_, obj_->id, kSockAcceptOp, &flags, &out, nullptr,
                     0, 0, 0, sent);
    });
    if (!r || !out.new_object_id) {
      ep_->release(child_obj->release());
      return kerr_t<std::unique_ptr<InetSocketBackend>>(r ? KError::Io : r.error());
    }
    (*child_obj)->id = out.new_object_id;
    std::unique_ptr<InetSocketBackend> child(new (std::nothrow) InetSocketProxy(
        ep_, std::move(*child_obj), domain_, type_));
    if (!child) {
      ep_->release(child_obj->release());
      return kerr_t<std::unique_ptr<InetSocketBackend>>(KError::Nomem);
    }
    return child;
  }

  [[nodiscard]] KStatus connect(const InetAddr& addr) override {
    if (net_ && !Ns::can_route(net_.get(), addr)) return kerr(KError::Acces);
    auto r = until_ready([&](bool* sent) {
      return run_rpc(*ep_, obj_->id, kSockConnectOp, &addr, nullptr, nullptr,
                     0, 0, 0, sent);
    });
    return r ? kok() : kerr(r.error());
  }

  [[nodiscard]] KStatus shutdown(int how) override {
    auto r = run_rpc(*ep_, obj_->id, kSockShutdownOp, &how);
    return r ? kok() : kerr(r.error());
  }

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override {
    return until_ready([&](bool* sent) {
      return finish_rpc(
          ep_->transfer(obj_->id, /*write=*/false, user_buf, len), sent);
    });
  }

  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf,
                                       size_t len) override {
    if (type_ == DAVEOS_SOCK_DGRAM) return udp_send(nullptr, user_buf, len, nullptr);
    return until_ready([&](bool* sent) {
      return finish_rpc(ep_->transfer(obj_->id, /*write=*/true, user_buf, len), sent);
    });
  }

  [[nodiscard]] KResult<int64_t> sendto_kbuf(const uint8_t* data, size_t len,
                                             const InetAddr* dest) override {
    if (type_ == DAVEOS_SOCK_DGRAM) return udp_send(data, 0, len, dest);
    SockSendToArg arg{};
    arg.has_dest = dest != nullptr;
    if (dest != nullptr) {
      arg.dest = *dest;
    }
    uint32_t written = 0;
    auto r = until_ready([&](bool* sent) {
      return run_rpc(*ep_, obj_->id, kSockSendToOp, &arg, &written, data, len,
                     0, 0, sent);
    });
    if (!r) {
      return r;
    }
    if (written > len) return kerr_t<int64_t>(KError::Io);
    return static_cast<int64_t>(written);
  }

  [[nodiscard]] KResult<int64_t> recvfrom(uintptr_t user_buf, size_t len,
                                          InetAddr* src_out) override {
    if (len > 65536) len = 65536;
    SockRecvFromArg arg{static_cast<uint32_t>(len), src_out != nullptr};
    InetAddr src{};
    auto r = until_ready([&](bool* sent) {
      return run_rpc(*ep_, obj_->id, kSockRecvFromOp, &arg, &src, nullptr,
                     0, user_buf, len, sent);
    });
    if (!r) {
      return r;
    }
    if (src_out != nullptr) {
      *src_out = src;
    }
    return r;
  }

  [[nodiscard]] KStatus get_local_addr(InetAddr& out) const override {
    bool peer = false;
    auto r = run_rpc(*ep_, obj_->id, kSockGetNameOp, &peer, &out);
    return r ? kok() : kerr(r.error());
  }

  [[nodiscard]] KStatus get_peer_addr(InetAddr& out) const override {
    bool peer = true;
    auto r = run_rpc(*ep_, obj_->id, kSockGetNameOp, &peer, &out);
    return r ? kok() : kerr(r.error());
  }

  KStatus get_bound_if(char (&name)[16]) const override {
    if (type_ != DAVEOS_SOCK_DGRAM) return kerr(KError::Inval);
    InterfaceArg arg{};
    auto r = run_rpc(*ep_, obj_->id, kInterfaceOp, &arg, name);
    return r ? kok() : kerr(r.error());
  }

  KStatus set_bound_if_checked(const char* name) override {
    if (type_ != DAVEOS_SOCK_DGRAM) return kerr(KError::Inval);
    InterfaceArg arg{};
    arg.set = true;
    if (name && *name) {
      if (net_.get() != Ns::init_net() && std::strcmp(name, "lo"))
        return kerr(KError::Acces);
      if (!NetRegistry::find(name)) return kerr(KError::NotFound);
      copy_string(arg.name, name);
    }
    auto r = run_rpc(*ep_, obj_->id, kInterfaceOp, &arg, arg.name);
    return r ? kok() : kerr(r.error());
  }

  int take_so_error() override { return option(1).value_or(DAVEOS_EIO); }
  size_t rx_cap() const override { return option(2).value_or(0); }
  KStatus set_rcvbuf(size_t bytes) override {
    return set_option(2, static_cast<int>(bytes));
  }
  bool keepalive_enabled() const override { return option(3).value_or(0) != 0; }
  int keepalive_idle() const override { return option(4).value_or(0); }
  int keepalive_intvl() const override { return option(5).value_or(0); }
  int keepalive_cnt() const override { return option(6).value_or(0); }
  void set_keepalive(bool enabled) override { (void)set_option(3, enabled); }
  KStatus set_keepalive_option(int optname, int value) override {
    return set_option(static_cast<uint32_t>(optname), value);
  }

  [[nodiscard]] uint16_t poll(uint16_t events) const override {
    if (ep_->dead()) {
      return static_cast<uint16_t>(DAVEOS_POLLHUP | DAVEOS_POLLERR);
    }
    uint32_t ev = events;
    uint32_t rev = 0;
    auto r = run_rpc(*ep_, obj_->id, kSockPollOp, &ev, &rev);
    if (!r) {
      // An interrupted or unsent poll is not a socket error: report not
      // ready so the caller's poll loop can apply its signal, timeout
      // and retry handling instead of failing the whole wait.
      if (r.error() == KError::Intr || r.error() == KError::Again) {
        return 0;
      }
      return static_cast<uint16_t>(DAVEOS_POLLERR);
    }
    return static_cast<uint16_t>(rev);
  }

  void poll_subscribe(PollWaiter& w) override {
    IrqSave lock;
    obj_->pollers.add(&w);
  }

  void poll_unsubscribe(PollWaiter& w) override {
    IrqSave lock;
    obj_->pollers.remove(&w);
  }

 private:
  KResult<int64_t> udp_send(const uint8_t* data, uintptr_t user, size_t len,
                            const InetAddr* dest) {
    if (len > DAVEOS_UDP_MAX_PAYLOAD) return kerr_t<int64_t>(KError::Inval);
    if (net_.get() != Ns::current_net() || (dest && !Ns::can_route(net_.get(), *dest)))
      return kerr_t<int64_t>(KError::Acces);
    PollWaitScope unwind;
    std::unique_ptr<uint8_t[]> copy;
    if (!data && len) {
      copy.reset(new (std::nothrow) uint8_t[len]);
      if (!copy) return kerr_t<int64_t>(KError::Nomem);
      if (!UAccess::copyin(copy.get(), user, len)) return kerr_t<int64_t>(KError::Fault);
      data = copy.get();
    }
    SockSendToArg arg{};
    arg.has_dest = dest != nullptr;
    if (dest) arg.dest = *dest;
    if (!io_nonblock_now()) {
      const int64_t us = scheduler.current->sock_timeout_us;
      arg.resolve_ms = us > 0 && us < 1000000 ? (us + 999) / 1000 : 1000;
    }
    uint32_t written = 0;
    auto r = until_ready([&](bool* sent) {
      return run_rpc(*ep_, obj_->id, kSockSendToOp, &arg, &written, data, len, 0, 0, sent);
    }, /*retry_reply=*/false);
    if (!r) return r;
    if (written != len) return kerr_t<int64_t>(KError::Io);
    return static_cast<int64_t>(len);
  }

  KResult<int> option(uint32_t key, bool set = false, int value = 0) const {
    SockOptionArg arg{key, value, set};
    int out = 0;
    auto r = run_rpc(*ep_, obj_->id, kSockOptionOp, &arg, &out);
    if (!r) return kerr_t<int>(r.error());
    return out;
  }
  KStatus set_option(uint32_t key, int value) {
    auto r = option(key, true, value);
    return r ? kok() : kerr(r.error());
  }

  /*
   * Run |op| until it returns something other than EAGAIN, sleeping between
   * tries until the service reports the socket ready. The wait is here, not
   * in the service, because a request held open there would use up the
   * request table and hit its timeout. The waiter is queued before |op| asks,
   * so a report that follows the answer is not missed.
   */
  template <class Op>
  [[nodiscard]] KResult<int64_t> until_ready(Op&& op, bool retry_reply = true) {
    Thread* self = scheduler.current;
    if (self == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    PollWaitScope unwind;
    const bool timed = self->sock_timeout_us > 0;
    const uint32_t deadline =
        scheduler.ticks +
        (timed ? sock_timeout_ticks(self->sock_timeout_us) : 0);
    for (;;) {
      PollWaiter w;
      w.thread = self;
      poll_subscribe(w);
      bool sent = false;
      auto r = op(&sent);
      if (r || r.error() != KError::Again || (sent && !retry_reply) || io_nonblock_now()) {
        poll_unsubscribe(w);
        return r;
      }
      bool interrupted = false;
      bool expired = false;
      {
        IrqSave lock;
        const int32_t left =
            static_cast<int32_t>(deadline - scheduler.ticks);
        expired = timed && left <= 0;
        interrupted = wait_interrupted(*self);
        if (!w.signaled && !expired && !interrupted) {
          if (!sent) {
            scheduler.sleep_current(1); /* the request table was full */
          } else if (timed) {
            scheduler.sleep_current(static_cast<uint32_t>(left));
          } else {
            self->state = THREAD_WAITING;
          }
          thread_block();
          interrupted = wait_interrupted(*self);
        }
        obj_->pollers.remove(&w);
        if (interrupted && self->kicked != 0) {
          self->kicked = 0;
          self->kick_eintr = 1;
        }
      }
      /* Before asking again: a request that a signal then cancelled could
       * take data that nobody receives. */
      if (interrupted) {
        return kerr_t<int64_t>(KError::Intr);
      }
      if (expired && !w.signaled) {
        return kerr_t<int64_t>(KError::Again);
      }
    }
  }

  [[nodiscard]] static bool wait_interrupted(const Thread& t) {
    return t.kicked != 0 || (t.uflags & THREAD_UF_EXIT_REQ) != 0 ||
           Process::has_actionable_signal();
  }

  KRefPtr<ServiceEndpoint> ep_;
  std::unique_ptr<ServiceObject> obj_;
  int domain_ = DAVEOS_AF_INET;
  int type_ = DAVEOS_SOCK_STREAM;
  KRefPtr<NetNamespace> net_;  // UDP sockets retain their opening namespace.
};

KRefPtr<ServiceEndpoint> live_netd() {
  KRefPtr<ServiceSlot> slot;
  {
    MutexGuard g(g_slot_lock);
    slot = g_slots[DAVEOS_SERVICE_CLASS_NET];
  }
  if (!slot) return {};
  KRefPtr<ServiceEndpoint> ep = slot->live();
  if (!ep || !service_net_active(*ep)) return {};
  return ep;
}

}  // namespace

#if DAVEOS_SERVICE_WIFI
KStatus service_wifi_join(const DaveosWifiJoin& args) {
  PollWaitScope unwind;
  KRefPtr<ServiceEndpoint> ep;
  {
    MutexGuard g(g_slot_lock);
    const auto& slot = g_nic_slots[DAVEOS_WIFI_INSTANCE];
    if (slot) ep = slot->live();
  }
  if (!ep || !ep->nic_active()) return kerr(KError::Nxio);
  static constexpr ServiceIoctl join{
      0, 0, 0, [](const void*, ServiceRequest& msg) {
        msg.mutable_driver_io()->set_op(DAVEOS_WIFI_JOIN);
      }, nullptr};
  auto r = run_rpc(*ep, 0, join, nullptr, nullptr, &args, sizeof(args));
  return r ? kok() : kerr(r.error());
}
#endif

KStatus service_net_control(uint32_t op, const void* data, size_t size, uint32_t timeout) {
  auto ep = live_netd();
  if (!ep) return kerr(KError::Io);
  struct Control { uint32_t op, timeout; };
  static constexpr ServiceIoctl call{
      0, sizeof(Control), 0,
      [](const void* in, ServiceRequest& msg) {
        auto ctl = load<Control>(in);
        auto* m = msg.mutable_driver_io();
        m->set_op(ctl.op);
        m->set_arg0(ctl.timeout);
      }, nullptr};
  Control ctl{op, timeout};
  auto r = run_rpc(*ep, 0, call, &ctl, nullptr, data, size);
  return r ? kok() : kerr(r.error());
}

#if DAVEOS_CONFIG_SVC_UDP
size_t Udp::snapshot(std::span<DaveOsSockInfo> out) {
  if (out.empty() || Ns::current_net() != Ns::init_net()) return 0;
  PollWaitScope unwind;
  auto ep = live_netd();
  if (!ep) return 0;
  static constexpr ServiceIoctl op{
      0, sizeof(uint32_t), 0,
      [](const void* in, ServiceRequest& msg) {
        auto* m = msg.mutable_udp_snapshot();
        m->set_netns(0);
        m->set_limit(load<uint32_t>(in));
      },
      [](const ServiceReply& msg, void*) { return msg.body_case() == 0; }};
  const auto limit = static_cast<uint32_t>(out.size());
  auto n = finish_rpc(ep->submit_kernel(0, op, &limit, nullptr, nullptr, 0,
                                        0, out.size_bytes(), out.data()));
  if (!n || *n % sizeof(DaveOsSockInfo)) return 0;
  return *n / sizeof(DaveOsSockInfo);
}
#endif

KResult<std::unique_ptr<InetSocketBackend>> service_net_socket(int domain,
                                                               int type,
                                                               int protocol) {
  auto net = KRefPtr<NetNamespace>::share(Ns::current_net());
  if (!net || (type != DAVEOS_SOCK_DGRAM && net.get() != Ns::init_net()))
    return kerr_t<std::unique_ptr<InetSocketBackend>>(KError::NotFound);
  auto ep = live_netd();
  if (!ep) {
    return kerr_t<std::unique_ptr<InetSocketBackend>>(KError::NotFound);
  }
  const uint64_t id = ++g_object_id;
  auto obj = ep->add_object(id);
  if (!obj) {
    return kerr_t<std::unique_ptr<InetSocketBackend>>(obj.error());
  }
  SockOpenArg arg{domain, type, protocol, net.get() == Ns::init_net() ? 0 : net->inum()};
  auto r = run_rpc(*ep, (*obj)->id, kSockOpenOp, &arg);
  if (!r) {
    ep->release(obj->release());
    return kerr_t<std::unique_ptr<InetSocketBackend>>(r.error());
  }
  if (type != DAVEOS_SOCK_DGRAM) net.reset();
  std::unique_ptr<InetSocketBackend> sock(new (std::nothrow) InetSocketProxy(
      std::move(ep), std::move(*obj), domain, type, std::move(net)));
  if (!sock) {
    ep->release(obj->release());
    return kerr_t<std::unique_ptr<InetSocketBackend>>(KError::Nomem);
  }
  return sock;
}

namespace {

/* Phase E: common proxy for read-only FS and writable EXT4 endpoints. */
struct FsLookupArg {
  uint32_t dir = 0;
  std::string_view name;
};

struct FsReadArg {
  uint32_t id = 0;
  uint64_t offset = 0;
  uint32_t size = 0;
};

struct FsReadDirArg {
  uint32_t dir = 0;
  uint64_t offset = 0;
};

struct FsDirEntryOut {
  uint32_t ino = 0;
  uint32_t type = 0;
  uint64_t next_offset = 0;
  bool valid = false;
  char name[256]{};
};

struct FsChildNameArg {
  uint32_t dir = 0;
  uint32_t child = 0;
};

struct FsStringOut {
  size_t len = 0;
  char value[256]{};
};

static_assert(sizeof(FsDirEntryOut) <= ServiceEndpoint::kMaxArg);
static_assert(sizeof(FsStringOut) <= ServiceEndpoint::kMaxArg);

bool valid_component(std::string_view name) {
  return !name.empty() && name.size() <= VFS_COMP_MAX && name != "." &&
         name != ".." && name.find('/') == std::string_view::npos &&
         name.find('\0') == std::string_view::npos;
}

void copy_sv_cstr(char* dst, size_t cap, std::string_view sv) {
  if (cap == 0) {
    return;
  }
  const size_t n = sv.size() < cap - 1 ? sv.size() : cap - 1;
  if (n != 0) {
    std::memcpy(dst, sv.data(), n);
  }
  dst[n] = '\0';
}

const ServiceIoctl kFsMountOp{
    0, 0, sizeof(uint32_t),
    [](const void*, ServiceRequest& msg) {
      msg.mutable_fs_mount()->set_reserved(0);
    },
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_fs_mounted()) {
        return false;
      }
      *static_cast<uint32_t*>(out) = msg.fs_mounted().root_id();
      return msg.fs_mounted().root_id() != 0;
    }};

// Boot skips dynamic initialization. Both descriptors need a link-time
// function address, not a load from another descriptor's decode member.
bool decode_fs_node(const ServiceReply& msg, void* out) {
  if (!msg.has_fs_node()) return false;
  *static_cast<uint32_t*>(out) = msg.fs_node().id();
  return msg.fs_node().id() != 0;
}

constinit const ServiceIoctl kFsLookupOp{
    0, 0, sizeof(uint32_t),
    [](const void* in, ServiceRequest& msg) {
      const auto* a = static_cast<const FsLookupArg*>(in);
      auto* m = msg.mutable_fs_lookup();
      m->set_dir(a->dir);
      m->set_name(a->name);
    },
    decode_fs_node};

const ServiceIoctl kFsStatOp{
    0, 0, sizeof(DaveWireStatus),
    [](const void* in, ServiceRequest& msg) {
      msg.mutable_fs_stat()->set_id(*static_cast<const uint32_t*>(in));
    },
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_fs_stat_result()) {
        return false;
      }
      auto* o = static_cast<DaveWireStatus*>(out);
      const auto& r = msg.fs_stat_result();
      std::memset(o, 0, sizeof(*o));
      o->inode = r.ino();
      o->size = r.size();
      o->hard_link_count = r.nlink();
      o->access_time_ns = r.atime_ns();
      o->modification_time_ns = r.mtime_ns();
      o->status_change_time_ns = r.ctime_ns();
      o->mode = r.mode();
      o->uid = r.uid() <= UINT16_MAX ? static_cast<uint16_t>(r.uid()) : 65534;
      o->gid = r.gid() <= UINT16_MAX ? static_cast<uint16_t>(r.gid()) : 65534;
      o->rdev = r.rdev();
      return true;
    }};

const ServiceIoctl kFsStatFsOp{
    0, 0, sizeof(DaveOsStatFs),
    [](const void*, ServiceRequest& msg) {
      msg.mutable_fs_statfs()->set_reserved(0);
    },
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_fs_statfs_result()) {
        return false;
      }
      auto* o = static_cast<DaveOsStatFs*>(out);
      const auto& r = msg.fs_statfs_result();
      std::memset(o, 0, sizeof(*o));
      o->bsize = r.bsize();
      o->blocks = r.blocks();
      o->bfree = r.bfree();
      o->bavail = r.bavail();
      o->files = r.files();
      o->ffree = r.ffree();
      copy_sv_cstr(o->fstype, sizeof(o->fstype), r.fstype());
      return true;
    }};

const ServiceIoctl kFsReadOp{
    0, 0, 0,
    [](const void* in, ServiceRequest& msg) {
      const auto* a = static_cast<const FsReadArg*>(in);
      auto* m = msg.mutable_fs_read();
      m->set_id(a->id);
      m->set_offset(a->offset);
      m->set_size(a->size);
    },
    [](const ServiceReply& msg, void*) { return msg.body_case() == 0; }};

const ServiceIoctl kFsReadDirOp{
    0, 0, sizeof(FsDirEntryOut),
    [](const void* in, ServiceRequest& msg) {
      const auto* a = static_cast<const FsReadDirArg*>(in);
      auto* m = msg.mutable_fs_readdir();
      m->set_dir(a->dir);
      m->set_offset(a->offset);
    },
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_fs_dir_entry()) {
        return false;
      }
      auto* o = static_cast<FsDirEntryOut*>(out);
      const auto& r = msg.fs_dir_entry();
      o->ino = r.ino();
      o->type = r.type();
      o->next_offset = r.next_offset();
      o->valid = r.valid();
      if (o->valid && !valid_component(r.name())) {
        return false;
      }
      copy_sv_cstr(o->name, sizeof(o->name), r.name());
      return true;
    }};

const ServiceIoctl kFsReadLinkOp{
    0, 0, 0,
    [](const void* in, ServiceRequest& msg) {
      msg.mutable_fs_readlink()->set_id(*static_cast<const uint32_t*>(in));
    },
    [](const ServiceReply& msg, void*) { return msg.body_case() == 0; }};

const ServiceIoctl kFsChildNameOp{
    0, 0, sizeof(FsStringOut),
    [](const void* in, ServiceRequest& msg) {
      const auto* a = static_cast<const FsChildNameArg*>(in);
      auto* m = msg.mutable_fs_child_name();
      m->set_dir(a->dir);
      m->set_child(a->child);
    },
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_fs_string()) {
        return false;
      }
      auto* o = static_cast<FsStringOut*>(out);
      const std::string_view sv = msg.fs_string().value();
      if (!valid_component(sv)) {
        return false;
      }
      copy_sv_cstr(o->value, sizeof(o->value), sv);
      o->len = sv.size();
      return true;
    }};

struct FsCreateArg {
  FsNodeId dir;
  std::string_view name;
  bool directory;
  uint32_t mode;
};

struct FsAttributeArg {
  FsNodeId id;
  uint32_t value;
};

constinit const ServiceIoctl kFsCreateOp{
    0, 0, sizeof(uint32_t),
    [](const void* in, ServiceRequest& msg) {
      const auto& a = *static_cast<const FsCreateArg*>(in);
      auto* m = msg.mutable_fs_create();
      m->set_dir(a.dir);
      m->set_name(a.name);
      m->set_directory(a.directory);
      m->set_mode(a.mode);
    }, decode_fs_node};

const ServiceIoctl kFsWriteOp{
    0, 0, sizeof(uint32_t),
    [](const void* in, ServiceRequest& msg) {
      const auto& a = *static_cast<const FsReadArg*>(in);
      auto* m = msg.mutable_fs_write();
      m->set_id(a.id);
      m->set_offset(a.offset);
    },
    [](const ServiceReply& msg, void* out) {
      if (!msg.has_written()) return false;
      *static_cast<uint32_t*>(out) = msg.written().count();
      return true;
    }};

bool fs_empty_reply(const ServiceReply& msg, void*) {
  return msg.body_case() == 0;
}

const ServiceIoctl kFsTruncateOp{
    0, 0, 0,
    [](const void* in, ServiceRequest& msg) {
      const auto& a = *static_cast<const FsAttributeArg*>(in);
      auto* m = msg.mutable_fs_truncate();
      m->set_id(a.id);
      m->set_size(a.value);
    }, fs_empty_reply};

const ServiceIoctl kFsSetModeOp{
    0, 0, 0,
    [](const void* in, ServiceRequest& msg) {
      const auto& a = *static_cast<const FsAttributeArg*>(in);
      auto* m = msg.mutable_fs_set_mode();
      m->set_id(a.id);
      m->set_mode(a.value);
    }, fs_empty_reply};

const ServiceIoctl kFsSyncOp{
    0, 0, 0,
    [](const void*, ServiceRequest& msg) { msg.mutable_fs_sync()->set_reserved(0); },
    fs_empty_reply};

struct FsMutationArg {
  FsMutationOp op;
  FsNodeId dir = 0;
  std::string_view name{};
  FsNodeId id = 0;
  FsNodeId to_dir = 0;
  int64_t mtime_ns = 0;
  uint32_t uid = 0;
  uint32_t gid = 0;
  bool change_uid = false;
  bool change_gid = false;
  int64_t atime_ns = 0;
  bool change_atime = false;
  bool change_mtime = false;
};

void encode_fs_mutation(const void* in, ServiceRequest& msg) {
  const auto& a = *static_cast<const FsMutationArg*>(in);
  auto* m = msg.mutable_fs_mutation();
  m->set_op(static_cast<uint32_t>(a.op));
  m->set_dir(a.dir);
  if (!a.name.empty()) m->set_name(a.name);
  m->set_id(a.id);
  m->set_to_dir(a.to_dir);
  m->set_mtime_ns(a.mtime_ns);
  m->set_uid(a.uid);
  m->set_gid(a.gid);
  m->set_change_uid(a.change_uid);
  m->set_change_gid(a.change_gid);
  m->set_atime_ns(a.atime_ns);
  m->set_change_atime(a.change_atime);
  m->set_change_mtime(a.change_mtime);
}

constinit const ServiceIoctl kFsMutationOp{
    0, 0, 0, encode_fs_mutation, fs_empty_reply};
constinit const ServiceIoctl kFsSymlinkOp{
    0, 0, sizeof(FsNodeId), encode_fs_mutation, decode_fs_node};

class ServiceFsProxy final : public Filesystem {
 public:
  ServiceFsProxy(KRefPtr<ServiceEndpoint> ep,
                 std::unique_ptr<ServiceObject> obj, FsNodeId root_id, bool writable)
      : Filesystem(ServiceMount{writable ? &namespace_mutex_ : nullptr}),
        ep_(std::move(ep)), obj_(std::move(obj)), root_id_(root_id) {}

  ~ServiceFsProxy() override {
    if (ep_ && obj_) {
      ep_->release(obj_.release());
    }
  }

  [[nodiscard]] FsNodeId root_id() const override { return root_id_; }

  [[nodiscard]] KResult<FsNodeId> lookup_at(
      FsNodeId dir, std::string_view name) const override {
    FsLookupArg arg{dir, name};
    uint32_t id = 0;
    auto r = run_rpc(*ep_, obj_->id, kFsLookupOp, &arg, &id);
    if (!r) {
      return kerr_t<FsNodeId>(r.error());
    }
    return id;
  }

  [[nodiscard]] KStatus mkdir_at(FsNodeId dir, std::string_view name) override {
    auto id = create_with_mode(dir, name, true, 0755);
    return id ? kok() : kerr(id.error());
  }
  [[nodiscard]] KResult<FsNodeId> create_file_at(FsNodeId dir,
                                                 std::string_view name) override {
    return create_with_mode(dir, name, false, 0644);
  }
  [[nodiscard]] KResult<FsNodeId> create_special_at(FsNodeId, std::string_view,
                                                    uint32_t,
                                                    uint32_t) override {
    return kerr_t<FsNodeId>(KError::Notsup);
  }
  [[nodiscard]] KResult<FsNodeId> create_symlink_at(
      FsNodeId dir, std::string_view name, std::string_view target) override {
    if (!service_writable()) return kerr_t<FsNodeId>(KError::Notsup);
    if (!valid_component(name) || target.empty() || target.size() >= VFS_NAME_MAX ||
        target.size() > ep_->message_max() - DAVEOS_SERVICE_PAYLOAD_OFFSET ||
        target.find('\0') != std::string_view::npos)
      return kerr_t<FsNodeId>(KError::Inval);
    FsMutationArg arg{FsMutationOp::Symlink, dir, name};
    FsNodeId id = 0;
    auto r = run_rpc(*ep_, obj_->id, kFsSymlinkOp, &arg, &id,
                     target.data(), target.size());
    if (!r) return kerr_t<FsNodeId>(r.error());
    return id;
  }
  [[nodiscard]] KStatus hardlink_at(FsNodeId dir, std::string_view name,
                                    FsNodeId target) override {
    return mutate({FsMutationOp::Hardlink, dir, name, target});
  }
  [[nodiscard]] KStatus unlink_at(FsNodeId dir, std::string_view name) override {
    return mutate({FsMutationOp::Unlink, dir, name});
  }
  [[nodiscard]] KStatus rename_at(FsNodeId dir, std::string_view name,
                                  FsNodeId to, std::string_view new_name) override {
    if (!valid_component(new_name)) return kerr(KError::Inval);
    return mutate({FsMutationOp::Rename, dir, name, 0, to}, new_name);
  }
  [[nodiscard]] KRefPtr<ExecLease> pin_exec(FsNodeId id) override {
    if (!service_writable()) return {};
    PollWaitScope unwind;
    MutexGuard lock(text_mutex_);
    return acquire_exec_lease(id);
  }
  [[nodiscard]] KStatus claim_image(Vnode& node, const File& writer) override {
    if (!service_writable()) return kerr(KError::Loop);
    PollWaitScope unwind;
    MutexGuard lock(text_mutex_);
    return acquire_image(node, writer);
  }
  [[nodiscard]] KStatus truncate(FsNodeId id, uint32_t size) override {
    PollWaitScope unwind;
    MutexGuard lock(text_mutex_);
    if (image_writer(id)) return kerr(KError::Busy);
    if (exec_pinned(id)) return kerr(KError::Again);
    return change(kFsTruncateOp, id, size);
  }
  [[nodiscard]] KStatus set_mode(FsNodeId id, uint32_t mode) override {
    return change(kFsSetModeOp, id, mode & 07777);
  }
  [[nodiscard]] KStatus sync() override {
    if (!service_writable()) return kok();
    auto r = run_rpc(*ep_, obj_->id, kFsSyncOp, nullptr);
    return r ? kok() : kerr(r.error());
  }
  [[nodiscard]] KStatus set_mtime(FsNodeId id, int64_t ns) override {
    return set_times(id, 0, ns, false, true);
  }
  [[nodiscard]] KStatus set_times(FsNodeId id, int64_t atime_ns, int64_t mtime_ns,
                                  bool change_atime, bool change_mtime) override {
    FsMutationArg arg{FsMutationOp::SetTimes};
    arg.id = id;
    arg.atime_ns = atime_ns;
    arg.mtime_ns = mtime_ns;
    arg.change_atime = change_atime;
    arg.change_mtime = change_mtime;
    return mutate(arg);
  }
  [[nodiscard]] KStatus set_owner(FsNodeId id, uint32_t uid, uint32_t gid,
                                  bool set_uid, bool set_gid) override {
    if (!service_writable()) return kerr(KError::Inval);
    FsMutationArg arg{FsMutationOp::SetOwner};
    arg.id = id;
    arg.uid = uid;
    arg.gid = gid;
    arg.change_uid = set_uid;
    arg.change_gid = set_gid;
    return mutate(arg);
  }

  [[nodiscard]] KStatus inode_status(FsNodeId id,
                                     DaveWireStatus* out) const override {
    if (out == nullptr) {
      return kerr(KError::Inval);
    }
    auto r = run_rpc(*ep_, obj_->id, kFsStatOp, &id, out);
    return r ? kok() : kerr(r.error());
  }

  [[nodiscard]] KStatus statfs(DaveOsStatFs* out) const override {
    if (out == nullptr) {
      return kerr(KError::Inval);
    }
    auto r = run_rpc(*ep_, obj_->id, kFsStatFsOp, nullptr, out);
    return r ? kok() : kerr(r.error());
  }

  [[nodiscard]] uint32_t inode_mode(FsNodeId id) const override {
    DaveWireStatus st{};
    if (!inode_status(id, &st)) {
      return 0;
    }
    return st.mode;
  }

  [[nodiscard]] uint32_t inode_rdev(FsNodeId id) const override {
    DaveWireStatus st{};
    if (!inode_status(id, &st)) {
      return 0;
    }
    return st.rdev;
  }

  [[nodiscard]] KResult<size_t> child_name(FsNodeId dir, FsNodeId child,
                                           char* out,
                                           size_t out_len) const override {
    if (out == nullptr || out_len == 0) {
      return kerr_t<size_t>(KError::Inval);
    }
    FsChildNameArg arg{dir, child};
    FsStringOut res{};
    auto r = run_rpc(*ep_, obj_->id, kFsChildNameOp, &arg, &res);
    if (!r) {
      return kerr_t<size_t>(r.error());
    }
    if (res.len + 1 > out_len) {
      return kerr_t<size_t>(KError::Inval);
    }
    std::memcpy(out, res.value, res.len + 1);
    return res.len;
  }

  [[nodiscard]] KResult<int64_t> read(FsNodeId id, size_t offset,
                                      uintptr_t user_buf,
                                      size_t len) const override {
    auto n = read_chunks(id, offset, user_buf, nullptr, len);
    if (!n) return kerr_t<int64_t>(n.error());
    return static_cast<int64_t>(*n);
  }

  [[nodiscard]] KResult<size_t> read_kernel(FsNodeId id, size_t offset,
                                            void* kbuf,
                                            size_t len) const override {
    if (!kbuf && len) return kerr_t<size_t>(KError::Inval);
    return read_chunks(id, offset, 0, static_cast<uint8_t*>(kbuf), len);
  }

  [[nodiscard]] KResult<size_t> readlink_at(FsNodeId id, std::string_view,
                                            char* buf,
                                            size_t cap) const override {
    if (buf == nullptr || cap == 0) {
      return kerr_t<size_t>(KError::Inval);
    }
    PollWaitScope unwind;
    auto r = finish_rpc(ep_->submit_kernel(obj_->id, kFsReadLinkOp, &id,
                                            nullptr, nullptr, 0, 0, cap, buf));
    if (!r) {
      return kerr_t<size_t>(r.error());
    }
    const size_t n = static_cast<size_t>(*r);
    if (!n || n >= VFS_NAME_MAX || std::memchr(buf, 0, n)) {
      return kerr_t<size_t>(KError::Io);
    }
    return n;
  }

  [[nodiscard]] KResult<int64_t> write(FsNodeId id, size_t offset, uintptr_t user,
                                       size_t len) override {
    return write_chunks(id, offset, user, nullptr, len);
  }

  [[nodiscard]] KResult<int64_t> write_file(FsNodeId id, size_t offset,
      uintptr_t user, size_t len, const File* writer) override {
    return write_chunks(id, offset, user, nullptr, len, writer);
  }

  [[nodiscard]] KResult<size_t> write_kernel(FsNodeId id, size_t offset, const void* buf,
                                             size_t len) override {
    if (!buf && len) return kerr_t<size_t>(KError::Inval);
    auto n = write_chunks(id, offset, 0, static_cast<const uint8_t*>(buf), len);
    if (!n) return kerr_t<size_t>(n.error());
    return static_cast<size_t>(*n);
  }

  KResult<int64_t> write_chunks(FsNodeId id, size_t offset, uintptr_t user,
                                const uint8_t* kernel, size_t len,
                                const File* writer = nullptr) {
    if (!service_writable()) return kerr_t<int64_t>(KError::Notsup);
    if (offset > UINT32_MAX || len > UINT32_MAX - offset || len > UINTPTR_MAX - user)
      return kerr_t<int64_t>(KError::Inval);
    PollWaitScope unwind;
    MutexGuard lock(text_mutex_);
    if (const auto* owner = image_writer(id); owner && owner != writer)
      return kerr_t<int64_t>(KError::Busy);
    if (exec_pinned(id)) return kerr_t<int64_t>(KError::Again);
    const size_t max = ep_->message_max() - DAVEOS_SERVICE_PAYLOAD_OFFSET;
    // A private user mapping can fault through this very endpoint. Never
    // take such a fault while publishing a request under the endpoint lock.
    std::unique_ptr<uint8_t[]> bounce;
    if (!kernel && len) {
      bounce.reset(new (std::nothrow) uint8_t[len < max ? len : max]);
      if (!bounce) return kerr_t<int64_t>(KError::Nomem);
    }
    size_t done = 0;
    while (done < len) {
      const size_t chunk = len - done < max ? len - done : max;
      FsReadArg arg{id, offset + done, static_cast<uint32_t>(chunk)};
      uint32_t written = 0;
      if (!kernel && !UAccess::copyin(bounce.get(), user + done, chunk)) {
        if (done) break;
        return kerr_t<int64_t>(KError::Fault);
      }
      auto r = run_rpc(*ep_, obj_->id, kFsWriteOp, &arg, &written,
                       kernel ? kernel + done : bounce.get(), chunk);
      if (!r || written == 0 || written > chunk) {
        if (done) break;
        return kerr_t<int64_t>(r ? KError::Io : r.error());
      }
      done += written;
      if (written < chunk) break;
    }
    return static_cast<int64_t>(done);
  }

  [[nodiscard]] KResult<int64_t> readdir(
      FsNodeId dir, size_t* offset, DaveGuestDirEntry* entry) const override {
    if (offset == nullptr || entry == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    FsReadDirArg arg{dir, *offset};
    FsDirEntryOut out{};
    auto r = run_rpc(*ep_, obj_->id, kFsReadDirOp, &arg, &out);
    if (!r) {
      return kerr_t<int64_t>(r.error());
    }
    if (!out.valid) {
      return int64_t{0};
    }
    if (out.next_offset <= *offset) {
      return kerr_t<int64_t>(KError::Io);
    }
    *offset = static_cast<size_t>(out.next_offset);
    entry->type = out.type;
    entry->reserved = 0;
    copy_sv_cstr(entry->name, sizeof(entry->name), out.name);
    return int64_t{1};
  }

 private:
  KResult<FsNodeId> create_with_mode(FsNodeId dir, std::string_view name,
                                     bool directory, uint32_t mode) override {
    if (!service_writable()) return kerr_t<FsNodeId>(KError::Notsup);
    if (!valid_component(name)) return kerr_t<FsNodeId>(KError::Inval);
    FsCreateArg arg{dir, name, directory, mode & 07777};
    FsNodeId id = 0;
    auto r = run_rpc(*ep_, obj_->id, kFsCreateOp, &arg, &id);
    if (!r) return kerr_t<FsNodeId>(r.error());
    return id;
  }

  KStatus change(const ServiceIoctl& op, FsNodeId id, uint32_t value) {
    if (!service_writable()) return kerr(KError::Notsup);
    FsAttributeArg arg{id, value};
    auto r = run_rpc(*ep_, obj_->id, op, &arg);
    return r ? kok() : kerr(r.error());
  }

  KStatus mutate(const FsMutationArg& arg, std::string_view payload = {}) {
    if (!service_writable()) return kerr(KError::Notsup);
    if ((arg.dir && !valid_component(arg.name)) ||
        payload.size() > ep_->message_max() - DAVEOS_SERVICE_PAYLOAD_OFFSET)
      return kerr(KError::Inval);
    auto r = run_rpc(*ep_, obj_->id, kFsMutationOp, &arg, nullptr,
                     payload.data(), payload.size());
    return r ? kok() : kerr(r.error());
  }

  KResult<size_t> read_chunks(FsNodeId id, size_t offset, uintptr_t user,
                              uint8_t* kernel, size_t len) const {
    PollWaitScope unwind;
    const size_t max = ep_->message_max() - DAVEOS_SERVICE_PAYLOAD_OFFSET;
    // Copy in the caller's context after the reply. The daemon cannot
    // service a recursive page-in from inside its own reply syscall.
    std::unique_ptr<uint8_t[]> bounce;
    if (!kernel && len) {
      if (len > UINTPTR_MAX - user) return kerr_t<size_t>(KError::Fault);
      bounce.reset(new (std::nothrow) uint8_t[len < max ? len : max]);
      if (!bounce) return kerr_t<size_t>(KError::Nomem);
    }
    size_t done = 0;
    while (done < len) {
      const size_t chunk = len - done < max ? len - done : max;
      FsReadArg arg{id, offset + done, static_cast<uint32_t>(chunk)};
      auto r = finish_rpc(ep_->submit_kernel(
          obj_->id, kFsReadOp, &arg, nullptr, nullptr, 0, 0, chunk,
          kernel ? kernel + done : bounce.get()));
      if (!r) {
        if (done) break;
        return kerr_t<size_t>(r.error());
      }
      if (!kernel && *r && !UAccess::copyout(user + done, bounce.get(), *r)) {
        if (done) break;
        return kerr_t<size_t>(KError::Fault);
      }
      done += static_cast<size_t>(*r);
      if (static_cast<size_t>(*r) < chunk) break;
    }
    return done;
  }

  KRefPtr<ServiceEndpoint> ep_;
  std::unique_ptr<ServiceObject> obj_;
  FsNodeId root_id_ = 0;
  Mutex namespace_mutex_;
  Mutex text_mutex_;  // Serialize exec/image leases with in-flight content changes.
};

// An explicit loop source must keep referring to the same image. Keep the
// pin with the granted file, including during the asynchronous release RPC.
class ServiceLoopSource final : public BlockOpenDevice {
 public:
  ServiceLoopSource(LoopDevice* loop, uint32_t rdev)
      : BlockOpenDevice(loop, rdev, VFS_O_RDONLY),
        pin_(KRefPtr<LoopDevice>::share(loop)) {}

 private:
  KRefPtr<LoopDevice> pin_;
};

}  // namespace

// Only a grant held by the filesystem service can delegate I/O. Resolve an
// actual pending request on this mount, never a PID supplied by userspace.
class ServiceVolume final : public BlockOpenDevice {
 public:
  ServiceVolume(BlockDevice* dev, uint32_t rdev, KRefPtr<BlockBinding> pin,
                KRefPtr<ServiceEndpoint> ep, uint64_t object)
      : BlockOpenDevice(dev, rdev, VFS_O_RDWR, std::move(pin)),
        ep_(std::move(ep)), object_(object) {}

  KResult<int64_t> ioctl(unsigned long req, uintptr_t arg) override {
    if (req != DAVEOS_SERVICE_IOC_VOLUME_REQUEST)
      return BlockOpenDevice::ioctl(req, arg);
    token_ = 0;
    uint64_t id;
    if (!UAccess::copyin(&id, arg, sizeof(id))) return kerr_t<int64_t>(KError::Fault);
    // Check generation even for an operation that can hit the EL0 cache.
    if (!seek(0, 1)) return kerr_t<int64_t>(KError::Io);
    auto token = ep_->volume_io_token(object_, id);
    if (!token) return kerr_t<int64_t>(token.error());
    token_ = *token;
    return int64_t{0};
  }

  KResult<int64_t> read(uintptr_t buf, size_t len) override {
    Charge charge(token_);
    return BlockOpenDevice::read(buf, len);
  }
  KResult<int64_t> write(uintptr_t buf, size_t len) override {
    Charge charge(token_);
    return BlockOpenDevice::write(buf, len);
  }

 private:
  struct Charge {
    uint64_t previous;
    explicit Charge(uint64_t token) : previous(scheduler.current->io_cgroup_token) {
      scheduler.current->io_cgroup_token = token;
    }
    ~Charge() { scheduler.current->io_cgroup_token = previous; }
  };
  KRefPtr<ServiceEndpoint> ep_;
  const uint64_t object_;
  uint64_t token_ = 0;
};

static KRefPtr<ServiceEndpoint> filesystem_endpoint(uint32_t cls) {
  KRefPtr<ServiceSlot> slot;
  {
    MutexGuard g(g_slot_lock);
    slot = g_slots[cls];
  }
  return slot ? slot->live() : KRefPtr<ServiceEndpoint>{};
}

#if DAVEOS_CONFIG_LOOP
namespace {

struct LoopIo {
  uint32_t op;
  uint64_t offset;
  uint32_t size;
};

constinit const ServiceIoctl kLoopIo{
    0, sizeof(LoopIo), 0,
    [](const void* in, ServiceRequest& msg) {
      auto* m = msg.mutable_driver_io();
      if (!in) {
        m->set_op(DAVEOS_LOOP_ATTACH);  // submit_mount supplies the grant
        return;
      }
      const auto& io = *static_cast<const LoopIo*>(in);
      m->set_op(io.op);
      m->set_offset(io.offset);
      m->set_size(io.size);
    },
    [](const ServiceReply& msg, void*) { return msg.body_case() == 0; }};

class ServiceLoopBackend final : public LoopBackend {
 public:
  ServiceLoopBackend(KRefPtr<ServiceEndpoint> ep, std::unique_ptr<ServiceObject> obj,
                     KRefPtr<File> grant)
      : ep_(std::move(ep)), obj_(std::move(obj)), grant_(std::move(grant)) {}
  ~ServiceLoopBackend() override { ep_->release(obj_.release()); }

  KStatus transfer(uint64_t off, size_t len, void* out, const void* in) override {
    auto* dst = static_cast<uint8_t*>(out);
    auto* src = static_cast<const uint8_t*>(in);
    while (len) {
      const uint32_t n = len < DAVEOS_BLK_MAX_IO ? len : DAVEOS_BLK_MAX_IO;
      LoopIo io{src ? DAVEOS_BLK_WRITE : DAVEOS_BLK_READ, off, n};
      auto r = finish_rpc(ep_->submit_kernel(obj_->id, kLoopIo, &io, nullptr,
                                             src, src ? n : 0, 0, dst ? n : 0, dst));
      if (!r) return kerr(r.error());
      if (*r != (dst ? n : 0)) return kerr(KError::Io);
      if (dst) dst += n;
      if (src) src += n;
      off += n;
      len -= n;
    }
    return kok();
  }

  KStatus flush() override {
    LoopIo io{DAVEOS_BLK_FLUSH, 0, 0};
    auto r = run_rpc(*ep_, obj_->id, kLoopIo, &io);
    return r ? kok() : kerr(r.error());
  }

  KStatus detach() override {
    // A stale attachment is cleanup only. A live driver closes its private
    // descriptor before replying, even when the backing fsync failed.
    if (ep_->dead()) return kok();
    LoopIo io{DAVEOS_LOOP_DETACH, 0, 0};
    auto r = run_rpc(*ep_, obj_->id, kLoopIo, &io);
    return r ? kok() : kerr(r.error());
  }

 private:
  KRefPtr<ServiceEndpoint> ep_;
  std::unique_ptr<ServiceObject> obj_;
  // Keep the image exclusive until detach, even if loopd exits while a
  // mounted filesystem still has blocks cached from this attachment.
  KRefPtr<File> grant_;
};

}  // namespace

KResult<std::unique_ptr<LoopBackend>> service_loop_attach(KRefPtr<Vnode> file,
                                                         uint64_t& bytes) {
  using Backend = std::unique_ptr<LoopBackend>;
  KRefPtr<ServiceEndpoint> ep;
  {
    MutexGuard guard(g_slot_lock);
    const auto& slot = g_slots[DAVEOS_SERVICE_CLASS_LOOP];
    if (!slot) {
      // Acquiring the binding lock may have slept since attach_vnode.
      if (file->image_busy()) return kerr_t<Backend>(KError::Busy);
      if (!file->fs()) bytes = file->size();
      if (!bytes) return kerr_t<Backend>(KError::Inval);
      return Backend{};  // no supervisor, e.g. kernel recovery
    }
    ep = slot->live();
  }
  if (!ep) return kerr_t<Backend>(KError::Nxio);
  if (LoopCtl::uses_backing(file.get())) return kerr_t<Backend>(KError::Busy);
  auto grant = File::open_loop_image(std::move(file), bytes);
  if (!grant) return kerr_t<Backend>(grant.error());
  const uint64_t id = ++g_object_id;
  auto obj = ep->add_object(id);
  if (!obj) return kerr_t<Backend>(obj.error());
  Backend backend(new (std::nothrow) ServiceLoopBackend(ep, std::move(*obj), *grant));
  if (!backend) {
    ep->release(obj->release());
    return kerr_t<Backend>(KError::Nomem);
  }
  auto r = finish_rpc(ep->submit_mount(id, kLoopIo, **grant, nullptr));
  if (!r) return kerr_t<Backend>(r.error());
  return backend;
}
#endif

static KResult<Filesystem*> submit_filesystem(KRefPtr<ServiceEndpoint> ep,
                                             uint64_t id, File& source,
                                             bool writable) {
  auto obj = ep->add_object(id);
  if (!obj) return kerr_t<Filesystem*>(obj.error());
  uint32_t root = 0;
  PollWaitScope unwind;
  auto r = finish_rpc(ep->submit_mount(id, kFsMountOp, source, &root));
  if (!r) {
    ep->release(obj->release());
    return kerr_t<Filesystem*>(r.error());
  }
  auto* proxy = new (std::nothrow) ServiceFsProxy(ep, std::move(*obj), root, writable);
  if (!proxy) {
    ep->release(obj->release());
    return kerr_t<Filesystem*>(KError::Nomem);
  }
  return proxy;
}

static KResult<KRefPtr<File>> grant_volume(KRefPtr<BlockBinding> pin, uint32_t rdev,
                                          KRefPtr<ServiceEndpoint> ep, uint64_t id) {
  if (pin->claimed()) return kerr_t<KRefPtr<File>>(KError::Busy);
  auto* bd = pin->device();
  std::unique_ptr<ServiceVolume> dev(new (std::nothrow)
      ServiceVolume(bd, rdev, std::move(pin), std::move(ep), id));
  if (!dev) return kerr_t<KRefPtr<File>>(KError::Nomem);
  if (auto st = dev->claim_volume(); !st) return kerr_t<KRefPtr<File>>(st.error());
  auto file = File::adopt_device(std::move(dev), VFS_O_RDWR);
  if (!file) return kerr_t<KRefPtr<File>>(KError::Nomem);
  return file;
}

KResult<Filesystem*> service_ext4_root(std::unique_ptr<BlockDevice> disk) {
  auto ep = filesystem_endpoint(DAVEOS_SERVICE_CLASS_EXT4);
  if (!ep || !disk) return kerr_t<Filesystem*>(KError::NotFound);
  auto pin = KRefPtr<BlockBinding>::adopt(new (std::nothrow) BlockBinding(std::move(disk)));
  if (!pin) return kerr_t<Filesystem*>(KError::Nomem);
  const uint64_t id = ++g_object_id;
  auto file = grant_volume(std::move(pin), VFS_RDEV_VDA, ep, id);
  if (!file) return kerr_t<Filesystem*>(file.error());
  return submit_filesystem(std::move(ep), id, **file, true);
}

static KStatus mount_service(uint32_t cls, std::string_view source, Vnode* cwd,
                             Filesystem** fs_out, uint32_t* root_out, bool* owns_out,
                             char* src_label, size_t src_label_len) {
  const bool writable = cls == DAVEOS_SERVICE_CLASS_EXT4;
  auto ep = filesystem_endpoint(cls);
  if (!ep) {
    return kerr(KError::NotFound);
  }
  // Resolve once in the caller's namespace. Never send a path for the
  // unprivileged driver to reopen, or publish a temporary /dev/loopN.
  KRefPtr<Vnode> parent;
  auto node = vfs.lookup(source, cwd, true, Landlock::active() ? &parent : nullptr);
  if (!node) {
    return kerr(KError::NotFound);
  }
  if (node->kind() != VnodeKind::Reg && node->kind() != VnodeKind::Block) {
    return kerr(KError::Inval);
  }
  if (node->fs() && node->fs()->service_backed()) {
    return kerr(KError::Loop);  // the driver cannot service its own backing reads
  }
  const uint64_t access = Landlock::ReadFile | (writable ? Landlock::WriteFile : 0);
  if (!Landlock::allows(node.get(), access, parent.get())) {
    return kerr(KError::Acces);
  }
  const uint64_t id = ++g_object_id;
  KRefPtr<File> file;
  if (writable && node->kind() == VnodeKind::Block) {
    // Only registry-owned removable devices have a generation pin. Never
    // lend ext4d the kernel's root disk, a legacy module or a loop device.
    const uint32_t rdev = node->fs() && node->fs_id()
                              ? node->fs()->inode_rdev(node->fs_id())
                              : node->rdev();
    KRefPtr<BlockBinding> pin;
    auto* bd = BlockNodes::lookup(rdev, &pin);
    if (!bd || !pin) return kerr(KError::Inval);
    auto grant = grant_volume(std::move(pin), rdev, ep, id);
    if (!grant) return kerr(grant.error());
    file = std::move(*grant);
  } else if (writable) {
    // A kernel mount could retain stale cached blocks through a loop even
    // if the vnode refused every loop write during the grant.
    if (LoopCtl::uses_backing(node.get())) return kerr(KError::Busy);
    auto grant = File::open_service_image(std::move(node));
    if (!grant) return kerr(grant.error());
    file = std::move(*grant);
  } else if (node->kind() == VnodeKind::Block && LoopCtl::is_loop(node->rdev())) {
    auto* loop = LoopCtl::device(LoopCtl::index_of(node->rdev()));
    if (!loop || !loop->attached()) return kerr(KError::Nxio);
    auto* fs = loop->file()->fs();
    // squashfsd -> loopd -> ext4d is acyclic. Never feed squashfsd a
    // loop whose own image is on a read-only service mount.
    if (fs && fs->service_backed() && (!fs->service_writable() || !loop->delegated()))
      return kerr(KError::Loop);
    std::unique_ptr<Device> dev(
        new (std::nothrow) ServiceLoopSource(loop, node->rdev()));
    if (!dev) return kerr(KError::Nomem);
    file = File::adopt_device(std::move(dev), VFS_O_RDONLY);
  } else {
    file = File::open(std::move(node), VFS_O_RDONLY);
  }
  if (!file) {
    return kerr(KError::Inval);
  }
  auto proxy = submit_filesystem(std::move(ep), id, *file, writable);
  if (!proxy) return kerr(proxy.error());
  *fs_out = *proxy;
  *root_out = (*proxy)->root_id();
  *owns_out = true;
  copy_sv_cstr(src_label, src_label_len, source);
  return kok();
}

KStatus service_fs_mount(std::string_view source, Vnode* cwd, Filesystem** fs_out,
                         uint32_t* root_out, bool* owns_out, char* src_label,
                         size_t src_label_len) {
  return mount_service(DAVEOS_SERVICE_CLASS_FS, source, cwd, fs_out, root_out,
                       owns_out, src_label, src_label_len);
}

KStatus service_ext4_mount(std::string_view source, Vnode* cwd, Filesystem** fs_out,
                           uint32_t* root_out, bool* owns_out, char* src_label,
                           size_t src_label_len) {
  return mount_service(DAVEOS_SERVICE_CLASS_EXT4, source, cwd, fs_out, root_out,
                       owns_out, src_label, src_label_len);
}
