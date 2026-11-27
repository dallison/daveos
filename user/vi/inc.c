/*
 * STEVIE - increment line pointer.
 */

#include "stevie.h"

int inc(LPtr *lp) {
  char *p = &(lp->linep->s[lp->index]);

  if (*p != NUL) {
    lp->index++;
    return (p[1] != NUL) ? 0 : 1;
  }
  if (lp->linep->next != Fileend->linep) {
    lp->index = 0;
    lp->linep = lp->linep->next;
    return 1;
  }
  return -1;
}
