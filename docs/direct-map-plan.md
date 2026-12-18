# Hybrid direct-map hardening plan

Keep the direct map for kernel-owned RAM, page tables, and explicitly shared
or DMA buffers. Remove the permanent kernel alias for private frames in an
opt-in safety profile. The default profile keeps today's user-copy path.
Start with one small service on QEMU and Raspberry Pi 4; widen coverage
only after the isolation tests and on-board timing meet that service's needs.
See [kernel safety](safety.md) for the broader review.

The guarantee is narrow: an accidental kernel access through `phys_to_virt`
cannot read or overwrite a protected frame; deliberate access goes through a
checked, short-lived mapping. This does not isolate a compromised EL1 kernel
or prevent a device from reaching physical RAM by DMA.

## 0. Capture a baseline

- Add a repeatable benchmark that measures a no-copy syscall, small copyin
  and copyout, aligned and unaligned multi-page copies, and COW faults.
  Include a 1 MiB in-memory transfer and one realistic IPC workload from
  the pilot service. Use resident buffers to isolate the copy cost, and
  measure cold faults and `exec` separately.
- Record median, p99, and worst observed latency, throughput, longest
  IRQ-masked section, and translation synchronization rounds. Count bytes
  and mapping operations without logging inside the timed path. Run on
  one and multiple CPUs, including with siblings busy on the Pi. Record
  clock and workload settings alongside the results.
- Use QEMU for functional regressions, not Pi timing. The earlier rough
  slowdown estimates are not measurements. Agree on the pilot's timing
  budget before deciding whether to enable the profile beyond the pilot.

## 1. Harden the permanent map first

Primary files: [`plat/qemu-virt/mmu.cc`](../plat/qemu-virt/mmu.cc),
[`plat/rpi4/mmu.cc`](../plat/rpi4/mmu.cc), their linker scripts, and
[`arch/aarch64/smp.S`](../arch/aarch64/smp.S).

- Page-align section boundaries and install final permissions: kernel text
  RX, rodata RO/NX, writable kernel RAM RW/NX. Keep large blocks for
  uniform ranges and split only at permission boundaries. Preserve MMIO
  attributes and verify there is no writable alias of executable kernel
  text. Make the shared zero page's direct alias RO/NX after initialization.
- Install the final tables before secondary CPUs start. Check both boot
  paths: secondaries currently use the boot identity tables before jumping
  high. Keep the required bootstrap mappings until each CPU is up, then
  verify the runtime policy on every online CPU. Use the architecture's
  required break-before-make and synchronization rules for live descriptor
  changes; do not copy `DirectMap::publish_table` as-is.
- In the hardened configuration, use built-in drivers and disable
  loadable kernel modules until their loader can seal separate RX and
  RW/NX mappings. The current loader executes from the heap. Leave the
  shipping configuration unchanged until it has a compatible module path
  or uses built-ins. Test rejection of EL0 RWX requests across ELF loads
  (including the streamed path), dynamic loading, `mmap`, and `mprotect`
  before enabling `SCTLR_EL1.WXN`; verify legitimate RW-to-RX transitions
  still work. WXN by itself does not prevent writable aliases.
- Follow with guarded kernel stack allocation, moving stacks out of the
  general heap where needed. Land exception entry that can switch to a
  known-good emergency stack **before** trying to save the trap frame onto
  an overflowed stack. Cover boot, secondary/idle, and caller-supplied
  kernel stacks; track which ones are guarded until migration is complete.
  Test guard faults through a deliberate diagnostic probe.

Gate: board and SMP smoke pass; controlled probes show that kernel text and
the zero page cannot be written, data cannot be executed, and a guard fault
reaches the intended handler. Those properties must hold with the protected
pool turned off.

## 2. Add a boot-reserved protected frame pool

Primary files: [`kernel/mm/pmm.cc`](../kernel/mm/pmm.cc),
[`kernel/mm/directmap.cc`](../kernel/mm/directmap.cc), and
[`kernel/mm/physmem.cc`](../kernel/mm/physmem.cc).

- Reserve a configurable, 2 MiB-aligned physical range after RAM discovery
  and before the normal allocator publishes its free list. Exclude the
  kernel, live boot/firmware regions (including the DTB), and device ranges.
  Ensure the range is absent from the final high-half and any surviving
  identity maps before the first protected allocation. A boot-time split
  is fine; no hide/show cycle on allocation or free.
