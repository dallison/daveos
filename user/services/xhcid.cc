// xHCI service. One event loop owns the controller and all DMA. Commands and
// control/bulk TDs are serialized; interrupt IN rings keep running during both.
#include "dma_sync.h"
#include "service.h"
#include "usb_peer.h"
#include "xhci_grant.h"
#include "xhci_regs.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
using namespace Xhci::Regs;
using usb::Message;
using usb::Op;
using usb::now_ms;

constexpr unsigned kPage = 4096;
constexpr unsigned kSlots = 16;
constexpr unsigned kPipes = 4;
constexpr unsigned kTimeoutMs = 1000;
constexpr uint32_t kTrbIsp = 1u << 2;
constexpr uint32_t kTrbStopEndpoint = 15;
constexpr uint32_t kTrbHostControllerEvent = 37;
constexpr uint32_t kStsFault = (1u << 2) | (1u << 12);
constexpr uint32_t kHalted = 2, kStopped = 3;  // Endpoint context states.
volatile sig_atomic_t stopping = 0;
void terminate(int) { stopping = 1; }

long request(int fd, uint32_t op, void* arg) {
  return syscall(SYS_ioctl, fd, static_cast<long>(op), arg);
}

// The endpoint owns these mappings until revoke. Grow to a high-water mark
// once, then reuse only after Disable Slot or controller reset completes.
struct Dma {
  uint8_t* va = nullptr;
  uint64_t address = 0;
  Dma at(unsigned offset) const { return {va + offset, address + offset}; }
};

class Ring {
 public:
  void init(Dma page) {
    page_ = page;
    enqueue_ = 0;
    cycle_ = 1;
    memset(page.va, 0, kPage);
    dma_sync_for_device(page.va, kPage);
  }

  uint64_t cursor() const {
    return (page_.address + enqueue_ * sizeof(Trb)) | cycle_;
  }

  uint64_t push(uint64_t param, uint32_t status, uint32_t control) {
    const uint64_t address = page_.address + enqueue_ * sizeof(Trb);
    write(param, status, control);
    if (enqueue_ == kRingTrbs - 1) {
      write(page_.address, 0, (kTrbLink << 10) | kTrbLinkToggle);
      enqueue_ = 0;
      cycle_ ^= 1;
    }
    return address;
  }

 private:
  void write(uint64_t param, uint32_t status, uint32_t control) {
    auto* t = reinterpret_cast<Trb*>(page_.va) + enqueue_++;
    t->param = param;
    t->status = status;
    dma_barrier();
    t->control = control | cycle_;
    dma_sync_for_device(t, sizeof(Trb));
  }

  Dma page_;
  unsigned enqueue_ = 0;
  uint32_t cycle_ = 1;
};

unsigned dci(uint8_t addr) {
  if ((addr & 0x70) || !(addr & 15)) return 0;
  return 2u * (addr & 15) + (addr >> 7);
}

// A report stays in its own cache-line-aligned buffer until the bus consumes
// it. Backpressure a slow reader instead of overwriting unread key releases.
class Pipe {
 public:
  unsigned id = 0;
  Ring ring;
  bool interrupt = false, failed = false;
  unsigned retries = 0;

  void prepare(const usb::Endpoint& ep, Dma page, Dma reports) {
    id = dci(ep.address);
    ring.init(page);
    interrupt = ep.attributes == 3;
    packet_ = ep.packet;
    reports_ = reports;
    stride_ = (packet_ + 63u) & ~63u;
    depth_ = (kPage / kPipes) / stride_;
    retries = 0;
    reset_queue();
  }

  void reset_queue() {
    failed = false;
    first_ = ready_ = armed_ = 0;
  }

  void arm(volatile uint8_t* db, unsigned slot) {
    if (!interrupt || failed || ready_ + armed_ == depth_) return;
    while (ready_ + armed_ < depth_) {
      unsigned i = (first_ + ready_ + armed_) % depth_;
      Dma report = reports_.at(i * stride_);
      dma_sync_for_device(report.va, packet_);
      trbs_[i] = ring.push(report.address, packet_, (kTrbNormal << 10) | kTrbIoc);
      ++armed_;
    }
    wr32(db, 4 * slot, id);
  }

  void complete(const Trb& event) {
    if (failed || !armed_) return;
    unsigned i = (first_ + ready_) % depth_;
    uint32_t code = event.status >> 24;
    unsigned residual = event.status & 0xffffff;
    if (trbs_[i] != event.param || residual > packet_ ||
        (code != kCcSuccess && code != kCcShortPacket)) {
      failed = true;
      return;
    }
    sizes_[i] = packet_ - residual;
    retries = 0;
    --armed_;
    ++ready_;
  }

