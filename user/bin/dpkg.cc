/*
 * /bin/dpkg — install and remove Debian binary packages.
 *
 *   dpkg [--root DIR] -i|--install PKG.deb...
 *   dpkg [--root DIR] -r|--remove PACKAGE...
 *   dpkg [--root DIR] -l|--list
 *   dpkg [--root DIR] -s|--status PACKAGE
 *   dpkg [--root DIR] -L|--listfiles PACKAGE
 *
 * A package is an ar archive of debian-binary, control.tar.gz, and
 * data.tar.gz (gzip or uncompressed ustar/gnu tar). Installed state is
 * /var/lib/dpkg/status plus a file list under /var/lib/dpkg/info.
 */
#include "inflate.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr size_t kTarBlock = 512;

struct Bytes {
  const uint8_t* p = nullptr;
  size_t n = 0;
};

enum class Kind { File, Dir, Link, Hard };

struct Entry {
  Kind kind = Kind::File;
  std::string path;
  uint32_t mode = 0644;
  std::string link;
  std::vector<uint8_t> data;
};

struct Control {
  std::string package;
  std::string version;
  std::string arch;
  std::string maintainer;
  std::string description;
  std::string section = "misc";
  std::string priority = "optional";
};

struct Paragraph {
  std::vector<std::pair<std::string, std::string>> fields;

  const std::string* get(std::string_view key) const {
    for (const auto& f : fields) {
      if (f.first == key) {
        return &f.second;
      }
    }
    return nullptr;
  }

  void set(std::string key, std::string value) {
    for (auto& f : fields) {
      if (f.first == key) {
        f.second = std::move(value);
        return;
      }
    }
    fields.emplace_back(std::move(key), std::move(value));
  }
};

std::string trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return std::string(s);
}

std::string root_join(std::string_view root, std::string_view rel) {
  std::string r(root);
  while (r.size() > 1 && r.back() == '/') {
    r.pop_back();
  }
  if (rel.empty() || rel.front() != '/') {
    r.push_back('/');
    r.append(rel);
  } else if (r == "/") {
    r = std::string(rel);
  } else {
    r.append(rel);
  }
  return r;
}

std::optional<std::vector<uint8_t>> read_file(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    return std::nullopt;
  }
  std::vector<uint8_t> out;
  uint8_t buf[8192];
  for (;;) {
    ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n < 0) {
      ::close(fd);
      return std::nullopt;
    }
    if (n == 0) {
      break;
    }
    out.insert(out.end(), buf, buf + n);
  }
  ::close(fd);
  return out;
}

bool write_file(const std::string& path, const void* data, size_t n, mode_t mode) {
  int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (fd < 0) {
    return false;
  }
  const auto* p = static_cast<const uint8_t*>(data);
  size_t off = 0;
  while (off < n) {
    ssize_t w = ::write(fd, p + off, n - off);
    if (w < 0) {
      ::close(fd);
      return false;
    }
    off += static_cast<size_t>(w);
  }
  ::close(fd);
  ::chmod(path.c_str(), mode);
  return true;
}

bool mkdir_one(const std::string& path, mode_t mode) {
  if (::mkdir(path.c_str(), mode) == 0) {
    return true;
  }
  struct stat st {};
  if (::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
    return true;
  }
  return false;
}

bool mkdir_p(const std::string& path, mode_t mode) {
  if (path.empty() || path == "/") {
    return true;
  }
  std::string cur;
  for (size_t i = 0; i < path.size(); i++) {
    cur.push_back(path[i]);
    if (path[i] == '/' && cur.size() > 1) {
      cur.pop_back();
      if (!cur.empty() && !mkdir_one(cur, mode)) {
        return false;
      }
      cur.push_back('/');
    }
  }
  return mkdir_one(path, mode);
}

uint64_t parse_octal(const char* s, size_t n) {
  uint64_t v = 0;
  bool any = false;
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (c == 0 || c == ' ') {
      if (any) {
        break;
      }
      continue;
    }
    if (c < '0' || c > '7') {
      break;
    }
    any = true;
    v = (v << 3) | static_cast<uint64_t>(c - '0');
  }
  return v;
}

std::string cstr_field(const char* s, size_t n) {
  size_t len = 0;
  while (len < n && s[len] != 0) {
    len++;
  }
  return std::string(s, len);
}

