#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void write_state(const char *path, int x, int y, int button, int clicks,
			int scrolls, const char *key, const char *clip)
{
	FILE *fp = fopen(path, "w");
	if (!fp)
		return;
	fprintf(fp,
		"{\"x\":%d,\"y\":%d,\"button\":%d,\"clicks\":%d,\"scrolls\":%d,\"key\":\"%s\",\"clip\":\"%s\"}\n",
		x, y, button, clicks, scrolls, key ? key : "", clip ? clip : "");
	fclose(fp);
}

int main(int argc, char **argv)
{
	const char *out = argc > 1 ? argv[1] : "/tmp/boxcast_probe.json";
	Display *dpy = XOpenDisplay(NULL);
	Window win, root;
	XEvent ev;
	int screen;
	int x = -1, y = -1, button = 0, clicks = 0, scrolls = 0;
	char key[64] = "";
	char clip[256] = "";
	Atom clipboard, utf8;
	if (!dpy) {
		fprintf(stderr, "probe: cannot open display\n");
		return 1;
	}
	screen = DefaultScreen(dpy);
	root = RootWindow(dpy, screen);
	win = XCreateSimpleWindow(dpy, root, 0, 0,
				  (unsigned)DisplayWidth(dpy, screen),
				  (unsigned)DisplayHeight(dpy, screen),
				  0, BlackPixel(dpy, screen), WhitePixel(dpy, screen));
	XStoreName(dpy, win, "boxcast-probe");
	XSelectInput(dpy, win, ButtonPressMask | ButtonReleaseMask | KeyPressMask |
				       PointerMotionMask | StructureNotifyMask);
	XMapRaised(dpy, win);
	XSetInputFocus(dpy, win, RevertToParent, CurrentTime);
	clipboard = XInternAtom(dpy, "CLIPBOARD", False);
	utf8 = XInternAtom(dpy, "UTF8_STRING", False);
	write_state(out, x, y, button, clicks, scrolls, key, clip);

	for (;;) {
		XNextEvent(dpy, &ev);
		if (ev.type == ButtonPress) {
			x = ev.xbutton.x;
			y = ev.xbutton.y;
			button = ev.xbutton.button;
			if (button == 4 || button == 5 || button == 6 || button == 7)
				scrolls++;
			else
				clicks++;
		} else if (ev.type == KeyPress) {
			KeySym ks = XLookupKeysym(&ev.xkey, 0);
			const char *name = XKeysymToString(ks);
			snprintf(key, sizeof key, "%s", name ? name : "");
		} else if (ev.type == MotionNotify) {
			x = ev.xmotion.x;
			y = ev.xmotion.y;
		}
		{
			Window owner = XGetSelectionOwner(dpy, clipboard);
			if (owner != None) {
				XConvertSelection(dpy, clipboard, utf8, utf8, win, CurrentTime);
			}
		}
		if (ev.type == SelectionNotify && ev.xselection.property != None) {
			Atom type;
			int fmt;
			unsigned long nitems, after;
			unsigned char *data = NULL;
			if (XGetWindowProperty(dpy, win, utf8, 0, 64, True, AnyPropertyType,
					       &type, &fmt, &nitems, &after, &data) == Success &&
			    data) {
				snprintf(clip, sizeof clip, "%.*s", (int)nitems, (char *)data);
				XFree(data);
			}
		}
		write_state(out, x, y, button, clicks, scrolls, key, clip);
	}
	return 0;
}
