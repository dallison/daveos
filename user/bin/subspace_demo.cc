/*
 * Subspace smoke: control plane + unreliable publish/subscribe data plane.
 */
#include "client.h"
#include "subspace.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void say(const char* s) {
  write(1, s, strlen(s));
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

  /* Fill the ring; unreliable publish must fail when full. */
  for (int i = 0; i < pub.num_slots; i++) {
    char m[32];
    m[0] = 'A' + (i % 26);
    m[1] = '\0';
    if (subspace_publish(&pub, m, 1) == 0) {
      say("subspace_demo: fill publish failed\n");
      return 13;
    }
  }
  if (subspace_publish(&pub, "X", 1) != 0) {
    say("subspace_demo: expected full-ring failure\n");
    return 14;
  }
  say("subspace_demo: full ok\n");

  for (int i = 0; i < pub.num_slots; i++) {
    char got[8]{};
    if (subspace_read(&sub, got, sizeof(got) - 1, true) != 1) {
      say("subspace_demo: drain failed\n");
      return 15;
    }
  }
  if (subspace_publish(&pub, "Z", 1) == 0) {
    say("subspace_demo: republish after drain failed\n");
    return 16;
  }
  {
    char got[8]{};
    (void)subspace_read(&sub, got, sizeof(got) - 1, true);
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
