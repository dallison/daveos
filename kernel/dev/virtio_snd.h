#pragma once

/*
 * QEMU virtio-sound playback, published as /dev/pcm0.
 * Probe is a no-op when the virtio-mmio slot is absent (Pi, or QEMU
 * without -device virtio-sound-device).
 */

[[nodiscard]] bool virtio_snd_probe();
[[nodiscard]] bool virtio_snd_register();
void virtio_snd_unregister();
