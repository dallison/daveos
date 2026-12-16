/*
 * Linux dma-heap: allocate a dma-buf, map it, sync the cache, and share it.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/pmem.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "dmabuf.h"

static int fail(int code) {
  char msg[32];
  int n = snprintf(msg, sizeof(msg), "dmabuf_demo fail %d\n", code);
  if (n > 0) {
    write(1, msg, (size_t)n);
  }
  return 1;
}

int main(void) {
  int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
  if (heap < 0) {
    return fail(1);
  }

  struct dma_heap_allocation_data alloc;
  memset(&alloc, 0, sizeof(alloc));
  alloc.len = 8192;
  alloc.fd_flags = O_RDWR | O_CLOEXEC;
  if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &alloc) != 0 || (int)alloc.fd < 0) {
    return fail(2);
  }
  int fd = (int)alloc.fd;

  struct stat st;
  memset(&st, 0, sizeof(st));
  if (fstat(fd, &st) != 0 || st.st_size < 8192 || (st.st_size & 4095) != 0) {
    return fail(3);
  }
  off_t end = lseek(fd, 0, SEEK_END);
  if (end != st.st_size) {
    return fail(4);
  }
  if (lseek(fd, 0, SEEK_CUR) != -1) {
    return fail(5);
  }
  int fl = fcntl(fd, F_GETFD);
  if (fl < 0 || (fl & FD_CLOEXEC) == 0) {
    return fail(6);
  }

  pmem_info_t info;
  memset(&info, 0, sizeof(info));
  if (pmem_info(fd, &info) != 0 || info.phys == 0 ||
      (info.phys & 0xfffu) != 0 || info.size != (unsigned long long)st.st_size) {
    return fail(7);
  }

  char path[64];
  char link[64];
  snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
  ssize_t ln = readlink(path, link, sizeof(link) - 1);
  if (ln < 0) {
    return fail(8);
  }
  link[ln] = '\0';
  if (strcmp(link, "anon_inode:[dmabuf]") != 0) {
    return fail(9);
  }

  void* p = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                 fd, 0);
  if (p == MAP_FAILED) {
    return fail(10);
  }
  if (mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0) !=
      MAP_FAILED) {
    return fail(11);
  }
  strcpy((char*)p, "parent");
  struct dma_buf_sync sync;
  sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
  if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) != 0) {
    return fail(12);
  }
  sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
  if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) != 0) {
    return fail(13);
  }
  if (strcmp((char*)p, "parent") != 0) {
    return fail(14);
  }

  pid_t child = fork();
  if (child < 0) {
    return fail(15);
  }
  if (child == 0) {
    if (strcmp((char*)p, "parent") != 0) {
      _exit(20);
    }
    strcpy((char*)p, "child");
    _exit(0);
  }
  int wst = 0;
  if (waitpid(child, &wst, 0) != child || wst != 0) {
    return fail(16);
  }
  if (strcmp((char*)p, "child") != 0) {
    return fail(17);
  }

  struct dma_heap_allocation_data bad;
  memset(&bad, 0, sizeof(bad));
  bad.len = 4096;
  bad.fd_flags = O_RDWR;
  bad.heap_flags = 1;
  if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &bad) == 0) {
    return fail(18);
  }
  bad.heap_flags = 0;
  bad.len = 0;
  if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &bad) == 0) {
    return fail(19);
  }
  if (ioctl(fd, 0, 0) == 0) {
    return fail(20);
  }

  struct dma_heap_allocation_data ro;
  memset(&ro, 0, sizeof(ro));
  ro.len = 4096;
  ro.fd_flags = O_RDONLY | O_CLOEXEC;
  if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &ro) != 0) {
    return fail(21);
  }
  if (mmap(NULL, 4096, PROT_WRITE, MAP_SHARED, (int)ro.fd, 0) != MAP_FAILED) {
    return fail(22);
  }
  void* rp = mmap(NULL, 4096, PROT_READ, MAP_SHARED, (int)ro.fd, 0);
  if (rp == MAP_FAILED) {
    return fail(23);
  }

  munmap(rp, 4096);
  munmap(p, (size_t)st.st_size);
  close((int)ro.fd);
  close(fd);
  close(heap);
  const char* ok = "dmabuf ok\n";
  write(1, ok, strlen(ok));
  return 0;
}
