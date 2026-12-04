#include "scratch.h"
#include <X11/Xatom.h>
#include <X11/XKBlib.h>
#include <X11/Xutil.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// Unassigned physical codes in Chromium's Linux dom_code_data.inc. Empty XKB
// mappings such as BrowserRefresh (181) aren't necessarily safe to type on.
static const KeyCode codes[] = {255, 254, 253, 251, 250, 249, 248, 247,
                               246, 245, 244, 230, 222, 219, 184, 183};
#define NSLOTS (sizeof(codes) / sizeof(codes[0]))
static size_t nextSlot;
static Atom ownership, protocols, ping;
// Journal each slot's previous and proposed symbol *before* remapping. Both
// values are possible if neko exits between the two X requests. The versioned
// property uses `codes` order; format-32 Xlib properties are arrays of longs.
static unsigned long leases[NSLOTS][2];
#define PING_TIMEOUT_MS 500

static void readLeases(Display *dpy) {
  Atom type;
  int format;
  unsigned long n, after;
  unsigned char *data = NULL;
  memset(leases, 0, sizeof(leases));
  if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), ownership, 0, NSLOTS * 2, False,
                         XA_CARDINAL, &type, &format, &n, &after, &data) == Success &&
      type == XA_CARDINAL && format == 32 && n == NSLOTS * 2 && !after)
    memcpy(leases, data, sizeof(leases));
  XFree(data);
}

static void writeLeases(Display *dpy) {
  XChangeProperty(dpy, DefaultRootWindow(dpy), ownership, XA_CARDINAL, 32,
                  PropModeReplace, (unsigned char *)leases, NSLOTS * 2);
}

void scratchOpen(Display *dpy) {
  ownership = XInternAtom(dpy, "_NEKO_SCRATCH_KEYSYMS_V1", False);
  protocols = XInternAtom(dpy, "WM_PROTOCOLS", False);
  ping = XInternAtom(dpy, "_NET_WM_PING", False);
  readLeases(dpy);
  nextSlot = 0;
}

static Bool owns(XkbDescPtr xkb, size_t slot) {
  KeyCode code = codes[slot];
  if (XkbKeyNumGroups(xkb, code) != 1 || XkbKeyNumSyms(xkb, code) != 1 ||
      XkbKeyKeyTypeIndex(xkb, code, 0) != XkbOneLevelIndex || xkb->map->modmap[code]) return False;
  KeySym sym = XkbKeySym(xkb, code, 0);
  return sym && (sym == leases[slot][0] || sym == leases[slot][1]);
}

// Read/check/write together: another X client may change the layout.
static KeyCode mapKey(Display *dpy, KeySym symbol) {
  KeyCode mapped = 0;
  XGrabServer(dpy);
  readLeases(dpy);
  XkbDescPtr xkb = XkbGetMap(dpy, XkbAllMapComponentsMask, XkbUseCoreKbd);
  if (xkb) {
    char pressed[32];
    XQueryKeymap(dpy, pressed);
    for (size_t i = 0; i < NSLOTS; i++) {
      size_t slot = (nextSlot + i) % NSLOTS;
      KeyCode code = codes[slot];
      if (!XkbKeycodeInRange(xkb, code) || (pressed[code / 8] & (1 << (code % 8))) ||
          xkb->map->modmap[code]) continue;
      Bool occupied = XkbKeyNumGroups(xkb, code) != 0;
      if (occupied && !owns(xkb, slot)) continue;
      KeySym previous = occupied ? XkbKeySym(xkb, code, 0) : NoSymbol;
      // The caller supplies the symbol after modifiers. Both cased and
      // uncased characters fit the same single-level scratch mapping.
      int type = XkbOneLevelIndex;
      XkbMapChangesRec changes = {0};
      if (XkbChangeTypesOfKey(xkb, code, 1, XkbGroup1Mask, &type, &changes) != Success) break;
      XkbKeySymsPtr(xkb, code)[0] = symbol;
      changes.changed |= XkbKeySymsMask;
      changes.first_key_sym = code;
      changes.num_key_syms = 1;
      leases[slot][0] = previous;
      leases[slot][1] = symbol;
      writeLeases(dpy);
      if (!XkbChangeMap(dpy, xkb, &changes)) break;
      // An XKB write is asynchronous. Check the installed map before
      // forgetting the previous symbol or sending the key.
      XkbDescPtr installed = XkbGetMap(dpy, XkbAllClientInfoMask, XkbUseCoreKbd);
      if (installed) {
        if (owns(installed, slot) && XkbKeySym(installed, code, 0) == symbol) {
          leases[slot][0] = NoSymbol;
          writeLeases(dpy);
          mapped = code;
          nextSlot = (slot + 1) % NSLOTS;
        }
        XkbFreeKeyboard(installed, XkbAllComponentsMask, True);
      }
      break;
    }
    XkbFreeKeyboard(xkb, XkbAllComponentsMask, True);
  }
  XUngrabServer(dpy);
  XSync(dpy, False);
  return mapped;
}

