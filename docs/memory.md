# Memory

DaveOS uses 4 KiB pages and two translation regimes. The kernel lives in
the high half (`TTBR1_EL1`). Each process has its own low-half page tables
(`TTBR0_EL1`). There is no swap. Anonymous memory is demand-zero. A
private file mapping stays unmapped until a fault copies that page from
the file. Anything else is a physical frame installed in a page table, or
it is not mapped.

User translation is 48-bit (`T0SZ=16`, four levels). The kernel high half
stays 39-bit (`T1SZ=25`). Physical address size is 40-bit (`IPS`). Granule
is 4 KiB, and `MAIR_EL1` has two attributes: device-nGnRnE and normal
write-back. The user walk is:

| Level | Index | Span |
| --- | --- | --- |
| L0 | VA[47:39] | 512 GiB |
| L1 | VA[38:30] | 1 GiB |
| L2 | VA[29:21] | 2 MiB |
| L3 | VA[20:12] | 4 KiB |

User page tables are built one L3 page at a time. The kernel's own map is
coarser: 1 GiB blocks installed once at boot (TTBR1 still uses an L1 root).

`KERNEL_VA_BASE` is `0xffffff8000000000`, the bottom of the top 39-bit
half. Every kernel pointer to RAM or MMIO is `physical address +
KERNEL_VA_BASE` (`phys_to_virt` / `virt_to_phys` in `plat/qemu-virt/board.h`).

## Boot

`arch/aarch64/boot.S` starts at the physical load address with the MMU off.
Firmware passes a DTB pointer in `x0`. The boot stack is 64 KiB of `.bss`
ending at `stack_top`.

`Mmu::init` (`plat/qemu-virt/mmu.cc`) fills one L1 table and installs it in
both `TTBR0` and `TTBR1`, so the same blocks are reachable at the physical
address and at `KERNEL_VA_BASE + PA`. `mmu_jump_higher_half` adds
`KERNEL_VA_BASE` to `PC`, `SP`, and `LR`. After the command line is read,
`mmu_drop_identity` points `TTBR0` at an empty L1 (`mmu_empty_user_l1`).
From then on the low half is only what a process maps, and the kernel
keeps running from `TTBR1`.

The default profile leaves that kernel L1 in place:

| L1 index | Physical range | Attribute |
| --- | --- | --- |
| 0 | `0x00000000`–`0x3fffffff` (1 GiB) | Device, EL1 only, no execute |
| 1 … | `0x40000000` upward, in 1 GiB blocks, through `BOARD_RAM_MAP_MAX` | Normal write-back, EL0 cannot execute |

When `kernel_safety` is on, boot splits the kernel image to 4 KiB leaves
before secondary CPUs start: text is read-execute, rodata is read-only
and non-executable, and writable RAM is read-write and non-executable.
`SCTLR_EL1.WXN` is then set. The shared zero page is read-only and
non-executable. User frames come from a 2 MiB-aligned pool that stays
absent from the direct map except while a copy pin is held.

`BOARD_RAM_MAP_MAX` is 511 GiB. That is the ceiling of the early map, not
the amount of RAM the machine has.

## Physical RAM

On QEMU `virt`, RAM starts at `BOARD_RAM_BASE_PHYS` (`0x40000000`).
`PhysMem::init` (`kernel/mm/physmem.cc`) picks the usable range in this order:

1. The FDT `memory` node that covers `0x40000000`. If `x0` was 0, the
   fallback DTB is at `0x4c000000`, the first byte past the kernel link
   window. The U-Boot staged ELF is at `0x43000000`.
2. Otherwise `daveos.ram_mb=` on the kernel command line, still based at
   `0x40000000`.
3. Otherwise 512 MiB (`BOARD_RAM_SIZE`).

The chosen range is clamped to `[0x40000000, 0x40000000 + 511 GiB)`.
`Pmm` only hands out frames inside that range.