bool tar_checksum_ok(const uint8_t* hdr) {
  unsigned sum = 0;
  for (size_t i = 0; i < kTarBlock; i++) {
    if (i >= 148 && i < 156) {
      sum += static_cast<unsigned>(' ');
    } else {
      sum += hdr[i];
    }
  }
  uint64_t got = parse_octal(reinterpret_cast<const char*>(hdr + 148), 8);
  return got == sum;
}

std::optional<std::string> clean_rel(std::string name) {
  while (!name.empty() && name.back() == '/') {
    name.pop_back();
  }
  if (name.starts_with("./")) {
    name.erase(0, 2);
  }
  while (!name.empty() && name.front() == '/') {
    name.erase(name.begin());
  }
  if (name.empty() || name == ".") {
    return std::string();
  }
  size_t i = 0;
  while (i < name.size()) {
    size_t slash = name.find('/', i);
    std::string part = name.substr(i, slash == std::string::npos ? std::string::npos : slash - i);
    if (part.empty() || part == "..") {
      return std::nullopt;
    }
    if (slash == std::string::npos) {
      break;
    }
    i = slash + 1;
  }
  return name;
}

bool parse_tar(const uint8_t* data, size_t n, std::vector<Entry>* out, std::string* err) {
  std::string long_name;
  std::string long_link;
  size_t off = 0;
  while (off + kTarBlock <= n) {
    const uint8_t* hdr = data + off;
    bool zero = true;
    for (size_t i = 0; i < kTarBlock; i++) {
      if (hdr[i] != 0) {
        zero = false;
        break;
      }
    }
    if (zero) {
      return true;
    }
    if (!tar_checksum_ok(hdr)) {
      *err = "bad tar checksum";
      return false;
    }
    off += kTarBlock;
    uint64_t size = parse_octal(reinterpret_cast<const char*>(hdr + 124), 12);
    if (off + size > n) {
      *err = "tar member truncated";
      return false;
    }
    char type = static_cast<char>(hdr[156]);
    std::string name = long_name.empty()
                           ? cstr_field(reinterpret_cast<const char*>(hdr), 100)
                           : long_name;
    if (long_name.empty()) {
      std::string prefix = cstr_field(reinterpret_cast<const char*>(hdr + 345), 155);
      if (!prefix.empty()) {
        name = prefix + "/" + name;
      }
    }
    std::string link = long_link.empty()
                           ? cstr_field(reinterpret_cast<const char*>(hdr + 157), 100)
                           : long_link;
    long_name.clear();
    long_link.clear();
    const uint8_t* body = data + off;
    size_t span = static_cast<size_t>((size + kTarBlock - 1) & ~(kTarBlock - 1));
    off += span;

    if (type == 'L') {
      long_name.assign(reinterpret_cast<const char*>(body),
                       strnlen(reinterpret_cast<const char*>(body), static_cast<size_t>(size)));
      continue;
    }
    if (type == 'K') {
      long_link.assign(reinterpret_cast<const char*>(body),
                       strnlen(reinterpret_cast<const char*>(body), static_cast<size_t>(size)));
      continue;
    }
    if (type == 'g' || type == 'x') {
      continue;
    }
    auto rel = clean_rel(name);
    if (!rel) {
      *err = "tar path escapes the package root";
      return false;
    }
    if (rel->empty()) {
      continue;
    }
    Entry e;
    e.path = "/" + *rel;
    e.mode = static_cast<uint32_t>(parse_octal(reinterpret_cast<const char*>(hdr + 100), 8));
    if (e.mode == 0) {
      e.mode = (type == '5') ? 0755 : 0644;
    }
    if (type == '5') {
      e.kind = Kind::Dir;
    } else if (type == '2') {
      e.kind = Kind::Link;
      e.link = link;
    } else if (type == '1') {
      e.kind = Kind::Hard;
      e.link = link;
    } else if (type == '0' || type == '\0') {
      e.kind = Kind::File;
      e.data.assign(body, body + size);
    } else {
      *err = "unsupported tar member";
      return false;
    }
    out->push_back(std::move(e));
  }
  return true;
}

struct Member {
  std::string name;
  Bytes body;
};

