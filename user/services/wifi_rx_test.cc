/* QEMU: real NETNIC:1 and NET channels; only the SDIO transfer is simulated. */
#include "net/net_addr.h"
#include "net_peer.h"
#include "net_service.h"
#include "nic_hw.h"
#include "wifi_rx.h"

#include <stdio.h>
#include <time.h>

namespace {
using namespace daveos::service;
using wifi::Rx;

#define CHECK(expr) do { if (!(expr)) { \
  fprintf(stderr, "wifi_rx_test:%d: %s\n", __LINE__, #expr); _exit(1); \
} } while (0)

struct Publisher : netd::NetPeer {
  SubspacePublisherBufferLease current{};
  SubspacePublisherBufferLease acquire() {
    current = NetPeer::acquire();
    return current;
  }
};

uint64_t nanos(clockid_t clock) {
  timespec ts{};
  CHECK(clock_gettime(clock, &ts) == 0);
  return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

struct Sample {
  unsigned frames = 0, copied = 0;
  uint64_t cpu = 0, elapsed = 0;

  void report(const char* mode) const {
    printf("PEER-TX %s frames=%u copied=%u cpu_ns=%llu wall_ns=%llu\n",
           mode, frames, copied, static_cast<unsigned long long>(cpu),
           static_cast<unsigned long long>(elapsed));
  }
};

// Same publisher, receiver, wake and byte checks in both runs. The old IP
// path built the header in a full-size frame and appended the payload there.
void check_tx(netd::NetPeer& stack, netd::NetPeer& nic, bool staged, Sample& sample,
              bool bench) {
  uint8_t frame[1514]{}, data[1480], out[DAVEOS_NIC_SLOT_SIZE];
  for (size_t j = 0; j < sizeof(data); ++j) data[j] = j ^ (j >> 8);
  size_t n = 0;
  CHECK(!stack.send({{frame, 13}, data}));
  CHECK(!stack.send({frame, data}));
  auto lease = stack.acquire();
  CHECK(lease.buffer && !stack.publish(lease, 13));
  CHECK(!nic.receive(out, n));

  const unsigned rounds = bench ? 2048 : 192;
  unsigned copied = 0;
  const auto start = nanos(CLOCK_MONOTONIC);
  const auto cpu = nanos(CLOCK_PROCESS_CPUTIME_ID);
  for (unsigned i = sample.frames; i < sample.frames + rounds; ++i) {
    const size_t head = i % 3 == 0 ? 34 : i % 3 == 1 ? 54 : 62;
    const size_t len = bench ? sizeof(frame) : head + (i * 79 % (sizeof(frame) - head + 1));
    memset(frame, 0, head);
    frame[0] = i;
    frame[1] = i >> 8;
    frame[12] = head == 34 ? 0x08 : 0x86;
    frame[13] = head == 34 ? 0x00 : 0xdd;
    frame[head - 1] = i + 1;
    data[0] = i + 2;
    if (staged) {
      // Use the same bounded, byte-wise append as the original IP engines,
      // not a synthetic libc memcpy in place of that operation.
      FrameBuf b{frame};
      b.copy(head, {data, len - head});
      CHECK(b.ok());
      copied += len - head;
      CHECK(stack.send(frame, len));
    } else {
      CHECK(stack.send({{frame, head}, {data, len - head}}));
    }
    CHECK(nic.receive(out, n) && n == len);
    copied += len + n;  // Publication and the NIC's private TX buffer.
    CHECK(!memcmp(out, frame, head) && !memcmp(out + head, data, len - head));
  }
  sample.cpu += nanos(CLOCK_PROCESS_CPUTIME_ID) - cpu;
  sample.elapsed += nanos(CLOCK_MONOTONIC) - start;
  sample.frames += rounds;
  sample.copied += copied;
}

void check_frames(Publisher& tx, netd::NetPeer& rx) {
  uint8_t frame[2048]{};
  uint8_t out[2048]{};
  size_t n = 0;
  frame[5] = 2;
  frame[7] = 12;
  frame[12] = 0x20;
  auto unexpected = [](const DaveosSdio&) -> long { CHECK(false); return 0; };
  CHECK(wifi::receive(tx, frame, 256, unexpected) == Rx::Scratch);
  frame[5] = 0;  // Control channel.
  CHECK(wifi::receive(tx, frame, 512, unexpected) == Rx::Scratch);
  frame[5] = 2;
  frame[7] = 255;
  CHECK(wifi::receive(tx, frame, 512, unexpected) == Rx::Scratch);
  frame[7] = 12;
  frame[15] = 255;  // BDC options do not fit in the first block.
  CHECK(wifi::receive(tx, frame, 512, unexpected) == Rx::Scratch);
  frame[15] = 0;
  frame[28] = 0x88;
  frame[29] = 0x8e;
  CHECK(wifi::receive(tx, frame, 512, unexpected) == Rx::Scratch);
  frame[28] = 8;
  CHECK(wifi::receive(tx, frame, 2049, unexpected) == Rx::Scratch);

  auto held = tx.acquire();
  CHECK(held.buffer);
  CHECK(wifi::receive(tx, frame, 512, unexpected) == Rx::Scratch);
  tx.release(held);
  CHECK(!tx.publish(held, 100));  // Released lease cannot become a frame.
  auto refused = wifi::receive(tx, frame, 512, [](const DaveosSdio&) { return -EAGAIN; });
  CHECK(refused == Rx::Scratch && wifi::needs_scratch(refused));
  auto aborted = wifi::receive(tx, frame, 512, [](const DaveosSdio&) { return -EFAULT; });
  CHECK(aborted == Rx::Dropped && !wifi::needs_scratch(aborted));
  CHECK(!rx.receive(out, n));

  // Exercise slot reuse, BDC options, first/last partial cache lines and
  // unpadded publication after a block-rounded transfer.
  for (unsigned i = 0; i < 130; ++i) {
    frame[15] = i % 9;
    const unsigned eth = 16 + frame[15] * 4;
    const unsigned length = 257 + (i * 79 % 1792);
    for (unsigned j = eth; j < sizeof(frame); ++j) frame[j] = i + j;
    frame[eth + 12] = 8;
    auto dma = [&](const DaveosSdio& io) {
      CHECK(io.op == DAVEOS_SDIO_RX_LEASE && io.data == 0);
      CHECK(io.net_generation == rx.net_generation());
      CHECK(io.slot == static_cast<uint32_t>(tx.current.slot_id));
      CHECK(io.offset == 64 - eth && io.len == ((length + 63) & ~63u) - 64);
      CHECK(io.offset + io.len <= tx.current.buffer_size);
      auto* dst = static_cast<uint8_t*>(tx.current.buffer);
      CHECK((reinterpret_cast<uintptr_t>(dst) & 63u) == 0);
      memset(dst, 0, 64);  // Discard any prefix written before the DMA.
      memcpy(dst + io.offset, frame + 64, io.len);
      return 0;
    };
    CHECK(wifi::receive(tx, frame, length, dma) == Rx::Consumed);
    CHECK(rx.receive(out, n));
    CHECK(n == length - eth && !memcmp(out, frame + eth, n));
  }
  // A poisoned transfer must not return the slot to the publisher.
  frame[15] = 0;
  frame[28] = 8;
  CHECK(wifi::receive(tx, frame, 512, [](const DaveosSdio&) { return -EIO; })
        == Rx::Fatal);
  CHECK(!tx.acquire().buffer && !rx.receive(out, n));
}
}  // namespace

