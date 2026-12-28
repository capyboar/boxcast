#include "x11_capture.h"
#include "log.h"
#include "util.h"

#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <sys/ipc.h>
#include <sys/shm.h>

#define BC_RAW_DIRTY 128

struct bc_capture {
	Display *dpy;
	Window root;
	int width;
	int height;
	int screen;
	XImage *image;
	XShmSegmentInfo shm;
	bool use_shm;
	int shm_w;
	int shm_h;
	Damage damage;
	int damage_event;
	int damage_error;
	int fixes_event;
	int fixes_error;
	int have_fixes;
	XserverRegion parts;
	bc_rect raw[BC_RAW_DIRTY];
	int raw_n;
	bool dirty;
	int wake[2];
	/* Full-screen snapshot used for coherent per-frame capture. */
	XImage *snap;
	XShmSegmentInfo snap_shm;
	bool snap_shm_ok;
	bool snap_valid;
};

static bool attach_snapshot(bc_capture *cap);
static void destroy_snapshot(bc_capture *cap);

static int shm_error;
static int (*prev_xerr)(Display *, XErrorEvent *);

static int shm_xerr(Display *d, XErrorEvent *e)
{
	(void)d;
	shm_error = 1;
	(void)e;
	return 0;
}

static int imin(int a, int b)
{
	return a < b ? a : b;
}

static int imax(int a, int b)
{
	return a > b ? a : b;
}

static void clip_rect(const bc_capture *cap, bc_rect *r)
{
	int x2, y2;
	if (r->x < 0) {
		r->w += r->x;
		r->x = 0;
	}
	if (r->y < 0) {
		r->h += r->y;
		r->y = 0;
	}
	if (r->x > cap->width)
		r->x = cap->width;
	if (r->y > cap->height)
		r->y = cap->height;
	x2 = imin(cap->width, r->x + r->w);
	y2 = imin(cap->height, r->y + r->h);
	r->w = x2 - r->x;
	r->h = y2 - r->y;
	if (r->w < 0)
		r->w = 0;
	if (r->h < 0)
		r->h = 0;
}

static bool rects_near(const bc_rect *a, const bc_rect *b, int gap)
{
	if (a->x + a->w + gap < b->x || b->x + b->w + gap < a->x)
		return false;
	if (a->y + a->h + gap < b->y || b->y + b->h + gap < a->y)
		return false;
	return true;
}

static void rect_union(bc_rect *a, const bc_rect *b)
{
	int x2 = imax(a->x + a->w, b->x + b->w);
	int y2 = imax(a->y + a->h, b->y + b->h);
	a->x = imin(a->x, b->x);
	a->y = imin(a->y, b->y);
	a->w = x2 - a->x;
	a->h = y2 - a->y;
}

static void add_raw(bc_capture *cap, bc_rect r)
{
	clip_rect(cap, &r);
	if (r.w <= 0 || r.h <= 0)
		return;
	if (cap->raw_n < BC_RAW_DIRTY)
		cap->raw[cap->raw_n++] = r;
	else
		rect_union(&cap->raw[0], &r);
	cap->dirty = true;
}

static void destroy_shm_image(bc_capture *cap)
{
	if (cap->use_shm && cap->image) {
		XShmDetach(cap->dpy, &cap->shm);
		XDestroyImage(cap->image);
		if (cap->shm.shmaddr && cap->shm.shmaddr != (char *)-1)
			shmdt(cap->shm.shmaddr);
		cap->image = NULL;
		cap->use_shm = false;
	} else if (cap->image) {
		XDestroyImage(cap->image);
		cap->image = NULL;
	}
	cap->shm_w = 0;
	cap->shm_h = 0;
}