bool parse_ar(const uint8_t* data, size_t n, std::vector<Member>* out, std::string* err) {
  std::string_view magic(reinterpret_cast<const char*>(data), n < 8 ? n : 8);
  if (n < 8 || magic != "!<arch>\n") {
    *err = "not a debian package (missing ar header)";
    return false;
  }
  size_t off = 8;
  while (off + 60 <= n) {
    const char* h = reinterpret_cast<const char*>(data + off);
    if (std::memcmp(h + 58, "`\n", 2) != 0) {
      *err = "bad ar member header";
      return false;
    }
    std::string name = trim(std::string_view(h, 16));
    if (!name.empty() && name.back() == '/') {
      name.pop_back();
    }
    uint64_t size = 0;
    for (int i = 48; i < 58; i++) {
      char c = h[i];
      if (c == ' ') {
        continue;
      }
      if (c < '0' || c > '9') {
        break;
      }
      size = size * 10 + static_cast<uint64_t>(c - '0');
    }
    off += 60;
    if (off + size > n) {
      *err = "ar member truncated";
      return false;
    }
    /* BSD long name: "#1/N" then N name bytes in the body. */
    if (name.starts_with("#1/")) {
      uint64_t nlen = 0;
      for (size_t i = 3; i < name.size(); i++) {
        if (name[i] < '0' || name[i] > '9') {
          *err = "bad ar long name";
          return false;
        }
        nlen = nlen * 10 + static_cast<uint64_t>(name[i] - '0');
      }
      if (nlen > size) {
        *err = "bad ar long name";
        return false;
      }
      name.assign(reinterpret_cast<const char*>(data + off),
                  strnlen(reinterpret_cast<const char*>(data + off), static_cast<size_t>(nlen)));
      off += static_cast<size_t>(nlen);
      size -= nlen;
    }
    Member m;
    m.name = std::move(name);
    m.body = {data + off, static_cast<size_t>(size)};
    out->push_back(std::move(m));
    off += static_cast<size_t>(size);
    if ((size & 1u) != 0 && off < n) {
      off++;
    }
  }
  return true;
}

bool unpack_member(Bytes body, std::string_view name, std::vector<uint8_t>* out, std::string* err) {
  bool gz = name.ends_with(".gz") ||
            (body.n >= 2 && body.p[0] == 0x1f && body.p[1] == 0x8b);
  if (name.ends_with(".xz") || name.ends_with(".zst") || name.ends_with(".bz2")) {
    *err = "package compression is not gzip";
    return false;
  }
  if (!gz) {
    out->assign(body.p, body.p + body.n);
    return true;
  }
  auto inflated = inflate::gzip(body.p, body.n, nullptr);
  if (!inflated.ok) {
    *err = "gzip inflate failed";
    return false;
  }
  *out = std::move(inflated.data);
  return true;
}

std::vector<Paragraph> parse_control_text(std::string_view text) {
  std::vector<Paragraph> paras;
  Paragraph cur;
  std::string key;
  std::string value;
  auto flush_field = [&]() {
    if (!key.empty()) {
      cur.set(key, value);
      key.clear();
      value.clear();
    }
  };
  auto flush_para = [&]() {
    flush_field();
    if (!cur.fields.empty()) {
      paras.push_back(std::move(cur));
      cur = Paragraph{};
    }
  };
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string_view::npos) {
      eol = text.size();
    }
    std::string_view line = text.substr(i, eol - i);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    i = eol < text.size() ? eol + 1 : text.size();
    if (line.empty()) {
      flush_para();
      continue;
    }
    if (line.front() == ' ' || line.front() == '\t') {
      if (!key.empty()) {
        value.push_back('\n');
        value.append(line.substr(1));
      }
      continue;
    }
    flush_field();
    size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    key = trim(line.substr(0, colon));
    value = trim(line.substr(colon + 1));
  }
  flush_para();
  return paras;
}

