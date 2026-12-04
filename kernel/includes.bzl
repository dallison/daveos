"""Include paths for the portable kernel sources.

Quoted includes stay `#include "vfs.h"`. Each functional directory is on
the include path so a file in one directory can see a header in another.

Userspace must not take this whole list. `proc/signal.h` would shadow
the libc `<signal.h>` if `-Ikernel/proc` were added to a user compile.
"""

KERNEL_INCLUDE_DIRS = [
    "kernel",
    "kernel/abi",
    "kernel/boot",
    "kernel/mm",
    "kernel/sched",
    "kernel/time",
    "kernel/proc",
    "kernel/fs",
    "kernel/net",
    "kernel/dev",
    "kernel/irq",
    "kernel/mod",
    "kernel/modules",
    "kernel/kern",
    "kernel/subspace",
]

KERNEL_INCLUDE_COPTS = ["-I" + d for d in KERNEL_INCLUDE_DIRS]
