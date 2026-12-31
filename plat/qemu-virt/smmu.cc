// QEMU virt routes PCI requester IDs, not platform VirtIO-MMIO, to SMMUv3.
// The bus-0 xHCI controller is currently our only PCI bus master. Bind one
// domain exclusively; a second requester must never inherit its mappings.
#include "board.h"
#include "cmdline.h"
#include "cpu.h"
#include "pmm.h"
#include "safety.h"

#include <stdio.h>

namespace {

constexpr uintptr_t kBase = 0x09050000;
constexpr unsigned kCr0 = 0x20, kCr0Ack = 0x24;
constexpr unsigned kGError = 0x60, kGErrorN = 0x64;
constexpr unsigned kStrtabBase = 0x80, kStrtabCfg = 0x88;
constexpr unsigned kCmdBase = 0x90, kCmdProd = 0x98, kCmdCons = 0x9c;
constexpr unsigned kEvtBase = 0xa0, kEvtProd = 0x100a8, kEvtCons = 0x100ac;
constexpr unsigned kQueueLog = 6;
constexpr unsigned kEntries = 1u << kQueueLog;
constexpr unsigned kIndex = kEntries - 1;
constexpr unsigned kCursor = 2 * kEntries - 1;  // Include the wrap bit.
constexpr uint32_t kQueues = (1u << 3) | (1u << 2);
constexpr unsigned kSidBits = 8;
constexpr unsigned kStreams = 1u << kSidBits;
constexpr uint64_t kVmid = 1;
constexpr uint64_t kTable = 3;
constexpr uint64_t kPage = 0x7ff;  // Valid L3, normal WB, RW, inner shareable, AF.
constexpr uintptr_t kLimit = 1ull << 39;

alignas(16384) uint64_t streams[kStreams][8];
alignas(4096) uint64_t commands[kEntries][2];
alignas(4096) uint64_t events[kEntries][4];
alignas(4096) uint64_t root[512];
enum class State { Unavailable, Failed, Enforcing };
State state = State::Failed;
unsigned owner = kStreams;
bool poll_events = false;

volatile uint32_t& reg(unsigned off) {
  return *reinterpret_cast<volatile uint32_t*>(phys_to_virt(kBase) + off);
}

uintptr_t physical(const void* p) {
  return virt_to_phys(reinterpret_cast<uintptr_t>(p));
}

void publish(const void* ptr, size_t size) {
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(ptr), size);
  cpu_dma_barrier();
}

void base_reg(unsigned off, const void* ptr, unsigned log = 0) {
  *reinterpret_cast<volatile uint64_t*>(phys_to_virt(kBase) + off) =
      physical(ptr) | log;
}

bool enable(uint32_t bits) {
  reg(kCr0) = bits;
  for (unsigned i = 0; i < 100000; ++i)
    if (reg(kCr0Ack) == bits) return true;
  return false;
}

// One synchronous issuer (controller initialization and serialized USB
// enumeration). Never overwrite a pending command or spin on a queue error.
bool issue(uint64_t word, uint64_t arg = 0) {
  const unsigned prod = reg(kCmdProd) & kCursor;
  if (reg(kCmdCons) != prod) return false;
  auto* cmd = commands[prod & kIndex];
  cmd[0] = word;
  cmd[1] = arg;
  publish(cmd, sizeof(commands[0]));
  const unsigned next = (prod + 1) & kCursor;
  reg(kCmdProd) = next;
  for (unsigned i = 0; i < 100000; ++i) {
    const unsigned cons = reg(kCmdCons);
    if ((cons >> 24) || (reg(kGError) ^ reg(kGErrorN))) return false;
    if (cons == next) return true;
  }
  return false;
}

bool invalidate() {
  // TLBI_S12_VMALL followed by CMD_SYNC. The VMID belongs to this domain.
  if (issue(0x28 | (kVmid << 32)) && issue(0x46)) return true;
  state = State::Failed;
  return false;
}

bool update_stream(uint16_t sid) {
  publish(streams[sid], sizeof(streams[0]));
  if (issue(0x03 | (uint64_t{sid} << 32), 1) && invalidate()) return true;
  state = State::Failed;
  return false;
}

uint64_t* child(uint64_t& desc) {
  if (!desc) {
    auto page = pmm.alloc();
    if (!page) return nullptr;
    publish(*page, PAGE_SIZE);
    desc = physical(*page) | kTable;
    publish(&desc, sizeof(desc));
  }
  return reinterpret_cast<uint64_t*>(phys_to_virt(desc & ~uintptr_t{0xfff}));
}

uint64_t* leaf(uintptr_t pa) {
  auto* l2 = child(root[pa >> 30]);
  if (!l2) return nullptr;
  auto* l3 = child(l2[(pa >> 21) & 511]);
  return l3 ? &l3[(pa >> 12) & 511] : nullptr;
}

