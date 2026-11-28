/*
 * Subspace control-plane smoke: Init + CreatePublisher + CreateSubscriber.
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

  (void)subspace_client_close(&client);
  say("subspace_demo: ok\n");
  return 0;
}
