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

# Start keyclick in every desktop session (XDG autostart).
install-autostart:
	install -Dm644 data/keyclick.desktop $(DESTDIR)$(SYSCONFDIR)/xdg/autostart/keyclick.desktop

clean:
	rm -f keyclick

.PHONY: all install install-autostart clean
