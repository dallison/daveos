#pragma once

/*
 * ZIP local headers, central directory, and end-of-central-directory
 * records. zip and unzip share these helpers.
 */

#include "inflate.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <time.h>
#include <vector>

namespace zipfmt {

inline constexpr uint32_t kLocalSig = 0x04034b50u;
inline constexpr uint32_t kCentralSig = 0x02014b50u;
inline constexpr uint32_t kEocdSig = 0x06054b50u;
inline constexpr uint16_t kMethodStore = 0;
inline constexpr uint16_t kMethodDeflate = 8;

inline uint16_t load_le16(const uint8_t* p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

inline uint32_t load_le32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

inline void put_le16(std::vector<uint8_t>* out, uint16_t v) {
  out->push_back(static_cast<uint8_t>(v & 0xffu));
  out->push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
}

inline void put_le32(std::vector<uint8_t>* out, uint32_t v) {
  out->push_back(static_cast<uint8_t>(v & 0xffu));
  out->push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
  out->push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
  out->push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
}

inline void dos_time(time_t t, uint16_t* time_out, uint16_t* date_out) {
  struct tm tm {};
  if (gmtime_r(&t, &tm) == nullptr) {
    *time_out = 0;
    *date_out = (1u << 5) | 1u; /* 1980-01-01 */
    return;
  }
  int year = tm.tm_year + 1900;
  if (year < 1980) {
    year = 1980;
  }
  *time_out = static_cast<uint16_t>(((tm.tm_hour & 0x1f) << 11) |
                                    ((tm.tm_min & 0x3f) << 5) |
                                    ((tm.tm_sec / 2) & 0x1f));
  *date_out = static_cast<uint16_t>((((year - 1980) & 0x7f) << 9) |
                                    (((tm.tm_mon + 1) & 0x0f) << 5) |
                                    (tm.tm_mday & 0x1f));
}

inline std::string store_name(std::string_view path) {
  while (!path.empty() && path.front() == '/') {
    path.remove_prefix(1);
  }
  std::string name(path);
  for (char& c : name) {
    if (c == '\\') {
      c = '/';
    }
  }
  return name;
}

inline bool safe_name(std::string_view name) {
  if (name.empty() || name.front() == '/') {
    return false;
  }
  size_t i = 0;
  while (i < name.size()) {
    size_t slash = name.find('/', i);
    std::string_view part =
        slash == std::string_view::npos ? name.substr(i) : name.substr(i, slash - i);
    if (part == "..") {
      return false;
    }
    if (slash == std::string_view::npos) {
      break;
    }
    i = slash + 1;
  }
  return true;
}

struct Entry {
  std::string name;
  uint16_t method = kMethodDeflate;
  uint16_t time = 0;
  uint16_t date = 0;
  uint32_t crc = 0;
  uint32_t comp_size = 0;
  uint32_t uncomp_size = 0;
  uint32_t local_off = 0;
  std::vector<uint8_t> payload;
};

inline bool write_local(std::vector<uint8_t>* out, Entry* e) {
  e->local_off = static_cast<uint32_t>(out->size());
  const Entry& rec = *e;
  put_le32(out, kLocalSig);
  put_le16(out, 20);
  put_le16(out, 0);
  put_le16(out, rec.method);
  put_le16(out, rec.time);
  put_le16(out, rec.date);
  put_le32(out, rec.crc);
  put_le32(out, rec.comp_size);
  put_le32(out, rec.uncomp_size);
  put_le16(out, static_cast<uint16_t>(rec.name.size()));
  put_le16(out, 0);
  out->insert(out->end(), rec.name.begin(), rec.name.end());
  out->insert(out->end(), rec.payload.begin(), rec.payload.end());
  return true;
}

inline bool write_central(std::vector<uint8_t>* out, const Entry& e) {
  put_le32(out, kCentralSig);
  put_le16(out, 20);
  put_le16(out, 20);
  put_le16(out, 0);
  put_le16(out, e.method);
  put_le16(out, e.time);
  put_le16(out, e.date);
  put_le32(out, e.crc);
  put_le32(out, e.comp_size);
  put_le32(out, e.uncomp_size);
  put_le16(out, static_cast<uint16_t>(e.name.size()));
  put_le16(out, 0);
  put_le16(out, 0);
  put_le16(out, 0);
  put_le16(out, 0);
  put_le32(out, 0);
  put_le32(out, e.local_off);
  out->insert(out->end(), e.name.begin(), e.name.end());
  return true;
}

inline bool write_eocd(std::vector<uint8_t>* out, uint16_t entries,
                       uint32_t cd_size, uint32_t cd_off) {
  put_le32(out, kEocdSig);
  put_le16(out, 0);
  put_le16(out, 0);
  put_le16(out, entries);
  put_le16(out, entries);
  put_le32(out, cd_size);
  put_le32(out, cd_off);
  put_le16(out, 0);
  return true;
}

inline bool find_eocd(const std::vector<uint8_t>& in, size_t* off) {
  if (in.size() < 22) {
    return false;
  }
  size_t max_back = in.size() - 22;
  if (max_back > 65535) {
    max_back = 65535;
  }
  for (size_t i = 0; i <= max_back; i++) {
    size_t pos = in.size() - 22 - i;
    if (load_le32(in.data() + pos) != kEocdSig) {
      continue;
    }
    uint16_t comment = load_le16(in.data() + pos + 20);
    if (pos + 22u + comment == in.size()) {
      *off = pos;
      return true;
    }
  }
  return false;
}

}  // namespace zipfmt
