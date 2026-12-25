// SPDX-License-Identifier: Apache-2.0
// apt update / install / search / show / download.

#pragma once

#include "fetch.h"
#include "types.h"

#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace apt {

class Client {
 public:
  [[nodiscard]] static Result<std::unique_ptr<Client>> create();

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  [[nodiscard]] int update();
  [[nodiscard]] int install(std::span<const std::string> names);
  [[nodiscard]] int download(std::span<const std::string> names);
  [[nodiscard]] int search(std::string_view term);
  [[nodiscard]] int show(std::string_view name);

 private:
  Client() = default;

  Fetcher fetch_;
};

void usage();

}  // namespace apt
