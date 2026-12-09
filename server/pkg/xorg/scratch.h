#pragma once

#include <X11/Xlib.h>

void scratchOpen(Display *dpy);
void scratchClose(Display *dpy);
KeyCode scratchResolve(Display *dpy, KeySym symbol, KeyCode layoutCode, Window *expectedFocus);
Bool scratchKeyEvent(Display *dpy, KeySym sym, KeyCode code, Bool down, Window expectedFocus);

// Why the last press was not sent: fixed text for the log, never the keysym.
extern const char *scratchRejection;
