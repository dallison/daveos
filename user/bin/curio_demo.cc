/* Exercise Curio: cells, color, a window, and a panel. */
#include <curses.h>
#include <panel.h>
#include <stdio.h>

static int fail(int code) {
  endwin();
  printf("curio FAIL %d\n", code);
  return code;
}

int main() {
  if (initscr() == nullptr) {
    printf("curio FAIL 1\n");
    return 1;
  }
  if (LINES < 4 || COLS < 12) {
    return fail(2);
  }
  if (start_color() != OK || has_colors() == FALSE) {
    return fail(3);
  }
  if (init_pair(1, COLOR_GREEN, COLOR_BLACK) != OK) {
    return fail(4);
  }
  cbreak();
  noecho();
  nonl();
  keypad(stdscr, TRUE);
  curs_set(0);
  if (wattron(stdscr, COLOR_PAIR(1) | A_BOLD) != OK) {
    return fail(5);
  }
  if (mvaddstr(1, 1, "curio") == ERR) {
    return fail(6);
  }
  wattroff(stdscr, COLOR_PAIR(1) | A_BOLD);
  if (box(stdscr, 0, 0) != OK) {
    return fail(7);
  }
  if (refresh() != OK) {
    return fail(8);
  }
  if ((mvinch(1, 1) & A_CHARTEXT) != 'c') {
    return fail(9);
  }
  if ((mvinch(0, 0) & A_ALTCHARSET) == 0) {
    return fail(10);
  }

  WINDOW* win = newwin(3, 8, 2, 2);
  if (win == nullptr) {
    return fail(11);
  }
  if (mvwaddstr(win, 1, 1, "ok") == ERR) {
    return fail(12);
  }
  PANEL* pan = new_panel(win);
  if (pan == nullptr) {
    return fail(13);
  }
  if (update_panels() != OK || doupdate() != OK) {
    return fail(14);
  }
  if ((mvwinch(win, 1, 1) & A_CHARTEXT) != 'o') {
    return fail(15);
  }
  if (hide_panel(pan) != OK || top_panel(pan) != OK || del_panel(pan) != OK) {
    return fail(16);
  }
  if (delwin(win) != OK) {
    return fail(17);
  }
  timeout(0);
  (void)getch();
  if (endwin() != OK) {
    printf("curio FAIL 18\n");
    return 18;
  }
  printf("curio ok\n");
  return 0;
}
