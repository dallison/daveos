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
extern char user_part_demo_elf[];
extern char user_part_demo_elf_end[];
extern char user_fdisk_elf[];
extern char user_fdisk_elf_end[];
extern char user_pipe_elf[];
extern char user_pipe_elf_end[];
extern char user_signal_elf[];
extern char user_signal_elf_end[];
extern char user_sighandler_elf[];
extern char user_sighandler_elf_end[];
extern char user_sigmask_elf[];
extern char user_sigmask_elf_end[];
extern char user_altstack_demo_elf[];
extern char user_altstack_demo_elf_end[];
extern char user_sigstop_elf[];
extern char user_sigstop_elf_end[];
extern char user_eventfd_elf[];
extern char user_eventfd_elf_end[];
extern char user_timerfd_elf[];
extern char user_timerfd_elf_end[];
extern char user_time_demo_elf[];
extern char user_time_demo_elf_end[];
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
extern char user_pidfd_elf[];
extern char user_pidfd_elf_end[];
extern char user_libc_demo_elf[];
extern char user_libc_demo_elf_end[];
extern char user_shell_elf[];
extern char user_shell_elf_end[];
extern char user_sh_elf[];
extern char user_sh_elf_end[];
extern char user_shm_demo_elf[];
extern char user_shm_demo_elf_end[];
extern char user_pmem_demo_elf[];
extern char user_pmem_demo_elf_end[];
extern char user_thread_demo_elf[];
extern char user_thread_demo_elf_end[];
extern char user_pie_demo_elf[];
extern char user_pie_demo_elf_end[];
extern char user_dyn_demo_elf[];
extern char user_dyn_demo_elf_end[];
extern char user_zygote_demo_elf[];
extern char user_zygote_demo_elf_end[];
extern char user_dyn_exec_elf[];
extern char user_dyn_exec_elf_end[];
extern char user_libc_dyn_elf[];
extern char user_libc_dyn_elf_end[];
extern char user_ls_elf[];
extern char user_ls_elf_end[];
extern char user_ln_elf[];
extern char user_ln_elf_end[];
extern char user_mkdir_elf[];
extern char user_mkdir_elf_end[];
extern char user_rmdir_elf[];
extern char user_rmdir_elf_end[];
extern char user_rm_elf[];
extern char user_rm_elf_end[];
extern char user_cp_elf[];
extern char user_cp_elf_end[];
extern char user_mv_elf[];
extern char user_mv_elf_end[];
extern char user_cat_elf[];
extern char user_cat_elf_end[];
extern char user_ps_elf[];
extern char user_ps_elf_end[];
extern char user_getty_elf[];
extern char user_getty_elf_end[];
extern char user_init_elf[];
extern char user_init_elf_end[];
extern char user_libplug_so[];
extern char user_libplug_so_end[];
extern char user_ld_daveos_so[];
extern char user_ld_daveos_so_end[];
extern char user_libcdaveos_so[];
extern char user_libcdaveos_so_end[];
extern char user_kmod_demo_elf[];
extern char user_kmod_demo_elf_end[];
extern char user_usb_demo_elf[];
extern char user_usb_demo_elf_end[];
extern char user_insmod_elf[];
extern char user_insmod_elf_end[];
extern char user_rmmod_elf[];
extern char user_rmmod_elf_end[];
extern char user_ifconfig_elf[];
extern char user_ifconfig_elf_end[];
extern char user_lsmod_elf[];
extern char user_lsmod_elf_end[];
extern char user_heaptest_elf[];
extern char user_heaptest_elf_end[];
extern char user_ping_elf[];
extern char user_ping_elf_end[];
extern char user_subspace_demo_elf[];
extern char user_subspace_demo_elf_end[];
extern char user_subspace_mp_demo_elf[];
extern char user_subspace_mp_demo_elf_end[];
extern char user_pipe_fanout_elf[];
extern char user_pipe_fanout_elf_end[];
extern char user_unix_fanout_elf[];
extern char user_unix_fanout_elf_end[];
extern char user_subspace_fds_demo_elf[];
extern char user_subspace_fds_demo_elf_end[];
extern char user_rtlock_demo_elf[];
extern char user_rtlock_demo_elf_end[];
extern char user_abi_demo_elf[];
extern char user_abi_demo_elf_end[];
extern char user_nonblock_demo_elf[];
extern char user_nonblock_demo_elf_end[];
extern char user_mmap_demo_elf[];
extern char user_mmap_demo_elf_end[];
extern char user_futex_demo_elf[];
extern char user_futex_demo_elf_end[];
extern char user_clone_demo_elf[];
extern char user_clone_demo_elf_end[];
extern char user_smp_demo_elf[];
extern char user_smp_demo_elf_end[];
extern char user_blk_stress_elf[];
extern char user_blk_stress_elf_end[];
extern char user_linux_static_elf[];
extern char user_linux_static_elf_end[];
extern char user_ptrace_demo_elf[];
extern char user_ptrace_demo_elf_end[];
extern char user_davedb_elf[];
extern char user_davedb_elf_end[];
extern char user_vi_elf[];
extern char user_vi_elf_end[];
extern char user_demo_ko[];
extern char user_demo_ko_end[];
#ifndef DAVEOS_BOARD_RPI4
extern char user_virtio_net_ko[];
extern char user_virtio_net_ko_end[];
#endif
extern char user_usb_storage_ko[];
extern char user_usb_storage_ko_end[];
}

