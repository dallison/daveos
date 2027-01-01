#pragma once

#include <cstddef>
#include <cstdint>

class Process;

/*
 * Out-of-memory killer and badness scoring (TODO 360).
 *
 * When physical frames above the PMM kernel reserve run dry on a user
 * allocation or page fault, reclaim() selects the highest-scoring killable
 * process (by resident pages + oom_score_adj) and sends SIGKILL so memory is
 * freed without panicking the kernel or starving critical services.
 *
 * PID 1 and processes with oom_score_adj == -1000 are never selected.
 */
namespace oom {

inline constexpr int16_t kScoreAdjMin = -1000;
inline constexpr int16_t kScoreAdjMax = 1000;

/* Badness score in [0, 1000]. 0 means unkillable (PID 1, adj == -1000, or
 * already dying). */
[[nodiscard]] unsigned score(Process* p);

/* Select and SIGKILL the highest-scoring victim. Returns true if a victim
 * was killed (or one is already dying with SIGKILL pending), false if no
 * killable process exists. */
[[nodiscard]] bool reclaim(Process* requester, const char* reason);

/* Total number of processes killed by the OOM killer since boot. */
[[nodiscard]] uint64_t kill_count();

}  // namespace oom