int main(int argc, char** argv) {
  const bool bench = argc == 2 && !strcmp(argv[1], "--bench");
  const int nic_binding = bind(DAVEOS_NETNIC_BIND(1));
  const int net_binding = bind(DAVEOS_SERVICE_CLASS_NET);
  CHECK(nic_binding >= 0 && net_binding >= 0);
  Endpoint driver(make_endpoint(nic_binding));
  CHECK(driver.ok() && driver.instance() == 1);
  const uint8_t mac[] = {2, 3, 4, 5, 6, 7};
  DaveosSdio probe{};
  probe.op = DAVEOS_SDIO_PROBE;
  CHECK(!nic::ioctl_cmd(driver.fd(), DAVEOS_SERVICE_IOC_SDIO, &probe));
  CHECK(!nic::announce(driver.fd(), DAVEOS_NIC_KIND_CYW43455, "wlan0", mac));
  CHECK(nic::announce(driver.fd(), DAVEOS_NIC_KIND_VIRTIO, "testnic", mac));
  Publisher tx;
  uint64_t previous = 0;
  for (int i = 0; i < 2; ++i) {
    Endpoint stack(make_endpoint(net_binding));
    CHECK(stack.ok() && nic::ioctl_cmd(stack.fd(), DAVEOS_SERVICE_IOC_NET_START, nullptr));
    CHECK(tx.refresh(driver.fd()) && tx.net_generation() != previous);
    previous = tx.net_generation();
    netd::NetPeer rx;
    CHECK(rx.refresh(stack.fd(), tx.nic_generation()));
    // Interleave short batches to share scheduler noise and warmup.
    Sample staged, split;
    for (int batch = 0; batch < (bench ? 16 : 1); ++batch) {
      for (int j = 0; j < 2; ++j) {
        bool old = (i + batch + j) % 2 == 0;
        check_tx(rx, tx, old, old ? staged : split, bench);
      }
    }
    if (bench) {
      staged.report("staged");
      split.report("split");
    }
    check_frames(tx, rx);
    close(stack.fd());
    CHECK(!tx.refresh(driver.fd()));
  }
  puts("WIFI-RX-PASS");
  return 0;
}