static bool attach_shm_image(bc_capture *cap, int w, int h)
{
	int major, minor;
	Bool pixmaps;
	if (!XShmQueryVersion(cap->dpy, &major, &minor, &pixmaps))
		return false;
	cap->image = XShmCreateImage(cap->dpy, DefaultVisual(cap->dpy, cap->screen),
				     (unsigned)DefaultDepth(cap->dpy, cap->screen), ZPixmap,
				     NULL, &cap->shm, (unsigned)w, (unsigned)h);
	if (!cap->image)
		return false;
	cap->shm.shmid = shmget(IPC_PRIVATE,
				(size_t)cap->image->bytes_per_line * (size_t)cap->image->height,
				IPC_CREAT | 0777);
	if (cap->shm.shmid < 0) {
		XDestroyImage(cap->image);
		cap->image = NULL;
		return false;
	}
	cap->shm.shmaddr = cap->image->data = shmat(cap->shm.shmid, NULL, 0);
	cap->shm.readOnly = False;
	shm_error = 0;
	prev_xerr = XSetErrorHandler(shm_xerr);
	XShmAttach(cap->dpy, &cap->shm);
	XSync(cap->dpy, False);
	XSetErrorHandler(prev_xerr);
	shmctl(cap->shm.shmid, IPC_RMID, NULL);
	if (shm_error || cap->shm.shmaddr == (char *)-1) {
		if (cap->shm.shmaddr && cap->shm.shmaddr != (char *)-1)
			shmdt(cap->shm.shmaddr);
		XDestroyImage(cap->image);
		cap->image = NULL;
		return false;
	}
	cap->use_shm = true;
	cap->shm_w = w;
	cap->shm_h = h;
	return true;
}

static bool ensure_shm(bc_capture *cap, int w, int h)
{
	if (cap->use_shm && cap->image && cap->shm_w == w && cap->shm_h == h)
		return true;
	destroy_shm_image(cap);
	return attach_shm_image(cap, w, h);
}

static void drain_events(bc_capture *cap)
{
	XEvent ev;
	while (XPending(cap->dpy)) {
		XNextEvent(cap->dpy, &ev);
		if (cap->damage && ev.type == cap->damage_event + XDamageNotify) {
			XDamageNotifyEvent *dev = (XDamageNotifyEvent *)&ev;
			if (dev->damage != cap->damage)
				continue;
			/* NonEmpty reports once until the region is subtracted. */
			cap->dirty = true;
			if (!cap->have_fixes) {
				bc_rect r;
				r.x = dev->area.x;
				r.y = dev->area.y;
				r.w = dev->area.width;
				r.h = dev->area.height;
				add_raw(cap, r);
			}
		}
	}
	if (cap->wake[0] >= 0) {
		char tmp[32];
		while (read(cap->wake[0], tmp, sizeof tmp) > 0) {
		}
	}
}

bc_capture *bc_capture_open(const char *display, int req_w, int req_h)
{
	bc_capture *cap = calloc(1, sizeof *cap);
	XWindowAttributes attr;
	if (!cap)
		return NULL;
	cap->wake[0] = cap->wake[1] = -1;
	cap->dpy = XOpenDisplay(display);
	if (!cap->dpy) {
		bc_log_error("cannot open X display %s", display ? display : "(null)");
		free(cap);
		return NULL;
	}
	cap->screen = DefaultScreen(cap->dpy);
	cap->root = RootWindow(cap->dpy, cap->screen);
	XGetWindowAttributes(cap->dpy, cap->root, &attr);
	cap->width = req_w > 0 ? req_w : attr.width;
	cap->height = req_h > 0 ? req_h : attr.height;
	if (cap->width > attr.width)
		cap->width = attr.width;
	if (cap->height > attr.height)
		cap->height = attr.height;

	if (!attach_shm_image(cap, 256, 256))
		bc_log_warn("XShm unavailable, falling back to XGetImage");
	cap->snap_shm_ok = attach_snapshot(cap);
	if (!cap->snap_shm_ok)
		bc_log_warn("XShm snapshot unavailable, snapshots use XGetImage");

	if (XFixesQueryExtension(cap->dpy, &cap->fixes_event, &cap->fixes_error)) {
		int major = 0, minor = 0;
		if (XFixesQueryVersion(cap->dpy, &major, &minor) && major >= 2)
			cap->have_fixes = 1;
	}
	if (XDamageQueryExtension(cap->dpy, &cap->damage_event, &cap->damage_error)) {
		/* NonEmpty wakes once per damage burst; XFixes then returns the rectangles. */
		cap->damage = XDamageCreate(cap->dpy, cap->root, XDamageReportNonEmpty);
		if (cap->damage && cap->have_fixes) {
			cap->parts = XFixesCreateRegion(cap->dpy, NULL, 0);
			if (!cap->parts)
				cap->have_fixes = 0;
			XDamageSubtract(cap->dpy, cap->damage, None, None);
		} else if (cap->damage) {
			XDamageSubtract(cap->dpy, cap->damage, None, None);
		}
	} else {
		bc_log_warn("XDamage unavailable, falling back to periodic capture");
	}
	cap->dirty = true;
	if (pipe(cap->wake) == 0) {
		bc_set_nonblock(cap->wake[0]);
		bc_set_nonblock(cap->wake[1]);
	}
	bc_log_info("capture %dx%d on %s (%s, dirty tiles)", cap->width, cap->height, display,
		    cap->use_shm ? "XShm" : "XGetImage");
	return cap;
}

