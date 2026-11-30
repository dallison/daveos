# Firmware blobs

## `u-boot-qemu-aarch64.bin`

Prebuilt U-Boot for QEMU `virt` aarch64 (`-bios`). GPL-2.0 (U-Boot);
source and build scripts live in https://github.com/dallison/daveos-uboot
(tag/commit recorded in `u-boot-qemu-aarch64.build-info.txt` when present).

DaveOS itself remains Apache-2.0; this binary is redistributed under U-Boot's
license. Rebuild from the sibling checkout:

```bash
../daveos-uboot/scripts/build-qemu-aarch64.sh
./firmware/sync_uboot.sh
```

Launchers stage `kernel.elf` at physical `0x43000000` (`force-raw`); U-Boot
runs `bootelf -p` to relocate PT_LOAD to `p_paddr` and jump after
`cleanup_before_linux()`. Bootargs DTB stays at `0x47e00000`.
