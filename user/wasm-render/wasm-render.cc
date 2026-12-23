// SPDX-License-Identifier: Apache-2.0
// /bin/wasm-render: run a davecc wasm32 program and present its drawing
// in a davewm window.

#include "davewm_client.h"
#include "wasm3.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

constexpr uint32_t kWasiSuccess = 0;
constexpr uint32_t kWasiBadf = 8;
constexpr uint32_t kWasiInval = 28;
constexpr uint32_t kWasiNoent = 44;
constexpr uint32_t kWasiNosys = 52;
constexpr uint8_t kFiletypeDir = 3;
constexpr uint8_t kFiletypeFile = 4;
constexpr int kPreopenFd = 3;

struct WasiIovec {
  uint32_t buf;
  uint32_t buf_len;
};

davewm::Client g_wm;
uint32_t g_window = 0;
int g_shm_fd = -1;
uint8_t* g_shm = nullptr;
size_t g_shm_bytes = 0;
char g_shm_name[64]{};
int g_width = 0;
int g_height = 0;
bool g_closed = false;
int g_exit_code = 0;
bool g_exited = false;
int g_argc = 0;
char** g_argv = nullptr;
int g_preopen_host = -1;
std::vector<int> g_fds;

uint32_t ErrnoToWasi(int err) {
  switch (err) {
    case EBADF:
      return kWasiBadf;
    case ENOENT:
      return kWasiNoent;
    case EINVAL:
      return kWasiInval;
    default:
      return kWasiNosys;
  }
}

int HostFd(int fd) {
  if (fd < 0 || static_cast<size_t>(fd) >= g_fds.size()) {
    return -1;
  }
  return g_fds[static_cast<size_t>(fd)];
}

void EnsureFdTable() {
  if (!g_fds.empty()) {
    return;
  }
  g_fds.resize(4, -1);
  g_fds[0] = 0;
  g_fds[1] = 1;
  g_fds[2] = 2;
  g_preopen_host = open("/", O_RDONLY);
  g_fds[3] = g_preopen_host;
}

int AllocFd(int host) {
  for (size_t i = 4; i < g_fds.size(); i++) {
    if (g_fds[i] < 0) {
      g_fds[i] = host;
      return static_cast<int>(i);
    }
  }
  g_fds.push_back(host);
  return static_cast<int>(g_fds.size() - 1);
}

void CloseWindow() {
  if (g_window != 0) {
    (void)g_wm.destroy_window(g_window);
    g_window = 0;
  }
  if (g_shm != nullptr) {
    (void)munmap(g_shm, g_shm_bytes);
    g_shm = nullptr;
    g_shm_bytes = 0;
  }
  if (g_shm_fd >= 0) {
    close(g_shm_fd);
    g_shm_fd = -1;
  }
  if (g_shm_name[0] != '\0') {
    (void)shm_unlink(g_shm_name);
    g_shm_name[0] = '\0';
  }
}

bool OpenWindow(int width, int height) {
  if (g_window != 0 && g_width == width && g_height == height) {
    return true;
  }
  CloseWindow();
  if (!g_wm.connect("wasm-render")) {
    return false;
  }
  g_window = g_wm.create_window("wasm32", static_cast<uint32_t>(width),
                                static_cast<uint32_t>(height));
  if (g_window == 0) {
    return false;
  }
  std::snprintf(g_shm_name, sizeof(g_shm_name), "/davewm-wasm-%u", g_window);
  g_shm_bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
  if (!davewm::make_shm_buffer(g_shm_name, g_shm_bytes, &g_shm_fd, &g_shm) ||
      !g_wm.set_buffer(g_window, g_shm_name, static_cast<uint32_t>(width),
                       static_cast<uint32_t>(height),
                       static_cast<uint32_t>(width) * 4u)) {
    CloseWindow();
    return false;
  }
  g_width = width;
  g_height = height;
  return true;
}

void PollWindow(bool wait) {
  if (g_window == 0 || g_closed) {
    return;
  }
  davewm::Event ev;
  if (!g_wm.next_event(&ev, wait)) {
    return;
  }
  if (ev.kind == davewm::Event::Kind::Close) {
    g_closed = true;
  }
}

