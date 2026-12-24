/* SPDX-License-Identifier: Apache-2.0 */
/* Tiny Xlib client: open the display, map a window, draw, print events. */

#include <X11/Xlib.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>

int main(void) {
  Display* dpy = XOpenDisplay(NULL);
  if (dpy == NULL) {
    fprintf(stderr, "xlibdemo: cannot open display\n");
    return 1;
  }
  const int screen = DefaultScreen(dpy);
  Window win = XCreateSimpleWindow(dpy, RootWindow(dpy, screen), 60, 60, 360,
                                   220, 1, BlackPixel(dpy, screen),
                                   WhitePixel(dpy, screen));
  XStoreName(dpy, win, "xlibdemo");
  XSelectInput(dpy, win,
               ExposureMask | KeyPressMask | ButtonPressMask |
                   StructureNotifyMask);
  XMapWindow(dpy, win);
  GC gc = XCreateGC(dpy, win, 0, NULL);
  XSetForeground(dpy, gc, BlackPixel(dpy, screen));

  printf("xlibdemo: mapped\n");
  fflush(stdout);

  bool saw_expose = false;
  bool saw_input = false;
  for (int i = 0; i < 16; i++) {
    if (!XPending(dpy)) {
      struct timeval tv;
      fd_set fds;
      int fd = ConnectionNumber(dpy);
      FD_ZERO(&fds);
      FD_SET(fd, &fds);
      tv.tv_sec = 2;
      tv.tv_usec = 0;
      if (select(fd + 1, &fds, NULL, NULL, &tv) <= 0) {
        break;
      }
    }
    XEvent ev;
    XNextEvent(dpy, &ev);
    if (ev.type == Expose) {
      XDrawString(dpy, win, gc, 24, 40, "Hello from Xlib", 15);
      XFillRectangle(dpy, win, gc, 24, 60, 80, 40);
      printf("xlibdemo: expose\n");
      fflush(stdout);
      saw_expose = true;
    } else if (ev.type == KeyPress) {
      printf("xlibdemo: key\n");
      fflush(stdout);
      saw_input = true;
      break;
    } else if (ev.type == ButtonPress) {
      printf("xlibdemo: button\n");
      fflush(stdout);
      saw_input = true;
    }
  }
  printf("xlibdemo: done\n");
  XFreeGC(dpy, gc);
  XDestroyWindow(dpy, win);
  XCloseDisplay(dpy);
  (void)saw_input;
  return saw_expose ? 0 : 1;
}