  bool recoverable() const {
    return interrupt && failed && !ready_ && retries < 3;
  }

  int consume(Message& msg) {
    if (!ready_) return failed && !recoverable() ? -EIO : -EAGAIN;
    auto* data = reports_.va + first_ * stride_;
    msg.size = sizes_[first_];
    dma_sync_for_cpu(data, msg.size);
    memcpy(msg.data, data, msg.size);
    first_ = (first_ + 1) % depth_;
    --ready_;
    return 0;
  }

 private:
  Dma reports_;
  unsigned packet_ = 0, stride_ = 0, depth_ = 0;
  unsigned first_ = 0, ready_ = 0, armed_ = 0;
  uint64_t trbs_[kPage / kPipes / 64]{};
  uint16_t sizes_[kPage / kPipes / 64]{};
};

struct Device {
  uint64_t token = 0, address_id = 0;
  bool detached = false;
  unsigned slot = 0, port = 0, speed = 0, route = 0;
  unsigned tt_slot = 0, tt_port = 0, hub_ports = 0, think = 0;
  unsigned count = 0, last = 1;
  Dma output, control, rings[kPipes], reports;
  Ring ep0;
  Pipe pipes[kPipes];

  Pipe* find(unsigned id) {
    for (unsigned i = 0; i < count; ++i)
      if (pipes[i].id == id) return &pipes[i];
    return nullptr;
  }
};

// At most 512 scratchpads, six controller pages, a 16-page bounce grant
// and seven pages per device: 646 pages / 631 grants, including hotplug.
static_assert(512 + 6 + 16 + kSlots * (3 + kPipes) <= 650);
static_assert(512 + 6 + 1 + kSlots * (3 + kPipes) <= 640);
static_assert(usb::kMaxData <= 32768);

class Controller {
 public:
  bool start(int fd, const DaveosXhciClaim& claim);
  bool restart();
  bool pump(bool irq);
  void recover_interrupt();
  int serve(Message& msg, unsigned size);
  bool failed() const { return fatal_; }
  bool denied() const { return denied_; }

 private:
  // Never reuse a DMA buffer after losing track of its controller owner.
  // Fail this generation; endpoint teardown performs the independent reset.
  bool fault(const char* reason) {
    if (!fatal_) fprintf(stderr, "xhcid: %s\n", reason);
    fatal_ = true;
    return false;
  }

  template <class Predicate>
  bool wait(Predicate done, uint64_t deadline) {
    bool irq = false;
    while (!stopping && !fatal_) {
      if (running_ && !pump(irq)) return false;
      if (done()) return true;
      if (now_ms() >= deadline) break;
      pollfd fds[] = {{fd_, 0, 0}, {running_ ? irq_ : -1, POLLIN, 0}};
      if (poll(fds, 2, 1) < 0 && errno != EINTR) return fault("poll failed");
      if (fds[0].revents || (fds[1].revents & ~POLLIN))
        return fault("controller revoked");
      irq = fds[1].revents & POLLIN;
    }
    return false;
  }

  volatile uint8_t* port_reg(unsigned p) const {
    return op_ + kOpPorts + (p - 1) * kOpPortStride;
  }
  bool allocate(Dma& buffer, unsigned pages = 1);
  uint32_t sample(unsigned port);
  int reset(Message& msg);
  void event(const Trb& e);
  bool command(uint32_t type, uint64_t param, uint32_t extra);
  void slot_context(const Device& d, unsigned last);
  bool context(const Device& d, uint32_t type, uint32_t add);
  int address(Message& msg);
  int release(Device& d);
  int configure(Device& d, const Message& msg);
  int clear(Device& d, unsigned id, Ring& ring, bool stop);
  int transfer(Device& d, Pipe* pipe, Message& msg, unsigned size);
  Device* lookup(uint64_t token) {
    if (token)
      for (unsigned i = 1; i <= slots_; ++i)
        if (devices_[i].token == token) return &devices_[i];
    return nullptr;
  }

  int fd_ = -1, irq_ = -1;
  volatile uint8_t *op_ = nullptr, *rt_ = nullptr, *db_ = nullptr;
  bool running_ = false, fatal_ = false, denied_ = false;
  unsigned slots_ = 0, ports_ = 0, csz_ = 0, scratch_count_ = 0;
  unsigned resetting_ = 0;
  bool changed_[256]{};
  Dma dcbaa_, array_, scratch_[512], command_page_, events_, erst_, input_;
  Dma bounce_grant_, bounce_;
  Ring commands_;
  unsigned dequeue_ = 0, cycle_ = 1;
  uint64_t command_ptr_ = 0, serial_ = 0;
  unsigned command_code_ = 0, command_slot_ = 0;
  struct Transfer {
    unsigned slot = 0, id = 0;
    uint64_t last = 0, data = 0;
    unsigned code = 0, residual = 0;
  } td_;
  Device devices_[kSlots + 1];
};

