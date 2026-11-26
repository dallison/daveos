#include "userimg.h"

#include <stdint.h>
#include <string.h>

extern "C" {
extern char user_hello_elf[];
extern char user_hello_elf_end[];
extern char user_bye_elf[];
extern char user_bye_elf_end[];
extern char user_fault_elf[];
extern char user_fault_elf_end[];
extern char user_fork_elf[];
extern char user_fork_elf_end[];
extern char user_cow_elf[];
extern char user_cow_elf_end[];
extern char user_mem_elf[];
extern char user_mem_elf_end[];
extern char user_exec_elf[];
extern char user_exec_elf_end[];
extern char user_fs_elf[];
extern char user_fs_elf_end[];
extern char user_pipe_elf[];
extern char user_pipe_elf_end[];
extern char user_signal_elf[];
extern char user_signal_elf_end[];
extern char user_sighandler_elf[];
extern char user_sighandler_elf_end[];
extern char user_sigmask_elf[];
extern char user_sigmask_elf_end[];
extern char user_sigstop_elf[];
extern char user_sigstop_elf_end[];
extern char user_eventfd_elf[];
extern char user_eventfd_elf_end[];
extern char user_timerfd_elf[];
extern char user_timerfd_elf_end[];
extern char user_poll_elf[];
extern char user_poll_elf_end[];
extern char user_select_elf[];
extern char user_select_elf_end[];
extern char user_epoll_elf[];
extern char user_epoll_elf_end[];
extern char user_sendfd_elf[];
extern char user_sendfd_elf_end[];
extern char user_console_elf[];
extern char user_console_elf_end[];
extern char user_argtest_elf[];
extern char user_argtest_elf_end[];
extern char user_libc_demo_elf[];
extern char user_libc_demo_elf_end[];
extern char user_shell_elf[];
extern char user_shell_elf_end[];
extern char user_shm_demo_elf[];
extern char user_shm_demo_elf_end[];
extern char user_thread_demo_elf[];
extern char user_thread_demo_elf_end[];
extern char user_dyn_demo_elf[];
extern char user_dyn_demo_elf_end[];
extern char user_dyn_exec_elf[];
extern char user_dyn_exec_elf_end[];
extern char user_libc_dyn_elf[];
extern char user_libc_dyn_elf_end[];
}

namespace {

#define IMG_LEN(sym) \
  static_cast<size_t>(reinterpret_cast<uintptr_t>(sym##_end) - \
                      reinterpret_cast<uintptr_t>(sym))

/* Filled in init(): boot skips C++ static constructors / data relocs. */
UserImage images[32];
size_t image_count;

}  // namespace

void UserImages::init() {
  size_t n = 0;
  images[n++] = {"hello", user_hello_elf, IMG_LEN(user_hello_elf)};
  images[n++] = {"bye", user_bye_elf, IMG_LEN(user_bye_elf)};
  images[n++] = {"fault", user_fault_elf, IMG_LEN(user_fault_elf)};
  images[n++] = {"fork", user_fork_elf, IMG_LEN(user_fork_elf)};
  images[n++] = {"cow", user_cow_elf, IMG_LEN(user_cow_elf)};
  images[n++] = {"mem", user_mem_elf, IMG_LEN(user_mem_elf)};
  images[n++] = {"exec", user_exec_elf, IMG_LEN(user_exec_elf)};
  images[n++] = {"fs", user_fs_elf, IMG_LEN(user_fs_elf)};
  images[n++] = {"pipe", user_pipe_elf, IMG_LEN(user_pipe_elf)};
  images[n++] = {"signal", user_signal_elf, IMG_LEN(user_signal_elf)};
  images[n++] = {"sighandler", user_sighandler_elf, IMG_LEN(user_sighandler_elf)};
  images[n++] = {"sigmask", user_sigmask_elf, IMG_LEN(user_sigmask_elf)};
  images[n++] = {"sigstop", user_sigstop_elf, IMG_LEN(user_sigstop_elf)};
  images[n++] = {"eventfd", user_eventfd_elf, IMG_LEN(user_eventfd_elf)};
  images[n++] = {"timerfd", user_timerfd_elf, IMG_LEN(user_timerfd_elf)};
  images[n++] = {"poll", user_poll_elf, IMG_LEN(user_poll_elf)};
  images[n++] = {"select", user_select_elf, IMG_LEN(user_select_elf)};
  images[n++] = {"epoll", user_epoll_elf, IMG_LEN(user_epoll_elf)};
  images[n++] = {"sendfd", user_sendfd_elf, IMG_LEN(user_sendfd_elf)};
  images[n++] = {"console", user_console_elf, IMG_LEN(user_console_elf)};
  images[n++] = {"argtest", user_argtest_elf, IMG_LEN(user_argtest_elf)};
  images[n++] = {"libc_demo", user_libc_demo_elf, IMG_LEN(user_libc_demo_elf)};
  images[n++] = {"shell", user_shell_elf, IMG_LEN(user_shell_elf)};
  images[n++] = {"shm_demo", user_shm_demo_elf, IMG_LEN(user_shm_demo_elf)};
  images[n++] = {"thread_demo", user_thread_demo_elf, IMG_LEN(user_thread_demo_elf)};
  images[n++] = {"dyn_demo", user_dyn_demo_elf, IMG_LEN(user_dyn_demo_elf)};
  images[n++] = {"dyn_exec", user_dyn_exec_elf, IMG_LEN(user_dyn_exec_elf)};
  images[n++] = {"libc_dyn", user_libc_dyn_elf, IMG_LEN(user_libc_dyn_elf)};
  image_count = n;
}

#undef IMG_LEN

const UserImage* UserImages::find(const char* name) {
  if (name == nullptr || name[0] == '\0') {
    return nullptr;
  }
  for (size_t i = 0; i < image_count; i++) {
    if (strcmp(images[i].name, name) == 0) {
      return &images[i];
    }
  }
  return nullptr;
}

size_t UserImages::count() { return image_count; }

const UserImage* UserImages::at(size_t index) {
  if (index >= image_count) {
    return nullptr;
  }
  return &images[index];
}