MMIO the kernel uses, all reached as `KERNEL_VA_BASE + PA` through the
device block:

| Device | Physical |
| --- | --- |
| GIC distributor | `0x08000000` |
| GIC CPU interface | `0x08010000` |
| GIC redistributor (CPU0) | `0x080a0000` |
| UART0 | `0x09000000` |
| virtio-mmio (32 slots of `0x200`) | `0x0a000000` |

## Kernel virtual layout

The kernel is linked at `KERNEL_VA_BASE + 0x40000000`
(`0xffffff8040000000`). `tools/elf_phys_load.py` rewrites `p_paddr` and
`e_entry` so QEMU `-kernel` loads the image at physical `0x40000000`.
The linker `MEMORY` length (`0x0c000000`, 192 MiB) is only the window the
image and `.bss` are allowed to occupy. It is not the RAM size. The
bootargs DTB is loaded at the first byte past this window.

| Virtual | What |
| --- | --- |
| `0xffffff8000000000` | 1 GiB device window (UART, GIC, virtio-mmio) |
| `0xffffff8040000000` | Kernel `.text`, `.rodata`, `.data`, `.bss` |
| inside `.bss` | 64 KiB boot stack |
| inside `.bss` | `__davecc_guest_heap_storage`, 64 MiB |
| `_end`, page-aligned | `Pmm` refcount table, then the free-frame list |
| up through `PhysMem::end_phys()` | remaining RAM, still mapped by the 1 GiB blocks |

Kernel text, the heap, page tables, and free frames are all ordinary RAM
inside that normal window. Kernel modules (`.ko`, ET_DYN, at most 4 MiB)
are copied into a page-aligned `malloc` buffer in the same heap and
executed there. The normal blocks are privileged-executable; the device
block is not.

### Kernel heap

`kernel/mm/heap.cc` replaces DaveCC's small guest arena with a fixed 64 MiB
array in `.bss`. `malloc` / `free` / `realloc` take the interrupt lock and
call DaveCC's `Malloc` / `Free` / `Realloc` on that array. The kernel does
not grow this heap with `sbrk`, and it does not allocate kernel objects
from `Pmm` except page tables, kernel stacks, user frames, and the
shared-memory pages described below.

Each thread kernel stack is `THREAD_KSTACK_SIZE` (64 KiB) of physically
contiguous frames from `Pmm`, plus one leading frame that `DirectMap::hide`
removes from the kernel map. The stack pointer starts at the top of the
64 KiB. A store into the hidden page faults. The boot stack and every
static kernel thread use the same shape.

## Frame allocator

`Pmm` (`kernel/mm/pmm.cc`) is the only allocator of 4 KiB frames.

At `Pmm::init`, everything from the page after `_end` to
`PhysMem::end_phys()` is RAM, except a refcount table carved off the
front. The table is one `uint16_t` per frame in the whole RAM range
(including the frames the kernel image already occupies). Those image
frames are never put on the free list; their refcount stays 0.

Linking every remaining frame onto the free list walks all of physical
memory, which dominated boot on a 4 GiB machine. Init therefore marks
those frames unreleased and links only the first 256 MiB. That is enough
to bring the kernel up and start AdAstra. Allocations pull more frames
on demand, and a background thread finishes the rest after the scheduler
starts. Unreleased frames count as free in `free_count` and in `/proc`.

Free frames are an intrusive singly-linked stack. The first word of a free
page holds the kernel virtual address of the next free page. `alloc` pops
one page, sets its refcount to 1, and zeroes it. `free` requires refcount
1 (page tables and other exclusive frames). `ref` / `unref` adjust the
count; `unref` returns the frame to the free list at 0. Alloc and free
run with interrupts masked.

One frame is allocated at init and kept with a permanent extra reference:
the shared zero page. Anonymous mappings point at it until something
writes. `break_cow` will not upgrade that page in place, even if it is
the only reference it can see, because the pin makes `refcount == 1`
possible while every other anonymous mapping still aliases it.

