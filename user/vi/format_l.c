/*
 * STEVIE - format a line for screen display.
 */

#include "stevie.h"

static char *tab_expand = "                ";

char *format_line(const char *ptr, int *len) {
  char *dest = IObuff;
  unsigned char c;
  int col = 0;
  char *p_extra = NULL;
  int n_extra = 0;
  int coff = P(P_NU) ? 8 : 0;

  for (;;) {
    if (n_extra > 0) {
      c = (unsigned char)*p_extra++;
      n_extra--;
    } else {
      c = (unsigned char)*ptr++;
      while (c >= 32 && c < 127) {
        *dest++ = (char)c;
        col++;
        if (col >= IOSIZE) {
          goto done_format_line;
        }
        c = (unsigned char)*ptr++;
      }
      if (!P(P_LS)) {
        if (c == TAB) {
          p_extra = tab_expand;
          n_extra = (P(P_TS) - 1) - (col - coff) % P(P_TS);
          c = ' ';
          goto emit_char;
        } else if (c == NUL) {
          break;
        }
      } else if (c == NUL) {
        *dest++ = '$';
        col++;
        break;
      }
      if ((n_extra = chars[c].ch_size - 1) > 0) {
        p_extra = chars[c].ch_str;
        c = (unsigned char)*p_extra++;
      }
    }
  emit_char:
    *dest++ = (char)c;
    col++;
    if (col >= IOSIZE) {
      break;
    }
  }
done_format_line:
  if (col >= IOSIZE) {
    dest--;
    col--;
  }
  *dest = NUL;

  if (len != NULL) {
    *len = col + coff;
  }

  return IObuff;
}
