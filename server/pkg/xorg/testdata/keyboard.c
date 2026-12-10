// Independent X client for the disposable-display keyboard tests.
#include "../scratch.h"
#include <X11/XKBlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/XTest.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Split resolution from delivery so the other client can change X state at
// exactly the boundary, without sleeping or depending on request timing.
static int deliveryRace(Display *dpy) {
  Display *other = XOpenDisplay(NULL);
  if (!other) return 1;
  Window root = DefaultRootWindow(other);
  Window a = XCreateSimpleWindow(other, root, 0, 0, 20, 20, 0, 0, 0);
  Window b = XCreateSimpleWindow(other, root, 20, 0, 20, 20, 0, 0, 0);
  XMapWindow(other, a);
  XMapWindow(other, b);
  XSetInputFocus(other, a, RevertToPointerRoot, CurrentTime);
  XSync(other, False);
  scratchOpen(dpy);
  const KeySym sym = 0x0100ac00;
  ScratchKey key;
  if (scratchResolve(dpy, sym, 0, &key) != KEY_OK || !key.leased || key.focus != a) return 2;
  KeyCode code = key.code;
  XSetInputFocus(other, b, RevertToPointerRoot, CurrentTime);
  XSync(other, False);
  if (scratchPress(dpy, sym, &key) != KEY_FOCUS_CHANGED) return 3;

  if (scratchResolve(dpy, sym, code, &key) != KEY_OK || key.code != code || key.focus != b) return 4;
  KeySym replacement = XK_F13;
  XChangeKeyboardMapping(other, code, 1, &replacement, 1);
  XSync(other, False);
  if (scratchPress(dpy, sym, &key) != KEY_MAP_CHANGED) return 5;
  // The layout lookup still has the old code, but the lease no longer owns it.
  if (scratchResolve(dpy, sym, code, &key) == KEY_OK && scratchPress(dpy, sym, &key) == KEY_OK) return 6;
  // The new, legitimate layout symbol on the same code must still work.
  if (scratchResolve(dpy, replacement, code, &key) != KEY_OK || key.code != code || key.leased ||
      scratchPress(dpy, replacement, &key) != KEY_OK ||
      !scratchRelease(dpy, replacement, code)) return 7;

  replacement = NoSymbol;
  XChangeKeyboardMapping(other, code, 1, &replacement, 1);
  XSync(other, False);
  scratchClose(dpy);
  XCloseDisplay(other);
  return 0;
}

static void pong(Display *dpy, XEvent *e) {
  e->xclient.window = DefaultRootWindow(dpy);
  XSendEvent(dpy, e->xclient.window, False, SubstructureNotifyMask | SubstructureRedirectMask, e);
  XFlush(dpy);
}

// Print each key press as the client translates it, refreshing its keymap from
// its event queue like a toolkit does. With pings, also answer _NET_WM_PING,
// and stop reading events for stallMs on the tenth press.
static int receiver(Display *dpy, Bool pings, int stallMs) {
  int xkbEvent = 0;
  if (!XkbQueryExtension(dpy, NULL, &xkbEvent, NULL, NULL, NULL)) return 2;
  XkbSelectEvents(dpy, XkbUseCoreKbd, XkbMapNotifyMask, XkbMapNotifyMask);
  Window root = DefaultRootWindow(dpy);
  Window win = XCreateSimpleWindow(dpy, root, 0, 0, 20, 20, 0, 0, 0);
  Atom ping = XInternAtom(dpy, "_NET_WM_PING", False);
  if (pings) XSetWMProtocols(dpy, win, &ping, 1);
  int presses = 0;
  XSelectInput(dpy, win, KeyPressMask);
  XMapWindow(dpy, win);
  XSetInputFocus(dpy, win, RevertToPointerRoot, CurrentTime);
  XSync(dpy, False);
  puts("ready");
  fflush(stdout);
  for (;;) {
    XEvent e;
    XNextEvent(dpy, &e);
    if (e.type == xkbEvent && ((XkbAnyEvent *)&e)->xkb_type == XkbMapNotify) {
      XkbRefreshKeyboardMapping((XkbMapNotifyEvent *)&e);
    } else if (e.type == MappingNotify) {
      XRefreshKeyboardMapping(&e.xmapping);
    } else if (e.type == KeyPress) {
      KeySym got = NoSymbol;
      char buf[16];
      XLookupString(&e.xkey, buf, sizeof(buf), &got, NULL);
      printf("%x %lx\n", e.xkey.state, got);
      fflush(stdout);
      if (++presses == 10 && stallMs) usleep(stallMs * 1000);
    } else if (pings && e.type == ClientMessage && (Atom)e.xclient.data.l[0] == ping) {
      pong(dpy, &e);
    }
  }
}

int main(int argc, char **argv) {
  Display *dpy = XOpenDisplay(NULL);
  if (!dpy || argc < 2) return 1;
  if (!strcmp(argv[1], "delivery-race")) return deliveryRace(dpy);
  if (!strcmp(argv[1], "capslock-case")) return receiver(dpy, False, 0);
  if (!strcmp(argv[1], "pong")) return receiver(dpy, True, argc > 2 ? atoi(argv[2]) : 0);
  if (!strcmp(argv[1], "no-pong")) {
    Window win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 20, 20, 0, 0, 0);
    Atom ping = XInternAtom(dpy, "_NET_WM_PING", False);
    XSetWMProtocols(dpy, win, &ping, 1);
    XSelectInput(dpy, win, KeyPressMask);
    XMapWindow(dpy, win);
    XSetInputFocus(dpy, win, RevertToPointerRoot, CurrentTime);
    XSync(dpy, False);
    puts("ready");
    fflush(stdout);
    // Stay unresponsive until resumed, then echo queued and new pings.
    if (getchar() == 'r') {
      for (;;) {
        XEvent e;
        XNextEvent(dpy, &e);
        if (e.type != ClientMessage || (Atom)e.xclient.data.l[0] != ping) continue;
        pong(dpy, &e);
      }
    }
  } else if (!strcmp(argv[1], "root-substructure")) {
    XWindowAttributes attr;
    if (!XGetWindowAttributes(dpy, DefaultRootWindow(dpy), &attr)) return 3;
    puts((attr.all_event_masks & SubstructureNotifyMask) ? "set" : "clear");
  } else {
    if (argc != 3) return 2;
    int code = atoi(argv[2]);
    if (code < 8 || code > 255) return 2;
    if (!strcmp(argv[1], "state")) {
      char keys[32];
      XQueryKeymap(dpy, keys);
      puts((keys[code / 8] & (1 << (code % 8))) ? "down" : "up");
    } else if (!strcmp(argv[1], "down") || !strcmp(argv[1], "up")) {
      XTestFakeKeyEvent(dpy, code, !strcmp(argv[1], "down"), CurrentTime);
    } else return 2;
  }
  XCloseDisplay(dpy);
  return 0;
}