m3ApiRawFunction(WasiArgsSizesGet) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArgMem(uint32_t*, argc);
  m3ApiGetArgMem(uint32_t*, argv_buf_size);
  m3ApiCheckMem(argc, 4);
  m3ApiCheckMem(argv_buf_size, 4);
  uint32_t bytes = 0;
  for (int i = 0; i < g_argc; i++) {
    bytes += static_cast<uint32_t>(std::strlen(g_argv[i]) + 1);
  }
  *argc = static_cast<uint32_t>(g_argc);
  *argv_buf_size = bytes;
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiArgsGet) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArgMem(uint32_t*, argv);
  m3ApiGetArgMem(char*, buf);
  m3ApiCheckMem(argv, static_cast<size_t>(g_argc) * 4u);
  uint32_t offset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(buf) -
                                          reinterpret_cast<uintptr_t>(_mem));
  for (int i = 0; i < g_argc; i++) {
    argv[i] = offset;
    const size_t n = std::strlen(g_argv[i]) + 1;
    m3ApiCheckMem(buf, n);
    std::memcpy(buf, g_argv[i], n);
    buf += n;
    offset += static_cast<uint32_t>(n);
  }
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiEnvironSizesGet) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArgMem(uint32_t*, count);
  m3ApiGetArgMem(uint32_t*, buf_size);
  m3ApiCheckMem(count, 4);
  m3ApiCheckMem(buf_size, 4);
  *count = 0;
  *buf_size = 0;
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiEnvironGet) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(uint32_t, environ);
  m3ApiGetArg(uint32_t, buf);
  (void)environ;
  (void)buf;
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiRandomGet) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArgMem(uint8_t*, buf);
  m3ApiGetArg(uint32_t, len);
  m3ApiCheckMem(buf, len);
  uint32_t done = 0;
  while (done < len) {
    uint32_t chunk = len - done;
    if (chunk > 256) {
      chunk = 256;
    }
    if (getentropy(buf + done, static_cast<size_t>(chunk)) != 0) {
      m3ApiReturn(ErrnoToWasi(errno));
    }
    done += chunk;
  }
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiClockTimeGet) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(uint32_t, clock_id);
  m3ApiGetArg(uint64_t, precision);
  m3ApiGetArgMem(uint64_t*, time);
  (void)precision;
  m3ApiCheckMem(time, 8);
  clockid_t clk = CLOCK_REALTIME;
  if (clock_id == 1) {
    clk = CLOCK_MONOTONIC;
  }
  timespec ts{};
  if (clock_gettime(clk, &ts) != 0) {
    m3ApiReturn(ErrnoToWasi(errno));
  }
  *time = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
          static_cast<uint64_t>(ts.tv_nsec);
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiProcExit) {
  m3ApiGetArg(uint32_t, code);
  g_exit_code = static_cast<int>(code);
  g_exited = true;
  m3ApiTrap("proc_exit");
}

m3ApiRawFunction(WasiFdWrite) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(int32_t, fd);
  m3ApiGetArgMem(WasiIovec*, iovs);
  m3ApiGetArg(uint32_t, iovs_len);
  m3ApiGetArgMem(uint32_t*, written);
  m3ApiCheckMem(iovs, static_cast<size_t>(iovs_len) * sizeof(WasiIovec));
  m3ApiCheckMem(written, 4);
  const int host = HostFd(fd);
  if (host < 0) {
    m3ApiReturn(kWasiBadf);
  }
  uint32_t total = 0;
  for (uint32_t i = 0; i < iovs_len; i++) {
    auto* bytes = static_cast<uint8_t*>(_mem) + iovs[i].buf;
    m3ApiCheckMem(bytes, iovs[i].buf_len);
    ssize_t n = write(host, bytes, iovs[i].buf_len);
    if (n < 0) {
      m3ApiReturn(ErrnoToWasi(errno));
    }
    total += static_cast<uint32_t>(n);
  }
  *written = total;
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiFdRead) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(int32_t, fd);
  m3ApiGetArgMem(WasiIovec*, iovs);
  m3ApiGetArg(uint32_t, iovs_len);
  m3ApiGetArgMem(uint32_t*, nread);
  m3ApiCheckMem(iovs, static_cast<size_t>(iovs_len) * sizeof(WasiIovec));
  m3ApiCheckMem(nread, 4);
  const int host = HostFd(fd);
  if (host < 0) {
    m3ApiReturn(kWasiBadf);
  }
  uint32_t total = 0;
  for (uint32_t i = 0; i < iovs_len; i++) {
    auto* bytes = static_cast<uint8_t*>(_mem) + iovs[i].buf;
    m3ApiCheckMem(bytes, iovs[i].buf_len);
    ssize_t n = read(host, bytes, iovs[i].buf_len);
    if (n < 0) {
      m3ApiReturn(ErrnoToWasi(errno));
    }
    total += static_cast<uint32_t>(n);
    if (static_cast<uint32_t>(n) < iovs[i].buf_len) {
      break;
    }
  }
  *nread = total;
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiFdClose) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(int32_t, fd);
  const int host = HostFd(fd);
  if (host < 0) {
    m3ApiReturn(kWasiBadf);
  }
  if (fd > 2) {
    close(host);
    g_fds[static_cast<size_t>(fd)] = -1;
  }
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiFdSeek) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(int32_t, fd);
  m3ApiGetArg(int64_t, offset);
  m3ApiGetArg(uint32_t, whence);
  m3ApiGetArgMem(uint64_t*, pos);
  m3ApiCheckMem(pos, 8);
  const int host = HostFd(fd);
  if (host < 0) {
    m3ApiReturn(kWasiBadf);
  }
  int host_whence = SEEK_SET;
  if (whence == 1) {
    host_whence = SEEK_CUR;
  } else if (whence == 2) {
    host_whence = SEEK_END;
  }
  off_t result = lseek(host, static_cast<off_t>(offset), host_whence);
  if (result < 0) {
    m3ApiReturn(ErrnoToWasi(errno));
  }
  *pos = static_cast<uint64_t>(result);
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiFdPrestatGet) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(int32_t, fd);
  m3ApiGetArgMem(uint8_t*, buf);
  m3ApiCheckMem(buf, 8);
  if (fd != kPreopenFd) {
    m3ApiReturn(kWasiBadf);
  }
  buf[0] = 0;
  const uint32_t name_len = 1;
  std::memcpy(buf + 4, &name_len, 4);
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiFdPrestatDirName) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(int32_t, fd);
  m3ApiGetArgMem(char*, path);
  m3ApiGetArg(uint32_t, path_len);
  if (fd != kPreopenFd) {
    m3ApiReturn(kWasiBadf);
  }
  if (path_len < 1) {
    m3ApiReturn(kWasiInval);
  }
  m3ApiCheckMem(path, 1);
  path[0] = '/';
  m3ApiReturn(kWasiSuccess);
}

