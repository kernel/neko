#include "xorg.h"
#include <unistd.h>

static Display *DISPLAY = NULL;

Display *getXDisplay(void) {
  return DISPLAY;
}

int XDisplayOpen(char *name) {
  DISPLAY = XOpenDisplay(name);
  return DISPLAY == NULL;
}

void XMove(int x, int y) {
  Display *display = getXDisplay();
  XWarpPointer(display, None, DefaultRootWindow(display), 0, 0, 0, 0, x, y);
  XSync(display, 0);
}

void XCursorPosition(int *x, int *y) {
  Display *display = getXDisplay();
  Window root = DefaultRootWindow(display);
  Window window;
  int i;
  unsigned mask;
  XQueryPointer(display, root, &root, &window, x, y, &i, &i, &mask);
}

void XScroll(int deltaX, int deltaY) {
  Display *display = getXDisplay();

  int ydir;
  if (deltaY > 0) {
    ydir = 5; // positive = scroll down = button 5
  } else {
    ydir = 4; // negative = scroll up = button 4
  }

  int xdir;
  if (deltaX > 0) {
    xdir = 7; // positive = scroll right = button 7
  } else {
    xdir = 6; // negative = scroll left = button 6
  }

  for (int i = 0; i < abs(deltaY); i++) {
    XTestFakeButtonEvent(display, ydir, 1, CurrentTime);
    XTestFakeButtonEvent(display, ydir, 0, CurrentTime);
  }

  for (int i = 0; i < abs(deltaX); i++) {
    XTestFakeButtonEvent(display, xdir, 1, CurrentTime);
    XTestFakeButtonEvent(display, xdir, 0, CurrentTime);
  }

  XSync(display, 0);
}

void XButton(unsigned int button, int down) {
  if (button == 0)
    return;

  Display *display = getXDisplay();
  XTestFakeButtonEvent(display, button, down, CurrentTime);
  XSync(display, 0);
}

static xkeyentry_t *xKeysHead = NULL;

// add keycode->keysym mapping to list
int XKeyEntryAdd(KeySym keysym, KeyCode keycode) {
  xkeyentry_t *entry = (xkeyentry_t *) malloc(sizeof(xkeyentry_t));
  if (entry == NULL)
    return 0;

  entry->keysym = keysym;
  entry->keycode = keycode;
  entry->next = xKeysHead;
  xKeysHead = entry;
  return 1;
}

// get keycode for keysym from list
KeyCode XKeyEntryGet(KeySym keysym) {
  xkeyentry_t *prev = NULL;
  xkeyentry_t *curr = xKeysHead;

  KeyCode keycode = 0;
  while (curr != NULL) {
    if (curr->keysym == keysym) {
      keycode = curr->keycode;

      if (prev == NULL) {
        xKeysHead = curr->next;
      } else {
        prev->next = curr->next;
      }

      free(curr);
      return keycode;
    }

    prev = curr;
    curr = curr->next;
  }

  return 0;
}

// From https://github.com/TigerVNC/tigervnc/blob/0946e298075f8f7b6d63e552297a787c5f84d27c/unix/x0vncserver/XDesktop.cxx#L343-L379
KeyCode XkbKeysymToKeycode(Display* dpy, KeySym keysym) {
  XkbDescPtr xkb;
  XkbStateRec state;
  unsigned int mods;
  unsigned keycode;

  xkb = XkbGetMap(dpy, XkbAllComponentsMask, XkbUseCoreKbd);
  if (!xkb)
    return 0;

  XkbGetState(dpy, XkbUseCoreKbd, &state);
  // XkbStateFieldFromRec() doesn't work properly because
  // state.lookup_mods isn't properly updated, so we do this manually
  mods = XkbBuildCoreState(XkbStateMods(&state), state.group);

  for (keycode = xkb->min_key_code;
       keycode <= xkb->max_key_code;
       keycode++) {
    KeySym cursym;
    unsigned int out_mods;
    XkbTranslateKeyCode(xkb, keycode, mods, &out_mods, &cursym);
    if (cursym == keysym)
      break;
  }

  if (keycode > xkb->max_key_code)
    keycode = 0;

  XkbFreeKeyboard(xkb, XkbAllComponentsMask, True);

  // Shift+Tab is usually ISO_Left_Tab, but RFB hides this fact. Do
  // another attempt if we failed the initial lookup
  if ((keycode == 0) && (keysym == XK_Tab) && (mods & ShiftMask))
    return XkbKeysymToKeycode(dpy, XK_ISO_Left_Tab);

  return keycode;
}

