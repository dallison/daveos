/*
 * Built-in modules: register FS types, BlockDrivers, LoadedDevices, IRQs.
 */
#include "blkopen.h"
#include "board.h"
#include "cgroup.h"
#include "davefs.h"
#include "dev_registry.h"
#include "dma_heap.h"
#include "ext4.h"
#include "fs_registry.h"
#include "squashfs.h"
#if DAVEOS_CONFIG_SERVICES
#include "dev/service_net.h"
#endif
#include "genet.h"
#include "input.h"
#include "input_abi.h"
#include "intc.h"
#include "ipv4.h"
#include "ipv6.h"
#include "irq_registry.h"
#include "klog.h"
#include "loaded_device.h"
#include "loop.h"
#include "module.h"
#include "mutex.h"
#include "pty.h"
#include "net.h"
#include "procfs.h"
#include "sysfs.h"
#include "thread.h"
#include "timer.h"
#include "uart.h"
#include "vfs.h"
#include "safety.h"

#ifndef DAVEOS_CONFIG_SAFETY
#define DAVEOS_CONFIG_SAFETY 0
#endif
#include "virtio_blk.h"
#include "virtio_console.h"
#include "virtio_snd.h"

#include <memory>
#include <new>
#include <string.h>
#include <string_view>

namespace {

class VirtioBlkDriver final : public BlockDriver {
 public:
  [[nodiscard]] const char* name() const override { return "virtio-blk"; }
  [[nodiscard]] std::unique_ptr<BlockDevice> probe() override {
    return VirtioBlk::probe();
  }
};

}  // namespace

static void copy_label(char* dst, size_t dst_len, std::string_view src) {
  if (dst == nullptr || dst_len == 0) {
    return;
  }
  size_t n = src.size();
  if (n >= dst_len) {
    n = dst_len - 1;
  }
  memcpy(dst, src.data(), n);
  dst[n] = '\0';
}

static KStatus mount_proc(std::string_view source, Vnode* cwd, Filesystem** fs_out,
                   FsNodeId* root_out, bool* owns_out, char* src_label,
                   size_t src_label_len) {
  (void)source;
  (void)cwd;
  *fs_out = &procfs;
  *root_out = procfs.root_id();
  *owns_out = false;
  copy_label(src_label, src_label_len, "proc");
  return kok();
}

static KStatus mount_cgroup2(std::string_view source, Vnode* cwd,
                          Filesystem** fs_out, FsNodeId* root_out,
                          bool* owns_out, char* src_label,
                          size_t src_label_len) {
  (void)source;
  (void)cwd;
  CgroupCtl::init();
  *fs_out = &cgroupfs;
  *root_out = cgroupfs.root_id();
  *owns_out = false;
  copy_label(src_label, src_label_len, "cgroup2");
  return kok();
}

static KStatus mount_sys(std::string_view source, Vnode* cwd, Filesystem** fs_out,
                  FsNodeId* root_out, bool* owns_out, char* src_label,
                  size_t src_label_len) {
  (void)source;
  (void)cwd;
  *fs_out = &sysfs;
  *root_out = sysfs.root_id();
  *owns_out = false;
  copy_label(src_label, src_label_len, "sysfs");
  return kok();
}

static bool davefs_magic(BlockDevice& dev) {
  if (dev.block_count() == 0) {
    return false;
  }
  uint8_t blk0[BLOCK_SIZE];
  if (!dev.read_sectors(0, 1, blk0)) {
    return false;
  }
  uint32_t magic = static_cast<uint32_t>(blk0[0]) |
                   (static_cast<uint32_t>(blk0[1]) << 8) |
                   (static_cast<uint32_t>(blk0[2]) << 16) |
                   (static_cast<uint32_t>(blk0[3]) << 24);
  return magic == DAVEFS_MAGIC;
}