bool Controller::allocate(Dma& buffer, unsigned pages) {
  if (!buffer.va) {
    DaveosXhciDma d{};
    d.pages = pages;
    long rc = request(fd_, DAVEOS_SERVICE_IOC_XHCI_DMA, &d);
    if (rc < 0) {
      // A failed mapping can revoke *all* grants, including BAR0. Never
      // attempt even a Disable Slot after this point.
      if (rc == -EPERM) {
        denied_ = true;
        fprintf(stderr, "xhcid: DMA denied; idle\n");
      } else {
        fprintf(stderr, "xhcid: DMA grant failed (%ld)\n", rc);
        fatal_ = true;
      }
      return false;
    }
    buffer.va = reinterpret_cast<uint8_t*>(d.va);
    buffer.address = d.address;
  }
  memset(buffer.va, 0, pages * kPage);
  dma_sync_for_device(buffer.va, pages * kPage);
  return true;
}

bool Controller::start(int fd, const DaveosXhciClaim& claim) {
  fd_ = fd;
  irq_ = claim.irq_fd;
  if (!claim.bar || claim.size < 0x20) return fault("invalid BAR");
  auto* cap = reinterpret_cast<volatile uint8_t*>(claim.bar);
  uint32_t len = *cap;
  uint32_t hcs1 = rd32(cap, kCapHcsParams1);
  uint32_t hcs2 = rd32(cap, kCapHcsParams2);
  ports_ = hcs1 >> 24;
  slots_ = hcs1 & 0xff;
  if (slots_ > kSlots) slots_ = kSlots;
  csz_ = rd32(cap, kCapHccParams1) & 4 ? 64 : 32;
  scratch_count_ = ((hcs2 >> 27) & 31) | (((hcs2 >> 21) & 31) << 5);
  uint64_t db = rd32(cap, kCapDboff) & ~3u;
  uint64_t rt = rd32(cap, kCapRtsoff) & ~31u;
  if (!ports_ || !slots_ || len < 0x20 || (len & 3) || scratch_count_ > 512 ||
      len + kOpPorts + ports_ * kOpPortStride > claim.size ||
      db + (slots_ + 1) * 4 > claim.size || rt + kIr0 + 32 > claim.size)
    return fault("invalid controller capabilities");
  op_ = cap + len;
  db_ = cap + db;
  rt_ = cap + rt;
  if (!restart()) return false;
  fprintf(stderr, "xhcid: %u ports, %u slots, %s\n", ports_, slots_,
          irq_ < 0 ? "polling" : "IRQ");
  return true;
}

bool Controller::restart() {
  running_ = false;
  wr32(op_, kOpUsbCmd, rd32(op_, kOpUsbCmd) & ~(kCmdRun | kCmdIntE));
  if (!wait([&] { return rd32(op_, kOpUsbSts) & kStsHch; }, now_ms() + kTimeoutMs))
    return fault("halt timed out");
  wr32(op_, kOpUsbCmd, kCmdHcRst);
  if (!wait([&] {
        return !(rd32(op_, kOpUsbCmd) & kCmdHcRst) &&
               !(rd32(op_, kOpUsbSts) & kStsCnr);
      }, now_ms() + kTimeoutMs)) return fault("reset timed out");

  for (unsigned i = 1; i <= slots_; ++i) devices_[i].token = 0;
  memset(changed_, 0, sizeof(changed_));
  td_ = {};
  command_ptr_ = 0;
  if (!allocate(dcbaa_) || !allocate(command_page_) ||
      !allocate(events_) || !allocate(erst_) || !allocate(input_) ||
      !allocate(bounce_grant_, 16)) return false;
  // Use the larger half of the grant on either side of a 64 KiB boundary.
  // Even the largest bulk/control payload then fits in one data TRB.
  unsigned boundary = 65536u - (bounce_grant_.address & 0xffffu);
  bounce_ = bounce_grant_.at(boundary < usb::kMaxData ? boundary : 0);
  if (scratch_count_) {
    if (!allocate(array_)) return false;
    for (unsigned i = 0; i < scratch_count_; ++i) {
      if (!allocate(scratch_[i])) return false;
      ctx64(array_.va, 8 * i, scratch_[i].address);
    }
    dma_sync_for_device(array_.va, kPage);
    ctx64(dcbaa_.va, 0, array_.address);
    dma_sync_for_device(dcbaa_.va, 8);
  }
  wr32(op_, kOpConfig, slots_);
  wr64(op_, kOpDcbaap, dcbaa_.address);
  commands_.init(command_page_);
  wr64(op_, kOpCrcr, commands_.cursor());
  dequeue_ = 0;
  cycle_ = 1;
  ctx64(erst_.va, 0, events_.address);
  ctx32(erst_.va, 8, kRingTrbs);
  dma_sync_for_device(erst_.va, 16);
  wr32(rt_, kIr0 + kIrErstSz, 1);
  wr64(rt_, kIr0 + kIrErdp, events_.address);
  wr64(rt_, kIr0 + kIrErstBa, erst_.address);
  wr32(rt_, kIr0 + kIrImod, 0);
  wr32(rt_, kIr0 + kIrIman, irq_ < 0 ? 0 : 2);
  wr32(op_, kOpUsbCmd, kCmdRun | (irq_ < 0 ? 0 : kCmdIntE));
  if (!wait([&] { return !(rd32(op_, kOpUsbSts) & kStsHch); },
            now_ms() + kTimeoutMs)) return fault("controller did not run");
  running_ = true;
  bool powered = false;
  for (unsigned p = 1; p <= ports_; ++p) {
    uint32_t v = rd32(port_reg(p), 0);
    if (!(v & kPortPp)) {
      wr32(port_reg(p), 0, (v & ~kPortRw1cMask) | kPortPp);
      powered = true;
    }
  }
  if (powered) (void)poll(nullptr, 0, 20);
  return pump(false);
}