// These XKB codes have no assigned physical key in Chromium's Linux
// dom_code_data.inc. An empty XKB mapping alone is not sufficient: e.g.
// Chromium interprets code 181 as BrowserRefresh regardless of its keysym.
static const KeyCode scratchCodes[] = {255, 254, 253, 251, 250, 249, 248, 247,
                                       246, 245, 244, 230, 222, 219, 184, 183};
#define SCRATCH_COUNT (sizeof(scratchCodes) / sizeof(scratchCodes[0]))
static KeySym scratchSymbols[SCRATCH_COUNT];
static size_t nextScratch;

static int ownsMapping(XkbDescPtr xkb, KeyCode code, KeySym symbol) {
  if (!symbol || XkbKeyNumGroups(xkb, code) != 1 || xkb->map->modmap[code]) return 0;
  KeySym lower, upper;
  XConvertCase(symbol, &lower, &upper);
  KeySym *syms = XkbKeySymsPtr(xkb, code);
  return XkbKeyNumSyms(xkb, code) == (upper == lower ? 1 : 2) &&
         syms[0] == lower && (upper == lower || syms[1] == upper);
}

void XDisplayClose(void) {
  XkbDescPtr xkb = XkbGetMap(DISPLAY, XkbAllClientInfoMask, XkbUseCoreKbd);
  if (xkb) {
    for (size_t i = 0; i < SCRATCH_COUNT; i++) {
      KeyCode code = scratchCodes[i];
      if (code < xkb->min_key_code || code > xkb->max_key_code ||
          !ownsMapping(xkb, code, scratchSymbols[i])) continue;
      KeySym empty = NoSymbol;
      XChangeKeyboardMapping(DISPLAY, code, 1, &empty, 1);
    }
    XkbFreeKeyboard(xkb, XkbAllComponentsMask, True);
  }
  memset(scratchSymbols, 0, sizeof(scratchSymbols));
  nextScratch = 0;
  XCloseDisplay(DISPLAY);
}

static KeyCode mapScratchKey(Display *dpy, KeySym keysym) {
  XkbDescPtr xkb = XkbGetMap(dpy, XkbAllClientInfoMask, XkbUseCoreKbd);
  if (!xkb) return 0;

  char pressed[32];
  XQueryKeymap(dpy, pressed);
  KeyCode mapped = 0;
  for (size_t i = 0; i < SCRATCH_COUNT; i++) {
    size_t slot = (nextScratch + i) % SCRATCH_COUNT;
    KeyCode code = scratchCodes[slot];
    if (code < xkb->min_key_code || code > xkb->max_key_code ||
        (pressed[code / 8] & (1 << (code % 8))) || xkb->map->modmap[code]) continue;
    if (XkbKeyNumGroups(xkb, code) && !ownsMapping(xkb, code, scratchSymbols[slot])) continue;

    KeySym lower, upper;
    XConvertCase(keysym, &lower, &upper);
    int type = lower == upper ? XkbOneLevelIndex : XkbAlphabeticIndex;
    XkbMapChangesRec changes = {0};
    if (XkbChangeTypesOfKey(xkb, code, 1, XkbGroup1Mask, &type, &changes) != Success) break;
    KeySym *syms = XkbKeySymsPtr(xkb, code);
    syms[0] = lower;
    if (lower != upper) syms[1] = upper;
    changes.changed |= XkbKeySymsMask;
    changes.first_key_sym = code;
    changes.num_key_syms = 1;
    if (XkbChangeMap(dpy, xkb, &changes)) {
      scratchSymbols[slot] = keysym;
      nextScratch = (slot + 1) % SCRATCH_COUNT;
      mapped = code;
      // XSync waits for the server, not for clients to refresh their keymap.
      XSync(dpy, False);
      usleep(20000);
    }
    break;
  }
  XkbFreeKeyboard(xkb, XkbAllComponentsMask, True);
  return mapped;
}

