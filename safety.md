# Memory-overwrite safety: microkernel and monolithic

Date: 1 January 2027. Tree: `microkernel-experiment` at `aaad769`, plus the
uncommitted AdAstra/Phaser build changes.

**Fix status:** C1–C5, H1 (except `waitpid`/ptrace producer copyouts, left open
for now), H2–H8, and M1–M3 have been fixed on `microkernel-experiment`.

This document asks one question: what can make DaveOS write to memory it
should not, either from the kernel or from a userland process? It lists
specific defects with fixes. [docs/safety.md](docs/safety.md) covers the wider
safety case (watchdog, scheduling, certification) and the DMA policy.

## Summary

**Neither configuration currently protects kernel memory from an unprivileged
local process.** The basic design (separate address spaces, checked user
copies, no kernel execution of user pages) is sound, but there are defects
in code above it.

- **The microkernel is the better base.** It removes the IP stack, USB and most
  device drivers from the kernel, so parser and driver bugs there damage one
  process. It does not fix the worst defects, which are in code both
  configurations share: Subspace, VFS, process lifetime, Unix sockets and the
  page-table code.
- **The microkernel does not contain DMA.** Only PCI xHCI on QEMU is behind an
  IOMMU. Other drivers that program DMA can direct a device at any physical
  address.
- **`kernel_safety` helps, but does not close these holes.** It makes code
  read-only and hides user frames. The kernel heap stays writable, and the
  syscall allowlist still permits the calls used below.