void FillFilestat(uint8_t* buf, const struct stat& st) {
  std::memset(buf, 0, 64);
  std::memcpy(buf + 0, &st.st_dev, sizeof(st.st_dev) > 8 ? 8 : sizeof(st.st_dev));
  uint64_t ino = static_cast<uint64_t>(st.st_ino);
  std::memcpy(buf + 8, &ino, 8);
  buf[16] = S_ISDIR(st.st_mode) ? kFiletypeDir : kFiletypeFile;
  uint64_t nlink = static_cast<uint64_t>(st.st_nlink);
  std::memcpy(buf + 24, &nlink, 8);
  uint64_t size = static_cast<uint64_t>(st.st_size);
  std::memcpy(buf + 32, &size, 8);
}

m3ApiRawFunction(WasiFdFilestatGet) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(int32_t, fd);
  m3ApiGetArgMem(uint8_t*, buf);
  m3ApiCheckMem(buf, 64);
  const int host = HostFd(fd);
  if (host < 0) {
    m3ApiReturn(kWasiBadf);
  }
  struct stat st {};
  if (fstat(host, &st) != 0) {
    m3ApiReturn(ErrnoToWasi(errno));
  }
  FillFilestat(buf, st);
  m3ApiReturn(kWasiSuccess);
}

bool CopyGuestPath(void* mem, uint32_t path_ptr, uint32_t path_len, char* out,
                   size_t out_size) {
  if (path_len + 1 > out_size) {
    return false;
  }
  std::memcpy(out, static_cast<uint8_t*>(mem) + path_ptr, path_len);
  out[path_len] = '\0';
  return true;
}

