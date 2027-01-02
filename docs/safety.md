# Kernel safety

This is a gap analysis of the DaveOS kernel against the properties a
safety case actually depends on. PAN is one of those properties. It is
already implemented. Most of the remaining distance is not another
CPU feature bit. It is the size of the trusted kernel, the fact that
the kernel's own RAM is writable and executable, and the lack of an
independent check that a wedged CPU resets.

For the scoped rollout of kernel map permissions and protected user frames,
see the [hybrid direct-map hardening plan](direct-map-plan.md).

SafeRTOS (IEC 61508 SIL 3, ISO 26262 ASIL D) and QNX Neutrino (the same
standards, in a certified configuration) do not get there by turning on
the same hardware flags. SafeRTOS certifies a small fixed-priority
kernel with static objects, an MPU region per task, stack-overflow
hooks, and an error hook that stops the system. QNX certifies a
microkernel whose drivers, filesystems, and network stack are
processes, with message passing as the only way into the kernel, plus
adaptive partitioning and a high-availability restart path. seL4, the
INTEGRITY separation kernel, and PikeOS go further: the safety argument
is a small kernel (or a hypervisor) that isolates partitions, and the
Unix-shaped services sit outside the argument.

DaveOS today is a monolithic Unix-shaped kernel. User processes are
isolated from each other. They are not isolated from a bug in the
kernel, a loadable module, or a device that can DMA. That is the same
shape as Linux, and it is a legitimate high-integrity target (the QNX
direction). It is not a shape that a SafeRTOS-style certificate covers
as a whole. A certificate, if one is ever pursued, would name a
configuration: which drivers are linked, whether modules are allowed,
which syscalls a safety process may call, and which board (ECC, lockstep
or split-lock, watchdog, SMMU, secure boot) the evidence was gathered
on. The Pi 4 and QEMU `virt` are development targets. LPDDR4 without
ECC, a non-lockstep Cortex-A72, and unsigned firmware are outside any
SIL/ASIL hardware assumption. The kernel work below is what makes a
later board able to host that configuration.

The C++ subset is already pointed the right way. The kernel builds with
`-fno-exceptions` and without RTTI. `KernelObject` rejects polymorphic
types, so kernel objects have no vtable. Errors are `KResult` values.
There is no `throw` in `kernel/`.

## What already holds

| Property | Where it lives |
| --- | --- |
| Per-process user address space, kernel in the high half | `TTBR0_EL1` / `TTBR1_EL1`, `docs/memory.md` |
| EL0 cannot execute the kernel map | `UXN` on the RAM and device blocks in `plat/*/mmu.cc` |
| EL1 cannot execute a user page | `PXN` on every user leaf in `arch/aarch64/pgtable.cc` |
| Privileged Access Never | `arch/aarch64/pan.cc`, hardware or software, with a boot self-check |
| User copies do not touch user VAs | `UAccess` walks the PTE and copies through the kernel map (`kernel/mm/uaccess.cc`) |
| `memfd_secret` frames are absent from that map | `DirectMap::hide` splits the 1 GiB block down to 4 KiB |
| Null page is unmapped | `USER_VA_MIN` is `0x10000` |
| A user fault kills the process | `exception_sync_entry` in `kernel/proc/syscall.cc` |
| A kernel sync fault stops the CPU | same function: print, then `wfe` forever |
| Fixed-priority preemptive scheduler | `kernel/sched/sched.cc`. Priority 0 is highest |
| Priority inheritance on kernel mutexes | `Mutex::propagate_pi` walks the owner chain (`kernel/sched/mutex.cc`) |
| `SCHED_FIFO` does not time-slice | `slice_sharing` is only `SCHED_OTHER` and `SCHED_RR` |
| CPU quota, freezer, pid cap | cgroup controller in `kernel/fs/cgroup.cc` |
| Credentials and Linux-shaped capabilities | `Process` uid/gid, permitted/effective/ambient, securebits |
| Frame refcounts checked before free | `Pmm`, `uint16_t` count, `contract_assert` on overflow and double-free |
| Kernel heap is a fixed 64 MiB BSS arena | `kernel/mm/heap.cc`. It does not grow with `sbrk` |
| User main stack stops at a hard ceiling | Faults below `USER_STACK_LIMIT` are fatal |