void scratchClose(Display *dpy) {
  XGrabServer(dpy);
  readLeases(dpy);
  XkbDescPtr xkb = XkbGetMap(dpy, XkbAllClientInfoMask, XkbUseCoreKbd);
  if (xkb) {
    char pressed[32];
    XQueryKeymap(dpy, pressed);
    Bool inUse = False;
    for (size_t i = 0; i < NSLOTS; i++) {
      KeyCode code = codes[i];
      if (XkbKeycodeInRange(xkb, code) && owns(xkb, i)) {
        if (pressed[code / 8] & (1 << (code % 8))) {
          inUse = True;
          continue;
        }
        KeySym empty = NoSymbol;
        XChangeKeyboardMapping(dpy, code, 1, &empty, 1);
      }
      leases[i][0] = leases[i][1] = NoSymbol;
    }
    if (inUse) writeLeases(dpy);
    else XDeleteProperty(dpy, DefaultRootWindow(dpy), ownership);
    XkbFreeKeyboard(xkb, XkbAllComponentsMask, True);
  }
  XUngrabServer(dpy);
  XSync(dpy, False);
}

// With a reparenting window manager the focus may be a child of the window
// advertising WM_PROTOCOLS, rather than that window or a child of the root.
static Window pingTarget(Display *dpy) {
  Window window;
  int revert;
  XGetInputFocus(dpy, &window, &revert);
  while (window != None && window != PointerRoot && window != DefaultRootWindow(dpy)) {
    Atom *atoms;
    int n;
    if (XGetWMProtocols(dpy, window, &atoms, &n)) {
      Bool found = False;
      for (int i = 0; i < n; i++) if (atoms[i] == ping) found = True;
      XFree(atoms);
      if (found) return window;
    }
    Window root, parent, *children;
    unsigned int count;
    if (!XQueryTree(dpy, window, &root, &parent, &children, &count)) break;
    XFree(children);
    window = parent;
  }
  return None;
}

static int64_t nowMs(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// Chromium refreshes its cached XKB map on its X event loop. A ping echoed
// by that loop fences earlier events; an XSync from neko does not.
static Bool roundTrip(Display *dpy, Window window) {
  Window root = DefaultRootWindow(dpy);
  XEvent msg = {0};
  msg.xclient.type = ClientMessage;
  msg.xclient.window = window;
  msg.xclient.message_type = protocols;
  msg.xclient.format = 32;
  msg.xclient.data.l[0] = ping;
  msg.xclient.data.l[1] = (uint32_t)NextRequest(dpy);
  msg.xclient.data.l[2] = window;
  XSelectInput(dpy, root, SubstructureNotifyMask);
  XSendEvent(dpy, window, False, NoEventMask, &msg);
  XFlush(dpy);

  Bool received = False;
  struct pollfd fd = {.fd = ConnectionNumber(dpy), .events = POLLIN};
  int64_t deadline = nowMs() + PING_TIMEOUT_MS;
  while (!received) {
    // This connection only injects input; xevent has its own display.
    while (nowMs() < deadline && XPending(dpy)) {
      XEvent e;
      XNextEvent(dpy, &e);
      if (e.type == ClientMessage && e.xclient.window == root &&
          e.xclient.message_type == protocols && e.xclient.format == 32 &&
          (Atom)e.xclient.data.l[0] == ping && e.xclient.data.l[1] == msg.xclient.data.l[1] &&
          (Window)e.xclient.data.l[2] == window) {
        received = True;
        break;
      }
    }
    int remaining = deadline - nowMs();
    if (received || remaining <= 0) break;
    int result = poll(&fd, 1, remaining);
    if (result == 0 || (result < 0 && errno != EINTR) || (fd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
  }
  XSelectInput(dpy, root, NoEventMask);
  return received;
}

KeyCode scratchResolve(Display *dpy, KeySym symbol, KeyCode layoutCode) {
  if (layoutCode) {
    size_t slot = 0;
    while (slot < NSLOTS && codes[slot] != layoutCode) slot++;
    if (slot == NSLOTS || (symbol != leases[slot][0] && symbol != leases[slot][1])) return layoutCode;
  }
  Window target = pingTarget(dpy);
  // Drain older keys before recycling. Also fence cache hits: the prior
  // attempt may have timed out, or this client may just have taken focus.
  if (target && !roundTrip(dpy, target)) return 0;
  if (layoutCode) return !target || pingTarget(dpy) == target ? layoutCode : 0;
  KeyCode code = mapKey(dpy, symbol);
  if (!code) return 0;
  if (target) {
    if (!roundTrip(dpy, target) || pingTarget(dpy) != target) return 0;
  } else {
    // Other X clients need not implement EWMH ping; retain best-effort input.
    usleep(20000);
  }
  return code;
}
