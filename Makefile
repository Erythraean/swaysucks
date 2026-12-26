.POSIX:
.SUFFIXES: .c .o

CC         ?= cc
PKG_CONFIG ?= pkg-config

WLS_DIR     = ../wlsucks
PKGS        = wayland-server xkbcommon pixman-1 libdrm gbm egl glesv2 libseat libinput libudev xcb freetype2

CFLAGS     ?= -O2 -pipe
WFLAGS      = -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wpedantic \
              -Wno-unused-parameter -I$(WLS_DIR)/include -I$(WLS_DIR)/protocols
PKG_CFLAGS != $(PKG_CONFIG) --cflags $(PKGS)
PKG_LIBS   != $(PKG_CONFIG) --libs $(PKGS)

OBJS = src/main.o

all: sway

sway: $(OBJS) $(WLS_DIR)/libwlsucks.a
	$(CC) $(CFLAGS) $(OBJS) $(WLS_DIR)/libwlsucks.a $(PKG_LIBS) -lm -o $@

.c.o:
	$(CC) $(CFLAGS) $(WFLAGS) $(PKG_CFLAGS) -c $< -o $@

clean:
	rm -f sway $(OBJS)

PREFIX ?= /usr/local

install: sway
	mkdir -p $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share/wayland-sessions $(DESTDIR)/etc/sway
	install -m 755 sway $(DESTDIR)$(PREFIX)/bin/sway
	sed -e 's|@datadir@|$(PREFIX)/share|g' -e 's|@sysconfdir@|/etc|g' config.in > $(DESTDIR)/etc/sway/config
	cp -f sway.desktop $(DESTDIR)$(PREFIX)/share/wayland-sessions/sway.desktop

.PHONY: all clean install
