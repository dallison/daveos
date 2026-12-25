// SPDX-License-Identifier: Apache-2.0
// Minimal Wayland compositor that presents xdg-toplevel surfaces through davewm.

#include "davewm_client.h"
#include "xdg-shell-server-protocol.h"

#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server.h>

#include <string>
#include <unordered_map>
#include <vector>

namespace {

volatile sig_atomic_t g_stop = 0;
davewm::Client g_wm;
struct wl_display* g_display = nullptr;
uint32_t g_serial = 1;

struct Surface {
  struct wl_resource* surface = nullptr;
  struct wl_resource* pending_buffer = nullptr;
  struct wl_resource* xdg_surface = nullptr;
  struct wl_resource* xdg_toplevel = nullptr;
  struct wl_resource* frame = nullptr;
  uint32_t davewm_id = 0;
  int width = 0;
  int height = 0;
  bool configured = false;
  bool acked = false;
  std::string title = "wayland";
  std::string shm_name;
};

std::unordered_map<struct wl_resource*, Surface*> g_surfaces;

void on_signal(int) { g_stop = 1; }

Surface* surface_from_resource(struct wl_resource* resource) {
  auto it = g_surfaces.find(resource);
  return it == g_surfaces.end() ? nullptr : it->second;
}

Surface* surface_from_davewm(uint32_t id) {
  for (auto& kv : g_surfaces) {
    if (kv.second->davewm_id == id) {
      return kv.second;
    }
  }
  return nullptr;
}

bool attach_davewm(Surface* s, int w, int h) {
  if (w < 1) {
    w = 1;
  }
  if (h < 1) {
    h = 1;
  }
  if (s->davewm_id != 0 && s->width == w && s->height == h) {
    return true;
  }
  if (s->davewm_id != 0) {
    g_wm.destroy_window(s->davewm_id);
    s->davewm_id = 0;
  }
  s->davewm_id = g_wm.create_window(s->title.c_str(), static_cast<uint32_t>(w),
                                    static_cast<uint32_t>(h), -1, -1, false,
                                    true, false);
  if (s->davewm_id == 0) {
    return false;
  }
  char name[64];
  snprintf(name, sizeof(name), "/wl-%u", s->davewm_id);
  s->shm_name = name;
  const uint32_t stride = static_cast<uint32_t>(w) * 4u;
  const size_t bytes = static_cast<size_t>(stride) * static_cast<size_t>(h);
  int fd = -1;
  uint8_t* map = nullptr;
  if (!davewm::make_shm_buffer(name, bytes, &fd, &map)) {
    return false;
  }
  close(fd);
  munmap(map, bytes);
  if (!g_wm.set_buffer(s->davewm_id, name, static_cast<uint32_t>(w),
                       static_cast<uint32_t>(h), stride)) {
    return false;
  }
  s->width = w;
  s->height = h;
  return true;
}

void present_surface(Surface* s) {
  if (s == nullptr || s->pending_buffer == nullptr) {
    return;
  }
  struct wl_shm_buffer* shm = wl_shm_buffer_get(s->pending_buffer);
  if (shm == nullptr) {
    return;
  }
  wl_shm_buffer_begin_access(shm);
  const int w = wl_shm_buffer_get_width(shm);
  const int h = wl_shm_buffer_get_height(shm);
  const int stride = wl_shm_buffer_get_stride(shm);
  auto* src = static_cast<uint8_t*>(wl_shm_buffer_get_data(shm));
  if (!attach_davewm(s, w, h)) {
    wl_shm_buffer_end_access(shm);
    return;
  }
  uint8_t* dst = g_wm.buffer(s->davewm_id);
  const uint32_t dst_stride = g_wm.buffer_stride(s->davewm_id);
  if (dst != nullptr && src != nullptr) {
    for (int y = 0; y < h; y++) {
      auto* drow = reinterpret_cast<uint32_t*>(dst + static_cast<size_t>(y) * dst_stride);
      auto* srow = reinterpret_cast<uint32_t*>(src + static_cast<size_t>(y) * stride);
      for (int x = 0; x < w; x++) {
        drow[x] = srow[x] & 0x00ffffffu;
      }
    }
    g_wm.damage_all(s->davewm_id);
  }
  wl_shm_buffer_end_access(shm);
  wl_buffer_send_release(s->pending_buffer);
  if (s->frame != nullptr) {
    wl_callback_send_done(s->frame, 0);
    wl_resource_destroy(s->frame);
    s->frame = nullptr;
  }
}

void surface_destroy(struct wl_client*, struct wl_resource* resource) {
  wl_resource_destroy(resource);
}

void surface_attach(struct wl_client*, struct wl_resource* resource, struct wl_resource* buffer, int32_t,
                    int32_t) {
  Surface* s = surface_from_resource(resource);
  if (s != nullptr) {
    s->pending_buffer = buffer;
  }
}

void surface_damage(struct wl_client*, struct wl_resource*, int32_t, int32_t, int32_t, int32_t) {}

void surface_frame(struct wl_client* client, struct wl_resource* resource, uint32_t callback) {
  Surface* s = surface_from_resource(resource);
  if (s == nullptr) {
    return;
  }
  if (s->frame != nullptr) {
    wl_resource_destroy(s->frame);
  }
  s->frame = wl_resource_create(client, &wl_callback_interface, 1, callback);
}

void surface_set_opaque(struct wl_client*, struct wl_resource*, struct wl_resource*) {}
void surface_set_input(struct wl_client*, struct wl_resource*, struct wl_resource*) {}

void surface_commit(struct wl_client*, struct wl_resource* resource) {
  Surface* s = surface_from_resource(resource);
  if (s == nullptr) {
    return;
  }
  if (s->xdg_surface != nullptr && !s->configured) {
    struct wl_array states;
    wl_array_init(&states);
    xdg_toplevel_send_configure(s->xdg_toplevel, 0, 0, &states);
    wl_array_release(&states);
    xdg_surface_send_configure(s->xdg_surface, g_serial++);
    s->configured = true;
    return;
  }
  if (s->xdg_surface != nullptr && !s->acked) {
    return;
  }
  present_surface(s);
}

void surface_set_transform(struct wl_client*, struct wl_resource*, int32_t) {}
void surface_set_scale(struct wl_client*, struct wl_resource*, int32_t) {}
void surface_damage_buffer(struct wl_client*, struct wl_resource*, int32_t, int32_t, int32_t,
                           int32_t) {}
void surface_offset(struct wl_client*, struct wl_resource*, int32_t, int32_t) {}

const struct wl_surface_interface kSurfaceImpl = {
    surface_destroy,     surface_attach,         surface_damage,
    surface_frame,       surface_set_opaque,     surface_set_input,
    surface_commit,      surface_set_transform,  surface_set_scale,
    surface_damage_buffer, surface_offset,
};

void surface_resource_destroyed(struct wl_resource* resource) {
  Surface* s = surface_from_resource(resource);
  if (s == nullptr) {
    return;
  }
  if (s->davewm_id != 0) {
    g_wm.destroy_window(s->davewm_id);
  }
  g_surfaces.erase(resource);
  delete s;
}

void compositor_create_surface(struct wl_client* client, struct wl_resource* resource,
                               uint32_t id) {
  struct wl_resource* surf = wl_resource_create(
      client, &wl_surface_interface, wl_resource_get_version(resource), id);
  if (surf == nullptr) {
    wl_resource_post_no_memory(resource);
    return;
  }
  auto* s = new Surface();
  s->surface = surf;
  g_surfaces[surf] = s;
  wl_resource_set_implementation(surf, &kSurfaceImpl, s,
                                 surface_resource_destroyed);
}

void region_destroy(struct wl_client*, struct wl_resource* resource) {
  wl_resource_destroy(resource);
}
void region_add(struct wl_client*, struct wl_resource*, int32_t, int32_t, int32_t, int32_t) {}
void region_subtract(struct wl_client*, struct wl_resource*, int32_t, int32_t, int32_t,
                     int32_t) {}

const struct wl_region_interface kRegionImpl = {region_destroy, region_add,
                                         region_subtract};

void compositor_create_region(struct wl_client* client, struct wl_resource* resource,
                              uint32_t id) {
  struct wl_resource* region = wl_resource_create(
      client, &wl_region_interface, wl_resource_get_version(resource), id);
  if (region == nullptr) {
    wl_resource_post_no_memory(resource);
    return;
  }
  wl_resource_set_implementation(region, &kRegionImpl, nullptr, nullptr);
}

const struct wl_compositor_interface kCompositorImpl = {compositor_create_surface,
                                                 compositor_create_region};

void bind_compositor(struct wl_client* client, void*, uint32_t version, uint32_t id) {
  struct wl_resource* resource =
      wl_resource_create(client, &wl_compositor_interface,
                         static_cast<int>(version > 4 ? 4 : version), id);
  wl_resource_set_implementation(resource, &kCompositorImpl, nullptr, nullptr);
}

void xdg_toplevel_destroy(struct wl_client*, struct wl_resource* resource) {
  wl_resource_destroy(resource);
}
void xdg_toplevel_set_parent(struct wl_client*, struct wl_resource*, struct wl_resource*) {}
void xdg_toplevel_set_title(struct wl_client*, struct wl_resource* resource, const char* title) {
  auto* s = static_cast<Surface*>(wl_resource_get_user_data(resource));
  if (s != nullptr && title != nullptr) {
    s->title = title;
  }
}
void xdg_toplevel_set_app_id(struct wl_client*, struct wl_resource*, const char*) {}
void xdg_toplevel_show_menu(struct wl_client*, struct wl_resource*, struct wl_resource*, uint32_t,
                            int32_t, int32_t) {}
void xdg_toplevel_move(struct wl_client*, struct wl_resource*, struct wl_resource*, uint32_t) {}
void xdg_toplevel_resize(struct wl_client*, struct wl_resource*, struct wl_resource*, uint32_t,
                         uint32_t) {}
void xdg_toplevel_set_max(struct wl_client*, struct wl_resource*, int32_t, int32_t) {}
void xdg_toplevel_set_min(struct wl_client*, struct wl_resource*, int32_t, int32_t) {}
void xdg_toplevel_set_maximized(struct wl_client*, struct wl_resource*) {}
void xdg_toplevel_unset_maximized(struct wl_client*, struct wl_resource*) {}
void xdg_toplevel_set_fullscreen(struct wl_client*, struct wl_resource*, struct wl_resource*) {}
void xdg_toplevel_unset_fullscreen(struct wl_client*, struct wl_resource*) {}
void xdg_toplevel_set_minimized(struct wl_client*, struct wl_resource*) {}

const struct xdg_toplevel_interface kToplevelImpl = {
    xdg_toplevel_destroy,          xdg_toplevel_set_parent,
    xdg_toplevel_set_title,        xdg_toplevel_set_app_id,
    xdg_toplevel_show_menu,        xdg_toplevel_move,
    xdg_toplevel_resize,           xdg_toplevel_set_max,
    xdg_toplevel_set_min,          xdg_toplevel_set_maximized,
    xdg_toplevel_unset_maximized,  xdg_toplevel_set_fullscreen,
    xdg_toplevel_unset_fullscreen, xdg_toplevel_set_minimized,
};

void xdg_surface_destroy(struct wl_client*, struct wl_resource* resource) {
  wl_resource_destroy(resource);
}

void xdg_surface_get_toplevel(struct wl_client* client, struct wl_resource* resource,
                              uint32_t id) {
  auto* s = static_cast<Surface*>(wl_resource_get_user_data(resource));
  struct wl_resource* top = wl_resource_create(
      client, &xdg_toplevel_interface, wl_resource_get_version(resource), id);
  if (top == nullptr) {
    wl_resource_post_no_memory(resource);
    return;
  }
  if (s != nullptr) {
    s->xdg_toplevel = top;
  }
  wl_resource_set_implementation(top, &kToplevelImpl, s, nullptr);
}

void xdg_surface_get_popup(struct wl_client*, struct wl_resource*, uint32_t, struct wl_resource*,
                           struct wl_resource*) {}
void xdg_surface_set_geometry(struct wl_client*, struct wl_resource*, int32_t, int32_t, int32_t,
                              int32_t) {}
void xdg_surface_ack(struct wl_client*, struct wl_resource* resource, uint32_t) {
  auto* s = static_cast<Surface*>(wl_resource_get_user_data(resource));
  if (s != nullptr) {
    s->acked = true;
  }
}

const struct xdg_surface_interface kXdgSurfaceImpl = {
    xdg_surface_destroy, xdg_surface_get_toplevel, xdg_surface_get_popup,
    xdg_surface_set_geometry, xdg_surface_ack,
};

void xdg_wm_destroy(struct wl_client*, struct wl_resource* resource) {
  wl_resource_destroy(resource);
}
void xdg_wm_create_positioner(struct wl_client* client, struct wl_resource* resource,
                              uint32_t id) {
  struct wl_resource* pos = wl_resource_create(
      client, &xdg_positioner_interface, wl_resource_get_version(resource), id);
  if (pos != nullptr) {
    wl_resource_set_implementation(pos, nullptr, nullptr, nullptr);
  }
}
void xdg_wm_get_xdg_surface(struct wl_client* client, struct wl_resource* resource, uint32_t id,
                            struct wl_resource* surface) {
  Surface* s = surface_from_resource(surface);
  struct wl_resource* xdg = wl_resource_create(
      client, &xdg_surface_interface, wl_resource_get_version(resource), id);
  if (xdg == nullptr) {
    wl_resource_post_no_memory(resource);
    return;
  }
  if (s != nullptr) {
    s->xdg_surface = xdg;
  }
  wl_resource_set_implementation(xdg, &kXdgSurfaceImpl, s, nullptr);
}
void xdg_wm_pong(struct wl_client*, struct wl_resource*, uint32_t) {}

const struct xdg_wm_base_interface kWmBaseImpl = {
    xdg_wm_destroy, xdg_wm_create_positioner, xdg_wm_get_xdg_surface, xdg_wm_pong};

void bind_xdg(struct wl_client* client, void*, uint32_t version, uint32_t id) {
  struct wl_resource* resource =
      wl_resource_create(client, &xdg_wm_base_interface,
                         static_cast<int>(version > 1 ? 1 : version), id);
  wl_resource_set_implementation(resource, &kWmBaseImpl, nullptr, nullptr);
}

}  // namespace