`alloc_contiguous(n)` is for objects that must be one kernel virtual run
(Subspace control blocks). `n` is at most 16. It pulls up to 256 frames
off the free list, sorts them by physical address, and keeps the first
run of `n` adjacent frames. The rest go back. If no run is found, the
call fails and every sampled frame is freed again.

`/proc` reports `Pmm::total_count` and `Pmm::free_count` as the physical
page counts behind `sysconf`.

## User address space

Each process owns an `AddrSpace`: one L0 root and the L1/L2/L3 tables
created as mappings are added. `AddrSpace::create` does not clone the
kernel map. On a context switch, `activate` writes the L0's physical
address to `TTBR0` and invalidates the EL1 TLB. With no user process,
`TTBR0` is the empty L0 again.

`USER_VA_MIN` is `0x10000` (the same floor Linux uses for `mmap_min_addr`).
`USER_VA_MAX` / `USER_STACK_TOP` is `1<<48` (TASK_SIZE). Addresses outside
`[USER_VA_MIN, USER_VA_MAX)` are rejected by `UAccess` and by `mprotect`.

```
0x0000000000000000  null
0x0000000000010000  USER_VA_MIN. ET_EXEC may place PT_LOAD here.
0x0000000000400000  Linux static non-PIE link address (link_linux.ld)
0x0000000080000000  USER_CODE_BASE. DaveOS ET_EXEC text.
                    link_dyn.ld: RX 0x80000000–0x84000000 (64 MiB),
                                 RW 0x84000000–0x88000000 (64 MiB)
0x0000000088000000  USER_ELF_END / USER_SIGTRAMP_BASE
0x0000000088001000  USER_THREAD_TRAMP_BASE  (one RX page)
0x0000000088002000  USER_AUX_PHDR_BASE      (one RW page, AT_PHDR)
0x0000000088003000  USER_VVAR_BASE          (one RO page, shared vvar)
0x0000000088004000  USER_VDSO_BASE          (vDSO ELF, RX, AT_SYSINFO_EHDR)
0x0000000088010000  USER_HEAP_BASE          brk grows up from here
0x0000000090000000  USER_DSO_BASE           preferred DynLoad / ld-daveos start
0x00000000a0000000  USER_MMAP_BASE          preferred anon mmap / worker stacks
…                   free holes below the stack (no separate windows)
0x0000ffffffff800000  USER_STACK_LIMIT (TASK_SIZE − 8 MiB)
0x0001000000000000  USER_STACK_TOP / USER_VA_MAX (exclusive; initial SP)
```

The fixed helper pages sit at `0x88000000` so an ET_EXEC image can use the
128 MiB below them. `ElfLoader` rejects a `PT_LOAD` segment whose end is
above `USER_ELF_END` or whose start is below `USER_VA_MIN`.

`PT_LOAD` pages are allocated immediately, filled from the file (the tail
past `p_filesz` stays zero), and installed as concrete frames. `PF_W`
wins over `PF_X`: a writable segment is read/write and not executable. An
executable non-writable segment is read/execute. Anything else is
read-only.

The initial user stack is anonymous pages at the top: one page
(`USER_STACK_INIT_PAGES`), or more when the `argc` / `argv` / `envp` /
auxv image needs it, up to the 8 MiB ceiling. That image is packed
against `USER_STACK_TOP`; its layout is in [auxv.md](auxv.md). The VMA
record covers the whole 8 MiB down to `USER_STACK_LIMIT`, so
`/proc/<pid>/maps` shows the reservation before those pages exist.
Further stack pages appear on a fault, one page at a time, and only
while the fault address is inside `[USER_STACK_LIMIT, USER_STACK_TOP)`.
A fault at or below the limit is fatal.