PAN, PXN, and the user/kernel `TTBR` split are the right base. Software
PAN (Cortex-A72 and anything else without `FEAT_PAN`) is the stronger of
the two modes against speculative user loads: while the CPU is in the
kernel, `TTBR0` is an empty root, so there is no user translation to
snoop. Hardware PAN leaves the user tables installed and faults the
access. Both modes still have the direct map.

## Safety overlay

`kernel_safety` is a combinable overlay. The `all`, `rtos`, `server`,
`minimal`, and `development` profiles keep their feature presets and
leave the overlay off unless it is selected later. With the overlay on,
the kernel:

- splits the image to 4 KiB leaves, sets `SCTLR_EL1.WXN`, and refuses
  `PROT_WRITE|PROT_EXEC`
- guards and paints kernel stacks, defaults a user-stack guard, and
  reports high-water marks from idle
- sets `SCTLR_EL1.SA`/`SA0` for stack alignment, leaves `A` clear for
  ordinary data accesses, and handles SError on its own vector
- arms the QEMU SBSA watchdog or the Pi BCM watchdog and kicks it from
  idle or a completed tick; the EL2 monitor owns the kick while it is live
- allocates user frames from a pool that stays out of the direct map
  except while `FramePin` holds a copy mapping
- enforces `RLIMIT_AS`, times out `Mutex::lock`, and reserves a priority
  band plus a cgroup CPU ceiling
- installs a per-process default-deny syscall allowlist; `ptrace`,
  `init_module`, and raw device `mmap` stay off that list
- requires SMMUv3 before enabling PCI bus mastering on QEMU;
  the Pi 4 overlay leaves PCI DMA, SD DMA, GENET, and CYW43455 off and boots a
  ramdisk copy of the root filesystem
- stays at EL2 with an identity stage-2 map, owns the watchdog, and
  resets EL1 on an unexpected trap

Loadable `.ko` files are not executed from the heap. Selected GPIO, I2C,
SPI, virtio-net and HDMI drivers are linked in. Selected USB storage is
linked in only with monolithic xHCI. Chromium,
wasm, `kmod_demo`, and Pi Wi-Fi stay incompatible with the overlay.

## The direct map is the hole PAN does not close

Every physical page the kernel knows about is also mapped at
`KERNEL_VA_BASE + PA`, in 1 GiB blocks. `UAccess` uses that alias on
purpose, so a copy never loads or stores an EL0 address and PAN stays
armed. The consequence is that any kernel pointer derived from a user
frame's physical address reads and writes that frame with privilege.
PAN never sees it.

`memfd_secret` already shows the other design. `DirectMap` replaces the
1 GiB block with page tables and clears the leaf for that one frame.
Extending that to ordinary user frames — unmapped from the kernel except
across an `UAccess` copy — is the feature that makes PAN's promise true
for buggy kernel code, not only for a stray user VA. Linux called the
same idea exclusive page-frame ownership. It is more valuable here than
another PSTATE bit, and the splitter is already written.

Until that exists, a bad `phys_to_virt` in a driver is a full read and
write of user memory, and of every other kernel object that lives in
the same RAM.

## Kernel RAM is writable and executable

`plat/qemu-virt/mmu.cc` and `plat/rpi4/mmu.cc` install the RAM window as
1 GiB normal blocks with `UXN` only. There is no privileged read-only
bit and no `PXN`. The linker script (`plat/qemu-virt/link.ld`) does put
`.text` and `.rodata` in an executable ELF segment and `.data` / `.bss`
in a writable one. The MMU never looks at those segments. EL1 can write
the kernel text and can execute the heap, the stacks, the page tables,
and free frames.

`mmu_enable` clears `SCTLR_EL1.WXN` explicitly (`arch/aarch64/mmu_enable.S`).
With the current map that clear is required: `WXN` would make every
writable page non-executable, and today the text pages are writable, so
the kernel would fault on the next instruction. `WXN` becomes useful
only after the kernel image is split into 4 KiB leaves:

- text: read, execute, not write
- rodata: read, not write, not execute
- data, bss, heap, stacks, page tables, free frames: read/write, not execute

`DirectMap::split_l1` is the existing way to break a block. The split
has to cover the kernel image before `WXN` is set.