m3ApiRawFunction(WasiPathFilestatGet) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(int32_t, dirfd);
  m3ApiGetArg(uint32_t, flags);
  m3ApiGetArg(uint32_t, path_ptr);
  m3ApiGetArg(uint32_t, path_len);
  m3ApiGetArgMem(uint8_t*, buf);
  (void)flags;
  m3ApiCheckMem(buf, 64);
  m3ApiCheckMem(static_cast<uint8_t*>(_mem) + path_ptr, path_len);
  if (dirfd != kPreopenFd) {
    m3ApiReturn(kWasiBadf);
  }
  char path[512];
  if (!CopyGuestPath(_mem, path_ptr, path_len, path, sizeof(path))) {
    m3ApiReturn(kWasiInval);
  }
  struct stat st {};
  if (stat(path[0] == '/' ? path : path, &st) != 0) {
    // Relative paths are resolved against the preopened root.
    char full[512];
    std::snprintf(full, sizeof(full), "/%s", path);
    if (stat(path[0] == '/' ? path : full, &st) != 0) {
      m3ApiReturn(ErrnoToWasi(errno));
    }
  }
  FillFilestat(buf, st);
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiPathOpen) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(int32_t, dirfd);
  m3ApiGetArg(uint32_t, dirflags);
  m3ApiGetArg(uint32_t, path_ptr);
  m3ApiGetArg(uint32_t, path_len);
  m3ApiGetArg(uint32_t, oflags);
  m3ApiGetArg(uint64_t, rights_base);
  m3ApiGetArg(uint64_t, rights_inheriting);
  m3ApiGetArg(uint32_t, fdflags);
  m3ApiGetArgMem(uint32_t*, opened);
  (void)dirflags;
  (void)rights_base;
  (void)rights_inheriting;
  m3ApiCheckMem(opened, 4);
  m3ApiCheckMem(static_cast<uint8_t*>(_mem) + path_ptr, path_len);
  if (dirfd != kPreopenFd) {
    m3ApiReturn(kWasiBadf);
  }
  char path[512];
  if (!CopyGuestPath(_mem, path_ptr, path_len, path, sizeof(path))) {
    m3ApiReturn(kWasiInval);
  }
  int flags = O_RDWR;
  if ((oflags & 1u) != 0) {
    flags |= O_CREAT;
  }
  if ((oflags & 8u) != 0) {
    flags |= O_TRUNC;
  }
  if ((fdflags & 1u) != 0) {
    flags |= O_APPEND;
  }
  char full[512];
  const char* host_path = path;
  if (path[0] != '/') {
    std::snprintf(full, sizeof(full), "/%s", path);
    host_path = full;
  }
  int host = open(host_path, flags, 0644);
  if (host < 0 && (flags & O_CREAT) == 0) {
    host = open(host_path, O_RDONLY);
  }
  if (host < 0) {
    m3ApiReturn(ErrnoToWasi(errno));
  }
  *opened = static_cast<uint32_t>(AllocFd(host));
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiPathUnlink) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(int32_t, dirfd);
  m3ApiGetArg(uint32_t, path_ptr);
  m3ApiGetArg(uint32_t, path_len);
  m3ApiCheckMem(static_cast<uint8_t*>(_mem) + path_ptr, path_len);
  if (dirfd != kPreopenFd) {
    m3ApiReturn(kWasiBadf);
  }
  char path[512];
  if (!CopyGuestPath(_mem, path_ptr, path_len, path, sizeof(path))) {
    m3ApiReturn(kWasiInval);
  }
  if (unlink(path) != 0) {
    m3ApiReturn(ErrnoToWasi(errno));
  }
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(WasiPathRmdir) {
  m3ApiReturnType(uint32_t);
  m3ApiGetArg(int32_t, dirfd);
  m3ApiGetArg(uint32_t, path_ptr);
  m3ApiGetArg(uint32_t, path_len);
  m3ApiCheckMem(static_cast<uint8_t*>(_mem) + path_ptr, path_len);
  if (dirfd != kPreopenFd) {
    m3ApiReturn(kWasiBadf);
  }
  char path[512];
  if (!CopyGuestPath(_mem, path_ptr, path_len, path, sizeof(path))) {
    m3ApiReturn(kWasiInval);
  }
  if (rmdir(path) != 0) {
    m3ApiReturn(ErrnoToWasi(errno));
  }
  m3ApiReturn(kWasiSuccess);
}

m3ApiRawFunction(DaveosPresent) {
  m3ApiGetArg(uint32_t, pixels_ptr);
  m3ApiGetArg(int32_t, width);
  m3ApiGetArg(int32_t, height);
  if (width <= 0 || height <= 0) {
    m3ApiTrap("present size");
  }
  const size_t bytes =
      static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
  m3ApiCheckMem(static_cast<uint8_t*>(_mem) + pixels_ptr, bytes);
  if (!OpenWindow(width, height)) {
    m3ApiTrap("present window");
  }
  std::memcpy(g_shm, static_cast<uint8_t*>(_mem) + pixels_ptr, bytes);
  (void)g_wm.damage_all(g_window);
  PollWindow(false);
  m3ApiSuccess();
}

m3ApiRawFunction(DaveosClosed) {
  m3ApiReturnType(uint32_t);
  PollWindow(true);
  m3ApiReturn(g_closed ? 1u : 0u);
}

