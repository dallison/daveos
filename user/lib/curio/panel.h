/* Curio panels. Same calls as the curses panel library, new code. */
#ifndef CURIO_PANEL_H
#define CURIO_PANEL_H

#include "curses.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct panel PANEL;

PANEL* new_panel(WINDOW* win);
int del_panel(PANEL* pan);
int hide_panel(PANEL* pan);
int show_panel(PANEL* pan);
int top_panel(PANEL* pan);
int bottom_panel(PANEL* pan);
int update_panels(void);
WINDOW* panel_window(const PANEL* pan);
int replace_panel(PANEL* pan, WINDOW* win);
int move_panel(PANEL* pan, int starty, int startx);
int panel_hidden(const PANEL* pan);
PANEL* panel_above(const PANEL* pan);
PANEL* panel_below(const PANEL* pan);

#ifdef __cplusplus
}
#endif

#endif
