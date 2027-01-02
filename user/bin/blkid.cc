/*
 * /bin/blkid — show the filesystem type, UUID and label of block devices.
 *
 *   blkid [NAME...]
 *
 *   NAME  a block device as the kernel names it (vda, ramdisk) or its /dev
 *         path (/dev/vda, /dev/ramdisk). With no NAME, every recognized
 *         device is listed.
 *
 * Each line is LABEL, UUID and TYPE in util-linux form, with LABEL or UUID
 * left out when the filesystem has none:
 *
 *   /dev/vda: LABEL="root" UUID="1f0c..." TYPE="ext4"
 *
 * The kernel reads the superblocks (/proc/blkid) because userland cannot
 * read a block device yet. There is no /dev/vda node, so that name is only a
 * label here. Recognized: ext4 (UUID and label) and squashfs (type only).
 *
 * Exit status: 0 when every NAME was recognized (or with no NAME, when at
 * least one device was listed), 2 when a NAME was not recognized or nothing
 * was found, 1 when /proc/blkid cannot be read.
 */
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr const char* kBlkidFile = "/proc/blkid";
constexpr std::string_view kDevPrefix = "/dev/";

struct Device {
  std::string name;
  std::string type;
  std::string uuid;
  std::string label;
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

/* Lines are NAME<TAB>TYPE<TAB>UUID<TAB>LABEL; the label is last, so it may
 * be empty. */
bool parse_line(std::string_view line, Device* out) {
  std::string_view fields[4];
  size_t count = 0;
  while (count < 3) {
    size_t tab = line.find('\t');
    if (tab == std::string_view::npos) {
      return false;
    }
    fields[count++] = line.substr(0, tab);
    line.remove_prefix(tab + 1);
  }
  fields[3] = line;
  out->name = std::string(fields[0]);
  out->type = std::string(fields[1]);
  out->uuid = std::string(fields[2]);
  out->label = std::string(fields[3]);
  return !out->name.empty() && !out->type.empty();
}

std::string_view strip_dev(std::string_view arg) {
  if (arg.starts_with(kDevPrefix)) {
    arg.remove_prefix(kDevPrefix.size());
  }
  return arg;
}

void print_device(const Device& d) {
  std::print("/dev/{}:", d.name);
  if (!d.label.empty()) {
    std::print(" LABEL=\"{}\"", d.label);
  }
  if (!d.uuid.empty()) {
    std::print(" UUID=\"{}\"", d.uuid);
  }
  std::println(" TYPE=\"{}\"", d.type);
}

void usage() { std::fprintf(stderr, "usage: blkid [NAME...]\n"); }

}  // namespace

int main(int argc, char** argv) {
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-h" || a == "--help") {
      usage();
      return 0;
    }
    if (a.size() > 1 && a[0] == '-') {
      usage();
      return 2;
    }
  }

  std::string text;
  if (!read_whole_file(kBlkidFile, &text)) {
    std::fprintf(stderr, "blkid: %s: %s\n", kBlkidFile, std::strerror(errno));
    return 1;
  }

  std::vector<Device> devices;
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    std::string_view line(text.data() + start, end - start);
    start = end + 1;
    if (line.empty()) {
      continue;
    }
    Device d;
    if (!parse_line(line, &d)) {
      std::fprintf(stderr, "blkid: bad line in %s\n", kBlkidFile);
      return 1;
    }
    devices.push_back(std::move(d));
  }

  if (argc == 1) {
    for (const Device& d : devices) {
      print_device(d);
    }
    return devices.empty() ? 2 : 0;
  }

  int status = 0;
  for (int i = 1; i < argc; i++) {
    std::string_view want = strip_dev(argv[i]);
    bool found = false;
    for (const Device& d : devices) {
      if (d.name == want) {
        print_device(d);
        found = true;
        break;
      }
    }
    if (!found) {
      std::fprintf(stderr, "blkid: %s: no known filesystem found\n", argv[i]);
      status = 2;
    }
  }
  return status;
}
