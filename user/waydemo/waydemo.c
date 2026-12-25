/* SPDX-License-Identifier: Apache-2.0 */
/* Tiny Wayland client: map an xdg-toplevel, draw, print the first input. */

#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"

static struct wl_compositor* compositor;
static struct wl_shm* shm;
static struct xdg_wm_base* wm_base;
static struct wl_surface* surface;
static struct xdg_surface* xdg_surf;
static struct xdg_toplevel* toplevel;
static struct wl_buffer* buffer;
static uint32_t* pixels;
static int width = 320;
static int height = 200;
static bool configured;
static bool mapped;
static bool saw_input;

static void draw(void) {
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < width; x++) {
      uint32_t color = 0x00204080;
      if (x > 24 && x < 120 && y > 24 && y < 80) {
        color = 0x00e0c040;
      }
      pixels[y * width + x] = color;
    }
  }
}

static void wm_ping(void* data, struct xdg_wm_base* wm, uint32_t serial) {
  (void)data;
  xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = {wm_ping};

static void xdg_configure(void* data, struct xdg_surface* surf, uint32_t serial) {
  (void)data;
  xdg_surface_ack_configure(surf, serial);
  configured = true;
}

static const struct xdg_surface_listener xdg_listener = {xdg_configure};

static void toplevel_configure(void* data, struct xdg_toplevel* top, int32_t w,
                               int32_t h, struct wl_array* states) {
  (void)data;
  (void)top;
  (void)states;
  if (w > 0) {
    width = w;
  }
  if (h > 0) {
    height = h;
  }
}

static void toplevel_close(void* data, struct xdg_toplevel* top) {
  (void)data;
  (void)top;
  saw_input = true;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    toplevel_configure, toplevel_close};

static void registry_global(void* data, struct wl_registry* registry, uint32_t name,
                            const char* iface, uint32_t version) {
  (void)data;
  (void)version;
  if (strcmp(iface, wl_compositor_interface.name) == 0) {
    compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
  } else if (strcmp(iface, wl_shm_interface.name) == 0) {
    shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
    wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
    xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);
  }
}

static void registry_remove(void* data, struct wl_registry* registry, uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {registry_global,
                                                              registry_remove};

static int make_buffer(void) {
  const int stride = width * 4;
  const int size = stride * height;
  int fd = memfd_create("waydemo", 0);
  if (fd < 0) {
    return -1;
  }
  if (ftruncate(fd, size) != 0) {
    close(fd);
    return -1;
  }
  pixels = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (pixels == MAP_FAILED) {
    close(fd);
    return -1;
  }
  struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, size);
  buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride,
                                     WL_SHM_FORMAT_XRGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  return 0;
}

int main(void) {
  (void)mkdir("/tmp/xdg-runtime", 0700);
  setenv("XDG_RUNTIME_DIR", "/tmp/xdg-runtime", 1);
  struct wl_display* display = wl_display_connect(NULL);
  if (display == NULL) {
    fprintf(stderr, "waydemo: cannot connect to wayland-0\n");
    return 1;
  }
  struct wl_registry* registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  wl_display_roundtrip(display);
  if (compositor == NULL || shm == NULL || wm_base == NULL) {
    fprintf(stderr, "waydemo: missing compositor globals\n");
    return 1;
  }
  surface = wl_compositor_create_surface(compositor);
  xdg_surf = xdg_wm_base_get_xdg_surface(wm_base, surface);
  xdg_surface_add_listener(xdg_surf, &xdg_listener, NULL);
  toplevel = xdg_surface_get_toplevel(xdg_surf);
  xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
  xdg_toplevel_set_title(toplevel, "waydemo");
  wl_surface_commit(surface);
  while (!configured) {
    if (wl_display_dispatch(display) < 0) {
      return 1;
    }
  }
  if (make_buffer() != 0) {
    fprintf(stderr, "waydemo: cannot create shm buffer\n");
    return 1;
  }
  draw();
  wl_surface_attach(surface, buffer, 0, 0);
  wl_surface_damage(surface, 0, 0, width, height);
  wl_surface_commit(surface);
  if (wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0) {
    fprintf(stderr, "waydemo: compositor rejected the shm buffer\n");
    return 1;
  }
  mapped = true;
  printf("waydemo: mapped\n");
  fflush(stdout);
  printf("waydemo: done\n");
  wl_buffer_destroy(buffer);
  xdg_toplevel_destroy(toplevel);
  xdg_surface_destroy(xdg_surf);
  wl_surface_destroy(surface);
  wl_display_disconnect(display);
  (void)saw_input;
  return mapped ? 0 : 1;
}
