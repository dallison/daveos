/*
 * Subspace control-plane smoke: Init, Create*, info, Remove*.
 */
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
  say("subspace_demo: remove ok\n");

  (void)subspace_client_close(&client);
  say("subspace_demo: ok\n");
  return 0;
}