`brk` starts at `USER_HEAP_BASE` and grows until it would overlap another
mapping or reach `USER_STACK_LIMIT`. Growth maps anonymous pages from the
old page-aligned break to the new one; shrinking unmaps that range.
`brk(0)` returns the current break. Anonymous `mmap`, DynLoad, and
worker stacks search free holes in `[USER_VA_MIN, USER_STACK_LIMIT)`,
preferring to bump from `USER_MMAP_BASE` / `USER_DSO_BASE`.

## Page-table permissions

User leaves are 4 KiB pages, normal memory, inner shareable,
access flag set. EL0 permission is the `AP` field plus execute-never:

| `flags` | EL0 | Notes |
| --- | --- | --- |
| `VMM_PAGE_RX_EL0` | read, execute | user code, vDSO, thread trampoline |
| `VMM_PAGE_RW_EL0` | read/write, no execute | data, heap, stack, anonymous mmap |
| `VMM_PAGE_R_EL0` | read, no execute | vvar, read-only segments |
| `VMM_PAGE_NONE_EL0` | no access | `PROT_NONE`; the PTE stays valid |

Four bits in the descriptor's ignored field are software state. The portable
VMM sees them as `Pgtable::Leaf` flags (`kernel/mm/pgtable.h`); the AArch64
encoding lives in `arch/aarch64/pgtable.cc`:

| Bit | Name | Meaning |
| --- | --- | --- |
| 55 | COW (`Leaf::cow`) | This PTE aliases a frame another mapping also owns |
| 56 | WANT_RW (`Leaf::want_rw`) | The mapping wants write; the hardware PTE is read-only until the write fault |
| 57 | SHARED (`Leaf::shared`) | `MAP_SHARED`. Fork does not copy-on-write it |
| 58 | LOCKED (`Leaf::locked`) | `mlock`. No demand fault, no later COW |

`COW` is cleared whenever `SHARED` or `LOCKED` is set. A COW page is
installed read-only even when the requested flags are read/write.

An `AddrSpace` also keeps a linked list of `VmArea` records (start, end,
protection, shared). Adjacent records with the same protection and shared
bit merge. The list is what `/proc/<pid>/maps` walks. It can cover pages
that have no PTE yet (the growable stack). Unmapping a range drops both
the PTEs and the VMA coverage.

## Anonymous memory, COW, and fork

`map_anon` is the path for `brk`, anonymous `mmap`, the initial stack, and
stack growth.

* Read-only or `PROT_NONE`: every page points at the shared zero page, and
  that page's refcount is bumped once per PTE.
* Read/write: same zero page, but the PTE is `COW | WANT_RW` and hardware
  read-only.
* `locked` and read/write: a fresh zeroed frame, marked `LOCKED`, already
  writable. This is the `mlockall(MCL_FUTURE)` path.

The first write to a COW page takes the data abort. `handle_fault` calls
`break_cow_pte`:

* If the frame's refcount is 1 and it is not the shared zero page, the PTE
  is rewritten read/write in place and the COW bits are cleared.
* Otherwise a new frame is allocated, the old page is copied, the PTE is
  pointed at the new frame, and the old frame is `unref`'d.

A read or execute fault on an already-mapped page is fatal. So is a write
fault on a locked page, or any fault when the process has turned the
demand paths off.

`clone_from` is what `fork` uses. It walks every user PTE:

* `LOCKED` pages are copied immediately. The parent PTE is left writable
  and private.
* `SHARED` pages are installed in the child with the same permissions and
  another reference. Both sides stay writable.
* Every other writable page (including a page that is already COW) is
  made COW in both parent and child. The parent PTE is write-protected in
  place, so the next write on either side copies.

Read-only pages, including text and the vDSO, are shared without becoming
writable. Destroying an address space walks the tables, `unref`s every
frame, and `free`s the table pages themselves (those were exclusive).

## Faults and locking

EL0 data and instruction aborts call `AddrSpace::handle_fault` with the
process's `VmPolicy`:

* `allow_stack_grow` — unmapped fault inside the stack window maps one
  anonymous page. After `mlockall(MCL_CURRENT)` this is false.
