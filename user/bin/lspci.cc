/*
 * /bin/lspci — list the PCI devices the kernel found on bus 0.
 *
 *   lspci [-v]
 *
 *   -v  also show each assigned BAR (decoded from its raw register value) and
 *       the INTx pin with the GIC interrupt it is routed to
 *
 * The data comes from /proc/pci, which the kernel builds from config space.
 * Class names come from a small built-in table, not a database, so a class
 * outside the table prints its numeric code.
 */
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <vector>

namespace {

constexpr const char* kPciFile = "/proc/pci";
constexpr size_t kBars = 6;

struct PciDev {
  unsigned bus = 0;
  unsigned dev = 0;
  unsigned fn = 0;
  unsigned vendor = 0;
  unsigned device = 0;
  unsigned cls = 0;
  unsigned sub = 0;
  unsigned prog_if = 0;
  unsigned pin = 0;   /* 1..4 = INTA..INTD, 0 = none */
  unsigned irq = 0;   /* GIC INTID, 0 = none */
  uint32_t bar[kBars] = {};
};

bool read_whole_file(const char* path, std::string* out) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    return false;
  }
  out->clear();
  char chunk[4096];
  for (;;) {
    ssize_t n = read(fd, chunk, sizeof(chunk));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      close(fd);
      return false;
    }
    if (n == 0) {
      break;
    }
    out->append(chunk, static_cast<size_t>(n));
  }
  close(fd);
  return true;
}

std::vector<std::string> split_fields(const std::string& line) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && line[i] == ' ') {
      i++;
    }
    size_t start = i;
    while (i < line.size() && line[i] != ' ') {
      i++;
    }
    if (i > start) {
      out.push_back(line.substr(start, i - start));
    }
  }
  return out;
}

/* Parses one /proc/pci line: "BB:DD.F VVVV DDDD CC SS PP PIN IRQ B0..B5". */
bool parse_line(const std::string& line, PciDev* d) {
  std::vector<std::string> f = split_fields(line);
  if (f.size() != 1 + 7 + kBars) {
    return false;
  }
  const std::string& loc = f[0];
  size_t colon = loc.find(':');
  size_t dot = loc.find('.');
  if (colon == std::string::npos || dot == std::string::npos || dot < colon) {
    return false;
  }
  d->bus = std::strtoul(loc.substr(0, colon).c_str(), nullptr, 16);
  d->dev = std::strtoul(loc.substr(colon + 1, dot - colon - 1).c_str(),
                        nullptr, 16);
  d->fn = std::strtoul(loc.substr(dot + 1).c_str(), nullptr, 16);
  unsigned* fields[] = {&d->vendor, &d->device, &d->cls, &d->sub,
                        &d->prog_if, &d->pin, &d->irq};
  for (size_t i = 0; i < 7; i++) {
    *fields[i] = std::strtoul(f[1 + i].c_str(), nullptr, 16);
  }
  for (size_t i = 0; i < kBars; i++) {
    d->bar[i] = static_cast<uint32_t>(
        std::strtoul(f[8 + i].c_str(), nullptr, 16));
  }
  return true;
}

std::string class_name(const PciDev& d) {
  switch (d.cls) {
    case 0x00:
      return "Unclassified device";
    case 0x01:
      if (d.sub == 0x06) return "SATA controller";
      if (d.sub == 0x08) return "Non-Volatile memory controller";
      return "Mass storage controller";
    case 0x02:
      return d.sub == 0x00 ? "Ethernet controller" : "Network controller";
    case 0x03:
      return d.sub == 0x00 ? "VGA compatible controller"
                           : "Display controller";
    case 0x04:
      return "Multimedia controller";
    case 0x05:
      return "Memory controller";
    case 0x06:
      if (d.sub == 0x00) return "Host bridge";
      if (d.sub == 0x01) return "ISA bridge";
      if (d.sub == 0x04) return "PCI bridge";
      return "Bridge";
    case 0x07:
      return "Communication controller";
    case 0x08:
      return "System peripheral";
    case 0x09:
      return "Input device controller";
    case 0x0c:
      if (d.sub == 0x03) return "USB controller";
      if (d.sub == 0x05) return "SMBus";
      return "Serial bus controller";
    case 0x0d:
      return "Wireless controller";
    default: {
      char buf[32];
      std::snprintf(buf, sizeof(buf), "Class %02x%02x", d.cls, d.sub);
      return buf;
    }
  }
}

/* Programming interface names for the USB controllers (class 0c, sub 03). */
std::string prog_if_name(const PciDev& d) {
  if (d.cls != 0x0c || d.sub != 0x03) {
    return "";
  }
  switch (d.prog_if) {
    case 0x00: return " (UHCI)";
    case 0x10: return " (OHCI)";
    case 0x20: return " (EHCI)";
    case 0x30: return " (XHCI)";
    case 0xfe: return " (device)";
    default: return "";
  }
}

void print_bars(const PciDev& d) {
  for (size_t i = 0; i < kBars; i++) {
    uint32_t lo = d.bar[i];
    if (lo == 0) {
      continue; /* not implemented or not assigned */
    }
    if ((lo & 1) != 0) {
      std::println("\tRegion {}: I/O ports at {:x}", i, lo & ~0x3u);
      continue;
    }
    bool prefetch = (lo & 0x8) != 0;
    bool is64 = ((lo >> 1) & 0x3) == 0x2;
    uint64_t addr = lo & ~0xfull;
    if (is64 && i + 1 < kBars) {
      addr |= static_cast<uint64_t>(d.bar[i + 1]) << 32;
      std::println("\tRegion {}: Memory at {:x} (64-bit, {}prefetchable)", i,
                   addr, prefetch ? "" : "non-");
      i++; /* the upper word is part of this BAR */
      continue;
    }
    std::println("\tRegion {}: Memory at {:x} (32-bit, {}prefetchable)", i,
                 addr, prefetch ? "" : "non-");
  }
}

void print_interrupt(const PciDev& d) {
  if (d.pin == 0) {
    std::println("\tInterrupt: none");
    return;
  }
  char letter = static_cast<char>('A' + d.pin - 1);
  if (d.irq == 0) {
    std::println("\tInterrupt: pin {} not routed", letter);
    return;
  }
  std::println("\tInterrupt: pin {} routed to GIC INTID {}", letter, d.irq);
}

void usage() { std::fprintf(stderr, "usage: lspci [-v]\n"); }

}  // namespace

int main(int argc, char** argv) {
  bool verbose = false;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "-v") == 0) {
      verbose = true;
    } else {
      usage();
      return 2;
    }
  }

  std::string text;
  if (!read_whole_file(kPciFile, &text)) {
    std::fprintf(stderr, "lspci: %s: %s\n", kPciFile, std::strerror(errno));
    return 1;
  }

  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    std::string line = text.substr(start, end - start);
    start = end + 1;
    if (line.empty()) {
      continue;
    }
    PciDev d;
    if (!parse_line(line, &d)) {
      std::fprintf(stderr, "lspci: bad line in %s: %s\n", kPciFile,
                   line.c_str());
      return 1;
    }
    std::println("{:02x}:{:02x}.{:x} {}{}: {:04x}:{:04x}", d.bus, d.dev, d.fn,
                 class_name(d), prog_if_name(d), d.vendor, d.device);
    if (verbose) {
      print_interrupt(d);
      print_bars(d);
    }
  }
  return 0;
}