bool load_control(const std::vector<Entry>& entries, Control* ctl, std::string* err) {
  const Entry* file = nullptr;
  for (const Entry& e : entries) {
    if (e.kind == Kind::File && (e.path == "/control" || e.path == "/./control")) {
      file = &e;
      break;
    }
  }
  if (file == nullptr) {
    *err = "package has no control file";
    return false;
  }
  std::string_view text(reinterpret_cast<const char*>(file->data.data()), file->data.size());
  auto paras = parse_control_text(text);
  if (paras.empty()) {
    *err = "empty control file";
    return false;
  }
  const Paragraph& p = paras[0];
  auto need = [&](const char* k, std::string* dest) -> bool {
    const std::string* v = p.get(k);
    if (v == nullptr || v->empty()) {
      *err = std::string("control file missing ") + k;
      return false;
    }
    *dest = *v;
    return true;
  };
  if (!need("Package", &ctl->package) || !need("Version", &ctl->version) ||
      !need("Architecture", &ctl->arch) || !need("Maintainer", &ctl->maintainer) ||
      !need("Description", &ctl->description)) {
    return false;
  }
  if (const std::string* s = p.get("Section")) {
    ctl->section = *s;
  }
  if (const std::string* s = p.get("Priority")) {
    ctl->priority = *s;
  }
  if (ctl->package.find('/') != std::string::npos ||
      ctl->package.find(' ') != std::string::npos) {
    *err = "invalid package name";
    return false;
  }
  return true;
}

bool arch_ok(std::string_view arch, bool force) {
  return force || arch == "all" || arch == "arm64" || arch == "aarch64";
}

std::string parent_dir(std::string_view path) {
  size_t slash = path.rfind('/');
  if (slash == std::string_view::npos || slash == 0) {
    return "/";
  }
  return std::string(path.substr(0, slash));
}

bool install_entries(const std::string& root, const std::vector<Entry>& entries, std::string* err) {
  for (const Entry& e : entries) {
    std::string dest = root_join(root, e.path);
    if (e.kind == Kind::Dir) {
      if (!mkdir_p(dest, e.mode & 07777)) {
        *err = "cannot create " + dest;
        return false;
      }
      continue;
    }
    if (!mkdir_p(parent_dir(dest), 0755)) {
      *err = "cannot create " + parent_dir(dest);
      return false;
    }
    ::unlink(dest.c_str());
    if (e.kind == Kind::File) {
      if (!write_file(dest, e.data.data(), e.data.size(), e.mode & 07777)) {
        *err = "cannot write " + dest;
        return false;
      }
    } else if (e.kind == Kind::Link) {
      if (::symlink(e.link.c_str(), dest.c_str()) != 0) {
        *err = "cannot symlink " + dest;
        return false;
      }
    } else {
      std::string target = e.link;
      if (!target.empty() && target.front() != '/') {
        auto rel = clean_rel(target);
        if (!rel || rel->empty()) {
          *err = "bad hard link in package";
          return false;
        }
        target = root_join(root, "/" + *rel);
      } else {
        target = root_join(root, target);
      }
      if (::link(target.c_str(), dest.c_str()) != 0) {
        *err = "cannot link " + dest;
        return false;
      }
    }
  }
  return true;
}

std::string info_dir(const std::string& root) {
  return root_join(root, "/var/lib/dpkg/info");
}

std::string status_path(const std::string& root) {
  return root_join(root, "/var/lib/dpkg/status");
}

bool ensure_db(const std::string& root, std::string* err) {
  if (!mkdir_p(info_dir(root), 0755)) {
    *err = "cannot create /var/lib/dpkg";
    return false;
  }
  std::string st = status_path(root);
  if (::access(st.c_str(), F_OK) != 0) {
    if (!write_file(st, "", 0, 0644)) {
      *err = "cannot create status file";
      return false;
    }
  }
  return true;
}

bool load_status(const std::string& root, std::vector<Paragraph>* out) {
  auto bytes = read_file(status_path(root));
  if (!bytes) {
    return true;
  }
  std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
  *out = parse_control_text(text);
  return true;
}

std::string format_paragraph(const Paragraph& p) {
  std::string out;
  for (const auto& f : p.fields) {
    out += f.first;
    out += ": ";
    bool first = true;
    size_t i = 0;
    while (i <= f.second.size()) {
      size_t eol = f.second.find('\n', i);
      if (eol == std::string::npos) {
        eol = f.second.size();
      }
      if (!first) {
        out += "\n ";
      }
      out.append(f.second, i, eol - i);
      first = false;
      if (eol == f.second.size()) {
        break;
      }
      i = eol + 1;
    }
    out += '\n';
  }
  return out;
}