* `allow_cow` — write fault on a COW PTE breaks the share. Also cleared by
  `mlockall(MCL_CURRENT)`.
* `lock_future` — new anonymous pages from `brk`, `mmap`, and stack growth
  are populated and locked.

`mlock` faults in the range (growing stack pages if they fall in the
window), breaks COW so the frame is private, sets `LOCKED`, and charges
`RLIMIT_MEMLOCK`. `munlock` clears the bit. `mlockall(MCL_CURRENT)` locks
every mapped user page and then commits the stack down to
`RLIMIT_STACK` (or the full 8 MiB if that limit is unlimited).
`MCL_FUTURE` only sets `lock_future_`. `munlockall` clears the lock bits,
the future flag, and re-enables stack growth and COW.

`UAccess` never trusts the live `TTBR0`. It walks the target process's
tables, turns the PTE physical address back into a kernel virtual
address, and copies there. A kernel write into a COW user page calls
`make_writable` first, so the kernel does not dirty the shared zero page
or another process's frame. User addresses must sit in
`[USER_VA_MIN, USER_VA_MAX)`. When `kernel_safety` is on, a `PageUse::User`
frame is absent from that map until `FramePin` installs a temporary
leaf for the copy.

## mmap

`Process::mmap` (`kernel/proc/process.cc`) implements the Linux-shaped
`mmap` syscall. `len` is rounded up to a page. Protection is
`PROT_READ` / `PROT_WRITE` / `PROT_EXEC`, and `prot == 0` is `PROT_NONE`.
The default profile still installs `VMM_PAGE_RWX_EL0` when write and
execute are both requested. The safety overlay refuses
`PROT_WRITE|PROT_EXEC` and `PF_W|PF_X`: a writable ELF segment is
installed non-executable, matching `flags_for_phdr`.

Where the mapping lands:

* `MAP_FIXED` requires a page-aligned address in
  `[USER_VA_MIN, USER_STACK_LIMIT)`. The range is unmapped first, then
  replaced.
* `MAP_FIXED_NOREPLACE` uses the same range and fails with `EEXIST` if
  any page is already mapped.
* A page-aligned hint in that range is used when the whole range is free.
* Otherwise `AddrSpace::find_hole` searches from `mmap_next` (which starts
  at `USER_MMAP_BASE`) toward the stack, and advances `mmap_next` on
  success.

Three kinds of mapping:

**Anonymous** (`MAP_ANONYMOUS`). `map_anon`, as above. `MAP_SHARED` versus
`MAP_PRIVATE` is not consulted; anonymous memory is private and COW.
`MAP_FIXED` is how a loader can place a library at a chosen address.
Ordinary allocations come from the free-hole search.

**Shared file** (`MAP_SHARED`, not anonymous). The fd must be a regular
vnode, `offset` must be page-aligned, and the vnode must be tmpfs or
ramfs (`fs_id == 0`). A davefs file is rejected. The vnode is converted
to page-backed storage (`ensure_shm_pages`) covering `offset + len`, then
each file page is mapped into the user range with `VMM_MARK_SHARED` and
an extra reference. Those pages are not copied on fork and not copied on
write. Two processes that map the same tmpfs file see each other's
stores, and `read` / `write` on the vnode go to the same frames.

**Private file** (`MAP_PRIVATE`, not anonymous). `mmap` records the vnode
and offset and installs no frames. The first fault of a page allocates a
private frame and copies that page from davefs (`read_kernel`), from the
vnode's shm pages if it has already been shared, or from the vnode's heap
buffer. The tail of a partial last page is zero. `MAP_POPULATE` and
`mlockall(MCL_FUTURE)` fill the range at `mmap`. A later
`POSIX_MADV_DONTNEED` drops the private copy so the next fault reads the
file again. Fork COWs pages that were already faulted and leaves the rest
to fault from the file. Writes never go back to the file.