// Remember connection edges until Port reads them, including a fast replug
// that leaves CCS set. A reset completion belongs only to the reset waiter.
uint32_t Controller::sample(unsigned port) {
  auto* reg = port_reg(port);
  uint32_t v = rd32(reg, 0);
  if (v & kPortCsc) {
    changed_[port] = true;
    // Acknowledging the edge must not revive an old token. Keep the slot
    // reachable by Release only, including every device below a removed hub.
    for (unsigned i = 1; i <= slots_; ++i)
      if (devices_[i].port == port) devices_[i].detached = true;
  }
  uint32_t clear = v & kPortChangeBits;
  if (port == resetting_) clear &= ~kPortPrc;
  if (clear) wr32(reg, 0, (v & ~(kPortRw1cMask | kPortPr)) | clear);
  return v;
}

int Controller::reset(Message& msg) {
  unsigned p = msg.port;
  uint32_t v = sample(p);
  if (!(v & kPortCcs)) return -ENODEV;
  resetting_ = p;
  wr32(port_reg(p), 0, (v & ~kPortRw1cMask) | kPortPr);
  bool done = wait([&] {
    uint32_t status = rd32(port_reg(p), 0);
    return !(status & kPortCcs) || (status & kPortPrc);
  }, now_ms() + kTimeoutMs);
  resetting_ = 0;
  if (!done) return -ETIMEDOUT;
  v = sample(p);
  if (!(v & kPortCcs) || !(v & kPortPed)) return -ENODEV;
  msg.speed = (v >> 10) & 15;
  return 0;
}

void Controller::event(const Trb& e) {
  unsigned type = (e.control >> 10) & 63;
  unsigned slot = e.control >> 24;
  unsigned id = (e.control >> 16) & 31;
  unsigned code = e.status >> 24;
  if (type == kTrbPortStatusChange) {
    unsigned port = (e.param >> 24) & 255;
    if (port && port <= ports_) sample(port);
  } else if (type == kTrbCommandComplete && e.param == command_ptr_) {
    command_slot_ = slot;
    command_code_ = code;
  } else if (type == kTrbTransferEvent && slot && slot <= slots_) {
    if (td_.slot == slot && td_.id == id) {
      // A short control IN produces a data event followed by status. Keep
      // its residual, but don't release the buffer until status completes.
      if (e.param == td_.data && code == kCcShortPacket) {
        td_.residual = e.status & 0xffffff;
      } else if (e.param == td_.last || code != kCcSuccess) {
        if (id != 1) td_.residual = e.status & 0xffffff;
        td_.code = code;
      }
    } else if (devices_[slot].token) {
      Pipe* pipe = devices_[slot].find(id);
      if (pipe && pipe->interrupt) pipe->complete(e);
    }
  } else if (type == kTrbHostControllerEvent) {
    fault("host controller event");
  }
}

