#include "scratch.h"
#include <X11/Xatom.h>
#include <X11/XKBlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// Unassigned physical codes in Chromium's Linux dom_code_data.inc. Empty XKB
// mappings such as BrowserRefresh (181) aren't necessarily safe to type on.
// Codes the layout uses are skipped. How many remain depends on the xkb rules:
// evdev binds XF86 keysyms to all of 244-255 but 248 and leaves eleven, base
// leaves sixteen.
static const KeyCode codes[] = {255, 254, 253, 251, 250, 249, 248, 247,
                               246, 245, 244, 230, 222, 219, 184, 183,
                               178, 168, 154, 149, 120};
#define NSLOTS (sizeof(codes) / sizeof(codes[0]))
static size_t nextSlot;
const char *scratchRejection = "";
static Atom ownership, protocols, ping;
// The property records the keysym before keydown and is cleared after keyup.
// X clears the selection owner on disconnect but keeps the root property,
// so a new injector can distinguish a dead holder from a live one.
static Atom held[NSLOTS];
static KeySym heldSyms[NSLOTS];
// Journal each slot's previous and proposed symbol *before* remapping. Both
// values are possible if neko exits between the two X requests or the remap
// does not take. The versioned property uses `codes` order; format-32 Xlib
// properties are arrays of longs.
static unsigned long leases[NSLOTS][2];
// Long enough to ride out a stall of the client's event loop: a press that
// waits arrives late and in order, one that times out is lost. The caller
// holds the lock every X request takes, so pointer input waits as well: for
// up to twice this, as a press of a new symbol pings before and after the remap.
#define PING_TIMEOUT_MS 2000
// After a timeout, queued presses for that window fail fast. The next press
// after the cooldown must still get its own pong before any key is sent.
#define PING_RETRY_MS 1000
static Window unresponsive;
static int64_t retryAt;

static void readCardinals(Display *dpy, Atom property, void *values, size_t count) {
  Atom type;
  int format;
  unsigned long n, after;
  unsigned char *data = NULL;
  memset(values, 0, count * sizeof(unsigned long));
  if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), property, 0, count, False,
                         XA_CARDINAL, &type, &format, &n, &after, &data) == Success &&
      type == XA_CARDINAL && format == 32 && n == count && !after)
    memcpy(values, data, count * sizeof(unsigned long));
  XFree(data);
}

static void readLeases(Display *dpy) {
  readCardinals(dpy, ownership, leases, NSLOTS * 2);
}

static void writeLeases(Display *dpy) {
  XChangeProperty(dpy, DefaultRootWindow(dpy), ownership, XA_CARDINAL, 32,
                  PropModeReplace, (unsigned char *)leases, NSLOTS * 2);
}

static Bool matchesLease(size_t slot, KeySym sym) {
  return sym && (sym == leases[slot][0] || sym == leases[slot][1]);
}

static Bool owns(XkbDescPtr xkb, size_t slot) {
  KeyCode code = codes[slot];
  if (!xkb->map || !XkbKeycodeInRange(xkb, code) || XkbKeyNumGroups(xkb, code) != 1 ||
      XkbKeyKeyTypeIndex(xkb, code, 0) != XkbAlphabeticIndex ||
      (xkb->map->modmap && xkb->map->modmap[code])) return False;
  int nsyms = XkbKeyNumSyms(xkb, code);
  if (nsyms < 1) return False;
  KeySym sym = XkbKeySym(xkb, code, 0);
  for (int k = 1; k < nsyms; k++) {
    if (XkbKeySym(xkb, code, k) != sym) return False;
  }
  return matchesLease(slot, sym);
}

static Bool isPressed(const char keys[32], KeyCode code) {
  return (keys[code / 8] & (1 << (code % 8))) != 0;
}

