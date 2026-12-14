#include "arm_clock.h"

#include "board.h"
#include "cmdline.h"
#include "cpu.h"
#include "irqsave.h"
#include "timer.h"

#include <stdint.h>
#include <stdio.h>

namespace {

/* BCM2711 VideoCore property channel. GET_CLOCK_RATE is the requested
 * rate, not necessarily what the core is actually running at. */
constexpr uintptr_t kMailbox = KERNEL_VA_BASE + UINT64_C(0xfe00b880);
constexpr uint32_t kArm = 3;
constexpr uint32_t kGetRate = 0x00030002;
constexpr uint32_t kGetMaxRate = 0x00030004;
constexpr uint32_t kGetTemperature = 0x00030006;
constexpr uint32_t kGetThrottled = 0x00030046;
constexpr uint32_t kGetMeasured = 0x00030047;
constexpr uint32_t kSetRate = 0x00038002;
constexpr uint32_t kResponse = 0x80000000u;
constexpr uint32_t kUnknown = UINT32_MAX;

/* Low kernel RAM, isolated from other data at cache-line granularity.
 * A late firmware write after a timeout must never hit a stack or PMM page. */
alignas(64) uint32_t message[16];
bool disabled = false;

bool exchange() {
  const uintptr_t va = reinterpret_cast<uintptr_t>(message);
  const uintptr_t pa = virt_to_phys(va);
  if ((pa & 63u) || pa >= 0x40000000u) {
    return false;
  }
  const uint32_t word = static_cast<uint32_t>(pa) | 0xc0000000u | 8u;
  auto* regs = reinterpret_cast<volatile uint32_t*>(kMailbox);
  const uint64_t start = timer.count();
  const uint64_t timeout = timer.freq() / 50;  // 20 ms total
  cpu_dcache_clean_range(va, sizeof(message));
  cpu_dma_barrier();
  while (regs[0x38 / 4] & 0x80000000u) {
    if (timer.count() - start >= timeout) {
      return false;
    }
  }
  regs[0x20 / 4] = word;
  cpu_dma_barrier();
  while (timer.count() - start < timeout) {
    if ((regs[0x18 / 4] & 0x40000000u) == 0 && regs[0] == word) {
      cpu_dma_barrier();
      cpu_dcache_invalidate_range(va, sizeof(message));
      cpu_dma_barrier();
      return true;
    }
  }
  return false;
}

/* One tag per transaction, so unsupported telemetry can't invalidate other
 * readings. Zero input to GET_THROTTLED preserves the sticky history bits. */
uint32_t property(uint32_t tag, uint32_t id, uint32_t rate = 0) {
  /* Boot is single-threaded. Profiled exec holds the kernel lock; prevent
   * a local reschedule while the shared buffer belongs to VideoCore. */
  IrqSave lock;
  if (disabled) {
    return kUnknown;
  }
  const uint32_t bytes = tag == kGetThrottled ? 4 : tag == kSetRate ? 12 : 8;
  message[0] = 24 + bytes;
  message[1] = 0;
  message[2] = tag;
  message[3] = bytes;
  message[4] = 0;
  message[5] = id;
  message[6] = rate;
  message[7] = 0;  // SET_CLOCK_RATE: leave normal firmware DVFS enabled
  message[8] = 0;
  if (!exchange()) {
    disabled = true;  // Never reuse a possibly in-flight buffer.
    return kUnknown;
  }
  const uint32_t expected = tag == kGetThrottled ? 4 : 8;
  if (message[1] != kResponse || message[2] != tag ||
      !(message[4] & kResponse) || (message[4] & ~kResponse) < expected) {
    return kUnknown;
  }
  if (tag == kGetThrottled) {
    return message[5];
  }
  return message[5] == id && message[6] != 0 ? message[6] : kUnknown;
}

struct Sample {
  uint32_t measured;
  uint32_t temp;
  uint32_t throttled;
};

Sample sample() {
  return {property(kGetMeasured, kArm), property(kGetTemperature, 0),
          property(kGetThrottled, 0)};
}

void log_sample(const char* phase, Sample s) {
  printf("rpi4: arm %s measured_hz=%d temp_mC=%d throttled=0x%x\n", phase,
         static_cast<int32_t>(s.measured), static_cast<int32_t>(s.temp),
         s.throttled);
}

/* Stock Pi 4 revisions run up to 1.5 or 1.8 GHz. Never use a higher
 * configured overclock. Bits 0..3 are active warnings, 16..19 are history. */
constexpr bool can_raise(uint32_t requested, uint32_t target, Sample s) {
  // A temporary boot boost can mask a low requested rate.
  return target >= 600000000 && target <= 1800000000 && requested <= target &&
         s.measured != kUnknown && (requested < target || s.measured < target) &&
         s.temp < 80000 && (s.throttled & 0xf) == 0;
}

static_assert(can_raise(600000000, 1500000000, {600000000, 50000, 0x10000}));
static_assert(can_raise(600000000, 1500000000, {1500000000, 50000, 0}));
static_assert(!can_raise(1500000000, 1500000000, {1500000000, 50000, 0}));
static_assert(!can_raise(600000000, 1500000000, {kUnknown, 50000, 0}));
static_assert(!can_raise(600000000, 1500000000, {600000000, 50000, 1}));
static_assert(!can_raise(600000000, 1500000000, {600000000, 80000, 0}));
static_assert(!can_raise(600000000, 2000000000, {600000000, 50000, 0}));

}  // namespace

void PiArmClock::init() {
  const uint32_t requested = property(kGetRate, kArm);
  const uint32_t maximum = property(kGetMaxRate, kArm);
  const Sample before = sample();
  if (disabled) {
    printf("rpi4: arm mailbox unavailable; leaving clock unchanged\n");
    return;
  }
  printf("rpi4: arm requested_hz=%d max_hz=%d\n",
         static_cast<int32_t>(requested), static_cast<int32_t>(maximum));
  log_sample("boot", before);
  if (Cmdline::has("daveos.arm_clock=keep") ||
      !can_raise(requested, maximum, before)) {
    printf("rpi4: arm clock unchanged\n");
    return;
  }
  const uint32_t accepted = property(kSetRate, kArm, maximum);
  printf("rpi4: arm target_hz=%u accepted_hz=%d\n", maximum,
         static_cast<int32_t>(accepted));
  log_sample("after", sample());
}

void PiArmClock::report() {
  if (!disabled) {
    log_sample("exec", sample());
  }
}