bool Controller::pump(bool irq) {
  if (irq) {
    uint64_t n;
    if (read(irq_, &n, sizeof(n)) != sizeof(n)) return fault("IRQ read failed");
  }
  uint32_t sts = rd32(op_, kOpUsbSts);
  if (sts & (kStsFault | kStsHch)) return fault("controller fault");
  if (sts & kStsRw1c) wr32(op_, kOpUsbSts, sts & kStsRw1c);
  uint32_t iman = rd32(rt_, kIr0 + kIrIman);
  if (iman & 1) wr32(rt_, kIr0 + kIrIman, iman);
  for (unsigned i = 0; i < kRingTrbs; ++i) {
    auto* entry = reinterpret_cast<Trb*>(events_.va) + dequeue_;
    dma_sync_for_cpu(entry, sizeof(Trb));
    volatile Trb* t = entry;
    uint32_t control = t->control;
    if ((control & kTrbCycle) != cycle_) break;
    dma_barrier();
    event({t->param, t->status, control});
    if (++dequeue_ == kRingTrbs) {
      dequeue_ = 0;
      cycle_ ^= 1;
    }
  }
  wr64(rt_, kIr0 + kIrErdp, (events_.address + dequeue_ * sizeof(Trb)) | kErdpEhb);
  if (irq) {
    // INTx is level triggered: clear USBSTS, IMAN and ERDP.EHB first.
    dma_barrier();
    uint32_t index = 0;
    if (request(fd_, DAVEOS_SERVICE_IOC_IRQ_ACK, &index) < 0)
      return fault("IRQ rearm failed");
  }
  return !fatal_;
}

bool Controller::command(uint32_t type, uint64_t param, uint32_t extra) {
  if (fatal_ || stopping) return false;
  command_code_ = 0;
  command_ptr_ = commands_.push(param, 0, (type << 10) | extra);
  wr32(db_, 0, 0);
  if (!wait([&] { return command_code_ != 0; }, now_ms() + kTimeoutMs))
    return fault("command timed out");
  if (command_code_ == kCcSuccess) return true;
  fprintf(stderr, "xhcid: command %u failed (%u)\n", type, command_code_);
  return false;
}

void Controller::slot_context(const Device& d, unsigned last) {
  uint32_t dw0 = d.route | (d.speed << 20) | (last << 27);
  if (d.hub_ports) dw0 |= 1u << 26;
  uint32_t dw2 = d.tt_slot | (d.tt_port << 8);
  if (d.hub_ports && d.speed == kSpeedHigh) dw2 |= d.think << 16;
  ctx32(input_.va, csz_, dw0);
  ctx32(input_.va, csz_ + 4, (d.port << 16) | (d.hub_ports << 24));
  ctx32(input_.va, csz_ + 8, dw2);
}

bool Controller::context(const Device& d, uint32_t type, uint32_t add) {
  ctx32(input_.va, 4, add);
  dma_sync_for_device(input_.va, kPage);
  return command(type, input_.address, d.slot << 24);
}

int Controller::address(Message& msg) {
  if (msg.speed < kSpeedFull || msg.speed > kSpeedSuper || msg.route > 0xfffff)
    return -EINVAL;
  if (serial_ == UINT32_MAX) return -EIO;
  Device* tt = lookup(msg.tt);
  if (msg.tt && (!tt || tt->detached || tt->speed != kSpeedHigh || tt->port != msg.port ||
                 !msg.tt_port || msg.tt_port > tt->hub_ports)) return -ENODEV;
  if (!(sample(msg.port) & kPortCcs) || changed_[msg.port]) return -ENODEV;
  for (unsigned i = 1; i <= slots_; ++i) {
    auto& d = devices_[i];
    if (d.token && d.port == msg.port && d.route == msg.route) return -EBUSY;
  }
  if (!command(kTrbEnableSlot, 0, 0)) return -EIO;
  unsigned slot = command_slot_;
  if (!slot || slot > slots_ || devices_[slot].token) {
    fault("invalid slot assignment");
    return -EIO;
  }
  Device& d = devices_[slot];
  d.slot = slot;
  d.port = msg.port;
  d.detached = false;
  d.route = msg.route;
  d.speed = msg.speed;
  d.tt_slot = tt ? tt->slot : 0;
  d.tt_port = tt ? msg.tt_port : 0;
  d.count = d.hub_ports = d.think = 0;
  d.last = 1;
  if (!allocate(d.output) || !allocate(d.control)) return -ENOMEM;
  d.ep0.init(d.control);
  ctx64(dcbaa_.va, 8 * slot, d.output.address);
  dma_sync_for_device(dcbaa_.va + 8 * slot, 8);
  memset(input_.va, 0, kPage);
  slot_context(d, 1);
  unsigned mps = d.speed == kSpeedSuper ? 512 : d.speed == kSpeedHigh ? 64 : 8;
  unsigned base = 2 * csz_;
  ctx32(input_.va, base + 4, (3u << 1) | (kEpControl << 3) | (mps << 16));
  ctx64(input_.va, base + 8, d.ep0.cursor());
  ctx32(input_.va, base + 16, 8);
  if (!context(d, kTrbAddressDevice, 3) || d.detached) {
    release(d);
    return -EIO;
  }
  d.address_id = msg.id;
  d.token = (msg.receiver << 32) | ++serial_;
  msg.device = d.token;
  return 0;
}