void scratchOpen(Display *dpy) {
  Window root = DefaultRootWindow(dpy);
  ownership = XInternAtom(dpy, "_NEKO_SCRATCH_KEYSYMS_V1", False);
  protocols = XInternAtom(dpy, "WM_PROTOCOLS", False);
  ping = XInternAtom(dpy, "_NET_WM_PING", False);
  for (size_t i = 0; i < NSLOTS; i++) {
    char name[40];
    snprintf(name, sizeof(name), "_NEKO_SCRATCH_HELD_V1_%u", (unsigned)codes[i]);
    held[i] = XInternAtom(dpy, name, False);
  }
  memset(heldSyms, 0, sizeof(heldSyms));
  nextSlot = 0;
  unresponsive = None;

  XGrabServer(dpy);
  readLeases(dpy);
  XkbDescPtr xkb = XkbGetMap(dpy, XkbAllClientInfoMask, XkbUseCoreKbd);
  if (xkb) {
    char keys[32];
    XQueryKeymap(dpy, keys);
    for (size_t i = 0; i < NSLOTS; i++) {
      unsigned long val;
      readCardinals(dpy, held[i], &val, 1);
      KeySym sym = (KeySym)val;
      if (!sym || XGetSelectionOwner(dpy, held[i]) != None) continue;
      if (isPressed(keys, codes[i]) && owns(xkb, i) && XkbKeySym(xkb, codes[i], 0) == sym)
        XTestFakeKeyEvent(dpy, codes[i], False, CurrentTime);
      XDeleteProperty(dpy, root, held[i]);
    }
    XkbFreeKeyboard(xkb, XkbAllComponentsMask, True);
  }
  XUngrabServer(dpy);
  XSync(dpy, False);
}