int main() {
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  signal(SIGPIPE, SIG_IGN);

  if (!g_wm.connect("waycomp")) {
    fprintf(stderr, "waycomp: cannot connect to davewm\n");
    return 1;
  }
  (void)mkdir("/tmp/xdg-runtime", 0700);
  (void)chmod("/tmp/xdg-runtime", 0700);
  setenv("XDG_RUNTIME_DIR", "/tmp/xdg-runtime", 1);

  g_display = wl_display_create();
  if (g_display == nullptr) {
    fprintf(stderr, "waycomp: wl_display_create failed\n");
    return 1;
  }
  if (wl_display_add_socket(g_display, "wayland-0") != 0) {
    fprintf(stderr, "waycomp: cannot bind wayland-0\n");
    return 1;
  }
  wl_global_create(g_display, &wl_compositor_interface, 4, nullptr,
                   bind_compositor);
  if (wl_display_init_shm(g_display) != 0) {
    fprintf(stderr, "waycomp: wl_shm failed\n");
    return 1;
  }
  wl_global_create(g_display, &xdg_wm_base_interface, 1, nullptr, bind_xdg);

  fprintf(stderr, "waycomp: listening on /tmp/xdg-runtime/wayland-0\n");
  struct wl_event_loop* loop = wl_display_get_event_loop(g_display);
  while (!g_stop) {
    wl_display_flush_clients(g_display);
    davewm::Event ev;
    while (g_wm.next_event(&ev, false)) {
      Surface* s = surface_from_davewm(ev.window_id);
      if (s != nullptr && ev.kind == davewm::Event::Kind::Close &&
          s->xdg_toplevel != nullptr) {
        xdg_toplevel_send_close(s->xdg_toplevel);
      }
    }
    wl_event_loop_dispatch(loop, 20);
  }
  wl_display_destroy(g_display);
  return 0;
}
