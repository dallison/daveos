#pragma once

#include <stdint.h>

struct Thread;
struct TrapFrame;

namespace Seccomp {
struct Chain;
unsigned depth(const Thread& thread);
void inherit(Thread& child, const Thread& parent);
void detach(Thread& thread);
int64_t control(unsigned operation, unsigned flags, uintptr_t arg);
int64_t set_mode(unsigned mode, uintptr_t program);

enum class Decision { Allow, Return, Terminated };
Decision evaluate(TrapFrame& frame, int64_t& result);
}  // namespace Seccomp
