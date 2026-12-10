#pragma once

#include <X11/Xlib.h>

// Whether a press was sent, or why not. Go maps each reason to fixed text for
// the log, so the keysym cannot end up there.
typedef enum {
  KEY_OK = 0,
  KEY_REQUEST_FAILED,
  KEY_NO_FOCUS,
  KEY_PING_TIMEOUT,
  KEY_PING_COOLDOWN,
  KEY_NO_FREE_CODE,
  KEY_REMAP_FAILED,
  KEY_FOCUS_CHANGED,
  KEY_MAP_CHANGED,
  KEY_ALREADY_DOWN,
} KeyResult;

// The keycode to press for a symbol. A leased code is a scratch key mapped to
// that symbol, and its press has to reach the window that had focus.
typedef struct {
  KeyCode code;
  Bool leased;
  Window focus;
} ScratchKey;

void scratchOpen(Display *dpy);
void scratchClose(Display *dpy);
KeyResult scratchResolve(Display *dpy, KeySym symbol, KeyCode layoutCode, ScratchKey *key);
KeyResult scratchPress(Display *dpy, KeySym sym, const ScratchKey *key);
Bool scratchRelease(Display *dpy, KeySym sym, KeyCode code);
