// SPDX-License-Identifier: Apache-2.0

#include "deb.h"

#include "fs.h"

namespace apt {

void Paragraph::set(std::string key, std::string value) {
  fields_[std::move(key)] = std::move(value);
}

const std::string* Paragraph::get(std::string_view key) const {
  auto it = fields_.find(std::string(key));
  return it == fields_.end() ? nullptr : &it->second;
}

std::vector<Paragraph> parse_paragraphs(std::string_view text) {
  std::vector<Paragraph> paras;
  for_each_paragraph(text, [&](Paragraph& p) { paras.push_back(std::move(p)); });
  return paras;
}

Result<std::vector<Source>> load_sources() {
  auto bytes = read_file(kSources);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  std::string_view text(reinterpret_cast<const char*>(bytes->data()),
                        bytes->size());
  std::vector<Source> out;
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string_view::npos) {
      eol = text.size();
    }
    std::string line = trim(text.substr(i, eol - i));
    i = eol < text.size() ? eol + 1 : text.size();
    if (line.empty() || line.front() == '#') {
      continue;
    }
    if (!line.starts_with("deb ")) {
      continue;
    }
    std::string_view rest = std::string_view(line).substr(4);
    auto take = [&]() -> std::string {
      while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
        rest.remove_prefix(1);
      }
      size_t n = 0;
      while (n < rest.size() && rest[n] != ' ' && rest[n] != '\t') {
        n++;
      }
      std::string tok(rest.substr(0, n));
      rest.remove_prefix(n);
      return tok;
    };
    Source src;
    src.uri = take();
    src.suite = take();
    while (true) {
      std::string c = take();
      if (c.empty()) {
        break;
      }
      src.components.push_back(std::move(c));
    }
    if (src.uri.empty() || src.suite.empty() || src.components.empty()) {
      return std::unexpected(fail("bad sources.list line"));
    }
    out.push_back(std::move(src));
  }
  if (out.empty()) {
    return std::unexpected(fail("no deb lines in sources.list"));
  }
  return out;
}

std::string join_uri(std::string_view uri, std::string_view path) {
  std::string out(uri);
  while (!out.empty() && out.back() == '/') {
    out.pop_back();
  }
  if (!path.empty() && path.front() != '/') {
    out.push_back('/');
  }
  out.append(path);
  return out;
}

std::string lists_name(const Source& src, std::string_view component,
                       std::string_view file) {
  std::string host = src.uri;
  if (auto p = host.find("://"); p != std::string::npos) {
    host = host.substr(p + 3);
  }
  for (char& c : host) {
    if (c == '/' || c == ':') {
      c = '_';
    }
  }
  return std::string(kLists) + "/" + host + "_" + src.suite + "_" +
         std::string(component) + "_binary-" + std::string(kArch) + "_" +
         std::string(file);
}

std::string release_sha256(std::string_view release, std::string_view want) {
  bool in_sha = false;
  size_t i = 0;
  while (i < release.size()) {
    size_t eol = release.find('\n', i);
    if (eol == std::string_view::npos) {
      eol = release.size();
    }
    std::string_view line = release.substr(i, eol - i);
    i = eol < release.size() ? eol + 1 : release.size();
    if (line == "SHA256:") {
      in_sha = true;
      continue;
    }
    if (!in_sha) {
      continue;
    }
    if (line.empty() || (line.front() != ' ' && line.front() != '\t')) {
      in_sha = false;
      continue;
    }
    std::string t = trim(line);
    size_t sp1 = t.find(' ');
    if (sp1 == std::string::npos) {
      continue;
    }
    std::string hash = t.substr(0, sp1);
    std::string rest = trim(t.substr(sp1));
    size_t sp2 = rest.find(' ');
    if (sp2 == std::string::npos) {
      continue;
    }
    std::string path = trim(rest.substr(sp2));
    if (path == want) {
      return lower(hash);
    }
  }
  return {};
}

Package package_from(const Paragraph& p, std::string_view uri) {
  Package pkg;
  if (const std::string* v = p.get("Package")) {
    pkg.name = *v;
  }
  if (const std::string* v = p.get("Version")) {
    pkg.version = *v;
  }
  if (const std::string* v = p.get("Architecture")) {
    pkg.arch = *v;
  }
  if (const std::string* v = p.get("Filename")) {
    pkg.filename = *v;
  }
  if (const std::string* v = p.get("SHA256")) {
    pkg.sha256 = lower(*v);
  }
  if (const std::string* v = p.get("Depends")) {
    pkg.depends = *v;
  }
  if (const std::string* v = p.get("Pre-Depends")) {
    pkg.pre_depends = *v;
  }
  if (const std::string* v = p.get("Provides")) {
    pkg.provides = *v;
  }
  if (const std::string* v = p.get("Description")) {
    pkg.description = *v;
  }
  if (const std::string* v = p.get("Size")) {
    pkg.size = 0;
    for (char c : *v) {
      if (c < '0' || c > '9') {
        break;
      }
      pkg.size = pkg.size * 10 + static_cast<uint64_t>(c - '0');
    }
  }
  pkg.source_uri = std::string(uri);
  return pkg;
}

std::vector<std::vector<std::string>> parse_depends(std::string_view text) {
  std::vector<std::vector<std::string>> groups;
  while (!text.empty()) {
    size_t comma = text.find(',');
    std::string_view group =
        comma == std::string_view::npos ? text : text.substr(0, comma);
    std::vector<std::string> alts;
    while (!group.empty()) {
      size_t bar = group.find('|');
      std::string_view one =
          bar == std::string_view::npos ? group : group.substr(0, bar);
      std::string name = trim(one);
      if (size_t p = name.find('('); p != std::string::npos) {
        name = trim(std::string_view(name).substr(0, p));
      }
      if (size_t p = name.find('['); p != std::string::npos) {
        std::string arch = name.substr(p);
        name = trim(std::string_view(name).substr(0, p));
        if (arch.find(kArch) == std::string::npos &&
            arch.find("linux-any") == std::string::npos &&
            arch.find("any-arm") == std::string::npos) {
          name.clear();
        }
      }
      if (size_t p = name.find(':'); p != std::string::npos) {
        name.resize(p);
      }
      if (!name.empty()) {
        alts.push_back(std::move(name));
      }
      if (bar == std::string_view::npos) {
        break;
      }
      group.remove_prefix(bar + 1);
    }
    if (!alts.empty()) {
      groups.push_back(std::move(alts));
    }
    if (comma == std::string_view::npos) {
      break;
    }
    text.remove_prefix(comma + 1);
  }
  return groups;
}

}  // namespace apt
