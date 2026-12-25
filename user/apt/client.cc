// SPDX-License-Identifier: Apache-2.0

#include "client.h"

#include "codec.h"
#include "deb.h"
#include "fs.h"
#include "index.h"

#include <sys/wait.h>
#include <unistd.h>

#include <print>
#include <set>
#include <vector>

namespace apt {
namespace {

int report(const Error& err) {
  std::println(stderr, "apt: {}", err.message);
  return 1;
}

Result<std::vector<uint8_t>> decompress_file(std::string_view path) {
  auto bytes = read_file(path);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  codec::Kind kind = codec::from_suffix(path);
  if (kind == codec::Kind::None) {
    kind = codec::detect(bytes->data(), bytes->size());
  }
  if (kind == codec::Kind::None) {
    return std::move(*bytes);
  }
  std::vector<uint8_t> out;
  if (!codec::decompress(kind, bytes->data(), bytes->size(), &out)) {
    return std::unexpected(fail(std::string(codec::name(kind)) +
                                " decompress failed for " + std::string(path)));
  }
  return out;
}

Status download_one(const Fetcher& fetch, const Package& pkg, std::string* path) {
  if (auto st = mkdir_p(kArchives, 0755); !st) {
    return st;
  }
  std::string base = pkg.filename;
  if (size_t slash = base.rfind('/'); slash != std::string::npos) {
    base = base.substr(slash + 1);
  }
  *path = std::string(kArchives) + "/" + base;
  if (auto have = read_file(*path)) {
    if (pkg.sha256.empty() || sha256_hex(*have) == pkg.sha256) {
      return {};
    }
  }
  std::string url = join_uri(pkg.source_uri, pkg.filename);
  std::println("Get: {}", url);
  if (auto st = fetch.to_file(url, *path); !st) {
    return st;
  }
  auto bytes = read_file(*path);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  if (!pkg.sha256.empty() && sha256_hex(*bytes) != pkg.sha256) {
    ::unlink(path->c_str());
    return std::unexpected(fail("SHA256 mismatch for " + pkg.name));
  }
  return {};
}

int run_dpkg_install(const std::string& deb) {
  pid_t pid = ::fork();
  if (pid < 0) {
    std::println(stderr, "apt: fork failed");
    return 1;
  }
  if (pid == 0) {
    ::execl("/bin/dpkg", "dpkg", "-i", deb.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }
  int status = 0;
  if (::waitpid(pid, &status, 0) < 0) {
    return 1;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    return 1;
  }
  return 0;
}

Status resolve(const Index& index, std::string_view name,
               std::set<std::string>* installed, std::set<std::string>* visiting,
               std::vector<Package>* order) {
  if (installed->contains(std::string(name)) || provided_by_daveos(name)) {
    return {};
  }
  if (visiting->contains(std::string(name))) {
    return {};
  }
  const Package* pkg = index.provider(name);
  if (pkg == nullptr) {
    return std::unexpected(fail("unable to locate package " + std::string(name)));
  }
  if (installed->contains(pkg->name)) {
    return {};
  }
  visiting->insert(pkg->name);
  auto walk = [&](std::string_view field) -> Status {
    for (const auto& group : parse_depends(field)) {
      bool satisfied = false;
      const std::string* pick = nullptr;
      for (const std::string& alt : group) {
        if (installed->contains(alt) || provided_by_daveos(alt)) {
          satisfied = true;
          break;
        }
        if (pick == nullptr && index.provider(alt) != nullptr) {
          pick = &alt;
        }
      }
      if (satisfied) {
        continue;
      }
      if (pick == nullptr) {
        return std::unexpected(fail(pkg->name + " depends on " + group.front()));
      }
      if (auto st = resolve(index, *pick, installed, visiting, order); !st) {
        return st;
      }
    }
    return {};
  };
  if (auto st = walk(pkg->pre_depends); !st) {
    visiting->erase(pkg->name);
    return st;
  }
  if (auto st = walk(pkg->depends); !st) {
    visiting->erase(pkg->name);
    return st;
  }
  visiting->erase(pkg->name);
  order->push_back(*pkg);
  installed->insert(pkg->name);
  return {};
}

}  // namespace

Result<std::unique_ptr<Client>> Client::create() {
  return std::unique_ptr<Client>(new Client());
}

int Client::update() {
  auto sources = load_sources();
  if (!sources) {
    return report(sources.error());
  }
  if (auto st = mkdir_p(kLists, 0755); !st) {
    return report(st.error());
  }
  int n = 0;
  for (const Source& src : *sources) {
    std::string inrelease =
        join_uri(src.uri, "dists/" + src.suite + "/InRelease");
    std::println("Get:{} {}", ++n, inrelease);
    auto release = fetch_.body(inrelease);
    if (!release) {
      return report(release.error());
    }
    for (const std::string& comp : src.components) {
      std::string rel_xz =
          comp + "/binary-" + std::string(kArch) + "/Packages.xz";
      std::string rel_gz =
          comp + "/binary-" + std::string(kArch) + "/Packages.gz";
      std::string want = rel_xz;
      std::string expect = release_sha256(*release, rel_xz);
      std::string suffix = ".xz";
      if (expect.empty()) {
        expect = release_sha256(*release, rel_gz);
        want = rel_gz;
        suffix = ".gz";
      }
      if (expect.empty()) {
        return report(fail("InRelease has no Packages hash for " + comp));
      }
      std::string url = join_uri(src.uri, "dists/" + src.suite + "/" + want);
      std::string compressed =
          lists_name(src, comp, std::string("Packages") + suffix);
      std::println("Get:{} {}", ++n, url);
      if (auto st = fetch_.to_file(url, compressed); !st) {
        return report(st.error());
      }
      auto bytes = read_file(compressed);
      if (!bytes) {
        return report(bytes.error());
      }
      if (sha256_hex(*bytes) != expect) {
        return report(fail("SHA256 mismatch for " + want));
      }
      auto plain = decompress_file(compressed);
      if (!plain) {
        return report(plain.error());
      }
      std::string lists = lists_name(src, comp, "Packages");
      if (auto st = write_file(lists, *plain); !st) {
        return report(st.error());
      }
      ::unlink(compressed.c_str());
    }
  }
  auto index = Index::load();
  if (!index) {
    return report(index.error());
  }
  std::println("Reading package lists... Done");
  std::println("{} packages available.", index->size());
  return 0;
}

int Client::download(std::span<const std::string> names) {
  auto index = Index::load();
  if (!index) {
    return report(index.error());
  }
  for (const std::string& name : names) {
    const Package* pkg = index->find(name);
    if (pkg == nullptr) {
      return report(fail("unable to locate package " + name));
    }
    std::string path;
    if (auto st = download_one(fetch_, *pkg, &path); !st) {
      return report(st.error());
    }
    std::println("downloaded {}", path);
  }
  return 0;
}

int Client::install(std::span<const std::string> names) {
  auto index = Index::load();
  if (!index) {
    return report(index.error());
  }
  std::set<std::string> installed = installed_names();
  std::vector<Package> order;
  for (const std::string& name : names) {
    if (provided_by_daveos(name)) {
      std::println("{} is provided by DaveOS.", name);
      continue;
    }
    std::set<std::string> visiting;
    if (auto st = resolve(*index, name, &installed, &visiting, &order); !st) {
      return report(st.error());
    }
  }
  if (order.empty()) {
    std::println("Nothing to install.");
    return 0;
  }
  std::print("The following packages will be installed:");
  for (const Package& pkg : order) {
    std::print(" {}", pkg.name);
  }
  std::println("");
  for (const Package& pkg : order) {
    std::string path;
    if (auto st = download_one(fetch_, pkg, &path); !st) {
      return report(st.error());
    }
    if (run_dpkg_install(path) != 0) {
      return report(fail("dpkg failed for " + pkg.name));
    }
  }
  return 0;
}

int Client::search(std::string_view term) {
  auto index = Index::load();
  if (!index) {
    return report(index.error());
  }
  std::string needle = lower(std::string(term));
  int hits = 0;
  for (const auto& [name, pkg] : index->packages()) {
    std::string hay = lower(name + " " + pkg.description);
    if (hay.find(needle) == std::string::npos) {
      continue;
    }
    std::string desc = pkg.description;
    if (size_t nl = desc.find('\n'); nl != std::string::npos) {
      desc.resize(nl);
    }
    std::println("{} - {}", name, desc);
    hits++;
  }
  return hits == 0 ? 1 : 0;
}

int Client::show(std::string_view name) {
  auto index = Index::load();
  if (!index) {
    return report(index.error());
  }
  const Package* pkg = index->find(name);
  if (pkg == nullptr) {
    return report(fail("unable to locate package " + std::string(name)));
  }
  std::println("Package: {}", pkg->name);
  std::println("Version: {}", pkg->version);
  std::println("Architecture: {}", pkg->arch);
  if (!pkg->depends.empty()) {
    std::println("Depends: {}", pkg->depends);
  }
  std::println("Filename: {}", pkg->filename);
  std::println("Size: {}", pkg->size);
  std::println("SHA256: {}", pkg->sha256);
  std::println("Description: {}", pkg->description);
  return 0;
}

void usage() {
  std::println(stderr, "usage: apt update");
  std::println(stderr, "       apt install PACKAGE...");
  std::println(stderr, "       apt search TERM");
  std::println(stderr, "       apt show PACKAGE");
  std::println(stderr, "       apt download PACKAGE...");
}

}  // namespace apt