bool save_status(const std::string& root, const std::vector<Paragraph>& paras, std::string* err) {
  std::string text;
  for (const Paragraph& p : paras) {
    if (!text.empty()) {
      text += '\n';
    }
    text += format_paragraph(p);
  }
  if (!text.empty() && text.back() != '\n') {
    text += '\n';
  }
  std::string path = status_path(root);
  std::string tmp = path + ".tmp";
  if (!write_file(tmp, text.data(), text.size(), 0644)) {
    *err = "cannot write status file";
    return false;
  }
  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    *err = "cannot replace status file";
    return false;
  }
  return true;
}

Paragraph* find_pkg(std::vector<Paragraph>* paras, std::string_view name) {
  for (Paragraph& p : *paras) {
    const std::string* n = p.get("Package");
    if (n != nullptr && *n == name) {
      return &p;
    }
  }
  return nullptr;
}

bool read_list(const std::string& path, std::vector<std::string>* out) {
  auto bytes = read_file(path);
  if (!bytes) {
    return false;
  }
  std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string_view::npos) {
      eol = text.size();
    }
    std::string line = trim(text.substr(i, eol - i));
    if (!line.empty()) {
      out->push_back(std::move(line));
    }
    i = eol < text.size() ? eol + 1 : text.size();
  }
  return true;
}

bool other_owns(const std::string& root, std::string_view pkg, std::string_view path) {
  /* A shared directory stays if some other package lists it. */
  std::string dir = info_dir(root);
  /* Scan status names rather than the directory, so a stale list is ignored. */
  std::vector<Paragraph> paras;
  load_status(root, &paras);
  for (const Paragraph& p : paras) {
    const std::string* name = p.get("Package");
    const std::string* st = p.get("Status");
    if (name == nullptr || *name == pkg || st == nullptr ||
        st->find("installed") == std::string::npos) {
      continue;
    }
    std::vector<std::string> list;
    if (!read_list(dir + "/" + *name + ".list", &list)) {
      continue;
    }
    for (const std::string& line : list) {
      if (line == path) {
        return true;
      }
    }
  }
  return false;
}

bool remove_paths(const std::string& root, std::string_view pkg, const std::vector<std::string>& paths) {
  std::vector<std::string> ordered = paths;
  /* Longer paths first so files go before the directories that hold them. */
  for (size_t i = 1; i < ordered.size(); i++) {
    std::string key = ordered[i];
    size_t j = i;
    while (j > 0 && ordered[j - 1].size() < key.size()) {
      ordered[j] = ordered[j - 1];
      j--;
    }
    ordered[j] = key;
  }
  for (const std::string& rel : ordered) {
    if (rel == "/" || other_owns(root, pkg, rel)) {
      continue;
    }
    std::string dest = root_join(root, rel);
    if (::unlink(dest.c_str()) != 0) {
      ::rmdir(dest.c_str());
    }
  }
  return true;
}

std::string list_text(const std::vector<Entry>& entries) {
  std::string text;
  for (const Entry& e : entries) {
    text += e.path;
    text += '\n';
  }
  return text;
}

size_t installed_bytes(const std::vector<Entry>& entries) {
  size_t n = 0;
  for (const Entry& e : entries) {
    n += e.data.size();
  }
  return n;
}

Paragraph status_paragraph(const Control& ctl, size_t bytes) {
  Paragraph p;
  p.set("Package", ctl.package);
  p.set("Status", "install ok installed");
  p.set("Priority", ctl.priority);
  p.set("Section", ctl.section);
  size_t kb = (bytes + 1023) / 1024;
  p.set("Installed-Size", std::to_string(kb));
  p.set("Maintainer", ctl.maintainer);
  p.set("Architecture", ctl.arch);
  p.set("Version", ctl.version);
  p.set("Description", ctl.description);
  return p;
}