void bc_capture_close(bc_capture *cap)
{
	if (!cap)
		return;
	if (cap->parts)
		XFixesDestroyRegion(cap->dpy, cap->parts);
	if (cap->damage)
		XDamageDestroy(cap->dpy, cap->damage);
	destroy_shm_image(cap);
	destroy_snapshot(cap);
	if (cap->wake[0] >= 0)
		close(cap->wake[0]);
	if (cap->wake[1] >= 0)
		close(cap->wake[1]);
	if (cap->dpy)
		XCloseDisplay(cap->dpy);
	free(cap);
}

void bc_capture_wakeup(bc_capture *cap)
{
	char b = 1;
	if (cap && cap->wake[1] >= 0) {
		ssize_t n = write(cap->wake[1], &b, 1);
		(void)n;
	}
}

int bc_capture_wait(bc_capture *cap, int timeout_ms)
{
	struct pollfd pfds[2];
	int n = 0;
	int rc;
	if (!cap)
		return -1;
	drain_events(cap);
	if (cap->dirty)
		return 1;
	pfds[n].fd = ConnectionNumber(cap->dpy);
	pfds[n].events = POLLIN;
	pfds[n].revents = 0;
	n++;
	if (cap->wake[0] >= 0) {
		pfds[n].fd = cap->wake[0];
		pfds[n].events = POLLIN;
		pfds[n].revents = 0;
		n++;
	}
	rc = poll(pfds, (nfds_t)n, timeout_ms);
	if (rc < 0)
		return -1;
	drain_events(cap);
	return cap->dirty ? 1 : 0;
}

Display *bc_capture_display(bc_capture *cap)
{
	return cap ? cap->dpy : NULL;
}

int bc_capture_width(const bc_capture *cap)
{
	return cap ? cap->width : 0;
}

int bc_capture_height(const bc_capture *cap)
{
	return cap ? cap->height : 0;
}

int bc_capture_has_damage(const bc_capture *cap)
{
	return cap && cap->damage;
}