// These secondary filesystems are singletons. Pin the resolved attachment
// from the first probe through the last mount namespace's unmount.
static KRefPtr<LoopDevice> davefs_loop;
static KRefPtr<LoopDevice> ext4_loop;
#if DAVEOS_CONFIG_KERNEL_EXT4
// Exclusive claim on a removable disk. Outlives unplug and driver restarts;
// I/O to the withdrawn disk then fails instead of reaching its successor.
static std::unique_ptr<BlockOpenDevice> ext4_volume;
#endif
// Mount and unmount can sleep in a storage driver. The volume is a singleton.
static Mutex ext4_mount_lock;
#if DAVEOS_CONFIG_SQUASHFS
static KRefPtr<LoopDevice> squashfs_loop;
#endif

void FsRegistry::release_builtin(Filesystem* fs) {
  KRefPtr<LoopDevice> pin;
  if (fs == &davefs_ram) {
    pin = std::move(davefs_loop);
    davefs_ram.unmount();
  } else if (fs == &ext4fs_ram) {
    PollWaitScope unwind;
    MutexGuard guard(ext4_mount_lock);
    pin = std::move(ext4_loop);
    ext4fs_ram.unmount();
#if DAVEOS_CONFIG_KERNEL_EXT4
    ext4_volume.reset();
#endif
#if DAVEOS_CONFIG_SQUASHFS
  } else if (fs == &squashfs) {
    pin = std::move(squashfs_loop);
    squashfs.unmount();
#endif
  }
}

static BlockDevice* mount_disk(std::string_view source, Vnode* cwd,
                               KRefPtr<LoopDevice>& pin,
                               uint32_t* rdev_out = nullptr,
                               KRefPtr<BlockBinding>* disk = nullptr) {
  auto src = vfs.lookup(source, cwd, true);
  if (!src || src->kind() != VnodeKind::Block) {
    return nullptr;
  }
  /* mknod block nodes such as /dev/sda carry rdev on the vnode and have
   * no filesystem inode. Disk nodes created on the root fs use inode_rdev. */
  uint32_t rdev = src->rdev();
  if (rdev == 0 && src->fs() != nullptr && src->fs_id() != 0) {
    rdev = src->fs()->inode_rdev(src->fs_id());
  }
  if (rdev_out) *rdev_out = rdev;
  // Without |disk|, lookup refuses removable disks that need a pin.
  auto* bd = rdev ? BlockNodes::lookup(rdev, disk) : nullptr;
  if (!bd || (bd == g_block_dev.get() && !g_ramdisk_is_root)) return nullptr;
  if (LoopCtl::is_loop(rdev)) {
    auto* loop = static_cast<LoopDevice*>(bd);
    if (!loop->attached() || loop->retiring()) return nullptr;
    pin = KRefPtr<LoopDevice>::share(loop);
  }
  return bd;
}

static KStatus mount_davefs(std::string_view source, Vnode* cwd, Filesystem** fs_out,
                     FsNodeId* root_out, bool* owns_out, char* src_label,
                     size_t src_label_len) {
  KRefPtr<LoopDevice> pin;
  auto* bd = mount_disk(source, cwd, pin);
  if (!bd) return kerr(KError::Inval);
  if (davefs_ram.mounted() || ext4fs_ram.mounted()) {
    return kerr(KError::Exist);
  }
  if (!davefs_ram.mount(*bd)) {
    /* Do not format a disk that already carries another filesystem. */
    if (Ext4Fs::probe_super(*bd)
#if DAVEOS_CONFIG_SQUASHFS
        || SquashFs::probe_super(*bd)
#endif
    ) {
      return kerr(KError::Inval);
    }
    if (!davefs_ram.format(*bd)) {
      davefs_ram.unmount();
      return kerr(KError::Inval);
    }
  }
  davefs_loop = std::move(pin);
  *fs_out = &davefs_ram;
  *root_out = davefs_ram.root_id();
  *owns_out = true;
  copy_label(src_label, src_label_len, source);
  return kok();
}

#if DAVEOS_CONFIG_SQUASHFS
static KStatus mount_squashfs(std::string_view source, Vnode* cwd,
                             Filesystem** fs_out, FsNodeId* root_out,
                             bool* owns_out, char* src_label,
                             size_t src_label_len) {
  KRefPtr<LoopDevice> pin;
  auto* bd = mount_disk(source, cwd, pin);
  if (!bd) return kerr(KError::Inval);
  if (squashfs.mounted()) {
    return kerr(KError::Exist);
  }
  if (auto st = squashfs.mount(*bd); !st) {
    squashfs.unmount();
    return st;
  }
  squashfs_loop = std::move(pin);
  *fs_out = &squashfs;
  *root_out = squashfs.root_id();
  *owns_out = true;
  copy_label(src_label, src_label_len, source);
  return kok();
}
#endif

