# boxcast — pure C11 dirty-tile remote desktop
CC       ?= gcc
CFLAGS   ?= -std=c11 -O2 -Wall -Wextra -Wshadow
CPPFLAGS += -D_DEFAULT_SOURCE

SRC := \
	src/main.c \
	src/log.c \
	src/util.c \
	src/config.c \
	src/http_server.c \
	src/web_assets.c \
	src/x11_capture.c \
	src/jpeg_encoder.c \
	src/audio.c \
	src/x11_input.c \
	src/x11_clipboard.c \
	src/media.c \
	src/webcam.c \
	src/session.c \
	src/actions.c

OBJ := $(SRC:.c=.o)
HDR := $(wildcard src/*.h)
WEB := $(wildcard web/*)
LIBS := -lssl -lcrypto -lturbojpeg -lpulse -lpulse-simple \
	-lX11 -lXtst -lXfixes -lXdamage -lXext -ljson-c -lpthread -lm

.PHONY: all clean assets test probe

all: boxcast

assets: src/web_assets.c

src/web_assets.c: $(WEB) scripts/embed_web.py
	python3 scripts/embed_web.py

boxcast: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDFLAGS) $(LIBS)

src/%.o: src/%.c $(HDR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

probe: tests/x11_probe

tests/x11_probe: tests/x11_probe.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< -lX11

clean:
	rm -f $(OBJ) boxcast tests/x11_probe tests/x11_paint tests/make_jpeg src/web_assets.c

test: boxcast probe
	./tests/run_integration.sh
