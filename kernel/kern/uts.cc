#include "uts.h"

#include "cpu.h"
#include "ns.h"
#include "version.h"

#include <davecc_guest_syscalls.h>

#include <stdio.h>

namespace Uts {

const char* sysname() { return "DaveOS"; }
const char* nodename() {
  UtsNamespace* ns = Ns::current_uts();
  return ns != nullptr ? ns->nodename() : "daveos";
}
const char* release() { return daveos_release_name(); }
const char* version() {
  static char buf[8];
  if (buf[0] == '\0') {
    snprintf(buf, sizeof(buf), "#%u", daveos_release_number());
  }
  return buf;
}
const char* machine() { return cpu_arch_name(); }
const char* domainname() {
  UtsNamespace* ns = Ns::current_uts();
  return ns != nullptr ? ns->domainname() : "(none)";
}

KStatus set_nodename(std::string_view name) {
  UtsNamespace* ns = Ns::current_uts();
  return ns != nullptr ? ns->set_nodename(name) : kerr(KError::Inval);
}

KStatus set_domainname(std::string_view name) {
  UtsNamespace* ns = Ns::current_uts();
  return ns != nullptr ? ns->set_domainname(name) : kerr(KError::Inval);
}

}  // namespace Uts
