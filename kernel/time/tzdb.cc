#include "tzdb.h"

#include "daveos_syscalls.h"
#include "process.h"
#include "uaccess.h"
#include "vfs.h"

#include <stdint.h>
#include <string.h>

namespace {

constexpr int64_t kBoundLo = -62135596800ll; /* year 0, wide enough */
constexpr int64_t kBoundHi = 253402300799ll; /* 9999-12-31 */

enum ZoneKind { kUtc = 0, kUs = 1, kEu = 2, kFixed = 3 };

struct Zone {
  const char* name;
  ZoneKind kind;
  int std_off;
  int dst_off;
  const char* std_abbr;
  const char* dst_abbr;
};

constexpr Zone kZones[] = {
    {"UTC", kUtc, 0, 0, "UTC", "UTC"},
    {"America/Los_Angeles", kUs, -8 * 3600, -7 * 3600, "PST", "PDT"},
    {"America/New_York", kUs, -5 * 3600, -4 * 3600, "EST", "EDT"},
    {"Europe/London", kEu, 0, 3600, "GMT", "BST"},
    {"Asia/Tokyo", kFixed, 9 * 3600, 9 * 3600, "JST", "JST"},
};

struct Link {
  const char* from;
  const char* to;
};

constexpr Link kLinks[] = {
    {"GMT", "UTC"},
    {"Etc/UTC", "UTC"},
    {"US/Pacific", "America/Los_Angeles"},
    {"US/Eastern", "America/New_York"},
    {"GB", "Europe/London"},
    {"Japan", "Asia/Tokyo"},
};

struct SysInfo {
  int64_t begin_seconds;
  int64_t end_seconds;
  int32_t offset_seconds;
  uint32_t flags;
  uint32_t reserved;
};

struct SysInfoReq {
  uint64_t seconds_address;
  uint64_t result_address;
  uint64_t abbrev_address;
  uint32_t abbrev_capacity;
  uint32_t reserved;
};

struct LocalInfo {
  int32_t result;
  uint32_t reserved;
  SysInfo first;
  SysInfo second;
};

constexpr int64_t days_from_civil(int64_t year, unsigned month, unsigned day) {
  year -= month <= 2;
  int64_t era = (year >= 0 ? year : year - 399) / 400;
  unsigned year_of_era = static_cast<unsigned>(year - era * 400);
  int adjusted_month = static_cast<int>(month) + (month > 2 ? -3 : 9);
  unsigned day_of_year = static_cast<unsigned>(
      ((int64_t)153 * adjusted_month + 2) / 5 + day - 1);
  int64_t day_of_era = (int64_t)year_of_era * 365 + year_of_era / 4 -
                       year_of_era / 100 + day_of_year;
  return era * 146097 + day_of_era - 719468;
}

void civil_from_days(int64_t days, int* year, unsigned* month, unsigned* day) {
  int64_t adjusted = days + 719468;
  int64_t era = (adjusted >= 0 ? adjusted : adjusted - 146096) / 146097;
  int64_t day_of_era = adjusted - era * 146097;
  int64_t year_of_era =
      (day_of_era - day_of_era / 1460 + day_of_era / 36524 -
       day_of_era / 146096) /
      365;
  int64_t y = year_of_era + era * 400;
  int64_t doy = day_of_era - (365 * year_of_era + year_of_era / 4 -
                              year_of_era / 100);
  int64_t mp = (5 * doy + 2) / 153;
  unsigned d = static_cast<unsigned>(doy - (153 * mp + 2) / 5 + 1);
  unsigned m = static_cast<unsigned>(mp < 10 ? mp + 3 : mp - 9);
  y += m <= 2;
  *year = static_cast<int>(y);
  *month = m;
  *day = d;
}

constexpr int weekday_sunday0(int64_t days) {
  int w = static_cast<int>((days + 4) % 7);
  if (w < 0) {
    w += 7;
  }
  return w;
}

constexpr int nth_sunday(int year, unsigned month, int n) {
  int64_t first = days_from_civil(year, month, 1);
  int w = weekday_sunday0(first);
  int day = w == 0 ? 1 : 8 - w;
  day += (n - 1) * 7;
  return day;
}

constexpr int last_sunday(int year, unsigned month) {
  static constexpr unsigned dim[12] = {31, 28, 31, 30, 31, 30,
                                   31, 31, 30, 31, 30, 31};
  unsigned last = dim[month - 1];
  if (month == 2) {
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    if (leap) {
      last = 29;
    }
  }
  int64_t days = days_from_civil(year, month, last);
  int w = weekday_sunday0(days);
  return static_cast<int>(last) - w;
}

int64_t utc_from_local(int year, unsigned month, unsigned day, int hour,
                       int offset_sec) {
  int64_t local = days_from_civil(year, month, day) * 86400 + hour * 3600;
  return local - offset_sec;
}

struct Span {
  int64_t begin;
  int64_t end;
  int offset;
  bool dst;
};

void us_transitions(const Zone& zone, int year, int64_t* start, int64_t* end) {
  int march = nth_sunday(year, 3, 2);
  int november = nth_sunday(year, 11, 1);
  *start = utc_from_local(year, 3, static_cast<unsigned>(march), 2, zone.std_off);
  *end = utc_from_local(year, 11, static_cast<unsigned>(november), 2, zone.dst_off);
}

void eu_transitions(int year, int64_t* start, int64_t* end) {
  int march = last_sunday(year, 3);
  int october = last_sunday(year, 10);
  *start = days_from_civil(year, 3, static_cast<unsigned>(march)) * 86400 + 3600;
  *end = days_from_civil(year, 10, static_cast<unsigned>(october)) * 86400 + 3600;
}

bool span_at(const Zone& zone, int64_t utc, Span* out) {
  if (zone.kind == kUtc || zone.kind == kFixed || zone.std_off == zone.dst_off) {
    out->begin = kBoundLo;
    out->end = kBoundHi;
    out->offset = zone.std_off;
    out->dst = false;
    return true;
  }
  int year = 0;
  unsigned month = 0;
  unsigned day = 0;
  int64_t days = utc / 86400;
  if (utc < 0 && utc % 86400 != 0) {
    days--;
  }
  civil_from_days(days, &year, &month, &day);
  int64_t start = 0;
  int64_t end = 0;
  int64_t prev_end = 0;
  int64_t next_start = 0;
  int64_t ignored = 0;
  if (zone.kind == kUs) {
    us_transitions(zone, year, &start, &end);
    us_transitions(zone, year - 1, &ignored, &prev_end);
    us_transitions(zone, year + 1, &next_start, &ignored);
  } else {
    eu_transitions(year, &start, &end);
    eu_transitions(year - 1, &ignored, &prev_end);
    eu_transitions(year + 1, &next_start, &ignored);
  }
  if (utc >= start && utc < end) {
    out->begin = start;
    out->end = end;
    out->offset = zone.dst_off;
    out->dst = true;
    return true;
  }
  if (utc < start) {
    out->begin = prev_end;
    out->end = start;
  } else {
    out->begin = end;
    out->end = next_start;
  }
  out->offset = zone.std_off;
  out->dst = false;
  return true;
}

const Zone* canonical(const char* name) {
  if (name == nullptr || name[0] == '\0') {
    return &kZones[0];
  }
  for (const Link& link : kLinks) {
    if (strcmp(name, link.from) == 0) {
      name = link.to;
      break;
    }
  }
  for (const Zone& zone : kZones) {
    if (strcmp(name, zone.name) == 0) {
      return &zone;
    }
  }
  return nullptr;
}

int zone_index(const Zone* zone) {
  for (size_t i = 0; i < sizeof(kZones) / sizeof(kZones[0]); i++) {
    if (&kZones[i] == zone) {
      return static_cast<int>(i);
    }
  }
  return 0;
}

bool copy_out_str(uintptr_t uaddr, size_t cap, const char* text) {
  if (uaddr == 0 || cap == 0 || text == nullptr) {
    return false;
  }
  size_t n = strlen(text);
  if (n + 1 > cap) {
    return false;
  }
  return UAccess::copyout(uaddr, text, n + 1).has_value();
}

bool read_file_text(const char* path, char* buf, size_t cap) {
  auto vn = vfs.lookup(path);
  if (!vn || vn->kind() != VnodeKind::Reg || cap < 2) {
    return false;
  }
  size_t n = 0;
  /* Block-backed files keep their bytes in the filesystem. The vnode's
   * cached size stays 0 across a userspace write. */
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    DaveWireStatus st{};
    if (!vn->fs()->inode_status(vn->fs_id(), &st) || st.size == 0) {
      return false;
    }
    n = static_cast<size_t>(st.size);
    if (n > cap - 1) {
      n = cap - 1;
    }
    auto got = vn->fs()->read_kernel(vn->fs_id(), 0, buf, n);
    if (!got) {
      return false;
    }
    n = *got;
  } else if (vn->data() != nullptr && vn->size() > 0) {
    n = vn->size();
    if (n > cap - 1) {
      n = cap - 1;
    }
    memcpy(buf, vn->data(), n);
  } else {
    return false;
  }
  while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                   buf[n - 1] == ' ')) {
    n--;
  }
  buf[n] = '\0';
  if (n >= 4 && memcmp(buf, "TZif", 4) == 0) {
    return false;
  }
  return n > 0;
}

