# Service payload copies

Counts are CPU transfers of a payload byte on a successful operation in the
service build. They exclude DMA, cache maintenance, zeroing, protocol headers,
checksums and retries. A wrap or a row split is still one pass over that byte.
Counts for adjacent layers add; a cache hit can skip an entire layer.

## Service boundary

`ServiceEndpoint::start` → `PrivateChannel::publish` copies a user or kernel
payload **once** into a request slot. `Endpoint` reads it there until the next
request; it must not keep a view for async work. `reply_data` fills a publisher
slot, then `ServiceEndpoint::copy_payload` copies **once** to the caller or its
kernel buffer. Count any copy *into* the reply separately. The optional pipe
transport adds a request read into `pipe_in_`; replies from `pipe_out_` to
user memory go through kernel scratch (two passes instead of one). A reply to
a kernel buffer is still one copy. Direct NIC channels are separate from RPC.

## Networking

- **Direct RX:** `virtionetd` and `genetd` copy a completed DMA frame to a
  peer slot before reposting the descriptor. `NetPeer::receive` copies it to
  `Network::drain` scratch before releasing the message: **two** to the parser.
  The old kernel `drain_rx()` in TODO 353 is gone. A held slot prevents normal
  recycling, not writes via the publisher mapping or DMA between validation
  and use. Parse the private snapshot; never keep a pointer after `input`.
- **Wi-Fi:** for eligible SDPCM frames, SDIO fills the tail in a pinned
  publisher lease; only the Ethernet prefix from the first 64-byte block is
  copied into the slot after DMA. That tail needs **one** CPU copy to the
  parser. Ordinary READ53 uses kernel scratch → `wifid` → slot → snapshot
  (**three** from scratch). `SdioBus::cmd53_xfer` adds **one** pass between
  scratch and its DMA buffer on ordinary block DMA, or for unaligned PIO
  padding. A failed transfer with uncertain completion must not recycle the
  lease. See [Wi-Fi handoff](../WIFI_HANDOFF.md).
- **Direct TX:** starting at an encoded TCP segment or owned UDP datagram,
  copy each fragment into the publisher slot and then into a free virtio or
  GENET TX buffer (**two**). Previously IP staged the payload in a complete
  stack frame first (**three**). Wi-Fi instead takes the slot into `wifid`
  scratch, adds SDPCM/BDC in `WlanDevice::transmit`, then copies to the
  kernel WRITE53 buffer (**four** from the segment through that buffer,
  **five** including the ordinary block DMA staging above).
  The device can hold TX descriptors past peer release.
- **Built-in NIC bridge:** `service_transport.cc` RX copies from IRQ context
  into a bounded queue, then into a cookie-tagged channel (**two**).
  `Network::builtin` borrows the kernel-produced bytes synchronously. TX
  copies into the tagged slot then into kernel scratch before `transmit`
  (**two**, excluding device-specific staging). Loopback takes **one** copy
  into the bounded local queue to avoid transport reentry. Each matching
  AF_PACKET socket adds **one** owned copy per observation, including TX
  after successful publication; capture must not read a released lease.
- **Socket TX before IP:** TCP `write` copies to the request, retransmit
  buffer and `tcp_wire::encode` segment (**three** before IP, with encoding
  repeated on retransmit). UDP `write` copies to kernel scratch, request and
  `Network::Pending` (**three**); `sendto_kbuf` starts at the kernel buffer.
  Pending bytes survive request reuse while resolving a neighbor; cancellation
  discards the job. No borrowed frame or slot survives a generation change.
- **Socket RX after IP:** unfragmented TCP/UDP payload goes into the socket
  ring/inbox, a reply slot, then the application (**three**). A fragmented
  datagram additionally needs a copy into reassembly storage. Do not dequeue
  on a failed `NET_DELIVER`: the application may retry. Capture queues
  similarly outlive the triggering frame.

### Reproduce the TX comparison

Build `//:kernel //:rootfs_img //user/services:udp_test //user/services:wifi_rx_test`
with services enabled, then run `python3 tools/test_peer_copies.py`. One guest
process drives both ends of real NET/NETNIC channels. It alternates 2,048-frame
batches across two NET generations. Each path sends 65,536 synthetic 1,514-byte
frames with 34-, 54- or 62-byte headers. Both include the same wake, receive
and exact byte comparisons. The baseline appends the segment with the original
`FrameBuf::copy` loop, then publishes a contiguous frame. The split path sends
the two spans directly. Counts sum the lengths passed to these copies; they
are not hardware memory-traffic counters.

Across five QEMU/HVF boots, staged → split was **294,387,736 → 198,443,008
bytes** per run (32.6% fewer), **16,022 → 10,681 CPU ns/frame** and
**61,945 → 92,605 frames/s** (medians). CPU time is tick-accounted. The
timing gain includes removing the byte-wise append: a separate trial using
optimized `memcpy` for staging showed no consistent speedup from splitting
alone. This measures the peer path, not full-stack throughput or Pi hardware.

## Storage

- **VirtIO block:** from `BlockDevice` to `virtioblkd` DMA, write via request
  slot → DMA or read via DMA → reply slot → kernel destination (**two** each).
  `BlockOpenDevice` adds **one** copy between its temporary and the caller
  (including `ext4d::Image`'s private volume fd); partial-sector writes may
  also read the previous sector. The DMA buffer belongs to the device until
  completion, not to the RPC caller.
- **ext4:** for a user-buffer `read_chunks`, from `ext4d`'s `read_kernel`
  result vector → reply → kernel bounce → caller (**three**). `write_chunks`
  goes caller → bounce → request (**two**) before `write_kernel`. Kernel
  buffers omit the user bounce pass. This avoids faults through the same
  filesystem while the endpoint is locked or replying. These are RPC costs,
  not a fixed disk-to-app total: `Ext4Fs` may copy cached blocks into the
  result, populate cache entries, journal writes or issue backing I/O. A
  vnode page-cache hit need not call the service at all.
- **USB storage:** **nine** passes in either direction. Write: `UsbDisk` →
  block request slot → `usbstoraged` wire snapshot → bulk message → class
  peer slot → `usbd` request → controller command → controller peer slot →
  `xhcid` message → DMA bounce. Read reverses this path through the reply
  slots. Add the same block-open pass for raw userspace I/O. Counts exclude
  the separate BOT command and status packets. Each reader snapshots its
  writable slot and releases it before waiting. Only `xhcid` has DMA grants;
  peer buffers never enter the requester domain. Storage can die without
  revoking the controller or keyboard. Sharing an immutable payload lease
  across the bus would reduce copies but needs independent lifetime fencing.

## Display and audio

- **Framebuffer:** contiguous writes/blits → request → `ramfbd` pixel
  shadow → scanout (**three** with scanout, **two** without). Strided
  multi-row input adds **one** packing pass to strip padding and clipped
  pixels. Upload can span unchanged bytes between rows. Fill generates the
  pixels in place; readback copies shadow → reply → caller (**two**). The
  shadow supports readback/repaint; the kernel retains the QEMU surface or
  validates Pi firmware pitch and bounds independently of driver lifetime.
- **VirtIO sound:** PCM write → request → `virtiosndd` DMA period (**two**).
  The service may release the request while playback owns the period; it
  must wait for completion or reset before reuse. Pi HDMI PCM is a separate
  kernel path: one `copyin` to scratch, sample accumulation and packing into
  DMA words (or PIO), not a service RPC.