static KStatus mount_ext4(std::string_view source, Vnode* cwd, Filesystem** fs_out,
                   FsNodeId* root_out, bool* owns_out, char* src_label,
                   size_t src_label_len) {
  PollWaitScope unwind;
  MutexGuard guard(ext4_mount_lock);
  KRefPtr<LoopDevice> pin;
#if DAVEOS_CONFIG_KERNEL_EXT4
  uint32_t rdev = 0;
  KRefPtr<BlockBinding> disk;
  auto* bd = mount_disk(source, cwd, pin, &rdev, &disk);
#else
  auto* bd = mount_disk(source, cwd, pin);
#endif
  if (!bd) return kerr(KError::Inval);
  if (ext4fs_ram.mounted() || davefs_ram.mounted()) {
    return kerr(KError::Exist);
  }
#if DAVEOS_CONFIG_KERNEL_EXT4
  if (disk) {
    std::unique_ptr<BlockOpenDevice> volume(
        new (std::nothrow) BlockOpenDevice(bd, rdev, VFS_O_RDWR, std::move(disk)));
    if (!volume) return kerr(KError::Nomem);
    if (auto st = volume->claim_volume(); !st) return st;
    // A read error can look like a blank disk. Never format removable media.
    if (auto st = ext4fs_ram.mount(*bd); !st) {
      ext4fs_ram.unmount();
      return st;
    }
    ext4_volume = std::move(volume);
  } else
#endif
  if (!ext4fs_ram.mount(*bd)) {
    /* Auto probe tries ext4 first. Formatting here would wipe squashfs
     * and davefs volumes before those drivers get a chance to mount. */
#if DAVEOS_CONFIG_SQUASHFS
    if (SquashFs::probe_super(*bd)) {
      return kerr(KError::Inval);
    }
#endif
    if (davefs_magic(*bd)) {
      return kerr(KError::Inval);
    }
    if (!ext4fs_ram.format(*bd)) {
      ext4fs_ram.unmount();
      return kerr(KError::Inval);
    }
  }
  ext4_loop = std::move(pin);
  *fs_out = &ext4fs_ram;
  *root_out = ext4fs_ram.root_id();
  *owns_out = true;
  copy_label(src_label, src_label_len, source);
  return kok();
}

static void uart_irq_trampoline(void* arg) {
  (void)arg;
  uart.handle_irq();
}

static void timer_irq_trampoline(void* arg) {
  (void)arg;
  timer.handle_irq();
}

static int fs_core_init() {
  (void)FsRegistry::register_filesystem("proc", mount_proc);
  (void)FsRegistry::register_filesystem("sysfs", mount_sys);
  (void)FsRegistry::register_filesystem("cgroup2", mount_cgroup2);
#if DAVEOS_CONFIG_DAVEFS
  (void)FsRegistry::register_filesystem("davefs", mount_davefs);
#endif
  (void)FsRegistry::register_filesystem("ext4", mount_ext4);
#if DAVEOS_CONFIG_SQUASHFS
  (void)FsRegistry::register_filesystem("squashfs", mount_squashfs);
#endif
#if DAVEOS_CONFIG_SERVICES
  (void)FsRegistry::register_filesystem("svcfs", service_fs_mount);
#if !DAVEOS_CONFIG_KERNEL_EXT4
  (void)FsRegistry::register_filesystem("svcext4", service_ext4_mount);
#endif
#endif
  return 0;
}

static void fs_core_exit() {
#if DAVEOS_CONFIG_SERVICES
#if !DAVEOS_CONFIG_KERNEL_EXT4
  FsRegistry::unregister_filesystem("svcext4");
#endif
  FsRegistry::unregister_filesystem("svcfs");
#endif
#if DAVEOS_CONFIG_SQUASHFS
  FsRegistry::unregister_filesystem("squashfs");
#endif
  FsRegistry::unregister_filesystem("ext4");
#if DAVEOS_CONFIG_DAVEFS
  FsRegistry::unregister_filesystem("davefs");
#endif
  FsRegistry::unregister_filesystem("cgroup2");
  FsRegistry::unregister_filesystem("sysfs");
  FsRegistry::unregister_filesystem("proc");
}

