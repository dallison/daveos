/*
 * Subspace smoke: control plane + unreliable publish/subscribe data plane.
 */
#include "client.h"
#include "subspace.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void say(const char* s) {
  write(1, s, strlen(s));
}

static int count_fds(void) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/fd", getpid());
  DIR* dir = opendir(path);
  if (dir == nullptr) {
    return -1;
  }
  int n = 0;
  while (readdir(dir) != nullptr) {
    n++;
  }
  closedir(dir);
  return n;
}

static bool split_heap_allocate(const SubspaceSplitBufferInfo* info,
                                SubspaceSplitBufferMapping* mapping,
                                void* /*user*/) {
  if (info == nullptr || mapping == nullptr) {
    return false;
  }
  void* p = malloc(static_cast<size_t>(info->allocation_size));
  if (p == nullptr) {
    return false;
  }
  mapping->address = p;
  mapping->size = static_cast<size_t>(info->allocation_size);
  mapping->handle = reinterpret_cast<uintptr_t>(p);
  mapping->fd = -1;
  mapping->private_data = nullptr;
  return true;
}

static bool split_heap_map(const SubspaceSplitBufferInfo* info,
                           SubspaceSplitBufferMapping* mapping,
                           void* /*user*/) {
  if (info == nullptr || mapping == nullptr || info->handle == 0) {
    return false;
  }
  mapping->address = reinterpret_cast<void*>(info->handle);
  mapping->handle = info->handle;
  mapping->size = static_cast<size_t>(info->allocation_size);
  mapping->fd = -1;
  mapping->private_data = nullptr;
  return mapping->address != nullptr;
}

static bool split_heap_free(const SubspaceSplitBufferInfo* /*info*/,
                            const SubspaceSplitBufferMapping* mapping,
                            void* /*user*/) {
  if (mapping != nullptr && mapping->address != nullptr) {
    free(mapping->address);
  }
  return true;
}