int bc_capture_take_dirty(bc_capture *cap, bc_rect *out, int max, bool force_full)
{
	bc_rect merged[BC_RAW_DIRTY];
	int n = 0;
	int i, j;
	int dirty_area = 0;
	if (!cap || !out || max <= 0)
		return -1;
	drain_events(cap);
	if (force_full || !cap->damage) {
		out[0].x = 0;
		out[0].y = 0;
		out[0].w = cap->width;
		out[0].h = cap->height;
		cap->raw_n = 0;
		cap->dirty = false;
		if (cap->damage)
			XDamageSubtract(cap->dpy, cap->damage, None, None);
		return 1;
	}
	if (cap->have_fixes && cap->parts) {
		XRectangle *rects;
		int nrects = 0;
		if (!cap->dirty)
			return 0;
		XDamageSubtract(cap->dpy, cap->damage, None, cap->parts);
		rects = XFixesFetchRegion(cap->dpy, cap->parts, &nrects);
		cap->raw_n = 0;
		if (!rects || nrects <= 0) {
			if (rects)
				XFree(rects);
			cap->dirty = false;
			return 0;
		}
		for (i = 0; i < nrects; i++) {
			bc_rect r;
			r.x = rects[i].x;
			r.y = rects[i].y;
			r.w = rects[i].width;
			r.h = rects[i].height;
			add_raw(cap, r);
		}
		XFree(rects);
	}
	if (cap->raw_n <= 0) {
		cap->dirty = false;
		if (cap->damage && !cap->have_fixes)
			XDamageSubtract(cap->dpy, cap->damage, None, None);
		return 0;
	}
	if (cap->damage && !cap->have_fixes)
		XDamageSubtract(cap->dpy, cap->damage, None, None);

	for (i = 0; i < cap->raw_n; i++) {
		bc_rect r = cap->raw[i];
		bool placed = false;
		clip_rect(cap, &r);
		if (r.w <= 0 || r.h <= 0)
			continue;
		for (j = 0; j < n; j++) {
			if (rects_near(&merged[j], &r, 12)) {
				rect_union(&merged[j], &r);
				placed = true;
				break;
			}
		}
		if (!placed && n < BC_RAW_DIRTY)
			merged[n++] = r;
	}
	/* Second pass: unions created by the first pass may now touch. */
	for (i = 0; i < n; i++) {
		for (j = i + 1; j < n;) {
			if (rects_near(&merged[i], &merged[j], 12)) {
				rect_union(&merged[i], &merged[j]);
				merged[j] = merged[n - 1];
				n--;
			} else {
				j++;
			}
		}
	}
	for (i = 0; i < n; i++)
		dirty_area += merged[i].w * merged[i].h;
	cap->raw_n = 0;
	cap->dirty = false;

	if (n <= 0)
		return 0;
	if (n > max || dirty_area * 5 >= cap->width * cap->height * 2) {
		out[0] = merged[0];
		for (i = 1; i < n; i++)
			rect_union(&out[0], &merged[i]);
		return 1;
	}
	for (i = 0; i < n; i++)
		out[i] = merged[i];
	return n;
}


static bool attach_snapshot(bc_capture *cap)
{
	int major, minor;
	Bool pixmaps;
	if (!XShmQueryVersion(cap->dpy, &major, &minor, &pixmaps))
		return false;
	cap->snap = XShmCreateImage(cap->dpy, DefaultVisual(cap->dpy, cap->screen),
				    (unsigned)DefaultDepth(cap->dpy, cap->screen), ZPixmap,
				    NULL, &cap->snap_shm, (unsigned)cap->width, (unsigned)cap->height);
	if (!cap->snap)
		return false;
	cap->snap_shm.shmid = shmget(IPC_PRIVATE,
					    (size_t)cap->snap->bytes_per_line * (size_t)cap->snap->height,
					    IPC_CREAT | 0777);
	if (cap->snap_shm.shmid < 0) {
		XDestroyImage(cap->snap);
		cap->snap = NULL;
		return false;
	}
	cap->snap_shm.shmaddr = cap->snap->data = shmat(cap->snap_shm.shmid, NULL, 0);
	cap->snap_shm.readOnly = False;
	shm_error = 0;
	prev_xerr = XSetErrorHandler(shm_xerr);
	XShmAttach(cap->dpy, &cap->snap_shm);
	XSync(cap->dpy, False);
	XSetErrorHandler(prev_xerr);
	shmctl(cap->snap_shm.shmid, IPC_RMID, NULL);
	if (shm_error || cap->snap_shm.shmaddr == (char *)-1) {
		if (cap->snap_shm.shmaddr && cap->snap_shm.shmaddr != (char *)-1)
			shmdt(cap->snap_shm.shmaddr);
		XDestroyImage(cap->snap);
		cap->snap = NULL;
		return false;
	}
	return true;
}

