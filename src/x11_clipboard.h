#ifndef BC_X11_CLIPBOARD_H
#define BC_X11_CLIPBOARD_H

#include <stdbool.h>
#include <X11/Xlib.h>

typedef struct bc_clip bc_clip;
typedef void (*bc_clip_fn)(const char *utf8, void *user);

bc_clip *bc_clip_open(const char *display);
void bc_clip_close(bc_clip *c);
void bc_clip_set(bc_clip *c, const char *utf8);
void bc_clip_pump(bc_clip *c);
void bc_clip_poll(bc_clip *c, bc_clip_fn cb, void *user);
const char *bc_clip_last(const bc_clip *c);

#endif