bool install_deb(const std::string& root, const std::string& deb, bool force_arch) {
  auto bytes = read_file(deb);
  if (!bytes) {
    std::println(stderr, "dpkg: cannot read {}", deb);
    return false;
  }
  std::string err;
  std::vector<Member> members;
  if (!parse_ar(bytes->data(), bytes->size(), &members, &err)) {
    std::println(stderr, "dpkg: {}: {}", deb, err);
    return false;
  }
  const Member* control = nullptr;
  const Member* data = nullptr;
  const Member* ver = nullptr;
  for (const Member& m : members) {
    if (m.name == "debian-binary") {
      ver = &m;
    } else if (m.name.starts_with("control.tar")) {
      control = &m;
    } else if (m.name.starts_with("data.tar")) {
      data = &m;
    }
  }
  if (ver == nullptr || control == nullptr || data == nullptr) {
    std::println(stderr, "dpkg: {}: missing debian-binary, control.tar, or data.tar", deb);
    return false;
  }
  std::string_view vb(reinterpret_cast<const char*>(ver->body.p), ver->body.n);
  if (vb != "2.0\n" && vb != "2.0") {
    std::println(stderr, "dpkg: {}: unsupported debian-binary version", deb);
    return false;
  }
  std::vector<uint8_t> control_tar;
  std::vector<uint8_t> data_tar;
  if (!unpack_member(control->body, control->name, &control_tar, &err) ||
      !unpack_member(data->body, data->name, &data_tar, &err)) {
    std::println(stderr, "dpkg: {}: {}", deb, err);
    return false;
  }
  std::vector<Entry> ctl_entries;
  std::vector<Entry> data_entries;
  if (!parse_tar(control_tar.data(), control_tar.size(), &ctl_entries, &err) ||
      !parse_tar(data_tar.data(), data_tar.size(), &data_entries, &err)) {
    std::println(stderr, "dpkg: {}: {}", deb, err);
    return false;
  }
  Control ctl;
  if (!load_control(ctl_entries, &ctl, &err)) {
    std::println(stderr, "dpkg: {}: {}", deb, err);
    return false;
  }
  if (!arch_ok(ctl.arch, force_arch)) {
    std::println(stderr, "dpkg: {}: architecture {} does not match this system", deb, ctl.arch);
    return false;
  }
  if (!ensure_db(root, &err)) {
    std::println(stderr, "dpkg: {}", err);
    return false;
  }
  std::vector<Paragraph> paras;
  load_status(root, &paras);
  if (Paragraph* old = find_pkg(&paras, ctl.package)) {
    const std::string* st = old->get("Status");
    if (st != nullptr && st->find("installed") != std::string::npos) {
      std::vector<std::string> old_list;
      read_list(info_dir(root) + "/" + ctl.package + ".list", &old_list);
      std::vector<std::string> keep;
      for (const std::string& path : old_list) {
        bool still = false;
        for (const Entry& e : data_entries) {
          if (e.path == path) {
            still = true;
            break;
          }
        }
        if (!still) {
          keep.push_back(path);
        }
      }
      remove_paths(root, ctl.package, keep);
    }
  }
  if (!install_entries(root, data_entries, &err)) {
    std::println(stderr, "dpkg: {}: {}", deb, err);
    return false;
  }
  std::string list = list_text(data_entries);
  std::string list_path = info_dir(root) + "/" + ctl.package + ".list";
  if (!write_file(list_path, list.data(), list.size(), 0644)) {
    std::println(stderr, "dpkg: cannot write {}", list_path);
    return false;
  }
  Paragraph neu = status_paragraph(ctl, installed_bytes(data_entries));
  if (Paragraph* old = find_pkg(&paras, ctl.package)) {
    *old = std::move(neu);
  } else {
    paras.push_back(std::move(neu));
  }
  if (!save_status(root, paras, &err)) {
    std::println(stderr, "dpkg: {}", err);
    return false;
  }
  std::println("dpkg: installed {} {}", ctl.package, ctl.version);
  return true;
}

bool remove_pkg(const std::string& root, const std::string& name) {
  std::string err;
  if (!ensure_db(root, &err)) {
    std::println(stderr, "dpkg: {}", err);
    return false;
  }
  std::vector<Paragraph> paras;
  load_status(root, &paras);
  Paragraph* p = find_pkg(&paras, name);
  if (p == nullptr) {
    std::println(stderr, "dpkg: {} is not installed", name);
    return false;
  }
  std::vector<std::string> list;
  read_list(info_dir(root) + "/" + name + ".list", &list);
  remove_paths(root, name, list);
  ::unlink((info_dir(root) + "/" + name + ".list").c_str());
  std::vector<Paragraph> kept;
  for (Paragraph& para : paras) {
    const std::string* n = para.get("Package");
    if (n == nullptr || *n != name) {
      kept.push_back(std::move(para));
    }
  }
  if (!save_status(root, kept, &err)) {
    std::println(stderr, "dpkg: {}", err);
    return false;
  }
  std::println("dpkg: removed {}", name);
  return true;
}

