#include "terminal.h"

#include <sys/ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <termcap.h>
#include <unistd.h>
#include <stdarg.h>
#include <string.h>

namespace aikido {

Terminal::Terminal() : sp(strings), is_open (false), nchars(0), bufptr(keybuf) {
    const char *term = getenv ("TERM") ;
    if (term == NULL || term[0] == '\0') {
        term = "vt100" ;
    }
    tgetent (termbuf, term) ;
    const char *tmp ;
    tmp = get_ctrl ("pc") ;
    if (tmp != NULL) {
        PC = *tmp ;
    }


    tmp = get_ctrl ("bc") ;
    if (tmp != NULL && tmp[1] == '\0') {
        BC = *tmp ;
    } else {
        BC = '\b' ;
    }

    tmp = get_ctrl ("nd") ;
    if (tmp != NULL && tmp[1] == '\0') {
        ND = *tmp ;
    }
    
    KS = get_ctrl("ks") ;
    KE = get_ctrl("ke") ;
    VS = get_ctrl("vs") ;
    VE = get_ctrl("ve") ;
    TI = get_ctrl("ti") ;
    TE = get_ctrl("te") ;
    CE = get_ctrl("ce") ;
    CL = get_ctrl("cl") ;
    AL = get_ctrl("al") ;
    DL = get_ctrl("dl") ;
    IC = get_ctrl("ic") ;
    IM = get_ctrl("im") ;
    EI = get_ctrl("ei") ;
    CM = get_ctrl("cm") ;
    HO = get_ctrl("ho") ;
    CS = get_ctrl("cs") ;
    sf = get_ctrl("sf") ;
    sr = get_ctrl("sr") ;
    SF = get_ctrl("SF") ;
    SR = get_ctrl("SR") ;
    SO = get_ctrl("so") ;
    MD = get_ctrl("md") ;
    ME = get_ctrl("me") ;
    SE = get_ctrl("se") ;
    RS = get_ctrl("rs") ;
    VB = get_ctrl("vb") ;
    DC = get_ctrl("dc") ;

    // relative cursor motion
    LE = get_ctrl("le") ;
    RI = get_ctrl("nd") ;
    DO = get_ctrl("do") ;
    UP = get_ctrl("up") ;

    get_state (cooked) ;                // get current state as cooked state
    raw = cooked ;                      // save as raw
    
    // now modify the raw state
#if defined (_OS_MACOSX)
    raw.c_oflag &= ~(OCRNL | ONLRET);
    raw.c_iflag &= ~(ICRNL | IGNCR | INLCR);
    raw.c_lflag &= ~(ICANON | ECHO | ECHOE | ECHOK | ECHONL | ECHOCTL | ECHOPRT | ECHOKE);
#else
    raw.c_oflag &= ~(OLCUC | OCRNL | ONLRET | XTABS);
    raw.c_iflag &= ~(ICRNL | IGNCR | INLCR);
    raw.c_lflag &= ~(ICANON | XCASE | ECHO | ECHOE | ECHOK | ECHONL | ECHOCTL | ECHOPRT | ECHOKE);
#endif

    
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    
}

Terminal::~Terminal() {
    close() ;
}

void Terminal::open() {
    if (is_open) {
        return ;
    }
   

    // set the terminal into raw mode now
    set_state (raw) ;
    is_open = true ;
    
    // no scroll region
    sr_top = 0 ;
    sr_bottom = 0 ;
    
}


void Terminal::close() {
    if (is_open) {
        set_state (cooked) ;           // set cooked state
        is_open = false ;
    }
}

void Terminal::put (const char *s, ...) {
    va_list ap ;
    va_start (ap, s) ;
    vprintf (s, ap) ;
    fflush (stdout) ;
    va_end (ap) ;
}

void Terminal::put (std::string s) {
    fprintf (stdout, "%s", s.c_str()) ;
    fflush (stdout) ;
}

void Terminal::put (char ch) {
    putchar (ch) ;
    fflush (stdout) ;
}

// called by tputs
static int outchar (int ch) {
    putchar (ch) ;
    fflush (stdout) ;
    return 0 ;
}


const char *Terminal::get_ctrl (const char *code) {
    return tgetstr (code, &sp) ;
}

// put a control code
void Terminal::put_ctrl (const char *code, int count) {
    if (code != NULL) {
        char buf[256] ;
        snprintf (buf, sizeof(buf), code, count) ;
        char *ch = buf ;
        while (*ch != 0) {
            outchar (*ch++) ;
        }
    }
}

void Terminal::delete_left() {
    put (BC) ;
    put_ctrl (DC, 1) ;
}

// clear the screen
void Terminal::clear_screen() {
    put_ctrl (CL, 1) ;
    fflush (stdout) ;
}

// erase the whole line
void Terminal::erase_line() {
    put_ctrl (CE, 1) ;
}

// insert a character at the current position
void Terminal::insert_char (char ch) {
    put_ctrl (IM, 1) ;
    put_ctrl (IC, 1) ;
    outchar (ch) ;
    put_ctrl (EI, 1) ;
}

// move the cursor to (x,y)
void Terminal::amove (int x, int y) {
    put_ctrl (tgoto (CM, x, y), 1) ;
}

// move relative
void Terminal::move (int dx, int dy) {
    if (dy < 0) {
        while (dy++ < 0) {
            put_ctrl (UP, 1) ;
        }
    } else while (dy-- > 0) {
        put_ctrl (DO, 1) ;
    }
    fflush (stdout) ;
    if (dx < 0) {               // move left?
        while (dx++ < 0) {
            put_ctrl (LE, 1) ;
        }
    } else while (dx-- > 0) {
        put_ctrl (RI, 1) ;
    }
}

void Terminal::set_state (struct termios &state, bool now) {
    tcsetattr (0, now ? TCSANOW : TCSADRAIN, &state) ;
}

void Terminal::get_state (struct termios &state) {
    tcgetattr (0, &state) ;
}

int Terminal::get_char() {
    if (nchars == 0) {
        nchars = read (0, keybuf, sizeof (keybuf)) ;
        if (nchars <= 0) {
            return EOF ;
        }
        bufptr = keybuf ;               // reset the char buffer pointer
    }
    nchars-- ;
    return *bufptr++ ;
}

void Terminal::set_input_timeout (int millisecs, int min) {
    // the time for the terminal timeout is in deciseconds
    int time = (millisecs + 99) / 100 ;
    raw.c_cc[VMIN] = min ;
    raw.c_cc[VTIME] = time;
    set_state(raw, true);
}

// get a character with a timeout
bool Terminal::get (char &ch, int timeout) {
    if (nchars > 0) {
        ch = (char)get_char() ;
        return true ;
    }
    set_input_timeout (timeout, 0) ;
    int c = get_char() ;
    set_input_timeout (0, 1) ;
    ch = (char)c ;
    return c != EOF ;
}

// get the screen size
void Terminal::get_screen_size (int &rows, int &cols) {
    if (!isatty(0)) {
        rows = 24 ;
        cols = 80 ;
        return ;
    }
    struct winsize winsz ;
    winsz.ws_row = 24 ;
    winsz.ws_col = 80 ;
    int err = ioctl (0, TIOCGWINSZ, (char *) &winsz);
    if (err < 0) {
        rows = 24 ;
        cols = 80 ;
    } else {
        rows = winsz.ws_row;
        cols = winsz.ws_col;
    }
    
    // defensive: check for malformed result from the ioctl (can happen with pseudo ttys)
    if (cols <= 0) {
        cols = 80 ;
    }
    if (rows <= 0) {
        rows = 24 ;
    }
    lines = rows ;

}

void Terminal::set_screen_size (int rows, int cols) {
    if (!isatty(0)) {
        return ;
    }
    struct winsize winsz ;
    winsz.ws_row = rows ;
    winsz.ws_col = cols ;
    ioctl (0, TIOCSWINSZ, (char *) &winsz);
    lines = rows ;
}

void Terminal::set_scroll_region (int top, int bottom) {
    if (top != sr_top || bottom != sr_bottom) {
        put_ctrl (tgoto (CS, bottom, top), bottom - top) ;
        sr_top = top ;
        sr_bottom = bottom ;
    }
}


void Terminal::scroll_up (int top, int bottom, int nlines) {
    set_scroll_region (top, bottom) ;
    put_ctrl (tgoto (CM, 0, bottom), 1) ;
    for (int i = 0 ; i < nlines ; i++) {
        put_ctrl (sf, bottom-top) ;
    }
    set_scroll_region (0, lines) ;
}

void Terminal::scroll_down (int top, int bottom, int nlines) {
    set_scroll_region (top, bottom) ;
    put_ctrl (tgoto (CM, 0, top), 1) ;      // move to top left of scroll region
    for (int i = 0 ; i < nlines ; i++) {
        put_ctrl (sr, bottom-top) ;
    }
    set_scroll_region (0, lines) ;
}

void Terminal::scroll (int top, int bottom, int direction, int nlines) {
    if (direction < 0) {
        scroll_up (top, bottom, nlines) ;
    } else {
        scroll_down (top, bottom, nlines) ;
    }
}

}

