#include "uts.h"

#include "cpu.h"
#include "version.h"

#include <davecc_guest_syscalls.h>

#include <stdio.h>
#include <string.h>

namespace {

char g_nodename[DAVE_UTSNAME_LENGTH] = "daveos";
char g_domainname[DAVE_UTSNAME_LENGTH] = "(none)";

KStatus set_field(char* dst, std::string_view name) {
  if (name.empty() || name.size() + 1 > DAVE_UTSNAME_LENGTH) {
    return kerr(KError::Inval);
  }
  for (char c : name) {
    if (c < 0x20 || c == 0x7f || c == '/') {
      return kerr(KError::Inval);
    }
  }
  memset(dst, 0, DAVE_UTSNAME_LENGTH);
  memcpy(dst, name.data(), name.size());
  return kok();
}

}  // namespace

namespace Uts {

const char* sysname() { return "DaveOS"; }
const char* nodename() { return g_nodename; }
const char* release() { return daveos_release_name(); }
const char* version() {
  static char buf[8];
  if (buf[0] == '\0') {
    snprintf(buf, sizeof(buf), "#%u", daveos_release_number());
  }
  return buf;
}
const char* machine() { return cpu_arch_name(); }
const char* domainname() { return g_domainname; }

KStatus set_nodename(std::string_view name) { return set_field(g_nodename, name); }

KStatus set_domainname(std::string_view name) {
  return set_field(g_domainname, name);
}

}  // namespace Uts