std::string first_line(const std::string& s) {
  size_t n = s.find('\n');
  if (n == std::string::npos) {
    return s;
  }
  return s.substr(0, n);
}

bool list_installed(const std::string& root) {
  std::vector<Paragraph> paras;
  load_status(root, &paras);
  std::println("{:<4}{:<24}{:<16}{:<10}{}", "ii", "Name", "Version", "Arch", "Description");
  for (const Paragraph& p : paras) {
    const std::string* st = p.get("Status");
    if (st == nullptr || st->find("installed") == std::string::npos) {
      continue;
    }
    auto field = [&](const char* k) -> std::string {
      const std::string* v = p.get(k);
      return v != nullptr ? *v : "";
    };
    std::println("{:<4}{:<24}{:<16}{:<10}{}", "ii", field("Package"), field("Version"),
                 field("Architecture"), first_line(field("Description")));
  }
  return true;
}

bool show_status(const std::string& root, const std::string& name) {
  std::vector<Paragraph> paras;
  load_status(root, &paras);
  Paragraph* p = find_pkg(&paras, name);
  if (p == nullptr) {
    std::println(stderr, "dpkg: {} is not installed", name);
    return false;
  }
  std::print("{}", format_paragraph(*p));
  return true;
}

bool list_files(const std::string& root, const std::string& name) {
  std::vector<Paragraph> paras;
  load_status(root, &paras);
  if (find_pkg(&paras, name) == nullptr) {
    std::println(stderr, "dpkg: {} is not installed", name);
    return false;
  }
  std::vector<std::string> list;
  if (!read_list(info_dir(root) + "/" + name + ".list", &list)) {
    std::println(stderr, "dpkg: {} has no file list", name);
    return false;
  }
  for (const std::string& path : list) {
    std::println("{}", root_join(root, path));
  }
  return true;
}

void usage() {
  std::println(stderr, "usage: dpkg [--root DIR] [--force-architecture] -i PACKAGE.deb...");
  std::println(stderr, "       dpkg [--root DIR] -r PACKAGE...");
  std::println(stderr, "       dpkg [--root DIR] -l");
  std::println(stderr, "       dpkg [--root DIR] -s PACKAGE");
  std::println(stderr, "       dpkg [--root DIR] -L PACKAGE");
}

}  // namespace

int main(int argc, char** argv) {
  std::string root = "/";
  bool force_arch = false;
  enum class Act { None, Install, Remove, List, Status, Files };
  Act act = Act::None;
  std::vector<std::string> args;
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    auto need = [&](std::string* dest) -> bool {
      if (i + 1 >= argc) {
        usage();
        return false;
      }
      *dest = argv[++i];
      return true;
    };
    if (a == "-h" || a == "--help") {
      usage();
      return 0;
    }
    if (a == "--root") {
      if (!need(&root)) {
        return 2;
      }
      continue;
    }
    if (a.starts_with("--root=")) {
      root = std::string(a.substr(7));
      continue;
    }
    if (a == "--force-architecture") {
      force_arch = true;
      continue;
    }
    if (a == "-i" || a == "--install") {
      act = Act::Install;
      continue;
    }
    if (a == "-r" || a == "--remove") {
      act = Act::Remove;
      continue;
    }
    if (a == "-l" || a == "--list") {
      act = Act::List;
      continue;
    }
    if (a == "-s" || a == "--status") {
      act = Act::Status;
      continue;
    }
    if (a == "-L" || a == "--listfiles") {
      act = Act::Files;
      continue;
    }
    if (a.starts_with('-')) {
      usage();
      return 2;
    }
    args.emplace_back(a);
  }
  if (act == Act::None) {
    usage();
    return 2;
  }
  if (act == Act::List) {
    return list_installed(root) ? 0 : 1;
  }
  if (args.empty()) {
    usage();
    return 2;
  }
  bool ok = true;
  for (const std::string& arg : args) {
    bool one = false;
    if (act == Act::Install) {
      one = install_deb(root, arg, force_arch);
    } else if (act == Act::Remove) {
      one = remove_pkg(root, arg);
    } else if (act == Act::Status) {
      one = show_status(root, arg);
    } else {
      one = list_files(root, arg);
    }
    ok = ok && one;
  }
  return ok ? 0 : 1;
}
