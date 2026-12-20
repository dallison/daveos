/*
 * /bin/mksquashfs — pack a directory tree into a SquashFS 4.0 image.
 *
 *   mksquashfs [--uncompressed] directory image
 *
 * Metadata and file blocks are zlib-compressed unless --uncompressed is
 * set, or compression does not shrink a block. Fragments are disabled.
 */
#include "deflate.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr uint32_t kMagic = 0x73717368u;
constexpr uint32_t kBlockSize = 131072;
constexpr uint16_t kBlockLog = 17;
constexpr size_t kMeta = 8192;
constexpr uint16_t kCompGzip = 1;
constexpr uint16_t kInodeDir = 1;
constexpr uint16_t kInodeFile = 2;
constexpr uint16_t kInodeSymlink = 3;
constexpr uint16_t kFlagNoFragments = 0x0010;

bool g_uncompressed = false;

void put16(std::vector<uint8_t>* out, uint16_t v) {
  out->push_back(static_cast<uint8_t>(v & 0xffu));
  out->push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
}

void put32(std::vector<uint8_t>* out, uint32_t v) {
  out->push_back(static_cast<uint8_t>(v & 0xffu));
  out->push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
  out->push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
  out->push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
}

void put64(std::vector<uint8_t>* out, uint64_t v) {
  put32(out, static_cast<uint32_t>(v));
  put32(out, static_cast<uint32_t>(v >> 32));
}

