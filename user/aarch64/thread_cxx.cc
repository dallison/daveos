#include <stdio.h>
#include <thread>

static int fail(int code) {
  printf("thread_cxx FAIL %d\n", code);
  return code;
}

static void add(int* slot, int n) { *slot += n; }

static void stopper(std::stop_token token, int* slot) {
  while (!token.stop_requested()) {
    std::this_thread::yield();
  }
  *slot = 1;
}

int main() {
  if (std::thread::hardware_concurrency() < 1) {
    return fail(1);
  }

  int slot = 0;
  std::thread worker(add, &slot, 5);
  if (!worker.joinable() ||
      worker.get_id() == std::this_thread::get_id()) {
    return fail(2);
  }
  std::thread moved(std::move(worker));
  if (worker.joinable() || !moved.joinable()) {
    return fail(3);
  }
  moved.join();
  if (slot != 5) {
    return fail(4);
  }

  std::thread detached([] { std::this_thread::yield(); });
  detached.detach();
  if (detached.joinable()) {
    return fail(5);
  }

  int stopped = 0;
  {
    std::jthread automatic(stopper, &stopped);
    if (!automatic.joinable()) {
      return fail(6);
    }
  }
  if (stopped != 1) {
    return fail(7);
  }

  printf("thread_cxx ok\n");
  return 0;
}