Fix first: [C1](#c1-subspace-trusts-a-slot-id-that-userland-can-write),
[C2](#c2-any-process-can-free-a-channel-the-kernel-is-using),
[C3](#c3-unmap-frees-a-page-before-removing-access-to-it),
[C4](#c4-closing-a-pidfd-writes-to-a-freed-process) and
[C5](#c5-connected-datagram-sockets-keep-a-dangling-peer). All are reachable
without privilege in both configurations.

**Fix status (1 January 2027, working tree, uncommitted):** C1–C5, H1
(`Vnode` bounce buffers; `epoll_ctl`, `timerfd_settime`, `publish_rights`,
`thread_join` claim, `dlclose` re-validation, clone settid capture,
`pidfd_getfds` revalidation, `mq_getsetattr`/`mq_notify`, `fallocate`,
`sys_pipe_buf` references; eventfd/timerfd/inotify/signalfd/pidfd
producers now wake parked readers with `kRetryWait` so the reader copies
in its own context), H2 (kill/`pidfd_getfd` credential checks, `mprotect`
may-write flag), H3 (`BLKRRPART` capability check; every partition view
now in a `BlockBinding`), H4, H5, the SquashFS buffer sizing, the ext4
kernel validation (group/extent checks, descriptor-size and per-group
caps, journal length bound), H7's `DMA_FREE` flag, and M1 are fixed.
Deferred: the `waitpid`/ptrace producer copyouts in `wake_one_waiter`
(reap ownership makes the retry conversion unsafe without restructuring),
H8 device-reset-on-timeout work, and the M2/M3 default-build mapping
changes. The QEMU smoke suite passes up to the pre-existing `usb_demo`
failure.

### How this was checked

This is a source review. **No finding was reproduced at runtime**, and no kernel
code was changed. Each finding carries one of these labels:

- **Read**: the defective code was read directly for this document. For races,
  the interleaving was reasoned about, not forced.
- **Reported**: found in a supporting audit pass and not fully re-read. Confirm
  it before fixing.

## The two configurations

| | Microkernel (`kernel_services = True`, checked in) | Monolithic (`False`) |
| --- | --- | --- |
| IPv4/IPv6/TCP/UDP | `netd` process | Kernel |
| xHCI, USB HID and storage | Processes | Kernel, plus optional `usb_storage.ko` |
| NIC, sound, framebuffer | Processes on the supported service paths | Kernel or `.ko` |
| Root ext4 | `ext4d` on QEMU by default; kernel on Pi 4, with `kernel_ext4`, or for recovery | Kernel |
| ext4, SquashFS, davefs code | Still linked into the kernel | Kernel |
| VFS, pipes, Unix sockets, Subspace, processes | Kernel | Kernel |
| Driver bug without DMA | Kills or corrupts one process | Can corrupt the kernel |
| Driver bug with DMA | Can corrupt anything, unless behind an IOMMU | Can corrupt anything |
| Extra kernel surface | Service endpoints, hardware grants | None |

## Protections that hold

These were checked and are worth preserving:

- `UAccess` rejects wrapping and out-of-range addresses, device mappings and
  secret frames. It walks the page tables and breaks copy-on-write before it
  writes.
- User pages are never executable by the kernel (`PXN`), and kernel pages are
  never executable by users (`UXN`).
- The shared zero page is never upgraded to writable in place.
- Device grants are not inherited by `fork`, and MMIO grants are checked for
  range, alignment and ownership.
- `PrivateChannel`, used for service endpoints, never uses a shared-memory value
  as an index. Service replies are copied to kernel memory before validation.
- Kernel thread stacks have an unmapped guard page in every build.
- `contract_assert` is enforced: DaveCC defaults to `enforce`, and the kernel
  panics on a violation. Frame refcount underflow and double free stop the
  kernel.
- BPF, inflate, MBR, IP reassembly and netlink bounds were audited and held up
  (Reported).

## Critical findings

All five apply to **both** configurations, and need no privilege.

### C1. Subspace trusts a slot ID that userland can write

`kernel/subspace/channel_ops.h:307`, `kernel/subspace/server.cc:427` and `:466`.
**Read.**

The kernel publishes `/subspace/Statistics` and `/subspace/ChannelDirectory`.
Any process can subscribe and receives a read-write descriptor for the channel
control block. When the kernel claims a slot, it computes the destination from
`slot->id` in that shared block:

```cpp
payload = payload_ptr(payload_base != nullptr ? payload_base : prefix_or_buf,
                      buffer_slot_size, slot->id, split, &cap, prefix_size);
```

`payload_ptr` rejects only negative IDs. A process that overwrites `slot->id`
chooses a forward offset from the buffer, and the kernel serializes a message
there. The statistics thread publishes every two seconds.

- **Overwrites:** kernel or other memory beyond the buffer in the direct map.
- **Safety overlay:** does not prevent it. The Subspace calls are allowlisted.
- **Fix:**
  1. Derive the index from the slot's position in the kernel's own slot array,
     and check it against the kernel's `num_slots`. Never read `slot->id`.
  2. Apply the same rule to the bitset and prefix operations in
     `common/slot_search.h`, `publish.h`, `subscribe.h` and `channel_view.h`.
  3. Move the kernel's own publishers to the `PrivateChannel` discipline, or
     give subscribers a read-only control block with separate writable state.

### C2. Any process can free a channel the kernel is using

`kernel/subspace/server.cc:269`, `kernel/subspace/channel.cc:625-677`. **Read.**

`remove_publisher` and `remove_subscriber` take a name and an ID and do not
check who owns them. Removing the last user deletes the `Channel`. The kernel's
`Publisher` and `Subscriber` objects hold raw `Channel*` pointers, and `valid()`
only checks for null.

Two routes:

- Remove publisher 0 of `/subspace/Statistics` while it has no subscribers. The
  statistics thread then uses the freed channel within two seconds.
- Remove both ends of a non-socket pipe's `/pipe/N` channel, including another
  process's. The next read, write or close uses freed memory.

`resize_channel` is similarly reachable by name (Reported).

- **Overwrites:** whatever reuses the freed heap memory.
- **Safety overlay:** does not prevent it.
- **Fix:**
  1. Record an owner for every user and require it to match the caller. Refuse
     RPC changes to kernel-owned users (`owner_pid == 0`).
  2. Keep kernel pipes out of the RPC namespace.
  3. Make `Channel` reference counted, so a missed check cannot become a
     use-after-free.

### C3. Unmap frees a page before removing access to it

`kernel/mm/vmm.cc:134-147`. **Read.**

```cpp
pmm.unref(reinterpret_cast<void*>(phys_to_virt(e.pa)));
...
Pgtable::clear(root, va);
cpu_tlb_invalidate_va(va);
```

`Pmm` keeps its free-list links **inside** the freed page. Another thread of the
same process, running on another CPU, can still write to the page until the TLB
invalidation finishes. The kernel lock does not stop it because user code runs
without that lock. If the thread overwrites the links, the next allocation or
neighbouring unlink follows them:

```cpp
page->prev->next = page->next;
```

That is a kernel write with a user-controlled address and value. The window is
short but can be retried, and a buggy program can hit it by accident. It is
reachable through `munmap`, and through `MADV_DONTNEED` via `discard_private`.

- **Overwrites:** an arbitrary kernel address.
- **Safety overlay:** pool frames use a separate table instead of in-page links,
  which removes this particular route.
- **Fix:**
  1. Clear the entry, invalidate the TLB, and only then release the frame. Do
     the same where `break_cow_pte`, `protect_page` and `force_private` replace
     a frame.
  2. Move free-list links out of the pages into a side table. This also stops
     any stale writer, including DMA, from corrupting the allocator.
  3. Use break-before-make when an entry changes to a different frame.

### C4. Closing a pidfd writes to a freed process

`kernel/proc/pidfd.cc:60-94`. **Read.**

A `PidFd` keeps a raw `target_` and is linked from `Process::pidfds_`. Reaping a
process does not unlink its pidfds. No race is needed:

1. `fork`, then `pidfd_open` the child.
2. The child exits and the parent calls `wait4`.
3. Close the pidfd. `unlink_from_process()` walks and writes the freed
   `Process`.

`SignalFd::owner_` (`kernel/fs/signalfd.cc:80`, `:160`, `:233`) has the same
flaw. A signalfd inherited across `fork` clears pending bits in its creator's
freed process and threads.

- **Overwrites:** reused kernel heap memory.
- **Safety overlay:** does not prevent it.
- **Fix:** detach every pidfd and signalfd before a `Process` is deleted. For
  signalfd, reading the current process's signals instead removes the stored
  owner entirely.

### C5. Connected datagram sockets keep a dangling peer

`kernel/net/unixsock.cc:449`, `:261-265`, `:591`. **Read.**

`connect()` on a Unix datagram socket stores a raw, one-way `peer_dgram_`.
Closing the peer clears only mutual links. Connect A to B, close B, then send on
A: the kernel reads a `Pipe*` from freed memory and writes the message through
it. No race is needed.

- **Overwrites:** the destination depends on what reuses the freed socket.
- **Safety overlay:** does not prevent it.
- **Fix:** hold a counted reference to the peer's endpoint, or store only the
  address and resolve it for each send.

## High findings

### H1. Kernel objects are used after a sleeping user copy

A user copy can sleep while it reads a file-backed page. The kernel lock is
dropped, so a sibling thread can close the descriptor, free the buffer or kill
the process. These sites keep a raw pointer across the copy. All are
unprivileged and affect **both** configurations.

| Site | What can be freed during the copy | Check |
| --- | --- | --- |
| `Vnode::write_at`, `kernel/fs/vfs.cc:923` | The tmpfs heap buffer, when another writer grows the file or maps it shared. User bytes then land in freed heap. **Treat as critical.** | Read |
| `FdTable::epoll_ctl`, `timerfd_settime`, `kernel/fs/fdtable.cc:1936`, `:1536` | The target `File` | Read |
| `Pipe::publish_rights`, `kernel/fs/pipe_subspace.cc:755` | A passed `File`; its reference is taken only after the lock wait | Read |
| `Inotify` emitters, `kernel/fs/inotify.cc:105-127` | Later instances in the raw snapshot | Read |
| `EventFd::try_wake_reader`, `kernel/fs/eventfd.cc:150` | The waiter's process and thread | Read |
| Process creation with `*_SETTID`, `kernel/proc/process.cc:3166` | The new child, if killed and reaped first | Read |
| `thread_join`, `kernel/proc/process.cc:6909` | The thread, finished twice by a second joiner or detach | Read |
| `pidfd_getfds`, `kernel/proc/process.cc:3344` | The target process | Read |
| AIO worker, `kernel/fs/aio.cc:95-122` | The submitting process, during its I/O | Read |
| `dlclose`, `kernel/proc/process.cc:7414` | The library object | Read |
| `signalfd`, `timerfd`, `pidfd`, `waitpid` and `ptrace` wakeups; `mq_getsetattr`; `fallocate`; `sys_pipe_buf` | Waiter, file, vnode or pipe | Reported |

**Fix the class, not just the sites:**

1. Adopt the rule that no raw object pointer survives a call that can sleep. Copy
   user input **before** looking objects up, and copy results out **after**
   releasing them.
2. Make `FdTable::file()` and `get()` return `KRefPtr<File>`. Keep a separately
   named borrowed accessor for code that cannot sleep.
3. Let a woken thread copy its own result, as the input driver already does.
   This removes cross-process copies from wake paths.
4. For `write_at`, copy through a bounded kernel buffer and look up `buf_` again
   for each chunk, or hold a per-vnode content lock.
5. In debug builds, assert that no borrowed pointer is live when a thread sleeps.

### H2. Processes can take or alter memory they have no right to

**Both** configurations, unprivileged. **Read.** These let one process change
another's data without corrupting the kernel.

- **`pidfd_getfd` has no credential check** (`kernel/proc/process.cc:3307`). Any
  process can copy descriptors from any process it can see, including root's
  writable files and shared memory. `kill` also has no user check
  (`kernel/proc/process.cc:4753`), which makes the H1 races easier to trigger.
- **`mprotect` ignores how memory was shared** (`kernel/proc/process.cc:5997`).
  It checks seals, not the original access. `shmat(SHM_RDONLY)` needs only read
  permission, but `mprotect` can then make the segment writable. Shared file
  mappings also do not check that the descriptor was opened for writing.

**Fix:** apply `may_attach()` from `ptrace.cc` to descriptor transfer, and add a
same-user or `CAP_KILL` check to signals. Store a "may write" flag on each shared
mapping when it is created, and have `mprotect` enforce it.

### H3. Partition rescan frees devices that are still open

`kernel/dev/blkopen.cc:115`, `:463`. **Both** configurations, wherever a
borrowed disk such as `/dev/ramdisk` is registered. **Read.**

For these disks, `BLKRRPART` deletes the old `PartitionView` objects, but open
descriptors keep raw pointers to them. The ioctl has no privilege check, and the
nodes are mode 0666. The next read or write makes a virtual call through freed
memory. Disks announced by services are reference counted and safe.

**Fix:** put every partition in a `BlockBinding`, as service disks are. Require
`CAP_SYS_ADMIN`, return `EBUSY` while a partition is open, and tighten the node
modes.

### H4. Framebuffer blit writes past the screen

`kernel/modules/hdmi/hdmi.cc:1548`. **Monolithic, and safety builds that link the
HDMI driver.** Unprivileged if the process can open `/dev/fb0`. **Read.**

```cpp
if (dy + h > static_cast<int32_t>(height_)) {
  h = static_cast<int32_t>(height_) - dy;
}
```

With `y = 1` and `height = INT32_MAX`, the sum overflows, the clip is skipped,
and user data is copied past the framebuffer. The non-safety microkernel uses
`ramfbd` and a different kernel path that clips in 64 bits.

**Fix:** clip with `h > height_ - dy` after validating `dy`, or use `int64_t`.
Do the same for width, for negating `dx` and `dy`, and for the fill operation.

### H5. Concurrent audio writes overflow a kernel buffer

`kernel/dev/hdmi_pcm.cc:825`. **Pi 4, both configurations, when HDMI audio DMA is
active.** **Read.**

`g_chunk_buf[g_chunk_pos++]` is flushed only when the position **equals** the
chunk size. The flush can sleep with the position at the limit. A second thread
writing to the same descriptor then continues past the end.

**Fix:** serialize writes with a mutex, copy the full chunk aside and reset the
position before queuing it, and test with `>=`.

### H6. Malformed disk images overwrite kernel memory

Needs `CAP_SYS_ADMIN` to mount, or a crafted root disk.

| Defect | Location | Check |
| --- | --- | --- |
| SquashFS reads up to 8 KiB of metadata into a 4 KiB buffer when the block size is 4 KiB. A valid image can do this. | `kernel/fs/squashfs.cc:993`, `:162` | Read |
| ext4 copies `s_desc_size` bytes of a smaller stack object into a cache page, with no upper limit | `kernel/fs/ext4.cc:703`, `:1887` | Read |
| ext4 block and inode bitmaps are indexed by unchecked per-group counts | `kernel/fs/ext4.cc:850-881`, `:1032-1055` | Read |
| ext4 trusts on-disk extent counts when inserting, promoting and truncating | `kernel/fs/ext4.cc:1184`, `:1287`, `:1397`, `:1468` | Read |
| A valid file with a depth-2 extent tree is truncated as if it were depth 1, freeing the wrong disk blocks | `kernel/fs/ext4.cc:1472` | Read |
| A 64-bit journal length is narrowed before it is checked | `kernel/fs/ext4_journal.cc:540` | Reported |

- **Monolithic:** the kernel driver is the root filesystem, so a damaged disk
  can corrupt the kernel.
- **Microkernel:** `ext4d` compiles the same file with strict checks that reject
  these images. The kernel copy, without those checks, is still linked and is
  used on Pi 4, with `kernel_ext4`, and for recovery. Kernel SquashFS is exposed
  in both.

**Fix:** enable `validate_groups()` and `valid_extents()` in the kernel build.
Accept a descriptor size of 32, or 64 with the 64-bit feature. Cap per-group
counts at `8 * block_size`. Allocate at least 8 KiB for SquashFS `packed_`. In
the microkernel, leave the kernel ext4 and SquashFS drivers out when the service
versions are used.

### H7. Devices can write anywhere in memory

**Both** configurations. **Read.** The first point is already documented as
accepted policy.

| Device | Driver runs in | IOMMU |
| --- | --- | --- |
| PCI xHCI, QEMU with SMMUv3 | `xhcid` / kernel | **Yes**, mapped pages only |
| PCI xHCI, QEMU without an advertised SMMU | same | No; a safety build refuses it |
| PCI xHCI, Pi 4 | same | No; a safety build refuses it |
| VirtIO-MMIO network, disk, sound, input | process / kernel | No, **including safety builds** |
| Pi 4 GENET | `genetd` / kernel | No; off in safety builds |
| Pi 4 SD and Wi-Fi | kernel-programmed | No; off in safety builds |

- **Userland drivers can aim DMA anywhere.** The kernel hides physical addresses
  from VirtIO and GENET drivers, but they can write their own descriptor rings.
  Binding needs `CAP_SYS_MODULE`, so the threat is a buggy or compromised
  driver, not an ordinary process.
- **`DMA_FREE` believes the driver** (`kernel/dev/hw_grant.cc:412`). If the
  request says `quiesced`, the pages return to the allocator with no check that
  the device has stopped. One driver ordering bug then lets the device write
  into reused memory.

**Fix:**

1. Ignore the caller's `quiesced` flag. Reuse pages only after the kernel has
   reset the device. Otherwise quarantine them until the driver is revoked.
2. On QEMU, move to VirtIO-PCI with one SMMU domain per device.
3. Where no IOMMU exists, keep descriptor rings in kernel memory that the driver
   cannot map. Have the kernel build descriptors from buffer handles and check
   address and length. This is the main option for GENET on Pi 4.

### H8. Kernel drivers abandon DMA after a timeout

| Defect | Affects | Check |
| --- | --- | --- |
| `virtio_blk` returns an error while the device still owns the caller's buffer, and reuses the same descriptors (`kernel/dev/virtio_blk.cc:395-412`). Its destructor frees the queue before resetting the device. | QEMU with the kernel disk driver | Read |
| SD command failure returns without resetting the armed DMA (`kernel/dev/sdhci.cc:865`) | Pi 4, both; off in safety builds | Read |
| The HDMI module frees its mailbox page after a timeout (`kernel/modules/hdmi/hdmi.cc:1208`) | Pi 4 monolithic and safety | Read |
| xHCI leaves bulk transfers queued on a shared bounce buffer (`kernel/dev/xhci.cc:1908`). This can corrupt disk data, not freed memory. | Monolithic | Read |

**Fix:** on timeout, reset the device and confirm it stopped. If that fails,
quarantine the buffer and mark the device dead. Reset before freeing queues, and
sample `last_used` before publishing a request.

## Medium and low findings

### M1. Software PAN does not separate cached user translations

`arch/aarch64/pan.h:23`, `arch/aarch64/mmu_enable.S:22`, `arch/aarch64/cpu.cc:71`.
Affects CPUs without hardware PAN: **Pi 4, and QEMU safety builds**, which select
Cortex-A72. **Read**; the effect follows from the Arm architecture and has not
been tested on hardware.

User translations are meant to use ASID 1 and the kernel's empty root ASID 0.
But `kPanUserAsid` is `1 << 56`, which sets ASID bit 8. `TCR_EL1.AS` is 0, so the
CPU uses only the low 8 ASID bits and treats both roots as ASID 0. User
translations that are still cached therefore stay usable in the kernel, and a
stray kernel write to a low address can reach user memory.

The boot self-check misses this because it flushes the TLB before its final
probe.

**Fix these together.** `cpu_tlb_invalidate_va` uses `tlbi vale1is` with ASID 0,
which works only because of this bug. Correcting the ASID alone would leave stale
user translations after `munmap`.

1. Set `kPanUserAsid` to `uint64_t{1} << 48`.
2. Invalidate by address for all ASIDs (`tlbi vaale1is`), and mask the operand to
   its address field.
3. Add a self-check that reads a user page, switches to the empty root
   **without** a flush, and requires the next read to fault.

### M2. Default builds allow writable and executable kernel memory

`plat/*/mmu.cc`. **Both**, without `kernel_safety`. **Read.**

RAM is mapped in large blocks that the kernel can read, write and execute. A
stray write can therefore change kernel code, and any corruption above is easier
to turn into code execution. User mappings may also be both writable and
executable.

**Fix:** make the overlay's split (`safety_harden_map` and `WXN`) the default.
Modules must first get separate read-execute and read-write mappings. Allow
writable and executable user mappings only by explicit opt-in for JITs.

### M3. User pages stay mapped in the kernel in default builds

`kernel/mm/uaccess.cc`, `kernel/mm/directmap.cc`. **Both.** **Read.**

Every physical page is writable through the direct map, so one bad kernel
pointer can reach any process. The overlay hides user frames except during a
copy. Two gaps remain there: the kernel heap is never hidden, and `pin()` and
`unpin()` drop their lock before changing the mapping. That ordering could fault
a copy if two CPUs overlap; the kernel lock probably prevents it today.

**Fix:** follow [the direct-map plan](docs/direct-map-plan.md) to make hiding the
default, and hold the pin lock across the mapping change.

### M4. Other defects

| Defect | Affects | Fix | Check |
| --- | --- | --- | --- |
| `usb_storage.ko` can be unloaded while `/dev/sda` is open (`usb_storage.cc:318`). Root only. | Monolithic, not safety | Use a reference-counted disk and hold the module while open | Read |
| The module loader copies `p_filesz` into a buffer sized by `p_memsz` and does not check relocation targets (`kernel/mod/kmod.cc:77`, `:172`, `:266`). Needs `CAP_SYS_MODULE`. | Both, not safety | Validate every segment, table and relocation; verify a signature | Read |
| HDMI accepts firmware widths up to 8192 but paints into a row sized by `kMaxWidth` (`hdmi.cc:966`, `:1156`) | Pi 4 monolithic and safety | Reject unsupported widths; require `pitch * height <= bytes` | Read |
| A spoofed TCP connection to itself may recurse until the kernel stack overflows (`kernel/net/tcp.cc:895`). The guard page should turn this into a crash. Remote. | Monolithic | Drop packets with a local source address; queue loopback delivery | Reported |
| The kernel heap has no redzones, and freed memory is not poisoned | Both | See below | Read |

## What the safety overlay changes

| Finding | Effect of `kernel_safety` |
| --- | --- |
| C1, C2, C4, C5, H1, H2, H3, H5, H6 | Not prevented |
| C3 | The free-list route is removed for pool frames |
| H4 | Not prevented; the affected driver is built in |
| H7, H8 | PCI is isolated on QEMU, and the main Pi 4 DMA devices are off. VirtIO-MMIO is not covered. |
| M1 | Still present on Cortex-A72 |
| M2 | Fixed |
| M3 | Mostly fixed for user frames |
| M4 | Module loading and unloading are disabled |

## Recommended order of work

1. **Close the direct routes:** C1, C2, C3, C4, C5 and `Vnode::write_at`.
2. **Fix small, local defects:** H2, H3, H4, H5, the `DMA_FREE` flag, the
   SquashFS buffer and the ext4 checks.
3. **Remove the lifetime bug class:** counted references from `FdTable`, and no
   borrowed pointers across sleeping calls (H1).
4. **Repair software PAN** and its TLB invalidation as one change (M1).
5. **Turn the overlay's memory protections on by default** (M2, M3).
6. **Contain DMA:** VirtIO-PCI behind the SMMU on QEMU, kernel-built descriptors
   on Pi 4, and verified resets on timeout (H7, H8).
7. **Shrink the microkernel:** leave out kernel ext4, SquashFS and module loading
   when services replace them.

Two measures would contain bugs that this review missed:

- **Heap hardening:** redzones, a quarantine for freed blocks, and a poison
  pattern checked on reuse. Enable it in all test builds.
- **Separate heaps by type** for `Process`, `Thread`, `File`, `Channel` and
  sockets, so a stale pointer cannot refer to a different kind of object.

## Tests to add

| Test | Covers |
| --- | --- |
| Overwrite every `slot->id` in a subscribed channel, then wait for a statistics publish | C1 |
| Remove kernel and other processes' publishers by RPC; expect `EPERM` | C2 |
| One thread stores to a page while another loops on `munmap` and `MADV_DONTNEED`, with at least two CPUs | C3 |
| Close a pidfd after reaping; read an inherited signalfd after its creator exits | C4 |
| Send on a datagram socket after its peer closes | C5 |
| Use an unfaulted file-backed page as the buffer for each H1 call while a sibling closes, grows or kills the object | H1 |
| `pidfd_getfd` and `kill` across users; `mprotect` of a read-only `shmat` | H2 |
| `BLKRRPART` with a partition open | H3 |
| Blit and fill with `INT32_MIN` and `INT32_MAX` in every field | H4 |
| Two threads writing to one `/dev/pcm0` descriptor | H5 |
| Fuzzed ext4 and SquashFS images against the kernel drivers | H6 |
| Probe a cached user page from the kernel without a flush | M1 |

Run these with heap poisoning on. Without it, many use-after-free bugs pass
silently.

## Not covered

- Userland daemons were reviewed for DMA and kernel boundaries, not for their
  own internal memory bugs.
- `kernel/fs/vfs.cc`, `kernel/boot/dynload.cc`, `kernel/proc/ns.cc` and the
  scheduler were only partly reviewed, as were pipe fan-out and the less common
  Subspace paths.
- The vendored Phaser and Abseil code was not reviewed.
- Nothing was tested on Pi 4 hardware.