void current_name(char* buf, size_t cap) {
  buf[0] = '\0';
  Process* p = Process::current;
  if (p != nullptr) {
    const std::string& env = p->environ_;
    size_t i = 0;
    while (i < env.size()) {
      const char* ent = env.c_str() + i;
      size_t n = strlen(ent);
      if (strncmp(ent, "TZ=", 3) == 0) {
        const char* v = ent + 3;
        if (v[0] != '\0' && strlen(v) + 1 <= cap) {
          memcpy(buf, v, strlen(v) + 1);
          return;
        }
      }
      i += n + 1;
    }
  }
  if (!read_file_text("/etc/localtime", buf, cap) || canonical(buf) == nullptr) {
    memcpy(buf, "UTC", 4);
  }
}

void fill_sys(const Zone& zone, const Span& span, SysInfo* info) {
  info->begin_seconds = span.begin;
  info->end_seconds = span.end;
  info->offset_seconds = span.offset;
  info->flags = span.dst ? 1u : 0u;
  info->reserved = 0;
}

const char* abbr(const Zone& zone, bool dst) {
  return dst ? zone.dst_abbr : zone.std_abbr;
}

int64_t sys_info(int64_t a0, int64_t a1) {
  char name[64];
  if (!UAccess::copyinstr(name, static_cast<uintptr_t>(a0), sizeof(name))) {
    return -DAVEOS_EFAULT;
  }
  const Zone* zone = canonical(name);
  if (zone == nullptr) {
    return -DAVEOS_ENOENT;
  }
  SysInfoReq req{};
  if (!UAccess::copyin(&req, static_cast<uintptr_t>(a1), sizeof(req))) {
    return -DAVEOS_EFAULT;
  }
  int64_t seconds = 0;
  if (!UAccess::copyin(&seconds, static_cast<uintptr_t>(req.seconds_address),
                       sizeof(seconds))) {
    return -DAVEOS_EFAULT;
  }
  Span span{};
  span_at(*zone, seconds, &span);
  SysInfo info{};
  fill_sys(*zone, span, &info);
  if (!UAccess::copyout(static_cast<uintptr_t>(req.result_address), &info,
                        sizeof(info))) {
    return -DAVEOS_EFAULT;
  }
  if (!copy_out_str(static_cast<uintptr_t>(req.abbrev_address),
                    req.abbrev_capacity, abbr(*zone, span.dst))) {
    return -DAVEOS_EFAULT;
  }
  return 0;
}

