#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Window find_named(Display *dpy, Window win, const char *want)
{
	Window root, parent, *kids = NULL;
	unsigned n = 0, i;
	char *name = NULL;
	if (XFetchName(dpy, win, &name) && name) {
		int hit = strcmp(name, want) == 0;
		XFree(name);
		if (hit)
			return win;
	}
	if (!XQueryTree(dpy, win, &root, &parent, &kids, &n))
		return 0;
	for (i = 0; i < n; i++) {
		Window found = find_named(dpy, kids[i], want);
		if (found) {
			if (kids)
				XFree(kids);
			return found;
		}
	}
	if (kids)
		XFree(kids);
	return 0;
}

int main(int argc, char **argv)
{
	Display *dpy;
	Window root, target;
	GC gc;
	int screen;
	int x = argc > 1 ? atoi(argv[1]) : 200;
	int y = argc > 2 ? atoi(argv[2]) : 150;
	int w = argc > 3 ? atoi(argv[3]) : 64;
	int h = argc > 4 ? atoi(argv[4]) : 48;
	unsigned long color = argc > 5 ? strtoul(argv[5], NULL, 0) : 0xff0000;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "paint: cannot open display\n");
		return 1;
	}
	screen = DefaultScreen(dpy);
	root = RootWindow(dpy, screen);
	target = find_named(dpy, root, "boxcast-probe");
	if (!target)
		target = root;
	gc = XCreateGC(dpy, target, 0, NULL);
	XSetForeground(dpy, gc, color);
	XFillRectangle(dpy, target, gc, x, y, (unsigned)w, (unsigned)h);
	XFlush(dpy);
	XFreeGC(dpy, gc);
	XCloseDisplay(dpy);
	return 0;
}
