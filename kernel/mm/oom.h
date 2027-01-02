#pragma once

#include "kresult.h"

#include <cstddef>
#include <cstdint>

class Process;
struct Thread;

/*
 * Out-of-memory killer.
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
class OomKiller {
 public:
  static constexpr int16_t kScoreAdjMin = -1000;
  static constexpr int16_t kScoreAdjMax = 1000;

  constexpr OomKiller() = default;
  OomKiller(const OomKiller&) = delete;
  OomKiller& operator=(const OomKiller&) = delete;

  /* Create the killer thread. Call once, before the scheduler starts. */
  [[nodiscard]] KStatus start();

  /* Ask for a kill and return at once. Safe for any thread. */
  void request(const char* reason) pre(reason != nullptr);

  /*
   * Wait for memory on behalf of the current thread, which must hold no mutex.
   * |failed| says an allocation failed, so a victim is wanted even if the
   * failing path has since given its own frames back. Returns false if there
   * is nothing to kill, the thread has to exit, or the wait timed out.
   */
  [[nodiscard]] bool relieve(const char* reason, bool failed)
      pre(reason != nullptr);

  /* Badness score in [0, 1000]. 0 means it will not be selected. */
  [[nodiscard]] static unsigned score(const Process& p);

  /* Mark the current thread as having run short of frames. */
  static void note_shortage();

  /* True when the current thread may use half the reserve: it is copying to or
   * from user memory, its process is a service driver, or it is dying. */
  [[nodiscard]] static bool may_use_reserve();

  /* Lets the current thread use half the reserve while in scope. */
  class ReserveScope {
   public:
    ReserveScope();
    ~ReserveScope();
    ReserveScope(const ReserveScope&) = delete;
    ReserveScope& operator=(const ReserveScope&) = delete;
  };

 private:
  [[noreturn]] void run();
  /* Sleep until there is a request, and take its reason. */
  [[nodiscard]] const char* next_request();
  void finish_request(bool found_victim);

  Thread* thread_ = nullptr;
  const char* reason_ = nullptr; /* pending request, or null */
  uint32_t runs_ = 0;            /* requests finished */
  bool no_victim_ = false;       /* the last run found nothing to kill */
};

static_assert(KernelObject<OomKiller>);

extern OomKiller oom_killer;