M3Result LinkHost(IM3Module module) {
  M3Result result = m3Err_none;
  const char* wasi = "wasi_snapshot_preview1";
#define LINK(mod, name, sig, fn)                                          \
  do {                                                                    \
    M3Result linked =                                                     \
        m3_LinkRawFunction(module, mod, name, sig, &fn);                  \
    if (linked != m3Err_none &&                                           \
        linked != m3Err_functionLookupFailed) {                           \
      return linked;                                                      \
    }                                                                     \
  } while (0)
  LINK(wasi, "args_get", "i(**)", WasiArgsGet);
  LINK(wasi, "args_sizes_get", "i(**)", WasiArgsSizesGet);
  LINK(wasi, "environ_get", "i(**)", WasiEnvironGet);
  LINK(wasi, "environ_sizes_get", "i(**)", WasiEnvironSizesGet);
  LINK(wasi, "random_get", "i(*i)", WasiRandomGet);
  LINK(wasi, "clock_time_get", "i(iI*)", WasiClockTimeGet);
  LINK(wasi, "proc_exit", "v(i)", WasiProcExit);
  LINK(wasi, "fd_seek", "i(iIi*)", WasiFdSeek);
  LINK(wasi, "fd_read", "i(i*i*)", WasiFdRead);
  LINK(wasi, "fd_write", "i(i*i*)", WasiFdWrite);
  LINK(wasi, "fd_close", "i(i)", WasiFdClose);
  LINK(wasi, "fd_prestat_get", "i(i*)", WasiFdPrestatGet);
  LINK(wasi, "fd_prestat_dir_name", "i(i*i)", WasiFdPrestatDirName);
  LINK(wasi, "path_open", "i(ii*iiIIi*)", WasiPathOpen);
  LINK(wasi, "path_filestat_get", "i(ii*i*)", WasiPathFilestatGet);
  LINK(wasi, "fd_filestat_get", "i(i*)", WasiFdFilestatGet);
  LINK(wasi, "path_unlink_file", "i(i*i)", WasiPathUnlink);
  LINK(wasi, "path_remove_directory", "i(i*i)", WasiPathRmdir);
  LINK("daveos", "present", "v(iii)", DaveosPresent);
  LINK("daveos", "closed", "i()", DaveosClosed);
#undef LINK
  return result;
}

bool ReadFile(const char* path, std::vector<uint8_t>* out) {
  FILE* f = std::fopen(path, "rb");
  if (f == nullptr) {
    return false;
  }
  if (std::fseek(f, 0, SEEK_END) != 0) {
    std::fclose(f);
    return false;
  }
  const long n = std::ftell(f);
  if (n < 0) {
    std::fclose(f);
    return false;
  }
  std::rewind(f);
  out->resize(static_cast<size_t>(n));
  const size_t got = std::fread(out->data(), 1, out->size(), f);
  std::fclose(f);
  return got == out->size();
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: wasm-render file.wasm [args...]\n");
    return 1;
  }
  EnsureFdTable();
  g_argc = argc - 1;
  g_argv = argv + 1;

  std::vector<uint8_t> wasm;
  if (!ReadFile(argv[1], &wasm)) {
    std::fprintf(stderr, "wasm-render: cannot read %s\n", argv[1]);
    return 1;
  }

  IM3Environment env = m3_NewEnvironment();
  IM3Runtime runtime = m3_NewRuntime(env, 256 * 1024, nullptr);
  IM3Module module = nullptr;
  M3Result result =
      m3_ParseModule(env, &module, wasm.data(), static_cast<uint32_t>(wasm.size()));
  if (result != m3Err_none) {
    std::fprintf(stderr, "wasm-render: parse: %s\n", result);
    return 1;
  }
  result = m3_LoadModule(runtime, module);
  if (result != m3Err_none) {
    std::fprintf(stderr, "wasm-render: load: %s\n", result);
    return 1;
  }
  result = LinkHost(module);
  if (result != m3Err_none) {
    std::fprintf(stderr, "wasm-render: link: %s\n", result);
    return 1;
  }

  IM3Function start = nullptr;
  result = m3_FindFunction(&start, runtime, "_start");
  if (result != m3Err_none) {
    result = m3_FindFunction(&start, runtime, "main");
  }
  if (result != m3Err_none) {
    std::fprintf(stderr, "wasm-render: no _start/main\n");
    return 1;
  }
  result = m3_CallV(start);
  if (result != m3Err_none && !g_exited &&
      std::strcmp(result, "proc_exit") != 0) {
    std::fprintf(stderr, "wasm-render: run: %s\n", result);
    CloseWindow();
    return 1;
  }
  while (!g_closed && g_window != 0) {
    PollWindow(true);
  }
  CloseWindow();
  m3_FreeRuntime(runtime);
  m3_FreeEnvironment(env);
  return g_exited ? g_exit_code : 0;
}