int main() {
  say("subspace_demo: begin\n");
  SubspaceClient client{};
  if (!subspace_client_init(&client, "demo")) {
    say("subspace_demo: init failed: ");
    say(client.error);
    say("\n");
    return 1;
  }
  say("subspace_demo: init ok\n");

  SubspacePublisher pub{};
  if (!subspace_create_publisher(&client, "/demo", 8, 256, false, &pub)) {
    say("subspace_demo: create_publisher failed: ");
    say(pub.error);
    say("\n");
    return 2;
  }
  say("subspace_demo: publisher ok\n");

  SubspaceSubscriber sub{};
  if (!subspace_create_subscriber(&client, "/demo", false, &sub)) {
    say("subspace_demo: create_subscriber failed: ");
    say(sub.error);
    say("\n");
    return 3;
  }
  say("subspace_demo: subscriber ok\n");

  char err[SUBSPACE_MAX_ERROR]{};
  int pubs = 0;
  int subs = 0;
  if (!subspace_channel_info(&client, "/demo", &pubs, &subs, err)) {
    say("subspace_demo: channel_info failed: ");
    say(err);
    say("\n");
    return 4;
  }
  if (pubs < 1 || subs < 1) {
    say("subspace_demo: unexpected pub/sub counts\n");
    return 5;
  }
  say("subspace_demo: info ok\n");

  if (!subspace_get_triggers(&client, "/demo", &pub, err)) {
    say("subspace_demo: get_triggers failed: ");
    say(err);
    say("\n");
    return 8;
  }
  if (pub.num_sub_triggers < 1) {
    say("subspace_demo: no subscriber triggers\n");
    return 9;
  }
  /* Each refresh dups every publisher trigger. Those copies must be closed,
   * or a publisher that refreshes per message (dave-terminal) leaks them. */
  const int fds_before = count_fds();
  for (int i = 0; i < 32; i++) {
    if (!subspace_get_triggers(&client, "/demo", &pub, err)) {
      say("subspace_demo: get_triggers failed: ");
      say(err);
      say("\n");
      return 8;
    }
  }
  const int fds_after = count_fds();
  if (fds_before < 0 || fds_after < 0 || fds_after != fds_before) {
    char buf[80];
    snprintf(buf, sizeof(buf),
             "subspace_demo: trigger fd leak %d -> %d\n", fds_before,
             fds_after);
    say(buf);
    return 7;
  }
  if (pub.num_sub_triggers < 1) {
    say("subspace_demo: no subscriber triggers\n");
    return 9;
  }
  say("subspace_demo: triggers ok\n");

  if (!subspace_publisher_map(&pub) || !subspace_subscriber_map(&sub)) {
    say("subspace_demo: map failed: ");
    say(pub.error[0] ? pub.error : sub.error);
    say("\n");
    return 10;
  }
  say("subspace_demo: map ok\n");

  const char* msg = "hello subspace";
  uint64_t ord = subspace_publish(&pub, msg, strlen(msg));
  if (ord == 0) {
    say("subspace_demo: publish failed: ");
    say(pub.error);
    say("\n");
    return 11;
  }
  say("subspace_demo: publish ok\n");

  char buf[64]{};
  size_t n = subspace_read(&sub, buf, sizeof(buf) - 1, true);
  if (n != strlen(msg) || strcmp(buf, msg) != 0) {
    say("subspace_demo: read mismatch: ");
    say(sub.error);
    say("\n");
    return 12;
  }
  say("subspace_demo: read ok\n");

  /* Fill the ring; upstream unreliable reuses oldest unreferenced slots
   * rather than failing when every slot holds an unread message. */
  for (int i = 0; i < pub.num_slots; i++) {
    char m[32];
    m[0] = 'A' + (i % 26);
    m[1] = '\0';
    if (subspace_publish(&pub, m, 1) == 0) {
      say("subspace_demo: fill publish failed\n");
      return 13;
    }
  }
  if (subspace_publish(&pub, "X", 1) == 0) {
    say("subspace_demo: reuse publish failed\n");
    return 14;
  }
  say("subspace_demo: full ok\n");

  /* Drain whatever is still readable, then republish. */
  for (int i = 0; i < pub.num_slots + 2; i++) {
    char got[8]{};
    if (subspace_read(&sub, got, sizeof(got) - 1, false) == 0) {
      break;
    }
  }
  if (subspace_publish(&pub, "Z", 1) == 0) {
    say("subspace_demo: republish after drain failed\n");
    return 16;
  }
  {
    char got[8]{};
    if (subspace_read(&sub, got, sizeof(got) - 1, true) != 1 ||
        got[0] != 'Z') {
      say("subspace_demo: drain read failed\n");
      return 15;
    }
  }
  say("subspace_demo: drain ok\n");

  /* Auto-resize: publish larger than the 256-byte slot. */
  char big[600];
  for (size_t i = 0; i < sizeof(big); i++) {
    big[i] = static_cast<char>('a' + (i % 26));
  }
  uint64_t big_ord = subspace_publish(&pub, big, sizeof(big));
  if (big_ord == 0) {
    say("subspace_demo: resize publish failed: ");
    say(pub.error);
    say("\n");
    return 17;
  }
  if (pub.slot_size < static_cast<int64_t>(sizeof(big)) || pub.num_buffers < 2) {
    say("subspace_demo: expected larger slot / second buffer\n");
    return 18;
  }
  char big_out[600]{};
  size_t big_n = subspace_read(&sub, big_out, sizeof(big_out), true);
  if (big_n != sizeof(big) || memcmp(big_out, big, sizeof(big)) != 0) {
    say("subspace_demo: resize read mismatch\n");
    return 19;
  }
  say("subspace_demo: resize ok\n");

  /* Reliable channel: no publish without a subscriber; then deliver. */
  SubspacePublisher rpub{};
  if (!subspace_create_publisher(&client, "/reliable", 4, 128, true, &rpub)) {
    say("subspace_demo: reliable publisher failed: ");
    say(rpub.error);
    say("\n");
    return 20;
  }
  if (!subspace_publisher_map(&rpub)) {
    say("subspace_demo: reliable map failed\n");
    return 21;
  }
  if (subspace_publish(&rpub, "x", 1) != 0) {
    say("subspace_demo: reliable published with no subscriber\n");
    return 22;
  }
  if (strcmp(rpub.error, "no subscribers") != 0) {
    say("subspace_demo: expected no subscribers: ");
    say(rpub.error);
    say("\n");
    return 23;
  }
  SubspaceSubscriber rsub{};
  if (!subspace_create_subscriber(&client, "/reliable", true, &rsub)) {
    say("subspace_demo: reliable subscriber failed: ");
    say(rsub.error);
    say("\n");
    return 24;
  }
  if (!subspace_get_triggers(&client, "/reliable", &rpub, err) ||
      !subspace_publisher_map(&rpub) || !subspace_subscriber_map(&rsub)) {
    say("subspace_demo: reliable remap failed\n");
    return 25;
  }
  const char* rmsg = "reliable-hi";
  uint64_t rord = subspace_publish(&rpub, rmsg, strlen(rmsg));
  if (rord == 0) {
    say("subspace_demo: reliable publish failed: ");
    say(rpub.error);
    say("\n");
    return 26;
  }
  char rbuf[32]{};
  size_t rn = subspace_read(&rsub, rbuf, sizeof(rbuf) - 1, true);
  if (rn != strlen(rmsg) || strcmp(rbuf, rmsg) != 0) {
    say("subspace_demo: reliable read mismatch\n");
    return 27;
  }
  /* Fill the ring; reliable waits are for multi-thread; drain then republish. */
  for (int i = 0; i < rpub.num_slots; i++) {
    char m[4] = {'R', static_cast<char>('0' + i), '\0', 0};
    if (subspace_publish(&rpub, m, 2) == 0) {
      say("subspace_demo: reliable fill failed\n");
      return 28;
    }
  }
  for (int i = 0; i < rpub.num_slots; i++) {
    char got[8]{};
    if (subspace_read(&rsub, got, sizeof(got) - 1, true) != 2) {
      say("subspace_demo: reliable drain failed\n");
      return 29;
    }
  }
  if (subspace_publish(&rpub, "ok", 2) == 0) {
    say("subspace_demo: reliable republish failed\n");
    return 30;
  }
  {
    char got[8]{};
    (void)subspace_read(&rsub, got, sizeof(got) - 1, true);
  }
  (void)subspace_remove_publisher(&client, "/reliable", rpub.publisher_id, err);
  (void)subspace_remove_subscriber(&client, "/reliable", rsub.subscriber_id,
                                   err);
  subspace_publisher_close(&rpub);
  subspace_subscriber_close(&rsub);
  say("subspace_demo: reliable ok\n");

  /* Checksum + retirement: CRC32 on publish, slot id on last release. */
  SubspacePublisherOptions copts{};
  copts.num_slots = 4;
  copts.slot_size = 128;
  copts.checksum_size = 4;
  copts.notify_retirement = true;
  SubspacePublisher cpub{};
  if (!subspace_create_publisher_opts(&client, "/chk", &copts, &cpub)) {
    say("subspace_demo: checksum publisher failed: ");
    say(cpub.error);
    say("\n");
    return 31;
  }
  if (cpub.retirement_fd < 0) {
    say("subspace_demo: missing retirement fd\n");
    return 32;
  }
  SubspaceSubscriber csub{};
  if (!subspace_create_subscriber(&client, "/chk", false, &csub)) {
    say("subspace_demo: checksum subscriber failed\n");
    return 33;
  }
  if (!subspace_get_triggers(&client, "/chk", &cpub, err) ||
      !subspace_publisher_map(&cpub) || !subspace_subscriber_map(&csub)) {
    say("subspace_demo: checksum map failed\n");
    return 34;
  }
  const char* cmsg = "crc-check";
  if (subspace_publish(&cpub, cmsg, strlen(cmsg)) == 0) {
    say("subspace_demo: checksum publish failed: ");
    say(cpub.error);
    say("\n");
    return 35;
  }
  char cbuf[32]{};
  if (subspace_read(&csub, cbuf, sizeof(cbuf) - 1, true) != strlen(cmsg) ||
      strcmp(cbuf, cmsg) != 0) {
    say("subspace_demo: checksum read failed: ");
    say(csub.error);
    say("\n");
    return 36;
  }
  int retired = -1;
  if (read(cpub.retirement_fd, &retired, sizeof(retired)) !=
          (ssize_t)sizeof(retired) ||
      retired < 0) {
    say("subspace_demo: retirement notify failed\n");
    return 37;
  }
  (void)subspace_remove_publisher(&client, "/chk", cpub.publisher_id, err);
  (void)subspace_remove_subscriber(&client, "/chk", csub.subscriber_id, err);
  subspace_publisher_close(&cpub);
  subspace_subscriber_close(&csub);
  say("subspace_demo: checksum ok\n");

  /* Zero-copy: claim SHM slot, write in place, read without memcpy API. */
  SubspacePublisher zpub{};
  if (!subspace_create_publisher(&client, "/zcopy", 4, 128, false, &zpub) ||
      !subspace_get_triggers(&client, "/zcopy", &zpub, err) ||
      !subspace_publisher_map(&zpub)) {
    say("subspace_demo: zcopy publisher failed\n");
    return 38;
  }
  SubspaceSubscriber zsub{};
  if (!subspace_create_subscriber(&client, "/zcopy", false, &zsub) ||
      !subspace_subscriber_map(&zsub)) {
    say("subspace_demo: zcopy subscriber failed\n");
    return 39;
  }
  SubspacePublisherSlot zslot{};
  if (!subspace_get_message_buffer(&zpub, 0, &zslot) || zslot.buffer == nullptr) {
    say("subspace_demo: get_message_buffer failed: ");
    say(zpub.error);
    say("\n");
    return 40;
  }
  const char* zmsg = "zero-copy";
  memcpy(zslot.buffer, zmsg, strlen(zmsg));
  if (subspace_publish_message(&zpub, strlen(zmsg)) == 0) {
    say("subspace_demo: publish_message failed: ");
    say(zpub.error);
    say("\n");
    return 41;
  }
  SubspaceMessage zread{};
  if (!subspace_read_message(&zsub, &zread, true) || zread.buffer == nullptr ||
      zread.length != strlen(zmsg) ||
      memcmp(zread.buffer, zmsg, zread.length) != 0) {
    say("subspace_demo: read_message failed: ");
    say(zsub.error);
    say("\n");
    return 42;
  }
  /* Pointer must be inside the mapped buffer (true zero-copy). */
  bool in_map = false;
  for (int i = 0; i < zsub.num_buffers; i++) {
    auto* base = static_cast<const char*>(zsub.buffers[i]);
    auto* p = static_cast<const char*>(zread.buffer);
    if (base != nullptr && p >= base && p < base + zsub.buffer_sizes[i]) {
      in_map = true;
      break;
    }
  }
  if (!in_map) {
    say("subspace_demo: read_message not in shm\n");
    return 43;
  }
  if (!subspace_release_message(&zsub, &zread)) {
    say("subspace_demo: release_message failed\n");
    return 44;
  }
  (void)subspace_remove_publisher(&client, "/zcopy", zpub.publisher_id, err);
  (void)subspace_remove_subscriber(&client, "/zcopy", zsub.subscriber_id, err);
  subspace_publisher_close(&zpub);
  subspace_subscriber_close(&zsub);
  say("subspace_demo: zcopy ok\n");

  /* C++ client API (upstream-shaped) with zero-copy. */
  {
    subspace::Client cxx;
    if (auto st = cxx.Init("cxxdemo"); !st) {
      say("subspace_demo: cxx init failed\n");
      return 45;
    }
    auto pub_or = cxx.CreatePublisher(
        "/cxx", subspace::PublisherOptions()
                    .SetSlotSize(128)
                    .SetNumSlots(4)
                    .SetReliable(false));
    if (!pub_or) {
      say("subspace_demo: cxx CreatePublisher failed: ");
      say(pub_or.status().message().c_str());
      say("\n");
      return 46;
    }
    auto sub_or = cxx.CreateSubscriber("/cxx");
    if (!sub_or) {
      say("subspace_demo: cxx CreateSubscriber failed\n");
      return 47;
    }
    subspace::Publisher& cpub = *pub_or;
    subspace::Subscriber& csub = *sub_or;
    auto buf_or = cpub.GetMessageBuffer();
    if (!buf_or || *buf_or == nullptr) {
      say("subspace_demo: cxx GetMessageBuffer failed\n");
      return 48;
    }
    const char* cxxmsg = "cxx-zcopy";
    memcpy(*buf_or, cxxmsg, strlen(cxxmsg));
    auto pubm = cpub.PublishMessage(static_cast<int64_t>(strlen(cxxmsg)));
    if (!pubm) {
      say("subspace_demo: cxx PublishMessage failed\n");
      return 49;
    }
    auto msg_or = csub.ReadMessage();
    if (!msg_or || msg_or->length == 0) {
      /* Non-blocking read may need a Wait first if trigger not set. */
      if (auto w = csub.Wait(std::chrono::milliseconds(500)); !w) {
        say("subspace_demo: cxx Wait failed\n");
        return 50;
      }
      msg_or = csub.ReadMessage();
    }
    if (!msg_or || msg_or->buffer == nullptr ||
        msg_or->length != strlen(cxxmsg) ||
        memcmp(msg_or->buffer, cxxmsg, msg_or->length) != 0) {
      say("subspace_demo: cxx ReadMessage failed\n");
      return 51;
    }
    say("subspace_demo: cxx ok\n");
  }

  /* Explicit publisher buffer leases (multi-slot). */
  {
    SubspacePublisherOptions lopts{};
    lopts.num_slots = 8;
    lopts.slot_size = 128;
    lopts.reliable = false;
    lopts.max_outstanding_slot_leases = 3;
    SubspacePublisher lpub{};
    SubspaceSubscriber lsub{};
    if (!subspace_create_publisher_opts(&client, "/leases", &lopts, &lpub) ||
        !subspace_publisher_map(&lpub)) {
      say("subspace_demo: lease publisher failed: ");
      say(lpub.error);
      say("\n");
      return 52;
    }
    if (!subspace_create_subscriber(&client, "/leases", false, &lsub) ||
        !subspace_subscriber_map(&lsub)) {
      say("subspace_demo: lease subscriber failed\n");
      return 53;
    }
    SubspacePublisherBufferLease a =
        subspace_acquire_publisher_buffer(&lpub);
    SubspacePublisherBufferLease b =
        subspace_acquire_publisher_buffer(&lpub);
    SubspacePublisherBufferLease c =
        subspace_acquire_publisher_buffer(&lpub);
    if (a.buffer == nullptr || b.buffer == nullptr || c.buffer == nullptr) {
      say("subspace_demo: acquire lease failed\n");
      return 54;
    }
    SubspacePublisherBufferLease over =
        subspace_acquire_publisher_buffer(&lpub);
    if (over.buffer != nullptr) {
      say("subspace_demo: lease over-limit should be empty\n");
      return 55;
    }
    const char* amsg = "lease-a";
    const char* bmsg = "lease-b";
    memcpy(a.buffer, amsg, strlen(amsg));
    memcpy(b.buffer, bmsg, strlen(bmsg));
    if (subspace_publish_publisher_buffer(&lpub, a, strlen(amsg)) == 0 ||
        subspace_publish_publisher_buffer(&lpub, b, strlen(bmsg)) == 0) {
      say("subspace_demo: publish lease failed: ");
      say(lpub.error);
      say("\n");
      return 56;
    }
    if (!subspace_release_publisher_buffer(&lpub, c)) {
      say("subspace_demo: release lease failed\n");
      return 57;
    }
    SubspaceMessage r1{};
    SubspaceMessage r2{};
    if (!subspace_read_message(&lsub, &r1, true) ||
        !subspace_read_message(&lsub, &r2, true)) {
      say("subspace_demo: lease read failed\n");
      return 58;
    }
    (void)subspace_release_message(&lsub, &r1);
    (void)subspace_release_message(&lsub, &r2);
    (void)subspace_remove_publisher(&client, "/leases", lpub.publisher_id,
                                    err);
    (void)subspace_remove_subscriber(&client, "/leases", lsub.subscriber_id,
                                     err);
    subspace_publisher_close(&lpub);
    subspace_subscriber_close(&lsub);
    say("subspace_demo: leases ok\n");
  }

  /* Split buffers: kernel prefix+payload SHM (no custom callbacks). */
  {
    SubspacePublisherOptions sopts{};
    sopts.num_slots = 4;
    sopts.slot_size = 128;
    sopts.use_split_buffers = true;
    SubspacePublisher spub{};
    SubspaceSubscriber ssub{};
    if (!subspace_create_publisher_opts(&client, "/split", &sopts, &spub) ||
        !subspace_publisher_map(&spub)) {
      say("subspace_demo: split publisher failed: ");
      say(spub.error);
      say("\n");
      return 59;
    }
    if (!spub.use_split_buffers) {
      say("subspace_demo: split flag not set\n");
      return 60;
    }
    if (!subspace_create_subscriber(&client, "/split", false, &ssub) ||
        !subspace_subscriber_map(&ssub)) {
      say("subspace_demo: split subscriber failed\n");
      return 61;
    }
    SubspacePublisherSlot sslot{};
    if (!subspace_get_message_buffer(&spub, 0, &sslot) ||
        sslot.buffer == nullptr) {
      say("subspace_demo: split get_message_buffer failed: ");
      say(spub.error);
      say("\n");
      return 62;
    }
    /* Payload must not sit inside the prefix arena. */
    auto* pbase = static_cast<char*>(spub.buffers[0]);
    auto* payload = static_cast<char*>(sslot.buffer);
    if (pbase != nullptr && payload >= pbase &&
        payload < pbase + static_cast<ptrdiff_t>(spub.buffer_sizes[0])) {
      say("subspace_demo: split payload inside prefix\n");
      return 63;
    }
    const char* smsg = "split-ok";
    memcpy(sslot.buffer, smsg, strlen(smsg));
    if (subspace_publish_message(&spub, strlen(smsg)) == 0) {
      say("subspace_demo: split publish failed: ");
      say(spub.error);
      say("\n");
      return 64;
    }
    SubspaceMessage sread{};
    if (!subspace_read_message(&ssub, &sread, true) ||
        sread.length != strlen(smsg) ||
        memcmp(sread.buffer, smsg, sread.length) != 0) {
      say("subspace_demo: split read failed\n");
      return 65;
    }
    (void)subspace_release_message(&ssub, &sread);
    (void)subspace_remove_publisher(&client, "/split", spub.publisher_id, err);
    (void)subspace_remove_subscriber(&client, "/split", ssub.subscriber_id,
                                     err);
    subspace_publisher_close(&spub);
    subspace_subscriber_close(&ssub);
    say("subspace_demo: split ok\n");
  }

  /* Split buffers with malloc allocate/map callbacks (same process). */
  {
    SubspacePublisherOptions hopts{};
    hopts.num_slots = 4;
    hopts.slot_size = 64;
    hopts.use_split_buffers = true;
    hopts.split_callbacks.allocate = split_heap_allocate;
    hopts.split_callbacks.free = split_heap_free;
    hopts.split_callbacks.user_data = nullptr;
    SubspaceSubscriberOptions sopts{};
    sopts.split_callbacks.map = split_heap_map;
    sopts.split_callbacks.unmap = split_heap_free;
    SubspacePublisher hpub{};
    SubspaceSubscriber hsub{};
    if (!subspace_create_publisher_opts(&client, "/split_heap", &hopts,
                                        &hpub) ||
        !subspace_publisher_map(&hpub)) {
      say("subspace_demo: heap-split publisher failed: ");
      say(hpub.error);
      say("\n");
      return 66;
    }
    if (!subspace_create_subscriber_opts(&client, "/split_heap", &sopts,
                                         &hsub) ||
        !subspace_subscriber_map(&hsub)) {
      say("subspace_demo: heap-split subscriber failed: ");
      say(hsub.error);
      say("\n");
      return 67;
    }
    SubspacePublisherSlot hslot{};
    if (!subspace_get_message_buffer(&hpub, 0, &hslot) ||
        hslot.buffer == nullptr) {
      say("subspace_demo: heap-split get failed: ");
      say(hpub.error);
      say("\n");
      return 68;
    }
    const char* hmsg = "heap-split";
    memcpy(hslot.buffer, hmsg, strlen(hmsg));
    if (subspace_publish_message(&hpub, strlen(hmsg)) == 0) {
      say("subspace_demo: heap-split publish failed\n");
      return 69;
    }
    SubspaceMessage hread{};
    if (!subspace_read_message(&hsub, &hread, true) ||
        hread.length != strlen(hmsg) ||
        memcmp(hread.buffer, hmsg, hread.length) != 0) {
      say("subspace_demo: heap-split read failed\n");
      return 70;
    }
    (void)subspace_release_message(&hsub, &hread);
    (void)subspace_remove_publisher(&client, "/split_heap", hpub.publisher_id,
                                    err);
    (void)subspace_remove_subscriber(&client, "/split_heap", hsub.subscriber_id,
                                     err);
    subspace_publisher_close(&hpub);
    subspace_subscriber_close(&hsub);
    say("subspace_demo: split_heap ok\n");
  }

  if (!subspace_remove_publisher(&client, "/demo", pub.publisher_id, err)) {
    say("subspace_demo: remove_publisher failed: ");
    say(err);
    say("\n");
    return 6;
  }
  if (!subspace_remove_subscriber(&client, "/demo", sub.subscriber_id, err)) {
    say("subspace_demo: remove_subscriber failed: ");
    say(err);
    say("\n");
    return 7;
  }
  subspace_publisher_close(&pub);
  subspace_subscriber_close(&sub);
  say("subspace_demo: remove ok\n");

  (void)subspace_client_close(&client);
  say("subspace_demo: ok\n");
  return 0;
}
