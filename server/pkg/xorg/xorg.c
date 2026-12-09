#include "xorg.h"
#include "scratch.h"

static Display *DISPLAY = NULL;

Display *getXDisplay(void) {
  return DISPLAY;
}

int XDisplayOpen(char *name) {
  if (!XInitThreads()) return 1;
  DISPLAY = XOpenDisplay(name);
  if (DISPLAY) scratchOpen(DISPLAY);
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

  if (XkbGetState(dpy, XkbUseCoreKbd, &state) != Success) {
    XkbFreeKeyboard(xkb, XkbAllComponentsMask, True);
    return 0;
  }
  // XkbStateFieldFromRec() doesn't work properly because
  // state.lookup_mods isn't properly updated, so we do this manually
  mods = XkbBuildCoreState(XkbStateMods(&state), state.group);

  for (keycode = xkb->min_key_code;
       keycode <= xkb->max_key_code;
       keycode++) {
    KeySym cursym;
    unsigned int out_mods;
    if (!XkbTranslateKeyCode(xkb, keycode, mods, &out_mods, &cursym))
      continue;
    if ((mods & ~out_mods) & LockMask) {
      KeySym lower, upper;
      XConvertCase(cursym, &lower, &upper);
      cursym = upper;
    }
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

void XDisplayClose(void) {
  if (!DISPLAY) return;
  scratchClose(DISPLAY);
  XCloseDisplay(DISPLAY);
  DISPLAY = NULL;
}

int XKey(KeySym keysym, int down) {
  scratchRejection = "request failed";
  if (!keysym) return 0;
  Display *display = getXDisplay();
  KeyCode code;
  Window expectedFocus = None;
  if (down) {
    code = XkbKeysymToKeycode(display, keysym);
    code = scratchResolve(display, keysym, code, &expectedFocus);
    if (!code || !XKeyEntryAdd(keysym, code)) return 0;
  } else {
    code = XKeyEntryGet(keysym);
    if (!code) return 0;
  }
  Bool sent = scratchKeyEvent(display, keysym, code, down, expectedFocus);
  if (!sent && down) XKeyEntryGet(keysym);
  // Releasing a scratch key sends this connection a SelectionClear. Nothing
  // reads events here outside a ping, so discard them rather than queue them.
  XSync(display, True);
  return sent;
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