namespace {

#define IMG_LEN(sym) \
  static_cast<size_t>(reinterpret_cast<uintptr_t>(sym##_end) - \
                      reinterpret_cast<uintptr_t>(sym))

/* Filled in init(): boot skips C++ static constructors / data relocs. */
UserImage images[96];
size_t image_count;

}  // namespace

void UserImages::init() {
  size_t n = 0;
  images[n++] = {"hello", "bin", user_hello_elf, IMG_LEN(user_hello_elf)};
  images[n++] = {"bye", "bin", user_bye_elf, IMG_LEN(user_bye_elf)};
  images[n++] = {"fault", "bin", user_fault_elf, IMG_LEN(user_fault_elf)};
  images[n++] = {"fork", "bin", user_fork_elf, IMG_LEN(user_fork_elf)};
  images[n++] = {"cow", "bin", user_cow_elf, IMG_LEN(user_cow_elf)};
  images[n++] = {"mem", "bin", user_mem_elf, IMG_LEN(user_mem_elf)};
  images[n++] = {"exec", "bin", user_exec_elf, IMG_LEN(user_exec_elf)};
  images[n++] = {"fs", "bin", user_fs_elf, IMG_LEN(user_fs_elf)};
  images[n++] = {"fdisk", "bin", user_fdisk_elf, IMG_LEN(user_fdisk_elf)};
  images[n++] = {"part_demo", "demo", user_part_demo_elf,
                 IMG_LEN(user_part_demo_elf)};
  images[n++] = {"pipe", "bin", user_pipe_elf, IMG_LEN(user_pipe_elf)};
  images[n++] = {"signal", "bin", user_signal_elf, IMG_LEN(user_signal_elf)};
  images[n++] = {"sighandler", "bin", user_sighandler_elf,
                 IMG_LEN(user_sighandler_elf)};
  images[n++] = {"sigmask", "bin", user_sigmask_elf, IMG_LEN(user_sigmask_elf)};
  images[n++] = {"altstack_demo", "demo", user_altstack_demo_elf,
                 IMG_LEN(user_altstack_demo_elf)};
  images[n++] = {"sigstop", "bin", user_sigstop_elf, IMG_LEN(user_sigstop_elf)};
  images[n++] = {"eventfd", "bin", user_eventfd_elf, IMG_LEN(user_eventfd_elf)};
  images[n++] = {"timerfd", "bin", user_timerfd_elf, IMG_LEN(user_timerfd_elf)};
  images[n++] = {"time_demo", "demo", user_time_demo_elf,
                 IMG_LEN(user_time_demo_elf)};
  images[n++] = {"poll", "bin", user_poll_elf, IMG_LEN(user_poll_elf)};
  images[n++] = {"select", "bin", user_select_elf, IMG_LEN(user_select_elf)};
  images[n++] = {"epoll", "bin", user_epoll_elf, IMG_LEN(user_epoll_elf)};
  images[n++] = {"sendfd", "bin", user_sendfd_elf, IMG_LEN(user_sendfd_elf)};
  images[n++] = {"console", "bin", user_console_elf, IMG_LEN(user_console_elf)};
  images[n++] = {"argtest", "bin", user_argtest_elf, IMG_LEN(user_argtest_elf)};
  images[n++] = {"pidfd", "bin", user_pidfd_elf, IMG_LEN(user_pidfd_elf)};
  images[n++] = {"libc_demo", "demo", user_libc_demo_elf,
                 IMG_LEN(user_libc_demo_elf)};
  images[n++] = {"shell", "bin", user_shell_elf, IMG_LEN(user_shell_elf)};
  images[n++] = {"sh", "bin", user_sh_elf, IMG_LEN(user_sh_elf)};
  images[n++] = {"shm_demo", "demo", user_shm_demo_elf,
                 IMG_LEN(user_shm_demo_elf)};
  images[n++] = {"pmem_demo", "demo", user_pmem_demo_elf,
                 IMG_LEN(user_pmem_demo_elf)};
  images[n++] = {"thread_demo", "demo", user_thread_demo_elf,
                 IMG_LEN(user_thread_demo_elf)};
  images[n++] = {"pie_demo", "demo", user_pie_demo_elf, IMG_LEN(user_pie_demo_elf)};
  images[n++] = {"dyn_demo", "demo", user_dyn_demo_elf,
                 IMG_LEN(user_dyn_demo_elf)};
  images[n++] = {"zygote_demo", "demo", user_zygote_demo_elf,
                 IMG_LEN(user_zygote_demo_elf)};
  images[n++] = {"dyn_exec", "demo", user_dyn_exec_elf,
                 IMG_LEN(user_dyn_exec_elf)};
  images[n++] = {"libc_dyn", "demo", user_libc_dyn_elf,
                 IMG_LEN(user_libc_dyn_elf)};
  images[n++] = {"ls", "bin", user_ls_elf, IMG_LEN(user_ls_elf)};
  images[n++] = {"ln", "bin", user_ln_elf, IMG_LEN(user_ln_elf)};
  images[n++] = {"mkdir", "bin", user_mkdir_elf, IMG_LEN(user_mkdir_elf)};
  images[n++] = {"rmdir", "bin", user_rmdir_elf, IMG_LEN(user_rmdir_elf)};
  images[n++] = {"rm", "bin", user_rm_elf, IMG_LEN(user_rm_elf)};
  images[n++] = {"cp", "bin", user_cp_elf, IMG_LEN(user_cp_elf)};
  images[n++] = {"mv", "bin", user_mv_elf, IMG_LEN(user_mv_elf)};
  images[n++] = {"cat", "bin", user_cat_elf, IMG_LEN(user_cat_elf)};
  images[n++] = {"ps", "bin", user_ps_elf, IMG_LEN(user_ps_elf)};
  images[n++] = {"getty", "sbin", user_getty_elf, IMG_LEN(user_getty_elf)};
  images[n++] = {"init", "sbin", user_init_elf, IMG_LEN(user_init_elf)};
  images[n++] = {"libplug.so", "lib", user_libplug_so, IMG_LEN(user_libplug_so)};
  images[n++] = {"ld-daveos.so", "lib", user_ld_daveos_so,
                 IMG_LEN(user_ld_daveos_so)};
  images[n++] = {"libcdaveos.so", "lib", user_libcdaveos_so,
                 IMG_LEN(user_libcdaveos_so)};
  images[n++] = {"kmod_demo", "demo", user_kmod_demo_elf,
                 IMG_LEN(user_kmod_demo_elf)};
  images[n++] = {"usb_demo", "demo", user_usb_demo_elf,
                 IMG_LEN(user_usb_demo_elf)};
  images[n++] = {"insmod", "sbin", user_insmod_elf, IMG_LEN(user_insmod_elf)};
  images[n++] = {"rmmod", "sbin", user_rmmod_elf, IMG_LEN(user_rmmod_elf)};
  images[n++] = {"ifconfig", "sbin", user_ifconfig_elf,
                 IMG_LEN(user_ifconfig_elf)};
  images[n++] = {"lsmod", "sbin", user_lsmod_elf, IMG_LEN(user_lsmod_elf)};
  images[n++] = {"heaptest", "bin", user_heaptest_elf,
                 IMG_LEN(user_heaptest_elf)};
  images[n++] = {"ping", "bin", user_ping_elf, IMG_LEN(user_ping_elf)};
  images[n++] = {"subspace_demo", "demo", user_subspace_demo_elf,
                 IMG_LEN(user_subspace_demo_elf)};
  images[n++] = {"subspace_mp_demo", "demo", user_subspace_mp_demo_elf,
                 IMG_LEN(user_subspace_mp_demo_elf)};
  images[n++] = {"pipe_fanout", "demo", user_pipe_fanout_elf,
                 IMG_LEN(user_pipe_fanout_elf)};
  images[n++] = {"unix_fanout", "demo", user_unix_fanout_elf,
                 IMG_LEN(user_unix_fanout_elf)};
  images[n++] = {"subspace_fds_demo", "demo", user_subspace_fds_demo_elf,
                 IMG_LEN(user_subspace_fds_demo_elf)};
  images[n++] = {"rtlock_demo", "demo", user_rtlock_demo_elf,
                 IMG_LEN(user_rtlock_demo_elf)};
  images[n++] = {"abi_demo", "demo", user_abi_demo_elf,
                 IMG_LEN(user_abi_demo_elf)};
  images[n++] = {"nonblock_demo", "demo", user_nonblock_demo_elf,
                 IMG_LEN(user_nonblock_demo_elf)};
  images[n++] = {"mmap_demo", "demo", user_mmap_demo_elf,
                 IMG_LEN(user_mmap_demo_elf)};
  images[n++] = {"futex_demo", "demo", user_futex_demo_elf,
                 IMG_LEN(user_futex_demo_elf)};
  images[n++] = {"clone_demo", "demo", user_clone_demo_elf,
                 IMG_LEN(user_clone_demo_elf)};
  images[n++] = {"smp_demo", "demo", user_smp_demo_elf,
                 IMG_LEN(user_smp_demo_elf)};
  images[n++] = {"blk_stress", "demo", user_blk_stress_elf,
                 IMG_LEN(user_blk_stress_elf)};
  images[n++] = {"linux_static", "demo", user_linux_static_elf,
                 IMG_LEN(user_linux_static_elf)};
  images[n++] = {"ptrace_demo", "demo", user_ptrace_demo_elf,
                 IMG_LEN(user_ptrace_demo_elf)};
  images[n++] = {"davedb", "bin", user_davedb_elf, IMG_LEN(user_davedb_elf)};
  images[n++] = {"vi", "bin", user_vi_elf, IMG_LEN(user_vi_elf)};
  images[n++] = {"demo.ko", "modules", user_demo_ko, IMG_LEN(user_demo_ko)};
#ifndef DAVEOS_BOARD_RPI4
  images[n++] = {"virtio_net.ko", "modules", user_virtio_net_ko,
                 IMG_LEN(user_virtio_net_ko)};
#endif
  images[n++] = {"usb_storage.ko", "modules", user_usb_storage_ko,
                 IMG_LEN(user_usb_storage_ko)};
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
