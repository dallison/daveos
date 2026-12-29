#include "filter.h"

#include "bpf_core.h"

#include <new>

namespace Seccomp {
namespace {

// Classic opcodes accepted by Linux seccomp (a subset of socket filters).
enum : uint16_t {
  kLd = 0x00, kLdx = 0x01, kSt = 0x02, kStx = 0x03,
  kAbs = 0x20, kMem = 0x60, kMemX = 0x61, kLen = 0x80, kLenX = 0x81,
  kTax = 0x07, kTxa = 0x87, kRetK = 0x06, kRetA = 0x16,
  kJa = 0x05, kJeq = 0x15, kJgt = 0x25, kJge = 0x35, kJset = 0x45,
  kAdd = 0x04, kSub = 0x14, kMul = 0x24, kDiv = 0x34, kOr = 0x44,
  kAnd = 0x54, kLsh = 0x64, kRsh = 0x74, kNeg = 0x84, kXor = 0xa4,
};
constexpr uint8_t kReg = 0x08;  // Register rather than immediate, in both ISAs.

// ALU32 and JA retain their classic encodings. JMP32 has class 6 instead
// of 5; unlike JMP it compares the low 32 bits even for high-bit immediates.
enum : uint8_t {
  kLoadWord = 0x61, kStoreWord = 0x63, kMov = 0xb4,
  kJne32 = 0x56, kExit = 0x95,
};
enum : uint8_t { kA = 0, kContext = 1, kX = 2, kFrame = 10 };
constexpr uint32_t kWords = 16;
constexpr uint32_t kPrologue = 2;
// DIV X is the largest expansion. This also bounds every allocation and
// keeps every forward displacement representable as a signed eBPF off16.
constexpr uint32_t kMaxExpanded = kPrologue + 4 * Filter::kMaxInstructions;
static_assert(kMaxExpanded <= 0x7fff);

bool comparison(uint16_t code) {
  switch (code & ~kReg) {
    case kJeq: case kJgt: case kJge: case kJset:
      return true;
    default:
      return false;
  }
}

bool arithmetic(uint16_t code, uint32_t k) {
  switch (code & ~kReg) {
    case kAdd: case kSub: case kMul: case kOr: case kAnd: case kXor:
      return true;
    case kDiv:
      return (code & kReg) || k != 0;
    case kLsh: case kRsh:
      // Register shifts use ALU32's count modulo 32.
      return (code & kReg) || k < 32;
    case kNeg:
      return code == kNeg;
    default:
      return false;
  }
}

struct Label {
  uint16_t pc;
  uint16_t initialized;
};

// All edges point forward. At each target, intersect the scratch words
// written on every incoming edge, including ordinary fallthrough.
uint32_t verify(const Instruction* program, uint32_t length, Label* labels) {
  if (program[length - 1].code != kRetK && program[length - 1].code != kRetA)
    return 0;
  for (uint32_t i = 0; i < length; ++i) labels[i].initialized = 0xffff;
  labels[0].initialized = 0;
  uint32_t count = kPrologue;
  for (uint32_t i = 0; i < length; ++i) {
    const Instruction& insn = program[i];
    const uint32_t k = insn.k;
    const uint32_t next = i + 1;
    labels[i].pc = count;
    uint16_t mask = labels[i].initialized;
    uint32_t width = 1;
    switch (insn.code) {
      case kLd: case kLdx: case kLen: case kLenX: case kTax: case kTxa:
        break;
      case kAbs:
        if (k % 4 || k >= Filter::kDataSize) return 0;
        break;
      case kSt: case kStx:
        if (k >= kWords) return 0;
        mask |= 1u << k;
        break;
      case kMem: case kMemX:
        if (k >= kWords || !(mask & (1u << k))) return 0;
        break;
      case kRetA: case kRetK:
        width = insn.code == kRetK ? 2 : 1;
        break;
      case kJa:
        if (k >= length - next) return 0;
        labels[next + k].initialized &= mask;
        ++count;
        continue;
      default:
        if (comparison(insn.code)) {
          if (insn.jt >= length - next || insn.jf >= length - next) return 0;
          labels[next + insn.jt].initialized &= mask;
          labels[next + insn.jf].initialized &= mask;
          count += insn.jf ? 2 : 1;
          continue;
        }
        if (!arithmetic(insn.code, k)) return 0;
        if (insn.code == (kDiv | kReg)) width = 4;
    }
    // Like Linux's check_load_and_stores, conservatively carry the current
    // mask past RET too, even though execution cannot fall through a return.
    if (next < length) labels[next].initialized &= mask;
    count += width;
  }
  return count;
}

// Little-endian eBPF encoding: opcode, dst/src nibbles, off16, imm32.
uint64_t encode(uint8_t op, uint8_t dst = 0, uint8_t src = 0, int16_t off = 0,
                uint32_t imm = 0) {
  return op | (uint64_t{dst} << 8) | (uint64_t{src} << 12) |
         (uint64_t{static_cast<uint16_t>(off)} << 16) | (uint64_t{imm} << 32);
}

bool translate(const Instruction* program, uint32_t length, const Label* labels,
               uint64_t* output, uint32_t count) {
  uint32_t pc = 0;
  auto emit = [&](uint64_t word) {
    if (pc < count) output[pc] = word;
    ++pc;
  };
  emit(encode(kMov, kA));
  emit(encode(kMov, kX));
  for (uint32_t i = 0; i < length; ++i) {
    if (pc != labels[i].pc) return false;
    const Instruction& insn = program[i];
    const uint16_t code = insn.code;
    const uint32_t k = insn.k;
    // verify() checked the classic targets and bounded every displacement.
    auto offset = [&](uint32_t skip) { return labels[i + 1 + skip].pc - pc - 1; };
    switch (code) {
      case kLd: case kLdx: case kLen: case kLenX:
        emit(encode(kMov, code == kLd || code == kLen ? kA : kX, 0, 0,
                    code == kLen || code == kLenX ? Filter::kDataSize : k));
        break;
      case kAbs:
        emit(encode(kLoadWord, kA, kContext, k));
        break;
      case kSt: case kStx:
        emit(encode(kStoreWord, kFrame, code == kSt ? kA : kX, -4 * (int(k) + 1)));
        break;
      case kMem: case kMemX:
        emit(encode(kLoadWord, code == kMem ? kA : kX, kFrame, -4 * (int(k) + 1)));
        break;
      case kTax:
        emit(encode(kMov | kReg, kX, kA));
        break;
      case kTxa:
        emit(encode(kMov | kReg, kA, kX));
        break;
      case kRetK: case kRetA:
        if (code == kRetK) emit(encode(kMov, kA, 0, 0, k));
        emit(encode(kExit));
        break;
      case kJa:
        emit(encode(kJa, 0, 0, offset(k)));
        break;
      default:
        if (comparison(code)) {
          emit(encode(code + 1, kA, code & kReg ? kX : 0, offset(insn.jt),
                      code & kReg ? 0 : k));
          if (insn.jf) emit(encode(kJa, 0, 0, offset(insn.jf)));
          break;
        }
        if (code == (kDiv | kReg)) {
          // Classic division by zero returns 0 from the entire filter.
          emit(encode(kJne32, kX, 0, 2));
          emit(encode(kMov, kA));
          emit(encode(kExit));
        }
        emit(encode(code, kA, code & kReg ? kX : 0, 0,
                    (code & kReg) || code == kNeg ? 0 : k));
    }
  }
  return pc == count;
}

bool scratch(int16_t off) {
  return off < 0 && off >= -4 * int(kWords) && off % 4 == 0;
}

// Check the actual encoded instructions before making the buffer executable.
// No arbitrary base registers, writes to r1/r10, helpers or backward edges.
bool valid_output(const uint64_t* program, uint32_t count) {
  if (count <= kPrologue || count > kMaxExpanded || program[count - 1] != kExit)
    return false;
  for (uint32_t pc = 0; pc < count; ++pc) {
    const uint64_t word = program[pc];
    const uint8_t op = word & 0xff;
    const uint8_t dst = (word >> 8) & 15;
    const uint8_t src = (word >> 12) & 15;
    const int16_t off = static_cast<int16_t>(word >> 16);
    const uint32_t imm = word >> 32;
    const bool ax = dst == kA || dst == kX;
    const bool operand = op & kReg ? src == kX && !imm : !src;
    if (op == kLoadWord) {
      if (!ax || imm) return false;
      if (src == kContext) {
        if (off < 0 || uint32_t(off) >= Filter::kDataSize || off % 4) return false;
      } else if (src != kFrame || !scratch(off)) return false;
    } else if (op == kStoreWord) {
      if (dst != kFrame || (src != kA && src != kX) || imm || !scratch(off))
        return false;
    } else if (op == kMov || op == (kMov | kReg)) {
      if (!ax || off || (op == kMov ? src != 0 : (src != kA && src != kX) || imm))
        return false;
    } else if (arithmetic(op, imm)) {
      if (dst != kA || !operand || off || (op == kNeg && imm)) return false;
    } else if (op == kJa || op == kJne32 || comparison(op - 1)) {
      if (off < 0 || uint32_t(off) >= count - pc - 1) return false;
      if (op == kJa) {
        if (dst || src || imm) return false;
      } else if (op == kJne32) {
        if (dst != kX || src || imm) return false;
      } else if (dst != kA || !operand) return false;
    } else if (word != kExit) return false;
  }
  return true;
}

}  // namespace

KStatus Filter::compile(const Instruction* program, uint32_t length) {
  if (insns_ || !program || !length || length > kMaxInstructions)
    return kerr(KError::Inval);
  std::unique_ptr<Label[]> labels(new (std::nothrow) Label[length]);
  if (!labels) return kerr(KError::Nomem);
  const uint32_t count = verify(program, length, labels.get());
  if (!count || count > kMaxExpanded) return kerr(KError::Inval);
  std::unique_ptr<uint64_t[]> output(new (std::nothrow) uint64_t[count]);
  if (!output) return kerr(KError::Nomem);
  if (!translate(program, length, labels.get(), output.get(), count) ||
      !valid_output(output.get(), count))
    return kerr(KError::Inval);
  insns_ = std::move(output);
  count_ = count;
  return kok();
}

bool Filter::run(const void* data, uint32_t* verdict) const {
  return insns_ && data && verdict &&
         BpfRunFilter(insns_.get(), count_, data, kDataSize, verdict);
}

}  // namespace Seccomp