int64_t local_info(int64_t a0, int64_t a1) {
  char name[64];
  if (!UAccess::copyinstr(name, static_cast<uintptr_t>(a0), sizeof(name))) {
    return -DAVEOS_EFAULT;
  }
  const Zone* zone = canonical(name);
  if (zone == nullptr) {
    return -DAVEOS_ENOENT;
  }
  SysInfoReq req{};
  if (!UAccess::copyin(&req, static_cast<uintptr_t>(a1), sizeof(req))) {
    return -DAVEOS_EFAULT;
  }
  int64_t local = 0;
  if (!UAccess::copyin(&local, static_cast<uintptr_t>(req.seconds_address),
                       sizeof(local))) {
    return -DAVEOS_EFAULT;
  }
  int offsets[2] = {zone->dst_off, zone->std_off};
  Span hits[2]{};
  int nhit = 0;
  for (int off : offsets) {
    if (nhit == 1 && offsets[0] == offsets[1]) {
      break;
    }
    int64_t utc = local - off;
    Span span{};
    span_at(*zone, utc, &span);
    if (span.offset == off) {
      bool dup = false;
      for (int i = 0; i < nhit; i++) {
        if (hits[i].offset == span.offset && hits[i].begin == span.begin) {
          dup = true;
        }
      }
      if (!dup && nhit < 2) {
        hits[nhit++] = span;
      }
    }
  }
  LocalInfo out{};
  if (nhit == 0) {
    out.result = 1; /* nonexistent */
    Span span{};
    span_at(*zone, local - zone->std_off, &span);
    fill_sys(*zone, span, &out.first);
    span_at(*zone, local - zone->dst_off, &span);
    fill_sys(*zone, span, &out.second);
  } else if (nhit == 1) {
    out.result = 0;
    fill_sys(*zone, hits[0], &out.first);
    out.second = out.first;
  } else {
    out.result = 2; /* ambiguous */
    fill_sys(*zone, hits[0], &out.first);
    fill_sys(*zone, hits[1], &out.second);
  }
  if (!UAccess::copyout(static_cast<uintptr_t>(req.result_address), &out,
                        sizeof(out))) {
    return -DAVEOS_EFAULT;
  }
  const char* text = abbr(*zone, nhit > 0 ? hits[0].dst : false);
  if (!copy_out_str(static_cast<uintptr_t>(req.abbrev_address),
                    req.abbrev_capacity, text)) {
    return -DAVEOS_EFAULT;
  }
  return 0;
}

}  // namespace

