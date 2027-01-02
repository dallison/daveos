"""Compiler flags for programs that use the Subspace client."""

SUBSPACE_COPTS = [
    "-dynamic",
    "-fPIC",
    "-fno-exceptions",
    "-O2",
    "-Iuser/lib/subspace",
    "-Ikernel",
    "-Ikernel/abi",
    "-Ikernel/sched",
    "-Ikernel/subspace",
    "-DSUBSPACE_MAX_CHANNELS=1024",
    "-DSUBSPACE_MAX_SLOT_OWNERS=1024",
    "-DSUBSPACE_MAX_BUFFERS=341",
    "-DSUBSPACE_MAX_VCHAN_ID=1023",
    "-Iproto/phaser_fs",
    "-Iexternal/phaser+",
    "-Iexternal/cpp_toolbelt+",
    "-I$(GENDIR)",
    "-I$(BINDIR)",
]
