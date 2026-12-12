# SPDX-License-Identifier: MIT
PREFIX ?= /usr
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share
SYSCONFDIR ?= /etc
PKG_CONFIG ?= pkg-config
CC ?= cc
CFLAGS ?= -O2
CFLAGS += -Wall -Wextra
LIBS := $(shell $(PKG_CONFIG) --cflags --libs x11 xi libpulse) -lm

all: keyclick

keyclick: keyclick.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(LIBS) $(LDFLAGS)

install: keyclick
	install -Dm755 keyclick $(DESTDIR)$(BINDIR)/keyclick
	install -Dm755 keyclick-toggle $(DESTDIR)$(BINDIR)/keyclick-toggle
	install -Dm644 data/keyclick-toggle.desktop $(DESTDIR)$(DATADIR)/applications/keyclick-toggle.desktop
	install -Dm644 data/keyclick-login.desktop $(DESTDIR)$(DATADIR)/applications/keyclick-login.desktop

# Start keyclick at login for every user by default (XDG autostart). Without this, each user
# turns it on with the "Key click at login" menu entry.
install-autostart:
	install -Dm644 data/keyclick.desktop $(DESTDIR)$(SYSCONFDIR)/xdg/autostart/keyclick.desktop

clean:
	rm -f keyclick

.PHONY: all install install-autostart clean
