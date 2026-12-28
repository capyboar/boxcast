#ifndef BC_X11_CAPTURE_H
#define BC_X11_CAPTURE_H

#include <stdbool.h>
#include <stdint.h>
#include <X11/Xlib.h>

#define BC_MAX_DIRTY 32

typedef struct bc_capture bc_capture;

typedef struct bc_rect {
	int x;
	int y;
	int w;
	int h;
} bc_rect;

bc_capture *bc_capture_open(const char *display, int req_w, int req_h);
void bc_capture_close(bc_capture *cap);
void bc_capture_wakeup(bc_capture *cap);
/* Block until XDamage, wakeup, or timeout. Returns 1 if dirty/wakeup, 0 on timeout. */
int bc_capture_wait(bc_capture *cap, int timeout_ms);
Display *bc_capture_display(bc_capture *cap);
int bc_capture_width(const bc_capture *cap);
int bc_capture_height(const bc_capture *cap);
int bc_capture_has_damage(const bc_capture *cap);
/* Drain damage events and return coalesced dirty rectangles.
 * force_full returns one rectangle covering the whole capture. */
int bc_capture_take_dirty(bc_capture *cap, bc_rect *out, int max, bool force_full);
/* Copy a packed BGRA rectangle. bgra must hold r->w * r->h * 4 bytes. */
int bc_capture_rect(bc_capture *cap, const bc_rect *r, uint8_t *bgra);
/* Take ONE coherent full-screen snapshot (single XShmGetImage). All tiles of a
 * frame are then sliced from this snapshot so they show the same instant. */
int bc_capture_snapshot(bc_capture *cap);
/* Copy a packed BGRA rectangle out of the latest snapshot. */
int bc_capture_snapshot_rect(bc_capture *cap, const bc_rect *r, uint8_t *bgra);

#endif