int64_t tzdb_syscall(uint64_t nr, int64_t a0, int64_t a1, int64_t a2,
                     int64_t a3) {
  (void)a3;
  if (nr == DAVEOS_SYS_TZDB_VERSION) {
    if (!copy_out_str(static_cast<uintptr_t>(a0), static_cast<size_t>(a1),
                      "2026a")) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (nr == DAVEOS_SYS_TZDB_GENERATION || nr == DAVEOS_SYS_TZDB_RELOAD) {
    uint64_t gen = 1;
    if (!UAccess::copyout(static_cast<uintptr_t>(a0), &gen, sizeof(gen))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (nr == DAVEOS_SYS_TZDB_CURRENT_ZONE) {
    char name[64];
    current_name(name, sizeof(name));
    if (!copy_out_str(static_cast<uintptr_t>(a0), static_cast<size_t>(a1),
                      name)) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (nr == DAVEOS_SYS_TZDB_ZONE_COUNT) {
    uint32_t count = static_cast<uint32_t>(sizeof(kZones) / sizeof(kZones[0]));
    if (!UAccess::copyout(static_cast<uintptr_t>(a0), &count, sizeof(count))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (nr == DAVEOS_SYS_TZDB_ZONE_NAME) {
    uint32_t index = static_cast<uint32_t>(a0);
    if (index >= sizeof(kZones) / sizeof(kZones[0])) {
      return -DAVEOS_EINVAL;
    }
    if (!copy_out_str(static_cast<uintptr_t>(a1), static_cast<size_t>(a2),
                      kZones[index].name)) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (nr == DAVEOS_SYS_TZDB_LOCATE_ZONE) {
    char query[64];
    if (!UAccess::copyinstr(query, static_cast<uintptr_t>(a0), sizeof(query))) {
      return -DAVEOS_EFAULT;
    }
    const Zone* zone = canonical(query);
    if (zone == nullptr) {
      return -DAVEOS_ENOENT;
    }
    if (!copy_out_str(static_cast<uintptr_t>(a1), static_cast<size_t>(a2),
                      zone->name)) {
      return -DAVEOS_EFAULT;
    }
    uint32_t index = static_cast<uint32_t>(zone_index(zone));
    if (a3 != 0 &&
        !UAccess::copyout(static_cast<uintptr_t>(a3), &index, sizeof(index))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (nr == DAVEOS_SYS_TZDB_SYS_INFO) {
    return sys_info(a0, a1);
  }
  if (nr == DAVEOS_SYS_TZDB_LOCAL_INFO) {
    return local_info(a0, a1);
  }
  if (nr == DAVEOS_SYS_TZDB_LEAP_COUNT) {
    uint32_t count = 0;
    if (!UAccess::copyout(static_cast<uintptr_t>(a0), &count, sizeof(count))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (nr == DAVEOS_SYS_TZDB_LEAP_INFO) {
    return -DAVEOS_EINVAL;
  }
  return -DAVEOS_ENOSYS;
}