static int virtio_blk_mod_init() {
  auto driver = std::unique_ptr<BlockDriver>(new (std::nothrow) VirtioBlkDriver{});
  if (!driver) {
    return -1;
  }
  auto st = DevRegistry::add_block(std::move(driver));
  return st ? 0 : -1;
}

static void virtio_blk_mod_exit() { DevRegistry::remove_block("virtio-blk"); }

static int virtio_console_mod_init() {
  /* Optional: QEMU without virtconsole falls back to PL011. */
  (void)VirtioConsole::probe();
  return 0;
}

static void virtio_console_mod_exit() {}

static int virtio_snd_mod_init() {
#if DAVEOS_CONFIG_SERVICES && !defined(DAVEOS_BOARD_RPI4)
  return 0;
#else
  if (!virtio_snd_register()) {
    return -1;
  }
  return 0;
#endif
}

static void virtio_snd_mod_exit() { virtio_snd_unregister(); }

static int console_mod_init() {
  auto console = std::unique_ptr<LoadedDevice>(
      new (std::nothrow) ConsoleDevice(VFS_RDEV_CONSOLE, "console"));
  auto tty = std::unique_ptr<LoadedDevice>(
      new (std::nothrow) ConsoleDevice(VFS_RDEV_TTY, "tty"));
  auto null =
      std::unique_ptr<LoadedDevice>(new (std::nothrow) NullDevice());
  auto urandom = std::unique_ptr<LoadedDevice>(
      new (std::nothrow) RandomDevice(VFS_RDEV_URANDOM, "urandom"));
  auto random = std::unique_ptr<LoadedDevice>(
      new (std::nothrow) RandomDevice(VFS_RDEV_RANDOM, "random"));
  auto kmsg =
      std::unique_ptr<LoadedDevice>(new (std::nothrow) KmsgDevice());
  if (!console || !tty || !null || !urandom || !random || !kmsg) {
    return -1;
  }
  if (!DevRegistry::add(std::move(console))) {
    return -1;
  }
  if (!DevRegistry::add(std::move(tty))) {
    DevRegistry::remove(VFS_RDEV_CONSOLE);
    return -1;
  }
  if (!DevRegistry::add(std::move(null))) {
    DevRegistry::remove(VFS_RDEV_TTY);
    DevRegistry::remove(VFS_RDEV_CONSOLE);
    return -1;
  }
  if (!DevRegistry::add(std::move(urandom))) {
    DevRegistry::remove(VFS_RDEV_NULL);
    DevRegistry::remove(VFS_RDEV_TTY);
    DevRegistry::remove(VFS_RDEV_CONSOLE);
    return -1;
  }
  if (!DevRegistry::add(std::move(random))) {
    DevRegistry::remove(VFS_RDEV_URANDOM);
    DevRegistry::remove(VFS_RDEV_NULL);
    DevRegistry::remove(VFS_RDEV_TTY);
    DevRegistry::remove(VFS_RDEV_CONSOLE);
    return -1;
  }
  if (!DevRegistry::add(std::move(kmsg))) {
    DevRegistry::remove(VFS_RDEV_RANDOM);
    DevRegistry::remove(VFS_RDEV_URANDOM);
    DevRegistry::remove(VFS_RDEV_NULL);
    DevRegistry::remove(VFS_RDEV_TTY);
    DevRegistry::remove(VFS_RDEV_CONSOLE);
    return -1;
  }
  if (!pty_register()) {
    DevRegistry::remove(VFS_RDEV_KMSG);
    DevRegistry::remove(VFS_RDEV_RANDOM);
    DevRegistry::remove(VFS_RDEV_URANDOM);
    DevRegistry::remove(VFS_RDEV_NULL);
    DevRegistry::remove(VFS_RDEV_TTY);
    DevRegistry::remove(VFS_RDEV_CONSOLE);
    return -1;
  }
  if (!Input::register_devices()) {
    /* Non-fatal: HDMI desktop can run without a mouse. */
  }
  auto heap =
      std::unique_ptr<LoadedDevice>(new (std::nothrow) DmaHeapDevice());
  if (!heap || !DevRegistry::add(std::move(heap))) {
    DevRegistry::remove(VFS_RDEV_KMSG);
    DevRegistry::remove(VFS_RDEV_RANDOM);
    DevRegistry::remove(VFS_RDEV_URANDOM);
    DevRegistry::remove(VFS_RDEV_NULL);
    DevRegistry::remove(VFS_RDEV_TTY);
    DevRegistry::remove(VFS_RDEV_CONSOLE);
    return -1;
  }
  return 0;
}