void poke16(std::vector<uint8_t>* out, size_t off, uint16_t v) {
  (*out)[off] = static_cast<uint8_t>(v & 0xffu);
  (*out)[off + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
}

void poke32(std::vector<uint8_t>* out, size_t off, uint32_t v) {
  (*out)[off] = static_cast<uint8_t>(v & 0xffu);
  (*out)[off + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
  (*out)[off + 2] = static_cast<uint8_t>((v >> 16) & 0xffu);
  (*out)[off + 3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

void poke64(std::vector<uint8_t>* out, size_t off, uint64_t v) {
  poke32(out, off, static_cast<uint32_t>(v));
  poke32(out, off + 4, static_cast<uint32_t>(v >> 32));
}

bool compress_block(const uint8_t* data, size_t n, std::vector<uint8_t>* packed,
                    bool* raw) {
  packed->clear();
  if (g_uncompressed || n == 0) {
    packed->assign(data, data + n);
    *raw = true;
    return true;
  }
  if (!deflate::zlib(data, n, packed)) {
    return false;
  }
  if (packed->size() >= n) {
    packed->assign(data, data + n);
    *raw = true;
    return true;
  }
  *raw = false;
  return true;
}

class MetaWriter {
 public:
  struct Pos {
    size_t block = 0;
    size_t offset = 0;
  };

  Pos tell() const { return {blocks_.size(), buf_.size()}; }

  Pos write(const std::vector<uint8_t>& data) {
    Pos start = tell();
    size_t i = 0;
    while (i < data.size()) {
      size_t room = kMeta - buf_.size();
      size_t take = data.size() - i;
      if (take > room) {
        take = room;
      }
      buf_.insert(buf_.end(), data.begin() + static_cast<std::ptrdiff_t>(i),
                  data.begin() + static_cast<std::ptrdiff_t>(i + take));
      i += take;
      if (buf_.size() == kMeta) {
        blocks_.push_back(buf_);
        buf_.clear();
      }
    }
    return start;
  }

  void reset() {
    blocks_.clear();
    buf_.clear();
    offsets_.clear();
  }

  bool finish(std::vector<uint8_t>* out) {
    if (!buf_.empty()) {
      blocks_.push_back(buf_);
      buf_.clear();
    }
    out->clear();
    offsets_.clear();
    for (const auto& block : blocks_) {
      offsets_.push_back(out->size());
      std::vector<uint8_t> packed;
      bool raw = false;
      if (!compress_block(block.data(), block.size(), &packed, &raw)) {
        return false;
      }
      uint16_t header = static_cast<uint16_t>(packed.size());
      if (raw) {
        header = static_cast<uint16_t>(header | 0x8000u);
      }
      put16(out, header);
      out->insert(out->end(), packed.begin(), packed.end());
    }
    return true;
  }

  uint64_t disk_ref(size_t block, size_t offset) const {
    return (static_cast<uint64_t>(offsets_[block]) << 16) |
           static_cast<uint64_t>(offset);
  }

  const std::vector<size_t>& offsets() const { return offsets_; }

 private:
  std::vector<std::vector<uint8_t>> blocks_;
  std::vector<uint8_t> buf_;
  std::vector<size_t> offsets_;
};

struct Node {
  std::string name;
  uint32_t mode = 0;
  uint32_t mtime = 0;
  uint32_t ino = 0;
  Node* parent = nullptr;
  std::vector<Node*> children;
  std::vector<uint8_t> data;
  std::string target;
  uint64_t start_block = 0;
  std::vector<uint32_t> block_sizes;
  size_t ino_block = 0;
  size_t ino_off = 0;
  size_t dir_block = 0;
  size_t dir_off = 0;
  uint32_t dir_size = 0;
};

std::string join_path(std::string_view dir, std::string_view name) {
  if (dir.empty() || dir == "/") {
    return std::string("/") + std::string(name);
  }
  if (dir.back() == '/') {
    return std::string(dir) + std::string(name);
  }
  return std::string(dir) + "/" + std::string(name);
}

bool read_file(const std::string& path, std::vector<uint8_t>* out) {
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    return false;
  }
  out->clear();
  uint8_t buf[4096];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0) {
      close(fd);
      return false;
    }
    if (n == 0) {
      break;
    }
    out->insert(out->end(), buf, buf + n);
  }
  close(fd);
  return true;
}

bool add_tree(Node* parent, const std::string& path) {
  DIR* dir = opendir(path.c_str());
  if (dir == nullptr) {
    std::println(stderr, "mksquashfs: cannot open '{}'", path);
    return false;
  }
  std::vector<std::string> names;
  for (;;) {
    dirent* dent = readdir(dir);
    if (dent == nullptr) {
      break;
    }
    if (std::strcmp(dent->d_name, ".") == 0 ||
        std::strcmp(dent->d_name, "..") == 0) {
      continue;
    }
    names.emplace_back(dent->d_name);
  }
  closedir(dir);
  std::sort(names.begin(), names.end());

  for (const auto& name : names) {
    if (name.size() > 256) {
      std::println(stderr, "mksquashfs: name too long '{}'", name);
      return false;
    }
    std::string child_path = join_path(path, name);
    struct stat st{};
    if (lstat(child_path.c_str(), &st) != 0) {
      std::println(stderr, "mksquashfs: cannot stat '{}'", child_path);
      return false;
    }
    auto* node = new Node();
    node->name = name;
    node->mode = static_cast<uint32_t>(st.st_mode);
    node->mtime = static_cast<uint32_t>(st.st_mtime);
    node->parent = parent;
    parent->children.push_back(node);
    if (S_ISDIR(st.st_mode)) {
      if (!add_tree(node, child_path)) {
        return false;
      }
    } else if (S_ISLNK(st.st_mode)) {
      char buf[1024];
      ssize_t n = readlink(child_path.c_str(), buf, sizeof(buf) - 1);
      if (n < 0) {
        std::println(stderr, "mksquashfs: cannot read link '{}'", child_path);
        return false;
      }
      buf[n] = '\0';
      node->target.assign(buf, static_cast<size_t>(n));
    } else if (S_ISREG(st.st_mode)) {
      if (!read_file(child_path, &node->data)) {
        std::println(stderr, "mksquashfs: cannot read '{}'", child_path);
        return false;
      }
    } else {
      std::println(stderr, "mksquashfs: skipping special file '{}'",
                   child_path);
      parent->children.pop_back();
      delete node;
    }
  }
  return true;
}

void free_tree(Node* node) {
  for (Node* child : node->children) {
    free_tree(child);
  }
  delete node;
}

void assign_inos(Node* node, uint32_t* next) {
  node->ino = (*next)++;
  for (Node* child : node->children) {
    assign_inos(child, next);
  }
}

uint32_t count_inos(const Node* node) {
  uint32_t n = 1;
  for (const Node* child : node->children) {
    n += count_inos(child);
  }
  return n;
}

void inode_header(std::vector<uint8_t>* out, const Node& node, uint16_t type) {
  put16(out, type);
  put16(out, static_cast<uint16_t>(node.mode & 0xffffu));
  put16(out, 0);
  put16(out, 0);
  put32(out, node.mtime);
  put32(out, node.ino);
}

std::vector<uint8_t> inode_bytes(const Node& node, uint32_t dir_disk_off) {
  std::vector<uint8_t> out;
  if (S_ISDIR(node.mode)) {
    inode_header(&out, node, kInodeDir);
    put32(&out, dir_disk_off);
    put32(&out, 2 + static_cast<uint32_t>(node.children.size()));
    put16(&out, static_cast<uint16_t>(node.dir_size + 3));
    put16(&out, static_cast<uint16_t>(node.dir_off));
    put32(&out, node.parent != nullptr ? node.parent->ino : 0);
    return out;
  }
  if (S_ISREG(node.mode)) {
    inode_header(&out, node, kInodeFile);
    put32(&out, static_cast<uint32_t>(node.start_block));
    put32(&out, 0xffffffffu);
    put32(&out, 0);
    put32(&out, static_cast<uint32_t>(node.data.size()));
    for (uint32_t sz : node.block_sizes) {
      put32(&out, sz);
    }
    return out;
  }
  inode_header(&out, node, kInodeSymlink);
  put32(&out, 1);
  put32(&out, static_cast<uint32_t>(node.target.size()));
  out.insert(out.end(), node.target.begin(), node.target.end());
  return out;
}

uint16_t dirent_type(uint32_t mode) {
  if (S_ISDIR(mode)) {
    return kInodeDir;
  }
  if (S_ISLNK(mode)) {
    return kInodeSymlink;
  }
  return kInodeFile;
}

std::vector<uint8_t> dir_listing(const Node& node,
                                 const std::vector<size_t>* inode_offsets) {
  std::vector<uint8_t> listing;
  size_t i = 0;
  while (i < node.children.size()) {
    size_t first = i;
    size_t last = i + 1;
    while (last < node.children.size() && last - first < 256) {
      const Node* head = node.children[first];
      const Node* next = node.children[last];
      int delta = static_cast<int>(next->ino) - static_cast<int>(head->ino);
      if (delta < -32768 || delta > 32767) {
        break;
      }
      /* Each entry stores only an offset in the header's inode block. */
      if (inode_offsets != nullptr && next->ino_block != head->ino_block) {
        break;
      }
      last++;
    }
    put32(&listing, static_cast<uint32_t>(last - first - 1));
    uint32_t start = 0;
    if (inode_offsets != nullptr) {
      start = static_cast<uint32_t>((*inode_offsets)[node.children[first]->ino_block]);
    }
    put32(&listing, start);
    put32(&listing, node.children[first]->ino);
    for (size_t e = first; e < last; e++) {
      const Node* child = node.children[e];
      put16(&listing, static_cast<uint16_t>(child->ino_off));
      int16_t delta = static_cast<int16_t>(static_cast<int>(child->ino) -
                                           static_cast<int>(node.children[first]->ino));
      put16(&listing, static_cast<uint16_t>(delta));
      put16(&listing, dirent_type(child->mode));
      put16(&listing, static_cast<uint16_t>(child->name.size() - 1));
      listing.insert(listing.end(), child->name.begin(), child->name.end());
    }
    i = last;
  }
  return listing;
}

void write_inode_tree(Node* node, const std::vector<size_t>* dir_offsets,
                      MetaWriter* inodes) {
  uint32_t disk = 0;
  if (dir_offsets != nullptr && S_ISDIR(node->mode) && !dir_offsets->empty()) {
    disk = static_cast<uint32_t>((*dir_offsets)[node->dir_block]);
  }
  auto pos = inodes->write(inode_bytes(*node, disk));
  node->ino_block = pos.block;
  node->ino_off = pos.offset;
  for (Node* child : node->children) {
    write_inode_tree(child, dir_offsets, inodes);
  }
}

void write_dir_tree(Node* node, const std::vector<size_t>* inode_offsets,
                    MetaWriter* dirs) {
  if (!S_ISDIR(node->mode)) {
    return;
  }
  auto listing = dir_listing(*node, inode_offsets);
  auto pos = dirs->write(listing);
  node->dir_block = pos.block;
  node->dir_off = pos.offset;
  node->dir_size = static_cast<uint32_t>(listing.size());
  for (Node* child : node->children) {
    write_dir_tree(child, inode_offsets, dirs);
  }
}

bool emit_files(Node* node, std::vector<uint8_t>* data, uint64_t data_start) {
  if (S_ISREG(node->mode)) {
    node->start_block = data_start + data->size();
    node->block_sizes.clear();
    size_t off = 0;
    while (off < node->data.size()) {
      size_t n = node->data.size() - off;
      if (n > kBlockSize) {
        n = kBlockSize;
      }
      std::vector<uint8_t> packed;
      bool raw = false;
      if (!compress_block(node->data.data() + off, n, &packed, &raw)) {
        return false;
      }
      uint32_t sz = static_cast<uint32_t>(packed.size());
      if (raw) {
        sz |= 0x01000000u;
      }
      node->block_sizes.push_back(sz);
      data->insert(data->end(), packed.begin(), packed.end());
      off += n;
    }
  }
  for (Node* child : node->children) {
    if (!emit_files(child, data, data_start)) {
      return false;
    }
  }
  return true;
}

bool write_image(const std::string& path, const std::vector<uint8_t>& image) {
  int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    return false;
  }
  size_t off = 0;
  while (off < image.size()) {
    ssize_t n = write(fd, image.data() + off, image.size() - off);
    if (n <= 0) {
      close(fd);
      return false;
    }
    off += static_cast<size_t>(n);
  }
  close(fd);
  return true;
}