Writable private `mmap` and `brk` add their full length to `Committed_AS`.
`CommitLimit` is the RAM size (`/proc/meminfo`); there is no swap. Past
that limit `mmap` and `brk` return `ENOMEM`. `MAP_NORESERVE` is not
charged, and neither is a read-only mapping until `mprotect` adds write.
Shared maps, the loaded image, and the stack window are not charged.

`munmap` unlocks, drops the VMA, and unmaps. Unmapping a shared page
drops the user reference; the vnode still holds one, so the file contents
remain. `mprotect` changes EL0 permissions on an existing range. If the
page is still the zero page or has more than one reference, and it is not
`MAP_SHARED`, `mprotect` copies it first. Leaving a shared zero page
installed as a concrete writable PTE would let one process dirty every
future anonymous mapping.

`mincore` reports one byte per page. A private resident frame counts as
resident; an untouched shared zero page or an unfaulted private file page
does not. An unaligned start returns `EINVAL`, and a hole returns `ENOMEM`.

`THREAD_CREATE` uses a caller-provided stack or maps the requested stack
and guard in the mmap window. The default stack is `USER_THREAD_STACK_SIZE`
(256 KiB). The thread enters at `USER_THREAD_TRAMP_BASE`. TLS is a separate
mapping; `TPIDR_EL0` points at the TCB. `THREAD_GETATTR` reports the usable
stack base and size, guard size and detach state to `pthread_getattr_np`.
The usable range excludes the guard and TLS, even when `/proc/<pid>/maps`
coalesces adjacent writable regions. Only kernel-allocated stacks are
unmapped on thread teardown.

## Shared memory

POSIX shared memory is a tmpfs file plus `MAP_SHARED`.

`Vfs::init` mounts a tmpfs on `/dev/shm` (a ramfs vnode tree, `fs_id` 0,
not the block-backed root). `shm_open` turns a name into `/dev/shm/<name>`
— one path component, an optional leading slash — and opens that file.
`shm_unlink` unlinks it. The creator sizes it with `ftruncate`. The first
time the file needs page backing, `Vnode::ensure_shm_pages` allocates one
frame per page, copies any previous heap-buffer contents into them, and
drops the heap buffer. A vnode holds at most `VFS_REG_MAX` (16 MiB).

Until something asks for shared pages, a small tmpfs file lives in a
`malloc` buffer that doubles from 64 bytes. `MAP_SHARED`, `shm_create`,
and a resize that follows page backing are what move it onto frames.

Subspace uses the same files, created directly by `shm_create` under
`/dev/shm/`. The session control block and each channel control block are
`alloc_contiguous` so `ChannelView` can treat the object as one kernel
pointer (`shm_kptr` checks that the frames are adjacent in kernel virtual
memory, which they are because contiguous physical frames are contiguous
in the `TTBR1` direct map). Buffer and prefix objects are ordinary
per-page shm. Userspace maps these files with `mmap(MAP_SHARED)` and sees
the same frames the kernel updates.

Fork of a `MAP_SHARED` range adds a reference and leaves both PTEs
writable. The last `unref` — the last user mapping and the vnode
destructor — returns the frames to `Pmm`.

## What each allocator is for

| Need | Where it comes from |
| --- | --- |
| Kernel objects, thread stacks, `.ko` images | 64 MiB `.bss` heap (`malloc`) |
| User anonymous pages, ELF pages, page tables, shm frames | `Pmm`, refcounted |
| A run of adjacent frames (≤ 16) | `Pmm::alloc_contiguous` |
| Process heap (`sbrk` / `brk`) | anonymous pages, `0x88010000` upward |
| `mmap(NULL, …)`, thread stacks, TLS | bump allocator from `0xa0000000` |
| `dlopen` of an ET_DYN | bump allocator from `0x90000000` (`dso_next`) |
| Shared bytes between processes | tmpfs vnode frames, mapped `MAP_SHARED` |