- Use an out-of-band free bitmap and refcounts so neither allocation nor
  release needs a dereference of an unmapped frame. Use a frame ID or
  physical-address type for ownership and refcounts; give out a pointer
  only for a valid scoped mapping. Keep kernel page-table allocations in
  mapped RAM, and exclude this pool from normal PMM and DMA allocations.
  Charge it separately; pool exhaustion returns `ENOMEM`, with no normal
  pool fallback. Keep `memfd_secret` inaccessible through the copy API.
- Validate the pool at boot and test first/last frame, exhaustion, rollback,
  freeing and reusing a formerly mapped frame, and zero-before-publication.
  On unmap, revoke the user PTE and complete the necessary invalidation
  before the last reference can make the frame reusable. A frame's
  direct-map address must remain unmapped in every lifecycle state.

## 3. Add a bounded copy window

Primary files: [`kernel/mm/uaccess.cc`](../kernel/mm/uaccess.cc),
[`kernel/mm/vmm.cc`](../kernel/mm/vmm.cc), and
[`arch/aarch64/pgtable.cc`](../arch/aarch64/pgtable.cc).

- Preallocate a small window per CPU and its page-table storage. Map only
  the validated frames for one chunk of work, privileged-only and NX,
  with read-only permissions for copyin. Check access and resolve demand
  faults or COW before opening the window. Keep mappings stable and frames
  pinned for the copy; a pin alone does not prevent `munmap` or `mprotect`
  from changing the PTE. No blocking or migration with a live window;
  close it on every exit and invalidate before reusing its slots. Keep an
  explicit rule for interrupt/nested access and a bounded IRQ-off interval.
- Start with a small configurable batch (up to 16 pages for measurement).
  Issue the needed per-address invalidations together and amortize
  completion barriers per batch. For 1 MiB aligned, 16-page chunks give
  16 batches, not 16 page checks or necessarily 16 TLBI instructions.
  Start with correctly scoped invalidation. A per-CPU VA in shared TTBR1
  does not itself justify local TLBI; switch to local invalidation only
  once the design establishes that no other CPU can retain those
  translations.
- Keep the current direct-map path for ordinary frames and a no-window
  path for calls that don't copy. Preserve the existing partial-copy
  behavior across an invalid page; test cross-page buffers, nested
  interrupts, process teardown, and concurrent mapping changes on SMP.
  Use the same scoped access for zero/fill, COW copies, and executable
  cache maintenance. Audit existing `phys_to_virt` users; hiding the pool
  only in `UAccess` would leave ELF, fault, and teardown paths broken.

## 4. Enable one service, then tune from evidence

- Select the pilot from trusted launch configuration, before loading its
  first image. Route its private ELF, anonymous, stack, file-private, and
  COW allocations through the pool. Define which special pages may be
  shared (e.g. immutable helper pages or a separately reviewed IPC region)
  and reject unsupported mapping modes and debug writes in this profile.
  Start with a static binary; reject unsupported dynamic exec or clone
  modes until those paths are covered. A subsequent exec or supported
  spawn must not silently downgrade the profile.
- Exercise both profiles: new and existing binaries, copyin/copyout,
  COW if enabled, `mprotect`, exhaustion and failure rollback, teardown,
  kernel-resident buffers, and unaffected shared-memory/DMA APIs in the
  default profile. Run QEMU single-core and SMP checks in hardware and
  software PAN modes where available, then boot the Pi 4 SD image and run
  the pilot there. Build with DaveCC, using the existing `//:qemu_smoke`
  and `//:rpi4_sd_img` targets as starting points.
- Compare against the baseline. If large copies are slow, compare batch
  sizes and reuse the last-level page table across adjacent pages rather
  than repeating a full four-level walk. If small copies are slow,
  consolidate repeated reads of the same syscall structure where the ABI
  permits. `AddrSpace::find_hole` and `prot_at` really do scan a VMA list
  and large `Pmm::find_run_locked` requests scan frame metadata, but index
  those only if profiling identifies those paths; neither removes copy
  window synchronization.

Release gate: publish the measured latency and memory cost with the tested
board/configuration. Expand only if the pilot meets its timing budget and
the regressions pass. If it does not, keep the map permissions and leave
the pool profile opt-in while tuning it. A measured maximum is not a
certified worst-case bound.
