// SPDX-License-Identifier: Apache-2.0

#include "breakpoint.h"

#include <algorithm>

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
    auto old = inferior.read_value<uint32_t>(at);
    Status wrote = old ? inferior.write_value(at, kBreakInstruction)
                       : Status(std::unexpected(old.error()));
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
    b.saved = *old;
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
      (void)inferior.write_value(b.addr + bias, b.saved);
    }
    b.inserted = false;
  }
}

std::vector<CodePatch> BreakpointTable::patches(uint64_t bias) const {
  std::vector<CodePatch> out;
  for (const Breakpoint& b : list_) {
    if (b.inserted) {
      out.push_back(CodePatch{b.addr + bias, b.saved});
    }
  }
  return out;
}

}  // namespace davedb
