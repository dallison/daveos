#pragma once

#include "kresult.h"

#include <cstddef>
#include <cstdint>

class Process;

/*
 * Out-of-memory handling.
 *
 * The PMM keeps a reserve that ordinary user allocations cannot touch. When
 * they fail, the "oom" kernel thread SIGKILLs the process with the highest
 * score (resident pages plus oom_score_adj), and the syscall or page fault
 * that failed waits for those frames and runs again.
 *
 * Only that thread kills. A kill tears down a parked victim on the caller's
 * stack, which can wait on a filesystem daemon; the caller may be that daemon.
 *
 * Never selected: PID 1, oom_score_adj == -1000, and service drivers (ext4d,
 * virtioblkd, netd, ...), whose loss takes down more than it frees.
 *
 * A charge refused by CommitLimit or a cgroup limit is an ordinary ENOMEM and
 * kills nothing. Nor does exhausting the kernel's fixed heap, which killing a
 * process with many resident pages does not relieve.
 */
namespace oom {

inline constexpr int16_t kScoreAdjMin = -1000;
inline constexpr int16_t kScoreAdjMax = 1000;

/* Create the killer thread. Call once, before the scheduler starts. */
[[nodiscard]] KStatus start();

/* Badness score in [0, 1000]. 0 means it will not be selected. */
[[nodiscard]] unsigned score(Process* p);

/* Ask for a kill and return at once. Safe for any thread. */
void request(const char* reason);

/*
 * Wait for memory on behalf of the current thread, which must hold no mutex.
 * |failed| says an allocation failed, so a victim is wanted even if the
 * failing path has since given its own frames back. Returns false if there is
 * nothing to kill, the thread has to exit, or the wait timed out.
 */
[[nodiscard]] bool relieve(const char* reason, bool failed);

/* Mark the current thread as having run short of frames. */
void note_shortage();

/* True when the current thread may use half the reserve: it is copying to or
 * from user memory, its process is a service driver, or it is dying. */
[[nodiscard]] bool may_use_reserve();

/* Lets the current thread use half the reserve while in scope. */
class ReserveScope {
 public:
  ReserveScope();
  ~ReserveScope();
  ReserveScope(const ReserveScope&) = delete;
  ReserveScope& operator=(const ReserveScope&) = delete;
};

}  // namespace oom