Loadable modules are the reason this cannot be a one-line flag.
`Kmod::load_image` (`kernel/mod/kmod.cc`) copies a `.ko` into the malloc
arena and runs it. That arena is writable data. An executable heap and
`WXN` contradict each other. A safety configuration wants modules gone,
or each module mapped as its own RX text and RW data, with the bytes
checked against a signature before the execute leaves are installed.
Unsigned code with the kernel's page tables is ambient authority over
every process.

Kernel stacks are `THREAD_KSTACK_SIZE` (64 KiB) of frames from `Pmm`,
with the page below left allocated and removed from the direct map
(`thread_alloc_kstack`). A store into that page faults. The current-EL
vectors switch to a per-CPU panic stack when SP itself is outside the
published range, so a frame that jumps the guard page is still reported
as `kernel stack overflow` instead of a second fault in the save path.
User threads have the same gap unless the caller passes
`guard_size`: `prepare_thread_stack` maps a writable stack and installs
a `PROT_NONE` guard only when that field is non-zero. The default is no
guard. The main stack's ceiling (`USER_STACK_LIMIT`) is a genuine
unmapped bound; worker stacks are not.

## User pages allow write and execute together

User leaves are otherwise in good shape. RX pages are not writable, RW
pages are `UXN|PXN`, and `PROT_NONE` stays a valid PTE with no EL0
access. The exception is `VMM_PAGE_RWX_EL0`. `ElfLoader::flags_for_phdr`
and `prot_to_flags` both return it when write and execute are both
requested (`kernel/boot/elf_load.cc`, `kernel/proc/process.cc`). PXN
still stops the kernel from executing those pages. EL0 can write them
and execute the result, which is the classic code-injection mapping.

`docs/memory.md` says a writable ELF segment is installed non-executable.
The code does not do that. A safety default is to refuse
`PROT_WRITE|PROT_EXEC` and `PF_W|PF_X`, and to require an explicit,
audited exception for a JIT. `WXN` at EL0 (`SCTLR_EL1.WXN` applies to
EL0 as well) then makes the policy architectural instead of a check
every `mmap` has to remember.

There is no ASLR. User images load at fixed bases (`USER_CODE_BASE`,
`USER_DSO_BASE`, the vDSO window). That is a product choice recorded in
`TODO.md` and it is acceptable inside a closed safety image whose
addresses are reviewed. It is a weak defense on a general-purpose
system that runs untrusted binaries. KASLR has the same shape: worth
doing once text is its own mapping, irrelevant until then, and not a
substitute for W^X.

## DMA isolation depends on device routing

The QEMU `virt` PCI host maps requester IDs to SMMUv3 stream IDs. The
launchers pair `-M virt,...,iommu=smmuv3 -global arm-smmuv3.stage=2` with
`daveos.iommu=smmuv3` because the minimal bootargs DTB omits the host
bridge's `iommu-map`. Custom launchers must supply both and leave PCI
IOMMU bypass disabled. An advertised but unusable SMMU blocks PCI bus
mastering. With no route advertised a normal build logs unisolated DMA;
a safety build refuses it.

In both kernel modes, `plat/qemu-virt/smmu.cc` starts with invalid stream
entries. Only xHCI's requester can attach to the single domain. It maps
controller rings, contexts, scratch, reports and the bulk bounce buffer at
identity IOVAs, never general kernel RAM, a user pool or all `PageUse::Dma`
allocations. Storage service restarts do not reset the shared controller.
Failed startup stops the controller and disables bus mastering before
returning pages; uncertain shutdown or invalidation leaves pages pinned.
Translation faults are reported, not automatically recovered.

With `kernel_services` and `kernel_usb_xhci`, Flight starts `xhcid`, `usbd`,
`usbhidd` and `usbstoraged` even on safety builds. Only `xhcid` can claim
BAR0, the PCI interrupt and the bounded DMA arena. The broker requires an
attached domain before publishing the BAR on safety QEMU. Pi safety refuses
the grant before PCI setup. Missing hardware or policy denial leaves the
services idle; no kernel fallback or raw device mapping is enabled.

