#pragma once

#include <stddef.h>
#include <stdint.h>

struct TrapFrame;

/*
 * Software CPU-clock profiler. Timer IRQs record the interrupted PC and a
 * bounded frame-pointer chain into a fixed sample ring. Control and readout
 * are /proc/perf:
 *   write "start [pid=N] [hz=N]", "stop", or "reset"
 *   read a text trace that /bin/perf report consumes
 */
namespace Perf {

void sample(const TrapFrame* tf);

[[nodiscard]] bool command(const char* data, size_t len);

[[nodiscard]] size_t size();
[[nodiscard]] size_t read(size_t offset, void* buf, size_t len);

}  // namespace Perf