void usage() {
  std::println(stderr, "usage: mksquashfs [--uncompressed] directory image");
}

}  // namespace

int main(int argc, char** argv) {
  const char* source = nullptr;
  const char* image_path = nullptr;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--uncompressed") == 0) {
      g_uncompressed = true;
    } else if (std::strcmp(argv[i], "-h") == 0 ||
               std::strcmp(argv[i], "--help") == 0) {
      usage();
      return 0;
    } else if (argv[i][0] == '-') {
      usage();
      return 1;
    } else if (source == nullptr) {
      source = argv[i];
    } else if (image_path == nullptr) {
      image_path = argv[i];
    } else {
      usage();
      return 1;
    }
  }
  if (source == nullptr || image_path == nullptr) {
    usage();
    return 1;
  }

  struct stat st{};
  if (lstat(source, &st) != 0 || !S_ISDIR(st.st_mode)) {
    std::println(stderr, "mksquashfs: '{}' is not a directory", source);
    return 1;
  }

  Node root;
  root.mode = static_cast<uint32_t>(st.st_mode);
  root.mtime = static_cast<uint32_t>(st.st_mtime);
  if (!add_tree(&root, source)) {
    for (Node* child : root.children) {
      free_tree(child);
    }
    return 1;
  }

  uint32_t next_ino = 1;
  assign_inos(&root, &next_ino);

  std::vector<uint8_t> data;
  constexpr uint64_t kDataStart = 96;
  bool ok = emit_files(&root, &data, kDataStart);

  /* Inode bytes do not depend on directory disk offsets, so two extra
   * passes publish the final metadata references. */
  MetaWriter dirs;
  MetaWriter inodes;
  std::vector<uint8_t> discard;
  write_dir_tree(&root, nullptr, &dirs);
  write_inode_tree(&root, nullptr, &inodes);
  ok = ok && inodes.finish(&discard);

  dirs.reset();
  write_dir_tree(&root, &inodes.offsets(), &dirs);
  ok = ok && dirs.finish(&discard);

  inodes.reset();
  write_inode_tree(&root, &dirs.offsets(), &inodes);
  ok = ok && inodes.finish(&discard);

  dirs.reset();
  write_dir_tree(&root, &inodes.offsets(), &dirs);
  std::vector<uint8_t> dir_bytes;
  ok = ok && dirs.finish(&dir_bytes);

  inodes.reset();
  write_inode_tree(&root, &dirs.offsets(), &inodes);
  std::vector<uint8_t> inode_bytes_out;
  ok = ok && inodes.finish(&inode_bytes_out);

  MetaWriter ids;
  std::vector<uint8_t> id_pair;
  put32(&id_pair, 0);
  put32(&id_pair, 0);
  ids.write(id_pair);
  std::vector<uint8_t> id_bytes;
  ok = ok && ids.finish(&id_bytes);

  uint32_t ninodes = count_inos(&root);
  uint64_t root_ref = inodes.disk_ref(root.ino_block, root.ino_off);
  for (Node* child : root.children) {
    free_tree(child);
  }
  if (!ok) {
    std::println(stderr, "mksquashfs: failed to build image");
    return 1;
  }

  uint64_t inode_table_start = kDataStart + data.size();
  uint64_t directory_table_start = inode_table_start + inode_bytes_out.size();
  uint64_t id_table_start = directory_table_start + dir_bytes.size();
  uint64_t id_index_at = id_table_start + id_bytes.size();
  uint64_t bytes_used = id_index_at + 8;

  std::vector<uint8_t> image(96, 0);
  poke32(&image, 0, kMagic);
  poke32(&image, 4, ninodes);
  poke32(&image, 8, static_cast<uint32_t>(time(nullptr)));
  poke32(&image, 12, kBlockSize);
  poke32(&image, 16, 0);
  poke16(&image, 20, kCompGzip);
  poke16(&image, 22, kBlockLog);
  poke16(&image, 24, kFlagNoFragments);
  poke16(&image, 26, 2);
  poke16(&image, 28, 4);
  poke16(&image, 30, 0);
  poke64(&image, 32, root_ref);
  poke64(&image, 40, bytes_used);
  poke64(&image, 48, id_index_at);
  poke64(&image, 56, 0xffffffffffffffffull);
  poke64(&image, 64, inode_table_start);
  poke64(&image, 72, directory_table_start);
  poke64(&image, 80, 0xffffffffffffffffull);
  poke64(&image, 88, 0xffffffffffffffffull);
  image.insert(image.end(), data.begin(), data.end());
  image.insert(image.end(), inode_bytes_out.begin(), inode_bytes_out.end());
  image.insert(image.end(), dir_bytes.begin(), dir_bytes.end());
  image.insert(image.end(), id_bytes.begin(), id_bytes.end());
  put64(&image, id_table_start);
  if (image.size() % 4096 != 0) {
    image.resize(image.size() + (4096 - (image.size() % 4096)), 0);
  }

  if (!write_image(image_path, image)) {
    std::println(stderr, "mksquashfs: cannot write '{}'", image_path);
    return 1;
  }
  std::println("wrote {} ({} bytes)", image_path, image.size());
  return 0;
}
