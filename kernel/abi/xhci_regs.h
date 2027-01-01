#pragma once

#include <stdint.h>

// Hardware layout shared by the monolithic and service xHCI controllers.
namespace Xhci::Regs {

/* Capability registers are at the start of BAR0. */
constexpr uint32_t kCapHcsParams1 = 0x04;
constexpr uint32_t kCapHcsParams2 = 0x08;
constexpr uint32_t kCapHccParams1 = 0x10;
constexpr uint32_t kCapDboff = 0x14;
constexpr uint32_t kCapRtsoff = 0x18;

/* Operational registers (offset from CAPLENGTH). */
constexpr uint32_t kOpUsbCmd = 0x00;
constexpr uint32_t kOpUsbSts = 0x04;
constexpr uint32_t kOpCrcr = 0x18;
constexpr uint32_t kOpDcbaap = 0x30;
constexpr uint32_t kOpConfig = 0x38;
constexpr uint32_t kOpPorts = 0x400;
constexpr uint32_t kOpPortStride = 0x10;

constexpr uint32_t kCmdRun = 1u << 0;
constexpr uint32_t kCmdHcRst = 1u << 1;
constexpr uint32_t kCmdIntE = 1u << 2;
constexpr uint32_t kStsHch = 1u << 0;
constexpr uint32_t kStsRw1c = (1u << 2) | (1u << 3) | (1u << 4) | (1u << 10);
constexpr uint32_t kStsCnr = 1u << 11;

/* PORTSC bits. */
constexpr uint32_t kPortCcs = 1u << 0;
constexpr uint32_t kPortPed = 1u << 1;
constexpr uint32_t kPortPr = 1u << 4;
constexpr uint32_t kPortPp = 1u << 9;
constexpr uint32_t kPortCsc = 1u << 17;
constexpr uint32_t kPortPrc = 1u << 21;
/* Change bits (write 1 to clear) and PED (writing 1 disables): not preserved. */
constexpr uint32_t kPortRw1cMask = 0x00fe0000u | kPortPed;
constexpr uint32_t kPortChangeBits = 0x00fe0000u;

/* Runtime interrupter 0 registers, at RTSOFF + 0x20. */
constexpr uint32_t kIr0 = 0x20;
constexpr uint32_t kIrIman = 0x00;
constexpr uint32_t kIrImod = 0x04;
constexpr uint32_t kIrErstSz = 0x08;
constexpr uint32_t kIrErstBa = 0x10;
constexpr uint32_t kIrErdp = 0x18;
constexpr uint64_t kErdpEhb = 1u << 3;

/* TRB types. */
constexpr uint32_t kTrbNormal = 1;
constexpr uint32_t kTrbSetup = 2;
constexpr uint32_t kTrbData = 3;
constexpr uint32_t kTrbStatus = 4;
constexpr uint32_t kTrbLink = 6;
constexpr uint32_t kTrbEnableSlot = 9;
constexpr uint32_t kTrbDisableSlot = 10;
constexpr uint32_t kTrbAddressDevice = 11;
constexpr uint32_t kTrbConfigureEndpoint = 12;
constexpr uint32_t kTrbEvaluateContext = 13;
constexpr uint32_t kTrbResetEndpoint = 14;
constexpr uint32_t kTrbStopEndpoint = 15;
constexpr uint32_t kTrbSetTrDequeue = 16;
constexpr uint32_t kTrbTransferEvent = 32;
constexpr uint32_t kTrbCommandComplete = 33;
constexpr uint32_t kTrbPortStatusChange = 34;

constexpr uint32_t kTrbCycle = 1u << 0;
constexpr uint32_t kTrbLinkToggle = 1u << 1;
constexpr uint32_t kTrbChain = 1u << 4;
constexpr uint32_t kTrbIoc = 1u << 5;
constexpr uint32_t kTrbIdt = 1u << 6;
constexpr uint32_t kTrbDirIn = 1u << 16;

/* Completion codes. */
constexpr uint32_t kCcSuccess = 1;
constexpr uint32_t kCcStall = 6;
constexpr uint32_t kCcShortPacket = 13;

/* Endpoint types (xHCI Table 6-9). */
constexpr uint32_t kEpControl = 4;
constexpr uint32_t kEpBulkOut = 2;
constexpr uint32_t kEpInterruptIn = 7;
constexpr uint32_t kEpBulkIn = 6;

/* Port speed IDs. */
constexpr uint32_t kSpeedFull = 1;
constexpr uint32_t kSpeedLow = 2;
constexpr uint32_t kSpeedHigh = 3;
constexpr uint32_t kSpeedSuper = 4;

constexpr unsigned kRingTrbs = 256; /* one 4 KiB page per ring */

struct Trb {
  uint64_t param;
  uint32_t status;
  uint32_t control;
};
static_assert(sizeof(Trb) == 16);

/* Register access through a mapped window. */
inline uint32_t rd32(volatile uint8_t* base, uint32_t off) {
  return *reinterpret_cast<volatile uint32_t*>(base + off);
}

inline void wr32(volatile uint8_t* base, uint32_t off, uint32_t v) {
  *reinterpret_cast<volatile uint32_t*>(base + off) = v;
}

inline void wr64(volatile uint8_t* base, uint32_t off, uint64_t v) {
  wr32(base, off, static_cast<uint32_t>(v));
  wr32(base, off + 4, static_cast<uint32_t>(v >> 32));
}

/* Context fields in DMA memory, written as volatile. */
inline void ctx32(uint8_t* base, uint32_t off, uint32_t v) {
  *reinterpret_cast<volatile uint32_t*>(base + off) = v;
}

inline void ctx64(uint8_t* base, uint32_t off, uint64_t v) {
  *reinterpret_cast<volatile uint64_t*>(base + off) = v;
}

}  // namespace Xhci::Regs