int XKey(KeySym keysym, int down) {
  if (!keysym) return 0;
  Display *display = getXDisplay();
  KeyCode code;
  if (down) {
    code = XkbKeysymToKeycode(display, keysym);
    if (!code) code = mapScratchKey(display, keysym);
    if (!code || !XKeyEntryAdd(keysym, code)) return 0;
  } else {
    code = XKeyEntryGet(keysym);
    if (!code) return 0;
  }
  XTestFakeKeyEvent(display, code, down, CurrentTime);
  XSync(display, False);
  return 1;
}

Status XSetScreenConfiguration(int width, int height, short rate) {
  Display *display = getXDisplay();
  Window root = DefaultRootWindow(display);
  XRRScreenConfiguration *conf = XRRGetScreenInfo(display, root);

  XRRScreenSize *xrrs;
  int num_sizes;
  xrrs = XRRConfigSizes(conf, &num_sizes);

  int size_index = -1;
  for (int i = 0; i < num_sizes; i++) {
    if (xrrs[i].width == width && xrrs[i].height == height) {
      size_index = i;
      break;
    }
  }

  // if we cannot find the size
  if (size_index == -1) {
    return RRSetConfigFailed;
  }

  Status status;
  status = XRRSetScreenConfigAndRate(display, conf, root, size_index, RR_Rotate_0, rate, CurrentTime);

  XRRFreeScreenConfigInfo(conf);
  return status;
}

void XGetScreenConfiguration(int *width, int *height, short *rate) {
  Display *display = getXDisplay();
  Window root = DefaultRootWindow(display);
  XRRScreenConfiguration *conf = XRRGetScreenInfo(display, root);

  Rotation current_rotation;
  SizeID current_size_id = XRRConfigCurrentConfiguration(conf, &current_rotation);

  XRRScreenSize *xrrs;
  int num_sizes;
  xrrs = XRRConfigSizes(conf, &num_sizes);

  // if we cannot find the size
  if (current_size_id >= num_sizes) {
    return;
  }

  *width = xrrs[current_size_id].width;
  *height = xrrs[current_size_id].height;
  *rate = XRRConfigCurrentRate(conf);

  XRRFreeScreenConfigInfo(conf);
}

void XGetScreenConfigurations() {
  Display *display = getXDisplay();
  Window root = DefaultRootWindow(display);
  XRRScreenSize *xrrs;
  int num_sizes;

  xrrs = XRRSizes(display, 0, &num_sizes);
  for (int i = 0; i < num_sizes; i++) {
    short *rates;
    int num_rates;

    goCreateScreenSize(i, xrrs[i].width, xrrs[i].height, xrrs[i].mwidth, xrrs[i].mheight);
    rates = XRRRates(display, 0, i, &num_rates);
    for (int j = 0; j < num_rates; j++) {
      goSetScreenRates(i, j, rates[j]);
    }
  }
}

// Inspired by https://github.com/raboof/xrandr/blob/master/xrandr.c
// width and height are in/out: on return they contain the actual dimensions
// of the created mode.
void XCreateScreenMode(int *width, int *height, short rate) {
  Display *display = getXDisplay();
  Window root = DefaultRootWindow(display);

  // create new mode info
  XRRModeInfo *mode_info = XCreateScreenModeInfo(*width, *height, rate);

  // write back the actual dimensions that were created
  *width = mode_info->width;
  *height = mode_info->height;

  // create new mode
  RRMode mode = XRRCreateMode(display, root, mode_info);
  XSync(display, 0);

  // add new mode to all outputs
	XRRScreenResources *resources = XRRGetScreenResources(display, root);
  for (int i = 0; i < resources->noutput; ++i) {
    XRRAddOutputMode(display, resources->outputs[i], mode);
  }

  XRRFreeScreenResources(resources);
  XRRFreeModeInfo(mode_info);
}