On endpoint loss the kernel masks the IRQ, revokes mappings, resets the
controller with a deadline, disables mastering and synchronizes domain
detach. Unconfirmed shutdown quarantines the arena and prevents reuse
until reboot. Each safety USB supervisor permits five automatic replacements
per start, including failures more than ten seconds apart. Flight must not
automatically restart the supervisor. After exhaustion, inspect the logs,
then run `flight stop usb` and `flight start usb`. Reopen disks and remount
filesystems; old handles stay stale. Restart cannot clear a quarantine.

Platform VirtIO-MMIO does **not** traverse this PCI SMMU. Neither do
the Pi 4's SD, GENET or SDIO Wi-Fi masters. Checked grants and mediated
register access do not by themselves confine a bus master that can read
driver-controlled descriptors. CPU PAN and PXN do not apply to DMA.

Cache maintenance for those buffers (`pmem_sync`, SDHCI ADMA) is part of
the same argument. A missing clean or invalidate is a silent data
error, which a safety case treats as a systematic fault, not a
performance bug.

## Time is only partly partitioned

The scheduler is the part of DaveOS that already resembles SafeRTOS:
fixed priority, FIFO within a priority, priority inheritance, and a
higher-priority thread preempting a lower one from the timer tick.
`SCHED_RR` and `SCHED_OTHER` rotate; `SCHED_FIFO` and kernel threads do
not. Inheritance is kernel `Mutex` only. A userspace futex does not
boost the lock owner, so two RT threads that share a userspace lock can
invert without bound.

Preemption of a running thread waits for the next 100 Hz tick
(`SCHED_HZ`) or for that thread to block. Waking a higher-priority
thread from a syscall does not switch immediately. The big kernel lock
(`kernel/sched/klock.h`) is held across the syscall. An IRQ from EL0
re-enters it; a thread that masks IRQs with `IrqSave` (the heap, the
frame allocator, the ready queues) cannot be preempted at all.
`Pmm::alloc_contiguous` can walk hundreds of frames in that window.
SafeRTOS evidence includes a measured worst-case for every critical
section. DaveOS has no such bound, and a `SCHED_FIFO` thread at a
priority above everyone else runs until it blocks.

cgroup CPU quota is a budget, and it is the closest thing in the tree
to QNX adaptive partitioning. It throttles a group after it has used
its ticks in the period. It is not an ARINC 653 time partition: there
is no static schedule, no partition major frame, and no guarantee that
a safety thread runs in its window when a higher-priority thread in
another group is runnable. `RLIMIT_CPU` and `RLIMIT_AS` exist as
numbers in `kernel/abi/daveos_syscalls.h` and have no checks in the
kernel. Address space, anonymous memory, and kernel heap allocations
fail when RAM or the 64 MiB arena runs out, which is a global failure,
not a per-process quota.

For a safety process the useful subset is:

- a priority band reserved for it, above general-purpose threads
- a cgroup quota that is a hard ceiling on everyone else, so the safety
  band cannot be starved by a bug in the low band's priority
- `RLIMIT_AS` enforced in `mmap` / `brk`
- every `Mutex::lock` and every blocking syscall given a timeout, so a
  lost wakeup is an error return instead of a permanent wait
- a measured ceiling on `IrqSave` sections and on syscall work that
  holds the big kernel lock

Priority inheritance should stay. It is the correct answer to inversion
on kernel locks, and SafeRTOS certifies the same mechanism. Extending
it to futexes matters only if safety tasks wait on userspace locks.

## Authority is ambient

Root starts with every capability. `ptrace` attaches to any thread with
the same uid, and root attaches to anyone (`kernel/proc/ptrace.cc`).
`UAccess::poke_process` writes a process's text even where EL0 has no
write permission, then invalidates the instruction cache. That is the
right primitive for a debugger and the wrong primitive to leave enabled
in a certified image.

QNX abilities and Linux seccomp are the same idea: a process carries an
allowlist of operations, and the kernel checks the allowlist at the
syscall, not a uid. DaveOS capabilities are the start of that list
(they already follow uid changes and securebits). They are not consulted
as a default-deny filter on `ioctl`, module load, `mmap(PROT_EXEC)`, or
DMA allocation. A safety process wants a profile that names the syscalls
it may issue, with everything else returning `EPERM`, and with
`ptrace`, module load, and raw MMIO absent from the profile.