int Controller::release(Device& d) {
  d.token = 0;
  d.count = 0;
  if (!command(kTrbDisableSlot, 0, d.slot << 24)) {
    fault("could not disable slot");
    return -EIO;
  }
  ctx64(dcbaa_.va, 8 * d.slot, 0);
  dma_sync_for_device(dcbaa_.va + 8 * d.slot, 8);
  return 0;
}

unsigned interval(unsigned speed, unsigned frames) {
  if (speed >= kSpeedHigh) return frames - 1;
  unsigned exponent = 3;  // Full/low speed: frames to power-of-two microframes.
  while (frames > 1) {
    frames >>= 1;
    ++exponent;
  }
  return exponent;
}

int Controller::configure(Device& d, const Message& msg) {
  if (!msg.count || msg.count > kPipes - d.count) return -EINVAL;
  unsigned last = d.last;
  uint32_t add = 1;
  memset(input_.va, 0, kPage);
  for (unsigned j = 0; j < msg.count; ++j) {
    const auto& ep = msg.eps[j];
    unsigned id = dci(ep.address);
    unsigned packet = ep.packet;
    bool interrupt = ep.attributes == 3;
    if (!id || (add & (1u << id)) || d.find(id) || !packet || packet > 1024 ||
        ep.burst > 15 || (ep.burst && d.speed < kSpeedSuper) ||
        (!interrupt && ep.attributes != 2) ||
        (interrupt && (!(id & 1) || !ep.interval ||
                       (d.speed >= kSpeedHigh && ep.interval > 16)))) return -EINVAL;

    unsigned i = d.count + j;
    if (!allocate(d.rings[i])) return -ENOMEM;
    if (interrupt && !d.reports.va && !allocate(d.reports)) return -ENOMEM;
    Dma reports{};
    if (interrupt) reports = d.reports.at(i * (kPage / kPipes));
    Pipe& pipe = d.pipes[i];
    pipe.prepare(ep, d.rings[i], reports);
    uint32_t type = interrupt ? kEpInterruptIn : (id & 1) ? kEpBulkIn : kEpBulkOut;
    unsigned base = (id + 1) * csz_;
    if (interrupt)
      ctx32(input_.va, base, interval(d.speed, ep.interval) << 16);
    ctx32(input_.va, base + 4, (3u << 1) | (type << 3) |
                              (uint32_t(ep.burst) << 8) | (packet << 16));
    ctx64(input_.va, base + 8, pipe.ring.cursor());
    unsigned esit = packet * (ep.burst + 1u);
    ctx32(input_.va, base + 16, interrupt ? packet | (esit << 16) : kPage);
    if (id > last) last = id;
    add |= 1u << id;
  }
  slot_context(d, last);
  if (!context(d, kTrbConfigureEndpoint, add)) return -EIO;
  d.last = last;
  unsigned first = d.count;
  d.count += msg.count;
  for (unsigned i = first; i < d.count; ++i) d.pipes[i].arm(db_, d.slot);
  return 0;
}

// Reset Endpoint is legal only for Halted. A healthy bulk pipe needs no
// controller command after BOT reset. A timed-out TD must instead be stopped
// before the shared bounce buffer can be used by another device.
int Controller::clear(Device& d, unsigned id, Ring& ring, bool stop) {
  const uint32_t target = (d.slot << 24) | (id << 16);
  auto* word = d.output.va + id * csz_;
  dma_sync_for_cpu(word, 4);
  const unsigned state = *reinterpret_cast<volatile uint32_t*>(word) & 7;
  if (state == kHalted) {
    if (!command(kTrbResetEndpoint, 0, target)) return -EIO;
  } else if (state == 1) {
    if (!stop) return 0;
    if (!command(kTrbStopEndpoint, 0, target)) return -EIO;
  } else if (state != kStopped) {
    return -EIO;
  }
  return command(kTrbSetTrDequeue, ring.cursor(), target) ? 0 : -EIO;
}

// Do at most one recovery per event-loop turn, outside the nonblocking
// Interrupt request. Keep already completed reports ahead of the new TDs.
void Controller::recover_interrupt() {
  for (unsigned i = 1; i <= slots_; ++i) {
    Device& d = devices_[i];
    if (!d.token || d.detached) continue;
    for (unsigned j = 0; j < d.count; ++j) {
      Pipe& pipe = d.pipes[j];
      if (!pipe.recoverable()) continue;
      ++pipe.retries;
      if (!clear(d, pipe.id, pipe.ring, true)) {
        pipe.reset_queue();
        pipe.arm(db_, d.slot);
      }
      return;
    }
  }
}