// Inspired by https://fossies.org/linux/xwayland/hw/xwayland/xwayland-cvt.c
XRRModeInfo *XCreateScreenModeInfo(int hdisplay, int vdisplay, short vrefresh) {
  char name[128];
  snprintf(name, sizeof name, "%dx%d_%d", hdisplay, vdisplay, vrefresh);
  XRRModeInfo *modeinfo = XRRAllocModeInfo(name, strlen(name));

  modeinfo->width  = hdisplay;
  modeinfo->height = vdisplay;

#ifdef _LIBCVT_H_
  struct libxcvt_mode_info *mode_info;

  // libxcvt rounds hdisplay down to a multiple of 8 (CVT convention). Generate
  // the timings for the width rounded up instead, so the requested width fits
  // inside the active area and the mode keeps the exact requested size.
  int hdisplay_cvt = (hdisplay + 7) & ~7;
  mode_info = libxcvt_gen_mode_info(hdisplay_cvt, vdisplay, vrefresh, false, false);

  // libxcvt also rounds the pixel clock down to a multiple of 250 kHz. On small
  // modes that lowers the refresh rate enough for X to round it to vrefresh - 1
  // (e.g. 1008x384 at 60 Hz becomes 59.45 Hz), and XRRSetScreenConfigAndRate
  // then rejects vrefresh with BadValue. Use the exact clock for vrefresh.
  modeinfo->dotClock   = (unsigned long) mode_info->htotal * mode_info->vtotal * vrefresh;
  modeinfo->hSyncStart = mode_info->hsync_start;
  modeinfo->hSyncEnd   = mode_info->hsync_end;
  modeinfo->hTotal     = mode_info->htotal;
  modeinfo->vSyncStart = mode_info->vsync_start;
  modeinfo->vSyncEnd   = mode_info->vsync_end;
  modeinfo->vTotal     = mode_info->vtotal;
  modeinfo->modeFlags  = mode_info->mode_flags;

  free(mode_info);
#endif

  return modeinfo;
}

void XSetKeyboardModifier(unsigned char mod, int on) {
  Display *display = getXDisplay();
  XkbLockModifiers(display, XkbUseCoreKbd, mod, on ? mod : 0);
  XFlush(display);
}

unsigned char XGetKeyboardModifiers() {
  XkbStateRec xkbState;
  Display *display = getXDisplay();
  XkbGetState(display, XkbUseCoreKbd, &xkbState);
  // XkbStateFieldFromRec() doesn't work properly because
  // state.lookup_mods isn't properly updated, so we do this manually
  return XkbBuildCoreState(XkbStateMods(&xkbState), xkbState.group);
}

XFixesCursorImage *XGetCursorImage(void) {
  Display *display = getXDisplay();
  return XFixesGetCursorImage(display);
}

char *XGetScreenshot(int *w, int *h) {
  Display *display = getXDisplay();
  Window root = DefaultRootWindow(display);

  XWindowAttributes attr;
  XGetWindowAttributes(display, root, &attr);
  int width = attr.width;
  int height = attr.height;

  XImage *ximage = XGetImage(display, root, 0, 0, width, height, AllPlanes, ZPixmap);

  *w = width;
  *h = height;
  char *pixels = (char *)malloc(width * height * 3);

  for (int row = 0; row < height; row++) {
    for (int col = 0; col < width; col++) {
      int pos = ((row * width) + col) * 3;
      unsigned long pixel = XGetPixel(ximage, col, row);

      pixels[pos]   = (pixel & ximage->red_mask)   >> 16;
      pixels[pos+1] = (pixel & ximage->green_mask) >> 8;
      pixels[pos+2] =  pixel & ximage->blue_mask;
    }
  }

  XDestroyImage(ximage);
  return pixels;
}