static void destroy_snapshot(bc_capture *cap)
{
	if (!cap->snap)
		return;
	if (cap->snap_shm_ok) {
		XShmDetach(cap->dpy, &cap->snap_shm);
		XDestroyImage(cap->snap);
		if (cap->snap_shm.shmaddr && cap->snap_shm.shmaddr != (char *)-1)
			shmdt(cap->snap_shm.shmaddr);
	} else {
		XDestroyImage(cap->snap);
	}
	cap->snap = NULL;
	cap->snap_valid = false;
}

static void copy_image_rect(XImage *img, int src_x, int src_y, int w, int h, uint8_t *bgra)
{
	int y, x;
	int bpp = img->bits_per_pixel;
	for (y = 0; y < h; y++) {
		uint8_t *dst = bgra + (size_t)y * (size_t)w * 4;
		if (bpp == 32 && img->bytes_per_line >= (src_x + w) * 4) {
			memcpy(dst, img->data + (src_y + y) * img->bytes_per_line + src_x * 4,
			       (size_t)w * 4);
		} else {
			for (x = 0; x < w; x++) {
				unsigned long p = XGetPixel(img, src_x + x, src_y + y);
				dst[x * 4 + 0] = (uint8_t)(p & 0xff);
				dst[x * 4 + 1] = (uint8_t)((p >> 8) & 0xff);
				dst[x * 4 + 2] = (uint8_t)((p >> 16) & 0xff);
				dst[x * 4 + 3] = 0xff;
			}
		}
	}
}

int bc_capture_rect(bc_capture *cap, const bc_rect *rin, uint8_t *bgra)
{
	bc_rect r;
	if (!cap || !rin || !bgra)
		return -1;
	r = *rin;
	clip_rect(cap, &r);
	if (r.w <= 0 || r.h <= 0)
		return -1;

	/* Keep one 256x256 SHM image so tile size changes do not reattach SHM. */
	if (r.w == 256 && r.h == 256 && ensure_shm(cap, 256, 256)) {
		if (!XShmGetImage(cap->dpy, cap->root, cap->image, r.x, r.y, AllPlanes))
			return -1;
		copy_image_rect(cap->image, 0, 0, r.w, r.h, bgra);
		return 0;
	}

	{
		XImage *img = XGetImage(cap->dpy, cap->root, r.x, r.y, (unsigned)r.w,
					(unsigned)r.h, AllPlanes, ZPixmap);
		if (!img)
			return -1;
		copy_image_rect(img, 0, 0, r.w, r.h, bgra);
		XDestroyImage(img);
	}
	return 0;
}

int bc_capture_snapshot(bc_capture *cap)
{
	if (!cap)
		return -1;
	cap->snap_valid = false;
	if (cap->snap_shm_ok && cap->snap) {
		if (!XShmGetImage(cap->dpy, cap->root, cap->snap, 0, 0, AllPlanes))
			return -1;
		cap->snap_valid = true;
		return 0;
	}
	if (cap->snap)
		XDestroyImage(cap->snap);
	cap->snap = XGetImage(cap->dpy, cap->root, 0, 0, (unsigned)cap->width,
			      (unsigned)cap->height, AllPlanes, ZPixmap);
	if (!cap->snap)
		return -1;
	cap->snap_valid = true;
	return 0;
}

int bc_capture_snapshot_rect(bc_capture *cap, const bc_rect *rin, uint8_t *bgra)
{
	bc_rect r;
	if (!cap || !rin || !bgra || !cap->snap_valid || !cap->snap)
		return -1;
	r = *rin;
	clip_rect(cap, &r);
	if (r.w <= 0 || r.h <= 0)
		return -1;
	copy_image_rect(cap->snap, r.x, r.y, r.w, r.h, bgra);
	return 0;
}