int Controller::transfer(Device& d, Pipe* pipe, Message& msg, unsigned size) {
  bool in = (pipe ? msg.endpoint : msg.request_type) & 0x80;
  unsigned len = msg.length;
  if (len > usb::kMaxData || size != (in ? 0 : len) || (pipe && !len))
    return -EINVAL;
  if (pipe && pipe->failed) return -EPIPE;
  if (len) {
    if (!in) memcpy(bounce_.va, msg.data, len);
    dma_sync_for_device(bounce_.va, len);
  }
  if (now_ms() >= msg.deadline) return -ETIMEDOUT;
  td_ = {};
  td_.slot = d.slot;
  td_.id = pipe ? pipe->id : 1;
  if (pipe) {
    td_.last = pipe->ring.push(bounce_.address, len, (kTrbNormal << 10) | kTrbIoc);
  } else {
    uint64_t setup = msg.request_type | (uint64_t(msg.request) << 8) |
                     (uint64_t(msg.value) << 16) | (uint64_t(msg.index) << 32) |
                     (uint64_t(len) << 48);
    uint32_t trt = !len ? 0 : in ? 3 : 2;
    d.ep0.push(setup, 8, (kTrbSetup << 10) | kTrbIdt | (trt << 16));
    if (len) td_.data = d.ep0.push(bounce_.address, len,
                                   (kTrbData << 10) | (in ? kTrbDirIn | kTrbIsp : 0));
    td_.last = d.ep0.push(0, 0, (kTrbStatus << 10) | kTrbIoc |
                               (len && in ? 0 : kTrbDirIn));
  }
  wr32(db_, d.slot * 4, td_.id);
  uint64_t end = now_ms() + kTimeoutMs;
  if (msg.deadline < end) end = msg.deadline;
  bool done = wait([&] { return td_.code != 0; }, end);
  td_.slot = 0;
  if (!done) {
    if (fatal_ || stopping) return -EIO;
    if (clear(d, td_.id, pipe ? pipe->ring : d.ep0, true))
      fault("could not retire timed-out transfer");
    return -ETIMEDOUT;
  }
  if (!(sample(d.port) & kPortCcs) || d.detached) return -ENODEV;
  if (td_.code != kCcSuccess && td_.code != kCcShortPacket) {
    // The next SETUP clears the device's default-pipe halt. Non-default
    // endpoints wait for usbd to send CLEAR_FEATURE, then Op::Clear.
    if (pipe) pipe->failed = true;
    else if (clear(d, 1, d.ep0, false)) return -EIO;
    return td_.code == kCcStall ? -EPIPE : -EIO;
  }
  if (td_.residual > len || (pipe && (td_.code != kCcSuccess || td_.residual)))
    return -EIO;
  if (in) {
    msg.size = len - td_.residual;
    dma_sync_for_cpu(bounce_.va, msg.size);
    memcpy(msg.data, bounce_.va, msg.size);
  }
  return 0;
}

int Controller::serve(Message& msg, unsigned size) {
  if (size && msg.op != Op::Control && msg.op != Op::Bulk) return -EINVAL;
  if (msg.op == Op::Cancel) {
    // Peer::call sends this after the original deadline. Synchronous TDs
    // have already completed or stopped. Reclaim any unclaimed Address.
    for (unsigned i = 1; i <= slots_; ++i) {
      auto& d = devices_[i];
      if (d.token && d.address_id == msg.id) return release(d);
    }
    return 0;
  }
  if (msg.op == Op::Ports) {
    msg.count = ports_;
    return 0;
  }
  if (msg.op == Op::Port || msg.op == Op::Reset || msg.op == Op::Address) {
    if (!msg.port || msg.port > ports_) return -EINVAL;
    if (msg.op == Op::Reset) return reset(msg);
    if (msg.op == Op::Address) return address(msg);
    uint32_t v = sample(msg.port);
    msg.connected = (v & kPortCcs) != 0;
    msg.changed = changed_[msg.port];
    changed_[msg.port] = false;
    msg.speed = (v >> 10) & 15;
    return 0;
  }
  Device* device = lookup(msg.device);
  if (!device) return -ENODEV;
  Device& d = *device;
  if (msg.op == Op::Release) return release(d);
  if (!(sample(d.port) & kPortCcs) || d.detached) return -ENODEV;
  if (msg.op == Op::Control) return transfer(d, nullptr, msg, size);
  if (msg.op == Op::Configure) return configure(d, msg);
  if (msg.op == Op::Evaluate) {
    unsigned mps = msg.max_packet;
    if (d.speed != kSpeedFull || (mps != 8 && mps != 16 && mps != 32 && mps != 64))
      return -EINVAL;
    memset(input_.va, 0, kPage);
    ctx32(input_.va, 2 * csz_ + 4, (3u << 1) | (kEpControl << 3) | (mps << 16));
    return context(d, kTrbEvaluateContext, 2) ? 0 : -EIO;
  }
  if (msg.op == Op::Hub) {
    if (!msg.count || msg.think > 3 || d.hub_ports) return -EINVAL;
    d.hub_ports = msg.count;
    d.think = msg.think;
    memset(input_.va, 0, kPage);
    slot_context(d, d.last);
    if (context(d, kTrbConfigureEndpoint, 1)) return 0;
    d.hub_ports = 0;
    return -EIO;
  }
  Pipe* pipe = d.find(dci(msg.endpoint));
  if (!pipe) return -EINVAL;
  if (msg.op == Op::Interrupt && pipe->interrupt) {
    int rc = pipe->consume(msg);
    if (!rc) pipe->arm(db_, d.slot);
    return rc;
  }
  if (msg.op == Op::Bulk && !pipe->interrupt) return transfer(d, pipe, msg, size);
  if (msg.op == Op::Clear) {
    if (pipe->interrupt && !pipe->failed) return 0;
    int rc = clear(d, pipe->id, pipe->ring, pipe->interrupt);
    if (!rc) {
      pipe->reset_queue();
      pipe->arm(db_, d.slot);
    }
    return rc;
  }
  return -EINVAL;
}

