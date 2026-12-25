// SPDX-License-Identifier: Apache-2.0

#include "index.h"

#include "deb.h"
#include "fs.h"

namespace apt {

Result<Index> Index::load() {
  auto sources = load_sources();
  if (!sources) {
    return std::unexpected(sources.error());
  }
  Index index;
  bool any = false;
  for (const Source& src : *sources) {
    for (const std::string& comp : src.components) {
      std::string path = lists_name(src, comp, "Packages");
      auto bytes = read_file(path);
      if (!bytes) {
        continue;
      }
      any = true;
      std::string_view text(reinterpret_cast<const char*>(bytes->data()),
                            bytes->size());
      for_each_paragraph(text, [&](const Paragraph& p) {
        Package pkg = package_from(p, src.uri);
        if (pkg.name.empty() || !pkg.usable_arch()) {
          return;
        }
        index.packages_[pkg.name] = std::move(pkg);
      });
    }
  }
  if (!any) {
    return std::unexpected(fail("no package lists; run apt update"));
  }
  return index;
}

const Package* Index::find(std::string_view name) const {
  auto it = packages_.find(std::string(name));
  return it == packages_.end() ? nullptr : &it->second;
}

const Package* Index::provider(std::string_view name) const {
  if (const Package* pkg = find(name)) {
    return pkg;
  }
  for (const auto& [_, pkg] : packages_) {
    if (pkg.provides.empty()) {
      continue;
    }
    std::string_view rest = pkg.provides;
    while (!rest.empty()) {
      size_t comma = rest.find(',');
      std::string one =
          trim(comma == std::string_view::npos ? rest : rest.substr(0, comma));
      size_t sp = one.find(' ');
      if (sp != std::string::npos) {
        one.resize(sp);
      }
      if (one == name) {
        return &pkg;
      }
      if (comma == std::string_view::npos) {
        break;
      }
      rest.remove_prefix(comma + 1);
    }
  }
  return nullptr;
}

std::set<std::string> installed_names() {
  std::set<std::string> out;
  out.insert("libc6");
  out.insert("libc-bin");
  out.insert("libgcc-s1");
  out.insert("libcrypt1");
  auto bytes = read_file(kStatus);
  if (!bytes) {
    return out;
  }
  std::string_view text(reinterpret_cast<const char*>(bytes->data()),
                        bytes->size());
  for (const Paragraph& p : parse_paragraphs(text)) {
    const std::string* name = p.get("Package");
    const std::string* st = p.get("Status");
    if (name != nullptr && st != nullptr &&
        st->find("installed") != std::string::npos) {
      out.insert(*name);
    }
    if (const std::string* prov = p.get("Provides")) {
      std::string_view rest = *prov;
      while (!rest.empty()) {
        size_t comma = rest.find(',');
        std::string one =
            trim(comma == std::string_view::npos ? rest : rest.substr(0, comma));
        size_t sp = one.find(' ');
        if (sp != std::string::npos) {
          one.resize(sp);
        }
        if (!one.empty()) {
          out.insert(one);
        }
        if (comma == std::string_view::npos) {
          break;
        }
        rest.remove_prefix(comma + 1);
      }
    }
  }
  return out;
}

}  // namespace apt