bool initialize() {
  const uint32_t id0 = reg(0), id1 = reg(4), id5 = reg(0x14);
  // S2P, 4 KiB granule, >=40-bit output, sufficient queues and SID bits.
  if (!(id0 & 1) || !(id5 & (1u << 4)) || (id5 & 7) < 2 ||
      ((id1 >> 21) & 31) < kQueueLog || ((id1 >> 16) & 31) < kQueueLog ||
      (id1 & 63) < kSidBits || !enable(0)) {
    printf("iommu: unsupported SMMU idr0=%x idr1=%x idr5=%x\n", id0, id1, id5);
    return false;
  }
  // BSS is zero: every stream and translation starts invalid.
  publish(streams, sizeof(streams));
  publish(root, sizeof(root));
  publish(events, sizeof(events));
  base_reg(kStrtabBase, streams);
  reg(kStrtabCfg) = kSidBits;
  base_reg(kCmdBase, commands, kQueueLog);
  base_reg(kEvtBase, events, kQueueLog);
  reg(kCmdProd) = 0;
  reg(kCmdCons) = 0;
  reg(kEvtProd) = 0;
  reg(kEvtCons) = 0;
  // Invalidate any cached firmware configuration before enabling translation.
  return enable(kQueues) && issue(0x04, 31) && invalidate() && enable(kQueues | 1);
}

}  // namespace

void safety_iommu_init() {
  if (!Cmdline::has("daveos.iommu=smmuv3")) {
    if (!kSafetyBuild && !Cmdline::value("daveos.iommu")) {
      state = State::Unavailable;
      printf("iommu: no PCI IOMMU advertised; DMA unisolated\n");
      return;
    }
  } else if (initialize()) {
    state = State::Enforcing;
    poll_events = true;
    printf("iommu: SMMUv3 enforcing PCI only (not virtio-mmio)\n");
    return;
  }
  printf("iommu: initialization failed; PCI DMA disabled\n");
}

bool safety_dma_allowed() { return state != State::Failed; }

bool PciDma::attach(uint16_t sid) {
  if (state == State::Unavailable) return true;
  if (state != State::Enforcing || sid >= kStreams || owner != kStreams)
    return false;
  auto* ste = streams[sid];
  // Stage 2 only, 39-bit IPA starting at L1, 4 KiB granule, 40-bit PA.
  // S2R requests a fault record as well as termination of an invalid access.
  ste[2] = kVmid | (25ull << 32) | (1ull << 38) | (2ull << 48) |
           (1ull << 51) | (1ull << 58);
  ste[3] = physical(root);
  publish(ste, sizeof(streams[0]));
  ste[0] = 1 | (6 << 1);
  if (!update_stream(sid)) return false;
  owner = sid;
  printf("iommu: attached PCI sid=%u\n", sid);
  return true;
}

bool PciDma::map(uint16_t sid, uintptr_t pa, size_t bytes) {
  if (state == State::Unavailable) return true;
  if (state != State::Enforcing || owner != sid || sid >= kStreams ||
      !bytes || ((pa | bytes) & (PAGE_SIZE - 1)) || pa >= kLimit ||
      bytes > kLimit - pa) return false;
  // Allocate every table before publishing any leaf of a multi-page range.
  for (uintptr_t p = pa; p < pa + bytes; p += PAGE_SIZE) {
    const auto* entry = leaf(p);
    if (!entry || *entry) return false;
  }
  for (uintptr_t p = pa; p < pa + bytes; p += PAGE_SIZE) {
    auto* entry = leaf(p);
    *entry = p | kPage;
    publish(entry, sizeof(*entry));
  }
  return invalidate();
}

bool PciDma::detach(uint16_t sid) {
  if (state == State::Unavailable) return true;
  if (state != State::Enforcing || owner != sid || sid >= kStreams) return false;
  streams[sid][0] = 0;
  if (!update_stream(sid)) return false;
  // Only after the old walk and TLB entries are gone can we return tables.
  for (auto& desc : root) {
    if (!desc) continue;
    auto* l2 = child(desc);
    for (unsigned i = 0; i < 512; ++i)
      if (l2[i]) pmm.free(child(l2[i]));
    pmm.free(l2);
    desc = 0;
  }
  publish(root, sizeof(root));
  owner = kStreams;
  return true;
}

void safety_smmu_poll() {
  if (!poll_events) return;
  const unsigned prod = reg(kEvtProd);
  unsigned cons = reg(kEvtCons) & kCursor;
  cpu_dma_barrier();
  for (unsigned i = 0; cons != (prod & kCursor) && i < kEntries; ++i) {
    const auto* ev = events[cons & kIndex];
    cpu_dcache_invalidate_va(reinterpret_cast<uintptr_t>(ev));
    cpu_dma_barrier();
    printf("iommu: fault sid=%u event=%u iova=%lx\n",
           static_cast<unsigned>(ev[0] >> 32), static_cast<unsigned>(ev[0] & 255),
           static_cast<unsigned long>(ev[2]));
    cons = (cons + 1) & kCursor;
    reg(kEvtCons) = cons | (prod & (1u << 31));
  }
}
