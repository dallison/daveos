#pragma once

#include "file.h"

#include <cstdint>

struct Thread;

/*
 * Open-state of one FIFO inode. The Pipe exists only while at least one
 * opener holds the node; the last close discards unread bytes.
 */
class FifoState {
 public:
  FifoState() = default;
  ~FifoState();

  FifoState(const FifoState&) = delete;
  FifoState& operator=(const FifoState&) = delete;

  /* Count this opener and hand back the shared pipe. |block| is set when
   * the caller must sleep until the other direction is open. A negative
   * return is -errno and counts nothing. */
  [[nodiscard]] int64_t begin_open(int flags, KRefPtr<Pipe>* pipe, bool* block,
                                   bool* read_end, bool* write_end);

  /* Wake openers whose opposite end is now present. */
  void wake();

  /* Queue |t| until the opposite end exists. 1 = queued, 0 = that end is
   * already open (do not sleep), -1 = out of memory. */
  [[nodiscard]] int enqueue(Thread* t, int64_t fd, bool waiting_for_readers)
      pre(t != nullptr);

  void close_end(bool read_end, bool write_end);

  static bool cancel_open(Thread* t, void* ctx, int64_t* partial);

 private:
  struct Waiter {
    Thread* thread = nullptr;
    int64_t fd = -1;
    bool waiting_for_readers = false;
    Waiter* next = nullptr;
  };

  KRefPtr<Pipe> pipe_;
  int readers_ = 0;
  int writers_ = 0;
  Waiter* waiters_ = nullptr;
  Mutex lock_;
};

/* Open-file description for one FIFO end. Drops the FifoState count on close. */
[[nodiscard]] KRefPtr<File> fifo_make_file(KRefPtr<Vnode> vn, KRefPtr<Pipe> pipe,
                                          bool read_end, bool write_end,
                                          int flags);
