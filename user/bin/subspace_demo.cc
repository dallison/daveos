/*
 * Subspace smoke: control plane + unreliable publish/subscribe data plane.
 */
#include "client.h"
#include "subspace.h"

#include <dirent.h>
#include <fcntl.h>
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

  /* A subscriber that joins after publishes must see every message still
   * in the ring, including slots a previous subscriber has already read. */
  SubspacePublisher lpub{};
  if (!subspace_create_publisher(&client, "/latehist", 8, 256, false, &lpub) ||
      !subspace_publisher_map(&lpub)) {
    say("subspace_demo: late publisher failed: ");
    say(lpub.error);
    say("\n");
    return 17;
  }
  if (subspace_publish(&lpub, "one", 3) == 0 ||
      subspace_publish(&lpub, "two", 3) == 0 ||
      subspace_publish(&lpub, "six", 3) == 0) {
    say("subspace_demo: late publish failed\n");
    return 18;
  }
  SubspaceSubscriber late{};
  if (!subspace_create_subscriber(&client, "/latehist", false, &late)) {
    say("subspace_demo: late subscriber failed: ");
    say(late.error);
    say("\n");
    return 19;
  }
  if (!subspace_subscriber_map(&late)) {
    say("subspace_demo: late map failed: ");
    say(late.error);
    say("\n");
    return 20;
  }
  {
    const char* expect[] = {"one", "two", "six"};
    for (int i = 0; i < 3; i++) {
      char got[8]{};
      if (subspace_read(&late, got, sizeof(got) - 1, false) != 3 ||
          strcmp(got, expect[i]) != 0) {
        say("subspace_demo: late subscriber missed current messages\n");
        return 21;
      }
    }
    char extra[8]{};
    if (subspace_read(&late, extra, sizeof(extra) - 1, false) != 0) {
      say("subspace_demo: late subscriber saw extra message\n");
      return 22;
    }
  }
  (void)subspace_remove_subscriber(&client, "/latehist", late.subscriber_id,
                                   err);
  subspace_subscriber_close(&late);
  SubspaceSubscriber held{};
  if (!subspace_create_subscriber(&client, "/latehist", false, &held) ||
      !subspace_subscriber_map(&held)) {
    say("subspace_demo: retired late subscriber failed\n");
    return 23;
  }
  {
    const char* expect[] = {"one", "two", "six"};
    for (int i = 0; i < 3; i++) {
      char got[8]{};
      if (subspace_read(&held, got, sizeof(got) - 1, false) != 3 ||
          strcmp(got, expect[i]) != 0) {
        say("subspace_demo: late subscriber missed retired messages\n");
        return 24;
      }
    }
  }
  (void)subspace_remove_subscriber(&client, "/latehist", held.subscriber_id,
                                   err);
  subspace_subscriber_close(&held);
  (void)subspace_remove_publisher(&client, "/latehist", lpub.publisher_id, err);
  subspace_publisher_close(&lpub);
  say("subspace_demo: late subscriber ok\n");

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

  /* Two reliable subscribers: fast one reading (ReadNext or ReadNewest) must
   * not let the publisher overwrite slots the slow one has not read yet. */
  for (int use_newest = 0; use_newest < 2; use_newest++) {
    const char* ch = use_newest ? "/rel_two_newest" : "/rel_two_next";
    SubspacePublisher tpub{};
    SubspaceSubscriber fast{};
    SubspaceSubscriber slow{};
    if (!subspace_create_publisher(&client, ch, 5, 64, true, &tpub) ||
        !subspace_create_subscriber(&client, ch, true, &fast) ||
        !subspace_create_subscriber(&client, ch, true, &slow) ||
        !subspace_get_triggers(&client, ch, &tpub, err) ||
        !subspace_publisher_map(&tpub) || !subspace_subscriber_map(&fast) ||
        !subspace_subscriber_map(&slow)) {
      say("subspace_demo: rel_two setup failed\n");
      return 31;
    }
    /* Make reliable wait non-blocking so fill() returns when the ring is full. */
    if (tpub.poll_fd >= 0) {
      int fl = fcntl(tpub.poll_fd, F_GETFL, 0);
      if (fl >= 0) {
        (void)fcntl(tpub.poll_fd, F_SETFL, fl | O_NONBLOCK);
      }
    }
    int published = 0;
    auto fill = [&]() {
      for (int i = 0; i < 10; i++) {
        SubspacePublisherSlot slot{};
        if (!subspace_get_message_buffer(&tpub, 0, &slot) ||
            slot.buffer == nullptr) {
          return;
        }
        ++published;
        memcpy(slot.buffer, &published, sizeof(published));
        (void)subspace_publish_message(&tpub, sizeof(published));
      }
    };
    fill();
    for (;;) {
      SubspaceMessage msg{};
      bool ok = use_newest ? subspace_read_newest_message(&fast, &msg)
                           : subspace_read_message(&fast, &msg, false);
      if (!ok || msg.length == 0) {
        break;
      }
      (void)subspace_release_message(&fast, &msg);
    }
    fill();
    int expected = 0;
    for (;;) {
      SubspaceMessage msg{};
      if (!subspace_read_message(&slow, &msg, false) || msg.length == 0) {
        break;
      }
      int got = 0;
      memcpy(&got, msg.buffer, sizeof(got));
      (void)subspace_release_message(&slow, &msg);
      if (got != ++expected) {
        char buf[96];
        snprintf(buf, sizeof(buf),
                 "subspace_demo: rel_two(%s) lost msg: expected %d got %d\n",
                 use_newest ? "newest" : "next", expected, got);
        say(buf);
        return 32;
      }
    }
    if (expected != published) {
      char buf[96];
      snprintf(buf, sizeof(buf),
               "subspace_demo: rel_two(%s) count mismatch: %d vs %d\n",
               use_newest ? "newest" : "next", expected, published);
      say(buf);
      return 33;
    }
    (void)subspace_remove_publisher(&client, ch, tpub.publisher_id, err);
    (void)subspace_remove_subscriber(&client, ch, fast.subscriber_id, err);
    (void)subspace_remove_subscriber(&client, ch, slow.subscriber_id, err);
    subspace_publisher_close(&tpub);
    subspace_subscriber_close(&fast);
    subspace_subscriber_close(&slow);
  }
  say("subspace_demo: rel_two ok\n");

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
  SubspaceSubscriberOptions csopts{};
  csopts.checksum = true;
  if (!subspace_create_subscriber_opts(&client, "/chk", &csopts, &csub)) {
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
                    .SetNumSlots(4));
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

  /* kReadNewest returns the newest unread message and skips older unread. */
  {
    SubspacePublisher npub{};
    SubspaceSubscriber nsub{};
    if (!subspace_create_publisher(&client, "/newest", 8, 64, false, &npub) ||
        !subspace_publisher_map(&npub) ||
        !subspace_create_subscriber(&client, "/newest", false, &nsub) ||
        !subspace_subscriber_map(&nsub)) {
      say("subspace_demo: newest setup failed\n");
      return 71;
    }
    if (subspace_publish(&npub, "old", 3) == 0 ||
        subspace_publish(&npub, "mid", 3) == 0 ||
        subspace_publish(&npub, "new", 3) == 0) {
      say("subspace_demo: newest publish failed\n");
      return 72;
    }
    SubspaceMessage newest{};
    if (!subspace_read_newest_message(&nsub, &newest) || newest.length != 3 ||
        memcmp(newest.buffer, "new", 3) != 0 || newest.timestamp == 0) {
      say("subspace_demo: kReadNewest mismatch\n");
      return 73;
    }
    (void)subspace_release_message(&nsub, &newest);
    SubspaceMessage skipped{};
    if (subspace_read_message(&nsub, &skipped, false)) {
      say("subspace_demo: kReadNewest left older unread messages\n");
      return 74;
    }
    (void)subspace_remove_publisher(&client, "/newest", npub.publisher_id, err);
    (void)subspace_remove_subscriber(&client, "/newest", nsub.subscriber_id,
                                     err);
    subspace_publisher_close(&npub);
    subspace_subscriber_close(&nsub);
    say("subspace_demo: newest ok\n");
  }

  /* Metadata lives in the prefix after the checksum bytes. */
  {
    SubspacePublisherOptions mopts{};
    mopts.num_slots = 4;
    mopts.slot_size = 128;
    mopts.checksum_size = 4;
    mopts.metadata_size = 16;
    SubspacePublisher mpub{};
    SubspaceSubscriber msub{};
    SubspaceSubscriberOptions msopts{};
    msopts.checksum = true;
    if (!subspace_create_publisher_opts(&client, "/meta", &mopts, &mpub) ||
        !subspace_create_subscriber_opts(&client, "/meta", &msopts, &msub) ||
        !subspace_get_triggers(&client, "/meta", &mpub, err) ||
        !subspace_publisher_map(&mpub) || !subspace_subscriber_map(&msub)) {
      say("subspace_demo: metadata setup failed\n");
      return 75;
    }
    SubspacePublisherSlot mslot{};
    if (!subspace_get_message_buffer(&mpub, 0, &mslot) ||
        mslot.buffer == nullptr) {
      say("subspace_demo: metadata buffer failed\n");
      return 76;
    }
    size_t meta_n = 0;
    void* meta = subspace_publisher_metadata(&mpub, &meta_n);
    if (meta == nullptr || meta_n != 16) {
      say("subspace_demo: publisher metadata missing\n");
      return 77;
    }
    const char* tag = "meta-tag-bytes!";
    memcpy(meta, tag, 16);
    memcpy(mslot.buffer, "payload", 7);
    if (subspace_publish_message(&mpub, 7) == 0) {
      say("subspace_demo: metadata publish failed\n");
      return 78;
    }
    SubspaceMessage mread{};
    if (!subspace_read_message(&msub, &mread, true) || mread.length != 7 ||
        memcmp(mread.buffer, "payload", 7) != 0) {
      say("subspace_demo: metadata read failed\n");
      return 79;
    }
    size_t got_n = 0;
    const void* got = subspace_subscriber_metadata(&msub, &got_n);
    if (got == nullptr || got_n != 16 || memcmp(got, tag, 16) != 0) {
      say("subspace_demo: subscriber metadata mismatch\n");
      return 80;
    }
    (void)subspace_release_message(&msub, &mread);
    (void)subspace_remove_publisher(&client, "/meta", mpub.publisher_id, err);
    (void)subspace_remove_subscriber(&client, "/meta", msub.subscriber_id, err);
    subspace_publisher_close(&mpub);
    subspace_subscriber_close(&msub);
    say("subspace_demo: metadata ok\n");
  }

  /* Default CreatePublisher / CreateSubscriber are unreliable, as upstream. */
  {
    subspace::Client dflt;
    if (auto st = dflt.Init("dfltdemo"); !st) {
      say("subspace_demo: default init failed\n");
      return 81;
    }
    auto pub_or = dflt.CreatePublisher(
        "/default", subspace::PublisherOptions()
                        .SetSlotSize(64)
                        .SetNumSlots(4));
    if (!pub_or) {
      say("subspace_demo: default CreatePublisher failed\n");
      return 82;
    }
    subspace::Publisher& dpub = *pub_or;
    if (dpub.IsReliable()) {
      say("subspace_demo: default publisher is reliable\n");
      return 83;
    }
    auto early = dpub.GetMessageBuffer();
    if (!early || *early == nullptr) {
      say("subspace_demo: default publish with no subscriber failed\n");
      return 84;
    }
    memcpy(*early, "pre", 3);
    auto published = dpub.PublishMessage(3);
    if (!published) {
      say("subspace_demo: default early publish failed\n");
      return 85;
    }
    auto sub_or = dflt.CreateSubscriber("/default");
    if (!sub_or) {
      say("subspace_demo: default CreateSubscriber failed\n");
      return 86;
    }
    subspace::Subscriber& dsub = *sub_or;
    if (dsub.IsReliable()) {
      say("subspace_demo: default subscriber is reliable\n");
      return 87;
    }
    auto seen = dsub.ReadMessage();
    if (!seen || seen->length != 3 || seen->buffer == nullptr ||
        memcmp(seen->buffer, "pre", 3) != 0) {
      say("subspace_demo: default late read mismatch\n");
      return 88;
    }
    for (int i = 0; i < dpub.NumSlots() + 1; i++) {
      auto slot = dpub.GetMessageBuffer();
      if (!slot || *slot == nullptr) {
        say("subspace_demo: default reuse publish failed\n");
        return 89;
      }
      *static_cast<char*>(*slot) = static_cast<char>('A' + (i % 26));
      if (!dpub.PublishMessage(1)) {
        say("subspace_demo: default reuse publish failed\n");
        return 90;
      }
    }
    say("subspace_demo: default unreliable ok\n");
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