// Read/check/write together: another X client may change the layout.
static KeyCode mapKey(Display *dpy, KeySym symbol) {
  KeyCode mapped = 0;
  Bool tried = False;
  XGrabServer(dpy);
  readLeases(dpy);
  XkbDescPtr xkb = XkbGetMap(dpy, XkbAllMapComponentsMask, XkbUseCoreKbd);
  if (xkb) {
    if (xkb->map) {
      char pressed[32];
      XQueryKeymap(dpy, pressed);
      for (size_t i = 0; i < NSLOTS; i++) {
        size_t slot = (nextSlot + i) % NSLOTS;
        KeyCode code = codes[slot];
        if (!XkbKeycodeInRange(xkb, code) || isPressed(pressed, code) ||
            (xkb->map->modmap && xkb->map->modmap[code]) || XGetSelectionOwner(dpy, held[slot]) != None) continue;
        Bool occupied = XkbKeyNumGroups(xkb, code) != 0;
        if (occupied && !owns(xkb, slot)) continue;
        KeySym previous = occupied ? XkbKeySym(xkb, code, 0) : NoSymbol;
        // Also on failure, so the next press does not start with this slot again.
        nextSlot = (slot + 1) % NSLOTS;
        tried = True;
        // The caller supplies the symbol after modifiers. Use ALPHABETIC with
        // identical levels so both ShiftMask and LockMask are consumed and
        // Xlib and xkbcommon clients do not case-fold lowercase symbols when
        // CapsLock is active. GTK does anyway; see pressSlot.
        int type = XkbAlphabeticIndex;
        XkbMapChangesRec changes = {0};
        if (XkbChangeTypesOfKey(xkb, code, 1, XkbGroup1Mask, &type, &changes) != Success) break;
        int nsyms = XkbKeyNumSyms(xkb, code);
        if (nsyms < 1) break;
        KeySym *syms = XkbKeySymsPtr(xkb, code);
        for (int k = 0; k < nsyms; k++) syms[k] = symbol;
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
          }
          XkbFreeKeyboard(installed, XkbAllComponentsMask, True);
        }
        break;
      }
    }
    XkbFreeKeyboard(xkb, XkbAllComponentsMask, True);
  }
  XUngrabServer(dpy);
  XSync(dpy, False);
  if (!mapped) scratchRejection = tried ? "scratch keycode remap failed" : "no free scratch keycode";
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
      if (owns(xkb, i)) {
        if (isPressed(pressed, code)) {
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

// PointerRoot follows the pointer, so the focus token alone isn't a destination.
static Window focusWindow(Display *dpy) {
  Window focus;
  int revert;
  XGetInputFocus(dpy, &focus, &revert);
  if (focus != PointerRoot) return focus;
  Window root, child;
  int x, y, wx, wy;
  unsigned int mask;
  focus = DefaultRootWindow(dpy);
  while (XQueryPointer(dpy, focus, &root, &child, &x, &y, &wx, &wy, &mask)) {
    if (!child) return focus;
    focus = child;
  }
  return None;
}

// With a reparenting window manager the focus may be a child of the window
// advertising WM_PROTOCOLS, rather than that window or a child of the root.
static Window pingTarget(Display *dpy, Window window) {
  while (window != None && window != DefaultRootWindow(dpy)) {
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
static unsigned long sendPing(Display *dpy, Window window) {
  XEvent msg = {0};
  msg.xclient.type = ClientMessage;
  msg.xclient.window = window;
  msg.xclient.message_type = protocols;
  msg.xclient.format = 32;
  msg.xclient.data.l[0] = ping;
  msg.xclient.data.l[1] = (uint32_t)NextRequest(dpy);
  msg.xclient.data.l[2] = window;
  XSendEvent(dpy, window, False, NoEventMask, &msg);
  return msg.xclient.data.l[1];
}

static Bool waitForPong(Display *dpy, Window window, unsigned long serial) {
  Window root = DefaultRootWindow(dpy);
  Bool received = False;
  struct pollfd fd = {.fd = ConnectionNumber(dpy), .events = POLLIN};
  int64_t deadline = nowMs() + PING_TIMEOUT_MS;
  while (!received) {
    while (XPending(dpy)) {
      XEvent e;
      XNextEvent(dpy, &e);
      if (e.type == ClientMessage && e.xclient.window == root &&
          e.xclient.message_type == protocols && e.xclient.format == 32 &&
          (Atom)e.xclient.data.l[0] == ping &&
          (uint32_t)e.xclient.data.l[1] == (uint32_t)serial &&
          (Window)e.xclient.data.l[2] == window) {
        received = True;
        break;
      }
      if (nowMs() >= deadline) break;
    }
    int remaining = deadline - nowMs();
    if (received || remaining <= 0) break;
    int result = poll(&fd, 1, remaining);
    if (result == 0 || (result < 0 && errno != EINTR) || (fd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
  }
  XSelectInput(dpy, root, NoEventMask);
  XSync(dpy, True);
  return received;
}

static Bool checkedRoundTrip(Display *dpy, Window target) {
  if (target == unresponsive && nowMs() < retryAt) {
    scratchRejection = "focused client timed out on an earlier key";
    return False;
  }
  XSelectInput(dpy, DefaultRootWindow(dpy), SubstructureNotifyMask);
  unsigned long serial = sendPing(dpy, target);
  XFlush(dpy);
  if (!waitForPong(dpy, target, serial)) {
    unresponsive = target;
    retryAt = nowMs() + PING_RETRY_MS;
    scratchRejection = "focused client did not answer ping";
    return False;
  }
  if (unresponsive == target) unresponsive = None;
  return True;
}

static int slotFor(KeyCode code) {
  for (int i = 0; i < (int)NSLOTS; i++) if (codes[i] == code) return i;
  return -1;
}

KeyCode scratchResolve(Display *dpy, KeySym symbol, KeyCode layoutCode, Window *expectedFocus) {
  *expectedFocus = None;
  if (layoutCode) {
    int slot = slotFor(layoutCode);
    if (slot < 0) return layoutCode;
    readLeases(dpy);
    if (!matchesLease(slot, symbol)) return layoutCode;
    XkbDescPtr xkb = XkbGetMap(dpy, XkbAllClientInfoMask, XkbUseCoreKbd);
    Bool owned = xkb && owns(xkb, slot);
    if (xkb) XkbFreeKeyboard(xkb, XkbAllComponentsMask, True);
    if (!owned) return layoutCode;
  }
  *expectedFocus = focusWindow(dpy);
  if (!*expectedFocus) {
    scratchRejection = "no focus window";
    return 0;
  }
  Window target = pingTarget(dpy, *expectedFocus);
  // Drain older keys before recycling. Also fence cache hits: the prior
  // attempt may have timed out, or this client may just have taken focus.
  if (target && !checkedRoundTrip(dpy, target)) return 0;
  if (layoutCode) return layoutCode;
  KeyCode code = mapKey(dpy, symbol);
  if (!code) return 0;
  if (target) {
    if (!checkedRoundTrip(dpy, target)) return 0;
  } else {
    // Other X clients need not implement EWMH ping; retain best-effort input.
    usleep(20000);
  }
  return code;
}

static void clearHold(Display *dpy, int slot) {
  XDeleteProperty(dpy, DefaultRootWindow(dpy), held[slot]);
  XSetSelectionOwner(dpy, held[slot], None, CurrentTime);
  heldSyms[slot] = NoSymbol;
}

static Bool translatesTo(Display *dpy, XkbDescPtr map, KeyCode code, KeySym sym) {
  XkbStateRec state;
  if (!XkbKeycodeInRange(map, code) || XkbGetState(dpy, XkbUseCoreKbd, &state) != Success) return False;
  unsigned int mods = XkbBuildCoreState(XkbStateMods(&state), state.group), consumed = 0;
  KeySym actual;
  return XkbTranslateKeyCode(map, code, mods, &consumed, &actual) && actual == sym;
}

// GTK, which Chromium translates keys with, counts a modifier as consumed only
// if it changes the symbol, so it upper-cases a scratch key while CapsLock is
// on. Such a press has to arrive without the lock. An X auto-repeat of the
// held key still carries it.
static Bool capsLockFolds(Display *dpy, KeySym sym) {
  XkbStateRec state;
  if (XkbGetState(dpy, XkbUseCoreKbd, &state) != Success || !(state.locked_mods & LockMask)) return False;
  KeySym lower, upper;
  XConvertCase(sym, &lower, &upper);
  return upper != sym;
}

// Called with the server grabbed: the slot and focus cannot be reassigned by
// another client between validation and the XTest request.
static Bool pressSlot(Display *dpy, size_t slot, KeySym sym, Window expectedFocus) {
  KeyCode code = codes[slot];
  if (expectedFocus && focusWindow(dpy) != expectedFocus) {
    scratchRejection = "focus changed before delivery";
    return False;
  }
  readLeases(dpy);
  XkbDescPtr map = XkbGetMap(dpy, XkbAllClientInfoMask, XkbUseCoreKbd);
  if (!map) return False;
  Bool owned = owns(map, slot);
  Bool valid = translatesTo(dpy, map, code, sym);
  XkbFreeKeyboard(map, XkbAllComponentsMask, True);
  if (!valid || owned != (expectedFocus != None)) {
    scratchRejection = "keyboard map changed before delivery";
    return False;
  }
  if (!owned) return XTestFakeKeyEvent(dpy, code, True, CurrentTime);

  char keys[32];
  XQueryKeymap(dpy, keys);
  if (isPressed(keys, code) || XGetSelectionOwner(dpy, held[slot]) != None) {
    scratchRejection = "scratch keycode already down";
    return False;
  }
  Window root = DefaultRootWindow(dpy);
  unsigned long val = sym;
  XSetSelectionOwner(dpy, held[slot], root, CurrentTime);
  XChangeProperty(dpy, root, held[slot], XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&val, 1);
  Bool unlock = capsLockFolds(dpy, sym);
  if (unlock) XkbLockModifiers(dpy, XkbUseCoreKbd, LockMask, 0);
  Bool sent = XTestFakeKeyEvent(dpy, code, True, CurrentTime);
  if (unlock) XkbLockModifiers(dpy, XkbUseCoreKbd, LockMask, LockMask);
  if (!sent) {
    clearHold(dpy, slot);
    return False;
  }
  heldSyms[slot] = sym;
  return True;
}

Bool scratchKeyEvent(Display *dpy, KeySym sym, KeyCode code, Bool down, Window expectedFocus) {
  int slot = slotFor(code);
  if (slot < 0 || (!down && heldSyms[slot] != sym))
    return XTestFakeKeyEvent(dpy, code, down, CurrentTime);

  XGrabServer(dpy);
  Bool sent;
  if (down) {
    sent = pressSlot(dpy, slot, sym, expectedFocus);
  } else {
    sent = XTestFakeKeyEvent(dpy, code, False, CurrentTime);
    if (sent) clearHold(dpy, slot);
  }
  XUngrabServer(dpy);
  XFlush(dpy);
  return sent;
}
