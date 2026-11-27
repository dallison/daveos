/*
 * STEVIE - decrement line pointer.
 */

#include "stevie.h"

int dec(LPtr *lp) {
  if (lp->index > 0) {
    lp->index--;
    return 0;
  }
  if (lp->linep->prev != Filetop->linep) {
    lp->linep = lp->linep->prev;
    lp->index = (int)strlen(lp->linep->s);
    return 1;
  }
  lp->index = 0;
  return -1;
}
