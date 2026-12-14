/*
 * Zygote-style smoke: dlopen in the parent, fork, then in the child
 * resolve symbols from the inherited handle and dlopen the same path
 * (must return the same cookie — no remap).
 */
#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/wait.h>
#include <unistd.h>

static int fail(int code) {
  char buf[16];
  int n = 0;
  buf[n++] = 'f';
  buf[n++] = 'a';
  buf[n++] = 'i';
  buf[n++] = 'l';
  buf[n++] = ' ';
  if (code >= 10) {
    buf[n++] = (char)('0' + (code / 10) % 10);
  }
  buf[n++] = (char)('0' + code % 10);
  buf[n++] = '\n';
  (void)write(1, buf, (size_t)n);
  return code;
}

static void* open_plug(void) {
  void* h = dlopen("/lib/libplug.so", RTLD_NOW);
  if (h == NULL) {
    h = dlopen("/bin/libplug.so", RTLD_NOW);
  }
  return h;
}

int main(void) {
  void* h = open_plug();
  if (h == NULL) {
    return fail(1);
  }

  pid_t child = fork();
  if (child < 0) {
    return fail(2);
  }

  if (child == 0) {
    /* The first main-image lookup happens in the child. For a streamed
     * executable its symbol metadata must refer to this address space. */
    if (dlsym(RTLD_DEFAULT, "main") != (void*)&main ||
        dlsym(RTLD_DEFAULT, "missing_zygote_export") != NULL) {
      return fail(12);
    }
    /* Inherited link map: same handle must still resolve. */
    int (*add)(int, int) = (int (*)(int, int))dlsym(h, "plug_add");
    int (*answer)(void) = (int (*)(void))dlsym(h, "plug_answer");
    if (add == NULL || answer == NULL) {
      return fail(3);
    }
    if (add(20, 22) != 42 || answer() != 42) {
      return fail(4);
    }

    /* Second open must be a cache hit (identical cookie). */
    void* h2 = open_plug();
    if (h2 == NULL || h2 != h) {
      return fail(5);
    }
    if (dlclose(h2) != 0) {
      return fail(6);
    }

    const char ok[] = "zygote ok\n";
    if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
      return fail(7);
    }
    return 0;
  }

  int status = 0;
  if (waitpid(child, &status, 0) != child) {
    return fail(8);
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    return fail(9);
  }
  if (dlsym(RTLD_DEFAULT, "main") != (void*)&main) {
    return fail(13);
  }
  if (dlclose(h) != 0) {
    return fail(10);
  }

  const char ok[] = "zygote parent ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(11);
  }
  return 0;
}