Controller controller;
Message message;

int run(daveos::service::Endpoint& ep) {
  usb::Peer bus(ep.fd(), DAVEOS_SERVICE_CLASS_USB_BUS);
  DaveosXhciClaim claim{};
  claim.irq_fd = -1;
  int availability = -EAGAIN;
  uint64_t next_claim = 0, generation = 0, last_id = 0;
  bool irq = false;
  daveos::service::notify_ready();
  while (!stopping) {
    if (availability == -EAGAIN && now_ms() >= next_claim) {
      availability = request(ep.fd(), DAVEOS_SERVICE_IOC_XHCI_CLAIM, &claim);
      if (availability == -EAGAIN) {
        next_claim = now_ms() + 100;  // Deferred until the login shell is up.
      } else if (availability == -ENXIO) {
        fprintf(stderr, "xhcid: no controller; idle\n");
      } else if (availability == -EPERM) {
        fprintf(stderr, "xhcid: controller denied by policy; idle\n");
      } else if (availability) {
        fprintf(stderr, "xhcid: controller claim failed (%d)\n", availability);
        return 1;
      } else if (!controller.start(ep.fd(), claim)) {
        if (!controller.denied()) return 1;
        availability = -EPERM;
      }
    }
    if (!availability && !controller.pump(irq)) return 1;
    irq = false;
    const uint64_t current = bus.refresh() ? bus.generation() : 0;
    if (current != generation) {
      if (generation && !availability) {
        fprintf(stderr, "xhcid: bus peer lost; resetting controller\n");
        if (!controller.restart()) return 1;
      }
      generation = current;
      last_id = 0;
    }
    bool work = generation && bus.receive(message);
    if (work && (message.id > last_id ||
                 (message.id == last_id && message.op == Op::Cancel))) {
      // FIFO, one outstanding call. Never replay an OUT after a lost reply.
      last_id = message.id;
      unsigned size = message.size;
      message.size = 0;
      int status = availability ? availability : controller.serve(message, size);
      if (controller.failed()) return 1;
      if (controller.denied()) status = availability = -EPERM;
      // reply checks the generation and the original deadline.
      // Cancellation is advisory and does not itself expect a completion.
      if (message.op != Op::Cancel && !bus.reply(message, status) &&
          !status && message.op == Op::Address) {
        message.op = Op::Cancel;
        if (controller.serve(message, 0)) return 1;
      }
    }
    if (!availability && generation) {
      controller.recover_interrupt();
      if (controller.failed()) return 1;
    }
    // Even during continuous peer traffic, check for a masked IRQ each turn.
    int irq_fd = availability ? -1 : claim.irq_fd;
    int timeout = work ? 0 : !availability && irq_fd < 0 ? 5 : 100;
    pollfd fds[] = {{ep.fd(), 0, 0}, {bus.trigger(), POLLIN, 0},
                    {irq_fd, POLLIN, 0}};
    if (poll(fds, 3, timeout) < 0) {
      if (errno == EINTR) continue;
      return 1;
    }
    if (fds[0].revents) break;
    if (fds[2].revents & ~POLLIN) return 1;
    irq = fds[2].revents & POLLIN;
  }
  return 0;
}

}  // namespace

int main() {
  struct sigaction sa{};
  sa.sa_handler = terminate;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  daveos::service::Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok()) return 1;
  // Endpoint teardown masks the IRQ, resets hardware and revokes DMA on
  // every exit path, including a partially initialized controller.
  return run(ep);
}
