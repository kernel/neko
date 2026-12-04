#pragma once

#include <X11/Xlib.h>

void scratchOpen(Display *dpy);
void scratchClose(Display *dpy);
KeyCode scratchResolve(Display *dpy, KeySym symbol, KeyCode layoutCode);
