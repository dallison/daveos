/* Vim path defaults for DaveOS. */
#include "vim.h"

char_u *default_vim_dir = (char_u *)"/usr/share/vim";
char_u *default_vimruntime_dir = (char_u *)"/usr/share/vim/vim92";
char_u *all_cflags = (char_u *)"davecc -c -DHAVE_CONFIG_H -std=c11 -O2";
char_u *all_lflags = (char_u *)"davecc -o vim";
char_u *compiled_user = (char_u *)"daveos";
char_u *compiled_sys = (char_u *)"daveos";
