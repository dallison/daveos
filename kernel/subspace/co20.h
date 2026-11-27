#pragma once

/*
 * Minimal C++20 coroutine runtime for the in-kernel Subspace server.
 * Exception-free ValueTask + a cooperative Scheduler that parks the
 * hosting DaveOS kernel thread when no coroutines are ready.
 */

#include "kresult.h"
#include "mutex.h"

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

struct Thread;

namespace subspace::co20 {

class Scheduler;

/* One-shot / level event a coroutine can co_await. */
class Event {
 public:
  explicit Event(Scheduler* sched = nullptr) : sched_(sched) {}

  void set_scheduler(Scheduler* sched) { sched_ = sched; }

  void signal();
  void reset() { signaled_ = false; }
  [[nodiscard]] bool signaled() const { return signaled_; }

  struct Awaiter {
    Event* event;
    bool await_ready() const noexcept { return event->signaled_; }
    void await_suspend(std::coroutine_handle<> h) noexcept;
    void await_resume() const noexcept {}
  };

  Awaiter operator co_await() noexcept { return Awaiter{this}; }

 private:
  friend class Scheduler;
  Scheduler* sched_ = nullptr;
  bool signaled_ = false;
  std::coroutine_handle<> waiter_{};
};

template <class T>
struct ValueTask;

namespace detail {

template <class Promise>
struct FinalAwaiter {
  bool await_ready() const noexcept { return false; }
  std::coroutine_handle<> await_suspend(
      std::coroutine_handle<Promise> h) const noexcept {
    if (auto cont = h.promise().continuation_) {
      return cont;
    }
    return std::noop_coroutine();
  }
  void await_resume() const noexcept {}
};

}  // namespace detail

template <class T>
struct [[nodiscard]] ValueTask {
  struct promise_type {
    alignas(T) unsigned char storage_[sizeof(T)];
    bool has_value_ = false;
    std::coroutine_handle<> continuation_{};

    promise_type() = default;
    ~promise_type() {
      if (has_value_) {
        reinterpret_cast<T*>(storage_)->~T();
      }
    }

    ValueTask get_return_object() {
      return ValueTask{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    detail::FinalAwaiter<promise_type> final_suspend() noexcept { return {}; }
    void unhandled_exception() noexcept { /* -fno-exceptions */ }

    template <class U>
    void return_value(U&& v) {
      ::new (static_cast<void*>(storage_)) T(std::forward<U>(v));
      has_value_ = true;
    }
  };

  std::coroutine_handle<promise_type> handle_{};

  explicit ValueTask(std::coroutine_handle<promise_type> h) : handle_(h) {}
  ~ValueTask() {
    if (handle_) {
      handle_.destroy();
    }
  }
  ValueTask(const ValueTask&) = delete;
  ValueTask& operator=(const ValueTask&) = delete;
  ValueTask(ValueTask&& o) noexcept : handle_(o.handle_) { o.handle_ = {}; }
  ValueTask& operator=(ValueTask&& o) noexcept {
    if (this != &o) {
      if (handle_) {
        handle_.destroy();
      }
      handle_ = o.handle_;
      o.handle_ = {};
    }
    return *this;
  }

  bool await_ready() const noexcept { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
    handle_.promise().continuation_ = caller;
    return handle_;
  }
  T await_resume() {
    return std::move(*reinterpret_cast<T*>(handle_.promise().storage_));
  }
};

template <>
struct [[nodiscard]] ValueTask<void> {
  struct promise_type {
    std::coroutine_handle<> continuation_{};

    ValueTask get_return_object() {
      return ValueTask{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    detail::FinalAwaiter<promise_type> final_suspend() noexcept { return {}; }
    void unhandled_exception() noexcept {}
    void return_void() noexcept {}
  };

  std::coroutine_handle<promise_type> handle_{};

  explicit ValueTask(std::coroutine_handle<promise_type> h) : handle_(h) {}
  ~ValueTask() {
    if (handle_) {
      handle_.destroy();
    }
  }
  ValueTask(const ValueTask&) = delete;
  ValueTask& operator=(const ValueTask&) = delete;
  ValueTask(ValueTask&& o) noexcept : handle_(o.handle_) { o.handle_ = {}; }
  ValueTask& operator=(ValueTask&& o) noexcept {
    if (this != &o) {
      if (handle_) {
        handle_.destroy();
      }
      handle_ = o.handle_;
      o.handle_ = {};
    }
    return *this;
  }

  bool await_ready() const noexcept { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
    handle_.promise().continuation_ = caller;
    return handle_;
  }
  void await_resume() const noexcept {}
};

/*
 * Root coroutine managed by Scheduler (like co20::Task). Starts suspended;
 * Scheduler resumes it. When finished, the scheduler destroys the handle.
 */
struct [[nodiscard]] Task {
  struct promise_type {
    Scheduler* sched_ = nullptr;
    std::coroutine_handle<> continuation_{};

    Task get_return_object() {
      return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void unhandled_exception() noexcept {}
    void return_void() noexcept {}
  };

  std::coroutine_handle<promise_type> handle_{};

  explicit Task(std::coroutine_handle<promise_type> h) : handle_(h) {}
  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;
  Task(Task&& o) noexcept : handle_(o.handle_) { o.handle_ = {}; }
  Task& operator=(Task&& o) noexcept {
    if (this != &o) {
      /* Ownership transferred to Scheduler; do not destroy here. */
      handle_ = o.handle_;
      o.handle_ = {};
    }
    return *this;
  }
};

class Scheduler {
 public:
  static constexpr size_t kMaxReady = 64;
  static constexpr size_t kMaxTasks = 64;

  Scheduler();
  ~Scheduler();

  Scheduler(const Scheduler&) = delete;
  Scheduler& operator=(const Scheduler&) = delete;

  /* Take ownership of a root Task and queue it to run. */
  void spawn(Task task);

  void make_ready(std::coroutine_handle<> h);
  void stop();
  [[nodiscard]] bool stop_requested() const { return stop_; }

  /*
   * Run until stop() or no live tasks remain. Parks the current DaveOS
   * kernel thread via thread_block when the ready queue is empty.
   */
  void run();

  /* Wake the kernel thread blocked in run(). Safe from other threads. */
  void wake_host();

  Event& wake_event() { return wake_event_; }

 private:
  friend class Event;

  void drain_ready();
  void reap_done();

  Mutex lock_;
  bool stop_ = false;
  bool host_waiting_ = false;
  Thread* host_thread_ = nullptr;

  std::coroutine_handle<> ready_[kMaxReady]{};
  size_t ready_head_ = 0;
  size_t ready_tail_ = 0;
  size_t ready_count_ = 0;

  std::coroutine_handle<Task::promise_type> tasks_[kMaxTasks]{};
  size_t task_count_ = 0;

  Event wake_event_;
};

}  // namespace subspace::co20
