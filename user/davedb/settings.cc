// SPDX-License-Identifier: Apache-2.0

#include "settings.h"

#include <climits>

namespace davedb {

namespace {

using enum SettingId;
using enum SettingType;

constexpr SettingSpec kSettings[] = {
    {Prompt, "prompt", String, "(davedb) ", "", 0, 0,
     "Text shown before each command line"},
    {Confirm, "confirm", Bool, "on", "", 0, 0,
     "Ask before killing the process or deleting all breakpoints"},
    {Pagination, "pagination", Bool, "on", "", 0, 0,
     "Pause long output a screen at a time"},
    {Height, "height", Int, "0", "", 0, 10000,
     "Lines per page of output; 0 follows the terminal"},
    {ListSize, "listsize", Int, "10", "", 1, 1000,
     "Source lines shown by \"list\""},
    {Args, "args", String, "", "", 0, 0,
     "Arguments given to the program by \"run\""},
    {HistorySize, "history size", Int, "500", "", 0, 100000,
     "Command lines remembered"},
    {HistorySave, "history save", Bool, "on", "", 0, 0,
     "Write the history to the history file on exit"},
    {HistoryFile, "history filename", String, "~/.davedb_history", "", 0, 0,
     "File the history is read from and saved to"},
    {OutputRadix, "output-radix", Enum, "10", "10 16 8", 0, 0,
     "Base that \"print\" shows integers in"},
    {PrintElements, "print elements", Int, "200", "", 1, 100000,
     "Most array elements or string characters printed"},
    {BacktraceLimit, "backtrace limit", Int, "64", "", 1, 100000,
     "Most frames a backtrace follows"},
    {StepMode, "step-mode", Enum, "skip", "skip stop", 0, 0,
     "On \"step\" into code with no line information: skip it or stop there"},
};

static_assert(sizeof(kSettings) / sizeof(kSettings[0]) ==
              static_cast<size_t>(SettingId::Count));

std::string_view trimmed(std::string_view s) {
  size_t a = s.find_first_not_of(" \t");
  if (a == std::string_view::npos) {
    return {};
  }
  size_t b = s.find_last_not_of(" \t");
  return s.substr(a, b - a + 1);
}

// Words of |name| matched by prefix against the leading words of |text|.
// Returns bytes of |text| consumed, 0 for no match.
size_t match_words(std::string_view name, std::string_view text, bool* exact) {
  size_t at = 0;
  *exact = true;
  while (!name.empty()) {
    size_t sp = name.find(' ');
    std::string_view want = name.substr(0, sp);
    name = sp == std::string_view::npos ? std::string_view() : name.substr(sp + 1);
    while (at < text.size() && text[at] == ' ') {
      at++;
    }
    size_t end = at;
    while (end < text.size() && text[end] != ' ' && text[end] != '\t') {
      end++;
    }
    std::string_view got = text.substr(at, end - at);
    if (got.empty() || !want.starts_with(got)) {
      return 0;
    }
    if (got.size() != want.size()) {
      *exact = false;
    }
    at = end;
  }
  return at;
}

}  // namespace

Settings::Settings() {
  values_.resize(static_cast<size_t>(SettingId::Count));
  for (const SettingSpec& s : kSettings) {
    values_[static_cast<size_t>(s.id)] = std::string(s.initial);
  }
}

std::span<const SettingSpec> Settings::specs() { return kSettings; }

Result<const SettingSpec*> Settings::find(std::string_view text,
                                          std::string_view* rest) {
  const SettingSpec* found = nullptr;
  size_t found_used = 0;
  std::string candidates;
  int matches = 0;
  for (const SettingSpec& s : kSettings) {
    bool exact = false;
    size_t used = match_words(s.name, text, &exact);
    if (used == 0) {
      continue;
    }
    if (exact) {
      found = &s;
      found_used = used;
      matches = 1;
      break;
    }
    if (!candidates.empty()) {
      candidates += ", ";
    }
    candidates += s.name;
    found = &s;
    found_used = used;
    matches++;
  }
  if (matches == 0) {
    return fail("no setting \"{}\"; \"show\" lists them", trimmed(text));
  }
  if (matches > 1) {
    return fail("ambiguous setting \"{}\": {}", trimmed(text), candidates);
  }
  // Leading blanks only: a prompt may end in a space on purpose.
  std::string_view tail = text.substr(found_used);
  size_t skip = tail.find_first_not_of(" \t");
  *rest = skip == std::string_view::npos ? std::string_view() : tail.substr(skip);
  return found;
}

Status Settings::set(const SettingSpec& spec, std::string_view value) {
  std::string& slot = values_[static_cast<size_t>(spec.id)];
  switch (spec.type) {
    case Bool:
      if (value.empty() || value == "on" || value == "1" || value == "yes") {
        slot = "on";
      } else if (value == "off" || value == "0" || value == "no") {
        slot = "off";
      } else {
        return fail("\"{}\" takes on or off", spec.name);
      }
      return {};
    case Int: {
      if (value.empty()) {
        return fail("\"{}\" takes a number", spec.name);
      }
      long n = 0;
      for (char c : value) {
        if (c < '0' || c > '9' || n > INT_MAX / 10) {
          return fail("\"{}\" takes a number", spec.name);
        }
        n = n * 10 + (c - '0');
      }
      if (n < spec.min || n > spec.max) {
        return fail("\"{}\" must be between {} and {}", spec.name, spec.min,
                    spec.max);
      }
      slot = std::string(value);
      return {};
    }
    case String:
      slot = std::string(value);
      return {};
    case Enum: {
      std::string_view rest = spec.choices;
      while (!rest.empty()) {
        size_t sp = rest.find(' ');
        std::string_view choice = rest.substr(0, sp);
        if (choice == value) {
          slot = std::string(value);
          return {};
        }
        rest = sp == std::string_view::npos ? std::string_view()
                                            : rest.substr(sp + 1);
      }
      return fail("\"{}\" takes one of: {}", spec.name, spec.choices);
    }
  }
  return {};
}

bool Settings::flag(SettingId id) const {
  return values_[static_cast<size_t>(id)] == "on";
}

int Settings::number(SettingId id) const {
  int n = 0;
  for (char c : values_[static_cast<size_t>(id)]) {
    if (c < '0' || c > '9') {
      break;
    }
    n = n * 10 + (c - '0');
  }
  return n;
}

const std::string& Settings::text(SettingId id) const {
  return values_[static_cast<size_t>(id)];
}

}  // namespace davedb
