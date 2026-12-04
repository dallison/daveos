// SPDX-License-Identifier: Apache-2.0
// The "set" / "show" variables. kSettings in settings.cc is the whole
// definition of each: name, type, default, limits and help text.

#pragma once

#include "result.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace davedb {

enum class SettingId : uint8_t {
  Prompt,
  Confirm,
  Pagination,
  Height,
  ListSize,
  Args,
  HistorySize,
  HistorySave,
  HistoryFile,
  OutputRadix,
  PrintElements,
  BacktraceLimit,
  StepMode,
  Count,
};

enum class SettingType : uint8_t { Bool, Int, String, Enum };

struct SettingSpec {
  SettingId id;
  std::string_view name;  // may be two words: "history size"
  SettingType type;
  std::string_view initial;
  std::string_view choices;  // Enum: space separated
  int min = 0;
  int max = 0;
  std::string_view summary;
};

class Settings {
 public:
  Settings();

  static std::span<const SettingSpec> specs();
  // The setting |text| starts with, and through |rest| what follows its
  // name. A unique prefix of a name is enough.
  static Result<const SettingSpec*> find(std::string_view text,
                                         std::string_view* rest);

  // Validates |value| against the setting's type.
  Status set(const SettingSpec& spec, std::string_view value);

  bool flag(SettingId id) const;
  int number(SettingId id) const;
  const std::string& text(SettingId id) const;

 private:
  std::vector<std::string> values_;
};

}  // namespace davedb