static void console_mod_exit() {
  Input::unregister_devices();
  DevRegistry::remove(VFS_RDEV_DMA_HEAP);
  DevRegistry::remove(VFS_RDEV_KMSG);
  DevRegistry::remove(VFS_RDEV_RANDOM);
  DevRegistry::remove(VFS_RDEV_URANDOM);
  DevRegistry::remove(VFS_RDEV_NULL);
  DevRegistry::remove(VFS_RDEV_TTY);
  DevRegistry::remove(VFS_RDEV_CONSOLE);
}

#if DAVEOS_CONFIG_USB_XHCI && !DAVEOS_CONFIG_SERVICES
static int xhci_mod_init() {
  /* Probe runs from the xhci poll thread after the scheduler starts, so
   * USB enumeration is off the path to /sbin/init and the login prompt. */
  return 0;
}

static void xhci_mod_exit() {}
#endif

static int irq_core_init() {
  (void)IrqRegistry::register_irq(BOARD_IRQ_TIMER, timer_irq_trampoline,
                                  nullptr, "timer");
  (void)IrqRegistry::register_irq(BOARD_IRQ_UART0, uart_irq_trampoline,
                                  nullptr, "uart");
  return 0;
}

static void irq_core_exit() {
  IrqRegistry::unregister_irq(BOARD_IRQ_UART0);
  IrqRegistry::unregister_irq(BOARD_IRQ_TIMER);
}

static int net_loopback_init() {
  auto lo =
      std::unique_ptr<NetDevice>(new (std::nothrow) LoopbackDevice());
  if (!lo) {
    return -1;
  }
  if (!NetRegistry::add(std::move(lo))) {
    return -1;
  }
  Ipv4::IfConfig cfg{};
  cfg.addr = 0x7f000001u;     /* 127.0.0.1 */
  cfg.netmask = 0xff000000u;  /* 255.0.0.0 */
  cfg.gateway = 0;
  cfg.configured = true;
  if (!Ipv4::set_ifconfig("lo", cfg)) {
    NetRegistry::remove("lo");
    return -1;
  }
  if (!Ipv6::configure_loopback()) {
    NetRegistry::remove("lo");
    return -1;
  }
  return 0;
}

static void net_loopback_exit() { NetRegistry::remove("lo"); }

const BuiltinModule daveos_builtin_modules[] = {
    {"fs_core", fs_core_init, fs_core_exit},
    {"virtio_blk", virtio_blk_mod_init, virtio_blk_mod_exit},
    {"virtio_console", virtio_console_mod_init, virtio_console_mod_exit},
    {"virtio_snd", virtio_snd_mod_init, virtio_snd_mod_exit},
    {"console", console_mod_init, console_mod_exit},
    {"irq_core", irq_core_init, irq_core_exit},
#if DAVEOS_CONFIG_USB_XHCI && !DAVEOS_CONFIG_SERVICES
    {"xhci", xhci_mod_init, xhci_mod_exit},
#endif
    {"net_loopback", net_loopback_init, net_loopback_exit},
#if defined(BOARD_GENET_BASE) && !DAVEOS_CONFIG_SAFETY
    {"bcmgenet", Genet::init, nullptr},
#endif
};

const size_t daveos_builtin_modules_count =
    sizeof(daveos_builtin_modules) / sizeof(daveos_builtin_modules[0]);
