#include "x11_clipboard.h"
#include "log.h"
#include "boxcast.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <X11/Xatom.h>
#include <X11/extensions/Xfixes.h>

struct bc_clip {
	Display *dpy;
	Window win;
	Atom clipboard;
	Atom utf8;
	Atom targets;
	Atom text;
	Atom plain;
	Atom plain_utf8;
	char *owned;
	char *last;
	int xfixes_event;
	bool watching;
};

static void handle_selection_request(bc_clip *c, XSelectionRequestEvent *req);

bc_clip *bc_clip_open(const char *display)
{
	bc_clip *c = calloc(1, sizeof *c);
	int err;
	Display *dpy;
	if (!c)
		return NULL;
	dpy = XOpenDisplay(display);
	if (!dpy) {
		free(c);
		return NULL;
	}
	c->dpy = dpy;
	c->win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 1, 1, 0, 0, 0);
	XSelectInput(dpy, c->win, PropertyChangeMask);
	c->clipboard = XInternAtom(dpy, "CLIPBOARD", False);
	c->utf8 = XInternAtom(dpy, "UTF8_STRING", False);
	c->targets = XInternAtom(dpy, "TARGETS", False);
	c->text = XInternAtom(dpy, "TEXT", False);
	c->plain = XInternAtom(dpy, "text/plain", False);
	c->plain_utf8 = XInternAtom(dpy, "text/plain;charset=utf-8", False);
	if (XFixesQueryExtension(dpy, &c->xfixes_event, &err)) {
		XFixesSelectSelectionInput(dpy, c->win, c->clipboard,
					   XFixesSetSelectionOwnerNotifyMask |
						   XFixesSelectionWindowDestroyNotifyMask |
						   XFixesSelectionClientCloseNotifyMask);
		c->watching = true;
	}
	c->owned = NULL;
	c->last = NULL;
	return c;
}

void bc_clip_close(bc_clip *c)
{
	if (!c)
		return;
	if (c->win)
		XDestroyWindow(c->dpy, c->win);
	if (c->dpy)
		XCloseDisplay(c->dpy);
	free(c->owned);
	free(c->last);
	free(c);
}

void bc_clip_set(bc_clip *c, const char *utf8)
{
	if (!c || !utf8)
		return;
	free(c->owned);
	c->owned = strdup(utf8);
	free(c->last);
	c->last = strdup(utf8);
	XSetSelectionOwner(c->dpy, c->clipboard, c->win, CurrentTime);
	XSetSelectionOwner(c->dpy, XA_PRIMARY, c->win, CurrentTime);
	XSync(c->dpy, False);
}

void bc_clip_pump(bc_clip *c)
{
	XEvent ev;
	if (!c)
		return;
	XFlush(c->dpy);
	while (XPending(c->dpy)) {
		XNextEvent(c->dpy, &ev);
		if (ev.type == SelectionRequest)
			handle_selection_request(c, &ev.xselectionrequest);
	}
}

const char *bc_clip_last(const bc_clip *c)
{
	return c ? c->last : NULL;
}

static char *read_selection(bc_clip *c)
{
	Atom type;
	int fmt;
	unsigned long nitems, after;
	unsigned char *data = NULL;
	XEvent ev;
	int i;
	Window owner = XGetSelectionOwner(c->dpy, c->clipboard);
	if (owner == None || owner == c->win)
		return c->owned ? strdup(c->owned) : NULL;
	XConvertSelection(c->dpy, c->clipboard, c->utf8, c->utf8, c->win, CurrentTime);
	XFlush(c->dpy);
	for (i = 0; i < 50; i++) {
		if (XCheckTypedWindowEvent(c->dpy, c->win, SelectionNotify, &ev)) {
			if (ev.xselection.property == None)
				return NULL;
			if (XGetWindowProperty(c->dpy, c->win, c->utf8, 0, BC_MAX_CLIP / 4, True,
					       AnyPropertyType, &type, &fmt, &nitems, &after,
					       &data) == Success &&
			    data) {
				char *s = strndup((char *)data, nitems);
				XFree(data);
				return s;
			}
			return NULL;
		}
		XFlush(c->dpy);
		{
			struct timespec ts = {0, 10 * 1000 * 1000};
			nanosleep(&ts, NULL);
		}
	}
	return NULL;
}

static void handle_selection_request(bc_clip *c, XSelectionRequestEvent *req)
{
	XEvent resp;
	memset(&resp, 0, sizeof resp);
	resp.xselection.type = SelectionNotify;
	resp.xselection.display = req->display;
	resp.xselection.requestor = req->requestor;
	resp.xselection.selection = req->selection;
	resp.xselection.target = req->target;
	resp.xselection.time = req->time;
	resp.xselection.property = None;
	if (c->owned) {
		if (req->target == c->targets) {
			Atom list[6] = {c->targets, c->utf8, c->plain_utf8, c->plain, c->text,
					XA_STRING};
			XChangeProperty(c->dpy, req->requestor, req->property, XA_ATOM, 32,
					PropModeReplace, (unsigned char *)list, 6);
			resp.xselection.property = req->property;
		} else if (req->target == c->utf8 || req->target == c->text ||
			   req->target == c->plain || req->target == c->plain_utf8 ||
			   req->target == XA_STRING) {
			/* Qt and other toolkits request UTF8_STRING or text/plain;charset=utf-8. */
			Atom type = (req->target == XA_STRING) ? XA_STRING : c->utf8;
			if (req->target == c->plain || req->target == c->plain_utf8 ||
			    req->target == c->text)
				type = req->target;
			XChangeProperty(c->dpy, req->requestor, req->property, type, 8,
					PropModeReplace, (unsigned char *)c->owned,
					(int)strlen(c->owned));
			resp.xselection.property = req->property;
		}
	}
	XSendEvent(c->dpy, req->requestor, False, 0, &resp);
	XFlush(c->dpy);
}

void bc_clip_poll(bc_clip *c, bc_clip_fn cb, void *user)
{
	XEvent ev;
	bool changed = false;
	if (!c)
		return;
	while (XPending(c->dpy)) {
		XNextEvent(c->dpy, &ev);
		if (ev.type == SelectionRequest) {
			handle_selection_request(c, &ev.xselectionrequest);
		} else if (ev.type == SelectionClear) {
			/* keep last text; another client took ownership */
		} else if (c->watching && ev.type == c->xfixes_event + XFixesSelectionNotify) {
			changed = true;
		}
	}
	if (changed && cb) {
		char *s = read_selection(c);
		if (s) {
			if (!c->last || strcmp(c->last, s) != 0) {
				free(c->last);
				c->last = strdup(s);
				cb(s, user);
			}
			free(s);
		}
	}
}
