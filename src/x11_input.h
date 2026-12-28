#ifndef BC_X11_INPUT_H
#define BC_X11_INPUT_H

#include <stdbool.h>
#include <X11/Xlib.h>

typedef struct bc_input bc_input;

bc_input *bc_input_open(const char *display, int width, int height);
void bc_input_set_allow_escape(bc_input *in, bool allow);
void bc_input_close(bc_input *in);
void bc_input_move(bc_input *in, int x, int y);
void bc_input_button(bc_input *in, int button, bool down);
void bc_input_scroll(bc_input *in, int dx, int dy);
void bc_input_key(bc_input *in, const char *key, const char *code, bool down);
void bc_input_text(bc_input *in, const char *utf8);
void bc_input_paste(bc_input *in);

#endif