Object handles in SafeRTOS carry a type tag so a stale pointer fails
the call. DaveOS kernel objects are raw pointers plus `KRefPtr`. A
use-after-free in the kernel is not trapped. Tagging live objects (a
generation in the TCB, the file, the mutex) is the incremental version
of that check and is much smaller than a capability kernel.

## Faults stop one CPU, and nothing checks that they happened

EL0 data aborts, alignment faults, and undefined instructions kill the
process. That containment is right. EL1 sync faults print a backtrace
and halt (`exception_sync_entry`). SError and FIQ are the "unexpected"
slots in `arch/aarch64/vectors.S` (`0x300`, `0x380`, `0x500`, `0x580`);
`exception_unexpected` prints and halts the same way. An asynchronous
abort from a bad device access is therefore indistinguishable from a
vector that should never be taken, and it is not charged to the driver
that caused it.

Halting is the correct fail-stop behavior for a kernel invariant. It is
not, by itself, a monitored system. A `SCHED_FIFO` thread in a tight
loop never takes a sync fault, so the halt path never runs. A section
that leaves IRQs masked never reaches the halt loop's `wfe` either.
SafeRTOS's error hook and QNX's high-availability manager both assume
something outside the failed component notices. On this hardware that
something is the BCM watchdog, kicked from the idle thread or from the
tick only when the scheduler has made progress. A stuck CPU then resets.
The reset path has to re-establish the same invariants the boot
self-check already has for PAN (`cpu_pan_self_check`): if the check
fails, stay in reset rather than run.

SError should be its own handler before the watchdog work. It should
record `ESR_EL1` / `FAR_EL1`, and for a fault that is synchronous to a
driver (a decoded abort the driver registered) kill that driver. An
unclaimed SError still halts.

On every CPU the safety kernel sets `SCTLR_EL1.SA` and `SA0`. An access
using a stack pointer that is not 16-byte aligned faults at EL1 or EL0.
It keeps `SCTLR_EL1.A` clear: AArch64 Linux binaries such as Bash use
unaligned scalar and SIMD transfers to Normal memory. Device memory and
instructions with their own alignment requirements still need correctly
aligned addresses.

`contract_assert` is used in the frame allocator, the mutex, and a few
process-table paths. It is not a systematic precondition on the syscall
boundary. Whether a failed contract traps or is deleted depends on the
DaveCC contract mode; a safety build wants the trap, and wants the
syscall entry to validate user pointers, sizes, and handles before any
of that code runs. `UAccess::user_range_ok` already rejects a range that
wraps or sits outside `[USER_VA_MIN, USER_VA_MAX)`. That check needs to
stay the only way user memory is read.

## Hardware features, in the order they pay off

Cortex-A72 is ARMv8.0. It does not implement `FEAT_PAN` (the kernel
already substitutes software PAN), pointer authentication, BTI, memory
tagging, `FEAT_E0PD`, enhanced PAN, or RAS records. Detecting a feature
and enabling it, the way `cpu_pan_init` does, is the right pattern for
QEMU and for a later core. Shipping a safety argument that requires
those features means leaving the Pi 4.

Worth doing on the CPUs the tree already runs:

| Control | Effect | Blocker |
| --- | --- | --- |
| `SCTLR_EL1.WXN` | EL0 and EL1 cannot execute a writable page | Kernel image and modules must be split into RX and RW leaves first |
| `SCTLR_EL1.SA`, `SA0` | Misaligned SP-based accesses fault at EL1 and EL0 | Enabled in safety builds; `A` stays clear |
| SError vector | Async abort is visible and attributed | Handler is shared with "unexpected" |
| Watchdog | A wedged CPU resets | No driver. Pi PM watchdog is the device |
| 4 KiB kernel guards | Stack overflow faults instead of corrupting the heap | Needs the same block split as W^X |
| Direct-map hide of user frames | Kernel bugs cannot touch user RAM through `phys_to_virt` | `DirectMap` splits one secret page today; the copy path would map a window for the duration of `UAccess` |
| Stage-2 / EL2 left in place | A small monitor can reset the kernel | `maybe_drop_to_el1` drops EL2 away at boot and never installs a stage-2 table |

Worth doing when the CPU reports the feature, ignored on A72:

- **Pointer authentication** (`FEAT_PAuth`). Sign return addresses and
  function pointers in the kernel. This is the practical control-flow
  check on a kernel that has no shadow stack. QEMU `virt` can expose it;
  the Pi 4 cannot.
- **BTI** (`FEAT_BTI`). Landing pads on branch targets. Pairs with PAC.
  Needs compiler support in DaveCC.
- **E0PD** (`TCR_EL1.E0PD0`). An EL0 access that would walk the user
  tables faults without a walk when the bit is set. Useful next to
  software PAN, and a cheaper mitigation than emptying `TTBR0` on cores
  that have it.
- **Enhanced PAN** (`SCTLR_EL1.EPAN`). Execution at EL1 of an
  EL0-accessible page faults even if PAN was cleared. PXN already
  covers the user leaves this kernel installs. EPAN matters if a future
  path clears PAN instead of using the direct map.
- **MTE** (`FEAT_MTE`). Tagging catches heap overflows in the kernel
  allocator. No core this tree runs has it. The 64 MiB arena would be
  the right first client on a core that does.
- **Guarded control stack** (ARMv9.4). A hardware shadow stack. Far
  ahead of the current machines.

EL2 is the long-term split if the goal is a certified partition next to
this Unix rather than a certificate of the Unix. `maybe_drop_to_el1`
already runs at EL2 on the Pi and on some U-Boot paths, then drops. A
monitor that stays at EL2 owns the watchdog, the stage-2 tables, and
the reset of EL1. The current kernel becomes a guest. That is the
PikeOS / QNX Hypervisor shape, and it is the only way to keep USB,
Wi-Fi, and a general-purpose userspace in the image while claiming that
a fault in them cannot write a safety process's memory. It is a new
component, not a flag.

## What not to spend the safety budget on

- Replacing the fixed-priority scheduler. It is already the model
  SafeRTOS certifies. The missing pieces are budgets, timeouts, and a
  latency ceiling, not a new algorithm.
- MTE, PAC, and BTI as requirements on the Pi 4. Detect and use them.
  Do not block the W^X and watchdog work on them.
- KASLR ahead of read-only text. Randomizing a writable executable
  mapping does not change the failure mode.
- A second Unix API for isolation. The process, the address space, and
  the capability set are the isolation objects. Tightening those beats
  a parallel safety subsystem that shares the same heap.

## Order of work

The list is the order in which each change starts being true in the
safety argument, not a ranking of difficulty.

The `kernel_safety` overlay now carries these steps. The default
profiles still boot the earlier kernel.

1. **Split the kernel map and set `WXN`.** Done in the overlay. Text is
   RX, rodata is RO/NX, writable RAM is RW/NX, and
   `PROT_WRITE|PROT_EXEC` is refused.
2. **Unmapped guard pages** under kernel stacks, a default user-stack
   guard, painted kernel stacks, and idle high-water reports.
3. **Stack alignment checks** (`SCTLR_EL1.SA`, `SA0`) and a dedicated
   SError handler.
4. **Watchdog**, kicked from idle or a completed tick. A failed PAN
   self-check still halts and does not kick.
5. **Hide user frames from the direct map** except during a `FramePin`
   copy. `memfd_secret` stays inaccessible through that path.
6. **Budgets.** `RLIMIT_AS` is enforced. Safety `Mutex::lock` times out.
   A priority band and a cgroup ceiling keep general-purpose threads
   from sitting above safety threads.
7. **Syscall allowlist** on a process, default-deny, with module load,
   `ptrace` poke, and raw device mmap absent. Selected drivers are
   built in; `.ko` load returns `EPERM`.
8. **IOMMU** for PCI on QEMU `virt` with SMMUv3. The Pi 4 overlay leaves
   PCI DMA, SD DMA, GENET, and Wi-Fi off.
9. **EL2 monitor** stays resident on the safety overlay, owns the
   watchdog, and resets EL1 after an unexpected trap. The default
   profile still drops to EL1.

Steps 1–4 are local, they match hardware the Pi 4 actually has, and
they are the same controls SafeRTOS and QNX turn on before they argue
about process isolation. Steps 5–7 are what make that isolation hold
against kernel bugs and against a hostile process. Steps 8–9 are the
point where the design either grows an IOMMU or stops pretending a
monolithic kernel with DMA devices is a partition.
