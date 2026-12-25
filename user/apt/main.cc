// SPDX-License-Identifier: Apache-2.0
// /bin/apt — fetch and install Debian packages.
//
//   apt update
//   apt install PACKAGE...
//   apt search TERM
//   apt show PACKAGE
//   apt download PACKAGE...
//
// Reads /etc/apt/sources.list, downloads InRelease and Packages over
// HTTPS, checks SHA256, and installs with dpkg. libc6 and the other
// libraries DaveOS already provides are treated as installed.
// apt-get is the same program.

#include "client.h"

#include <print>
#include <span>
#include <string>
#include <string_view>
#include <vector>

int main(int argc, char** argv) {
  std::span<char*> args(argv, static_cast<size_t>(argc));
  if (args.size() >= 2 && (std::string_view(args[1]) == "-h" ||
                           std::string_view(args[1]) == "--help")) {
    apt::usage();
    return 0;
  }
  if (args.size() < 2) {
    apt::usage();
    return 2;
  }
  auto client = apt::Client::create();
  if (!client) {
    std::println(stderr, "apt: {}", client.error().message);
    return 1;
  }
  std::string_view cmd = args[1];
  std::vector<std::string> rest;
  for (size_t i = 2; i < args.size(); i++) {
    rest.emplace_back(args[i]);
  }
  if (cmd == "update") {
    return (*client)->update();
  }
  if (cmd == "install") {
    if (rest.empty()) {
      apt::usage();
      return 2;
    }
    return (*client)->install(rest);
  }
  if (cmd == "download") {
    if (rest.empty()) {
      apt::usage();
      return 2;
    }
    return (*client)->download(rest);
  }
  if (cmd == "search") {
    if (rest.size() != 1) {
      apt::usage();
      return 2;
    }
    return (*client)->search(rest[0]);
  }
  if (cmd == "show") {
    if (rest.size() != 1) {
      apt::usage();
      return 2;
    }
    return (*client)->show(rest[0]);
  }
  apt::usage();
  return 2;
}
