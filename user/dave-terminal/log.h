// SPDX-License-Identifier: Apache-2.0
// Append a line to /tmp/dave-terminal.log and stderr.

#pragma once

#include <format>
#include <string_view>
#include <utility>

namespace dave_terminal {

void log_line(std::string_view s);

template <class... Args>
void log_fmt(std::format_string<Args...> fmt, Args&&... args) {
  log_line(std::format(fmt, std::forward<Args>(args)...));
}

}  // namespace dave_terminal
