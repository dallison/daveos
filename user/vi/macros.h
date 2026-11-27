/*
 * STEVIE - Simply Try this Editor for VI Enthusiasts
 *
 * Common buffer and cursor position macros.
 */

#ifndef STEVIE_MACROS_H
#define STEVIE_MACROS_H

#define gchar(lp) ((lp)->linep->s[(lp)->index])
#define pchar(lp, c) ((lp)->linep->s[(lp)->index] = (c))

#define pswap(a, b) \
  {                 \
    LPtr pswaptmp;  \
    pswaptmp = a;   \
    a = b;          \
    b = pswaptmp;   \
  }

#define lt(a, b) \
  ((LINEOF(a) != LINEOF(b)) ? (LINEOF(a) < LINEOF(b)) : ((a)->index < (b)->index))

#define ltoreq(a, b) \
  ((LINEOF(a) != LINEOF(b)) ? (LINEOF(a) < LINEOF(b)) : ((a)->index <= (b)->index))

#define gt(a, b) \
  ((LINEOF(a) != LINEOF(b)) ? (LINEOF(a) > LINEOF(b)) : ((a)->index > (b)->index))

#define gtoreq(a, b) \
  ((LINEOF(a) != LINEOF(b)) ? (LINEOF(a) > LINEOF(b)) : ((a)->index >= (b)->index))

#define equal(a, b) (((a)->linep == (b)->linep) && ((a)->index == (b)->index))

#define anyinput() (Readbuffptr != NULL)
#define buf1line() (Filemem->linep->next == Fileend->linep)
#define bufempty() (buf1line() && Filemem->linep->s[0] == NUL)
#define lineempty(p) ((p)->linep->s[0] == NUL)
#define startofline(p) ((p)->index == 0)

#define endofline(p) \
  ((p)->linep->s[(p)->index] == NUL || (p)->linep->s[(p)->index + 1] == NUL)

#define RowNumber(p) (UndoInProgress ? 0 : cntllines(Filemem, (p)))

#endif
