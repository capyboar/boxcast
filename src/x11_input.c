#include "x11_input.h"
#include "log.h"

#include <stdlib.h>
#include <string.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>

struct bc_input {
	Display *dpy;
	int width;
	int height;
	bool allow_escape;
};

bc_input *bc_input_open(const char *display, int width, int height)
{
	bc_input *in = calloc(1, sizeof *in);
	int ev, err, maj, min;
	if (!in)
		return NULL;
	in->dpy = XOpenDisplay(display);
	if (!in->dpy) {
		bc_log_error("input: cannot open display %s", display);
		free(in);
		return NULL;
	}
	if (!XTestQueryExtension(in->dpy, &ev, &err, &maj, &min)) {
		bc_log_error("XTest extension missing");
		XCloseDisplay(in->dpy);
		free(in);
		return NULL;
	}
	in->width = width;
	in->height = height;
	return in;
}

void bc_input_set_allow_escape(bc_input *in, bool allow)
{
	if (in)
		in->allow_escape = allow;
}

void bc_input_close(bc_input *in)
{
	if (!in)
		return;
	if (in->dpy)
		XCloseDisplay(in->dpy);
	free(in);
}

static int clampi(int v, int lo, int hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

void bc_input_move(bc_input *in, int x, int y)
{
	if (!in)
		return;
	x = clampi(x, 0, in->width - 1);
	y = clampi(y, 0, in->height - 1);
	XTestFakeMotionEvent(in->dpy, -1, x, y, CurrentTime);
	XFlush(in->dpy);
}

void bc_input_button(bc_input *in, int button, bool down)
{
	if (!in || button < 1 || button > 9)
		return;
	XTestFakeButtonEvent(in->dpy, (unsigned)button, down ? True : False, CurrentTime);
	XFlush(in->dpy);
}

void bc_input_scroll(bc_input *in, int dx, int dy)
{
	int i, n;
	if (!in)
		return;
	n = dy > 0 ? dy : -dy;
	if (n > 20)
		n = 20;
	for (i = 0; i < n; i++) {
		int btn = dy > 0 ? 5 : 4;
		XTestFakeButtonEvent(in->dpy, (unsigned)btn, True, CurrentTime);
		XTestFakeButtonEvent(in->dpy, (unsigned)btn, False, CurrentTime);
	}
	n = dx > 0 ? dx : -dx;
	if (n > 20)
		n = 20;
	for (i = 0; i < n; i++) {
		int btn = dx > 0 ? 7 : 6;
		XTestFakeButtonEvent(in->dpy, (unsigned)btn, True, CurrentTime);
		XTestFakeButtonEvent(in->dpy, (unsigned)btn, False, CurrentTime);
	}
	XFlush(in->dpy);
}

static KeySym keysym_from_name(const char *key, const char *code)
{
	if (key && key[0]) {
		if (!strcmp(key, "Enter"))
			return XK_Return;
		if (!strcmp(key, "Backspace"))
			return XK_BackSpace;
		if (!strcmp(key, "Tab"))
			return XK_Tab;
		if (!strcmp(key, "Escape"))
			return XK_Escape;
		if (!strcmp(key, "Delete"))
			return XK_Delete;
		if (!strcmp(key, "ArrowLeft"))
			return XK_Left;
		if (!strcmp(key, "ArrowRight"))
			return XK_Right;
		if (!strcmp(key, "ArrowUp"))
			return XK_Up;
		if (!strcmp(key, "ArrowDown"))
			return XK_Down;
		if (!strcmp(key, "Home"))
			return XK_Home;
		if (!strcmp(key, "End"))
			return XK_End;
		if (!strcmp(key, "PageUp"))
			return XK_Page_Up;
		if (!strcmp(key, "PageDown"))
			return XK_Page_Down;
		if (!strcmp(key, "Shift"))
			return XK_Shift_L;
		if (!strcmp(key, "Control"))
			return XK_Control_L;
		if (!strcmp(key, "Alt"))
			return XK_Alt_L;
		if (!strcmp(key, "Meta"))
			return XK_Super_L;
		if (!strcmp(key, "CapsLock"))
			return XK_Caps_Lock;
		if (!strcmp(key, " "))
			return XK_space;
		if (key[1] == '\0')
			return (KeySym)(unsigned char)key[0];
		{
			KeySym ks = XStringToKeysym(key);
			if (ks != NoSymbol)
				return ks;
		}
	}
	if (code && code[0]) {
		if (!strncmp(code, "Key", 3) && code[3] && !code[4])
			return (KeySym)code[3];
		if (!strncmp(code, "Digit", 5) && code[5])
			return (KeySym)code[5];
	}
	return NoSymbol;
}

void bc_input_key(bc_input *in, const char *key, const char *code, bool down)
{
	KeySym ks;
	KeyCode kc;
	if (!in)
		return;
	ks = keysym_from_name(key, code);
	if (ks == NoSymbol)
		return;
#ifdef WXCAST
	if (ks == XK_Escape && !in->allow_escape) {
		bc_log_debug("dropping Escape to protect WeChat session");
		return;
	}
#endif
	kc = XKeysymToKeycode(in->dpy, ks);
	if (!kc)
		return;
	if (ks >= 'A' && ks <= 'Z') {
		KeyCode shift = XKeysymToKeycode(in->dpy, XK_Shift_L);
		if (down) {
			XTestFakeKeyEvent(in->dpy, shift, True, CurrentTime);
			XTestFakeKeyEvent(in->dpy, kc, True, CurrentTime);
		} else {
			XTestFakeKeyEvent(in->dpy, kc, False, CurrentTime);
			XTestFakeKeyEvent(in->dpy, shift, False, CurrentTime);
		}
	} else {
		XTestFakeKeyEvent(in->dpy, kc, down ? True : False, CurrentTime);
	}
	XFlush(in->dpy);
}

static void tap_key(Display *dpy, KeySym ks)
{
	KeyCode kc = XKeysymToKeycode(dpy, ks);
	if (!kc)
		return;
	XTestFakeKeyEvent(dpy, kc, True, CurrentTime);
	XTestFakeKeyEvent(dpy, kc, False, CurrentTime);
}

void bc_input_paste(bc_input *in)
{
	KeyCode ctrl, v;
	if (!in)
		return;
	ctrl = XKeysymToKeycode(in->dpy, XK_Control_L);
	v = XKeysymToKeycode(in->dpy, XK_v);
	XTestFakeKeyEvent(in->dpy, ctrl, True, CurrentTime);
	XTestFakeKeyEvent(in->dpy, v, True, CurrentTime);
	XTestFakeKeyEvent(in->dpy, v, False, CurrentTime);
	XTestFakeKeyEvent(in->dpy, ctrl, False, CurrentTime);
	XFlush(in->dpy);
}

void bc_input_text(bc_input *in, const char *utf8)
{
	const unsigned char *p;
	if (!in || !utf8)
		return;
	/* Non-ASCII or multi-byte text is injected by the session via clipboard paste. */
	for (p = (const unsigned char *)utf8; *p; p++) {
		if (*p >= 0x80) {
			bc_log_debug("utf8 text requires clipboard paste path");
			return;
		}
	}
	for (p = (const unsigned char *)utf8; *p; p++) {
		char s[2] = {(char)*p, 0};
		if (*p == '\n') {
			tap_key(in->dpy, XK_Return);
			continue;
		}
		bc_input_key(in, s, NULL, true);
		bc_input_key(in, s, NULL, false);
	}
}
