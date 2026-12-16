#pragma once

#include "kresult.h"

#include <string_view>

/*
 * Fixed utsname fields. /proc/sys/kernel/{hostname,domainname} and uname(2)
 * share this store. sysname, release, version, and machine are constants.
 * release is the current star (see version.h); version is "#N".
 */
namespace Uts {

[[nodiscard]] const char* sysname();
[[nodiscard]] const char* nodename();
[[nodiscard]] const char* release();
[[nodiscard]] const char* version();
[[nodiscard]] const char* machine();
[[nodiscard]] const char* domainname();

[[nodiscard]] KStatus set_nodename(std::string_view name);
[[nodiscard]] KStatus set_domainname(std::string_view name);

}  // namespace Uts
