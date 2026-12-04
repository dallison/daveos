// SPDX-License-Identifier: Apache-2.0

#include "breakpoint.h"

#include "arch/isa.h"

#include <algorithm>
#include <cstring>

namespace davedb {

Breakpoint& BreakpointTable::add(uint64_t addr, std::string spec,
                                 bool temporary) {
  Breakpoint b;
  b.id = next_id_++;
  b.addr = addr;
  b.spec = std::move(spec);
  b.temporary = temporary;
  list_.push_back(std::move(b));
  return list_.back();
}

Breakpoint& BreakpointTable::add_internal(uint64_t addr, uint64_t frame) {
  Breakpoint b;
  b.id = next_internal_--;
  b.addr = addr;
  b.frame = frame;
  list_.push_back(std::move(b));
  return list_.back();
}

bool BreakpointTable::remove(int id) {
  auto it = std::find_if(list_.begin(), list_.end(),
                         [&](const Breakpoint& b) { return b.id == id; });
  if (it == list_.end()) {
    return false;
  }
  list_.erase(it);
  return true;
}

void BreakpointTable::remove_internal() {
  std::erase_if(list_, [](const Breakpoint& b) { return b.internal(); });
}

void BreakpointTable::clear() { list_.clear(); }

Breakpoint* BreakpointTable::find(int id) {
  for (Breakpoint& b : list_) {
    if (b.id == id) {
      return &b;
    }
  }
  return nullptr;
}

bool BreakpointTable::any_enabled_at(uint64_t addr) const {
  for (const Breakpoint& b : list_) {
    if (b.enabled && b.addr == addr) {
      return true;
    }
  }
  return false;
}

bool BreakpointTable::empty_of_user() const {
  for (const Breakpoint& b : list_) {
    if (!b.internal()) {
      return false;
    }
  }
  return true;
}

Status BreakpointTable::insert_all(Inferior& inferior, uint64_t bias) {
  Status result;
  for (size_t i = 0; i < list_.size(); i++) {
    Breakpoint& b = list_[i];
    if (!b.enabled || b.inserted) {
      continue;
    }
    // Two breakpoints on one address share one instruction.
    bool shared = false;
    for (size_t j = 0; j < i; j++) {
      if (list_[j].inserted && list_[j].addr == b.addr) {
        b.saved = list_[j].saved;
        b.inserted = true;
        shared = true;
        break;
      }
    }
    if (shared) {
      continue;
    }
    uint64_t at = b.addr + bias;
    const Isa& isa = Isa::native();
    uint32_t n = isa.breakpoint_size();
    uint8_t cur[4] = {};
    uint8_t brk[4] = {};
    if (n > sizeof cur) {
      n = sizeof cur;
    }
    Status got = inferior.read(at, std::span<uint8_t>(cur, n));
    isa.breakpoint_bytes(brk);
    Status wrote = got ? inferior.write(at, std::span<const uint8_t>(brk, n))
                       : got;
    if (!wrote) {
      b.enabled = false;
      if (result) {
        result = b.internal()
                     ? fail("cannot place a stop at {:#x}: {}", at,
                            wrote.error().message)
                     : fail("cannot insert breakpoint {} at {:#x} "
                            "(now disabled): {}",
                            b.id, at, wrote.error().message);
      }
      continue;
    }
    uint32_t saved = 0;
    std::memcpy(&saved, cur, n);
    b.saved = saved;
    b.inserted = true;
  }
  return result;
}

void BreakpointTable::remove_all(Inferior& inferior, uint64_t bias) {
  for (Breakpoint& b : list_) {
    if (!b.inserted) {
      continue;
    }
    if (inferior.live()) {
      const Isa& isa = Isa::native();
      uint32_t n = isa.breakpoint_size();
      if (n > 4) {
        n = 4;
      }
      (void)inferior.write(b.addr + bias,
                           std::span<const uint8_t>(
                               reinterpret_cast<const uint8_t*>(&b.saved), n));
    }
    b.inserted = false;
  }
}

std::vector<CodePatch> BreakpointTable::patches(uint64_t bias) const {
  std::vector<CodePatch> out;
  for (const Breakpoint& b : list_) {
    if (b.inserted) {
      uint8_t n = static_cast<uint8_t>(Isa::native().breakpoint_size());
      out.push_back(CodePatch{b.addr + bias, b.saved, n == 0 ? uint8_t{4} : n});
    }
  }
  return out;
}

}  // namespace davedb
