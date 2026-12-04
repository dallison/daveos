#pragma once

#include <cstdint>

class File;
class Process;
struct Thread;

/*
 * Advisory locks. flock is owned by the open file description (shared across
 * dup and fork). POSIX record locks are owned by the process: they are not
 * inherited across fork, and closing any descriptor for the file drops every
 * record lock that process holds on it. The two lock spaces do not conflict.
 */
class FileLock {
 public:
  [[nodiscard]] static int64_t flock(File* file, int operation);
  [[nodiscard]] static int64_t fcntl(File* file, int cmd, uintptr_t user_flock);

  /* Drop this process's record locks on |file| (close of one descriptor). */
  static void release_posix(Process* proc, File* file);
  /* Process is exiting: drop its record locks and any lock waits. */
  static void drop_process(Process* proc);
  /* Last reference to an open file description is going away. */
  static void drop_bsd(File* file);
  /* A signal or teardown pulled |thread| off a lock wait. */
  static bool cancel_waiter(Thread* thread);
};
