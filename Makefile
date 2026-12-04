# Ketch - FTP/SFTP client.
#
#   make                 builds ketch (GTK) and ketch-tui (terminal)
#   make ketch           only the GTK version
#   make ketch-tui       only the terminal version; GTK is not needed
#   make NO_SFTP=1       FTP only, without libssh2
#
# GNU make is required (gmake on the BSDs).
VERSION ?= 0.2.0
CC      ?= cc
CFLAGS  ?= -O2 -g
PREFIX  ?= /usr/local
PKG_CONFIG ?= pkg-config
NCURSES_PKG ?= ncursesw

KETCH_CFLAGS := -std=gnu11 -Wall -Wextra -DKETCH_VERSION='"$(VERSION)"'
CORE_PKGS    := glib-2.0
CORE_SRC     := src/engine.c src/hosts.c src/session.c src/ftp.c

ifndef NO_SFTP
CORE_PKGS    += libssh2
CORE_SRC     += src/sftp.c
KETCH_CFLAGS += -DHAVE_SFTP
endif

GUI_SRC := src/main.c src/connections.c
TUI_SRC := src/tui.c
CORE_OBJ := $(CORE_SRC:.c=.o)
GUI_OBJ  := $(GUI_SRC:.c=.o)
TUI_OBJ  := $(TUI_SRC:.c=.o)

# Recursive (=), so pkg-config only runs for what is being built: building
# ketch-tui must not need GTK, nor ketch need ncurses.
CORE_CFLAGS = $(shell $(PKG_CONFIG) --cflags $(CORE_PKGS))
CORE_LIBS   = $(shell $(PKG_CONFIG) --libs $(CORE_PKGS))
GUI_CFLAGS  = $(shell $(PKG_CONFIG) --cflags gtk+-3.0)
GUI_LIBS    = $(shell $(PKG_CONFIG) --libs gtk+-3.0)
TUI_CFLAGS  = $(shell $(PKG_CONFIG) --cflags $(NCURSES_PKG))
TUI_LIBS    = $(shell $(PKG_CONFIG) --libs $(NCURSES_PKG))

ICON_SIZES := 16 24 32 48 64 128 256
# Absolute, because ~/.local/bin isn't on every PATH. A shell may pass PREFIX
# with its ~ unexpanded.
BINPATH := $(patsubst ~/%,$(HOME)/%,$(PREFIX))/bin/ketch
# On Wayland the desktop finds the icon through its copy of the .desktop file.
REFRESH  = update-desktop-database -q $(PREFIX)/share/applications 2>/dev/null; \
	kbuildsycoca6 2>/dev/null || kbuildsycoca5 2>/dev/null; true

all: ketch ketch-tui

ketch: $(GUI_OBJ) $(CORE_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(GUI_OBJ) $(CORE_OBJ) $(GUI_LIBS) $(CORE_LIBS) $(LDLIBS)

ketch-tui: $(TUI_OBJ) $(CORE_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(TUI_OBJ) $(CORE_OBJ) $(TUI_LIBS) $(CORE_LIBS) $(LDLIBS)

$(CORE_OBJ): %.o: %.c
	$(CC) $(CPPFLAGS) $(KETCH_CFLAGS) $(CORE_CFLAGS) $(CFLAGS) -c -o $@ $<

$(GUI_OBJ): %.o: %.c
	$(CC) $(CPPFLAGS) $(KETCH_CFLAGS) $(GUI_CFLAGS) $(CORE_CFLAGS) $(CFLAGS) -c -o $@ $<

$(TUI_OBJ): %.o: %.c
	$(CC) $(CPPFLAGS) $(KETCH_CFLAGS) $(TUI_CFLAGS) $(CORE_CFLAGS) $(CFLAGS) -c -o $@ $<

$(CORE_OBJ) $(GUI_OBJ) $(TUI_OBJ): src/proto.h
src/engine.o src/main.o src/tui.o: src/engine.h
src/hosts.o src/connections.o src/main.o src/tui.o: src/hosts.h
src/main.o src/connections.o: src/connections.h
src/main.o: src/icon_data.h

proto_test: tests/proto_test.c src/session.o src/ftp.o $(if $(NO_SFTP),,src/sftp.o)
	$(CC) $(CPPFLAGS) $(KETCH_CFLAGS) $(CORE_CFLAGS) $(CFLAGS) -o $@ $^ $(CORE_LIBS)

key_test: tests/key_test.c src/session.o src/ftp.o src/sftp.o
	$(CC) $(CPPFLAGS) $(KETCH_CFLAGS) $(CORE_CFLAGS) $(CFLAGS) -o $@ $^ $(CORE_LIBS)

install: install-gui install-tui

install-gui: ketch
	install -Dm755 ketch $(DESTDIR)$(PREFIX)/bin/ketch
	install -d $(DESTDIR)$(PREFIX)/share/applications
	sed 's|^Exec=.*|Exec=$(BINPATH)|' data/ketch.desktop \
		> $(DESTDIR)$(PREFIX)/share/applications/ketch.desktop
	chmod 644 $(DESTDIR)$(PREFIX)/share/applications/ketch.desktop
	install -Dm644 data/icons/ketch.svg \
		$(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/ketch.svg
	for n in $(ICON_SIZES); do \
		install -Dm644 data/icons/ketch-$$n.png \
			$(DESTDIR)$(PREFIX)/share/icons/hicolor/$${n}x$$n/apps/ketch.png; \
	done
	@if [ -z "$(DESTDIR)" ]; then $(REFRESH); fi

install-tui: ketch-tui
	install -Dm755 ketch-tui $(DESTDIR)$(PREFIX)/bin/ketch-tui

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/ketch $(DESTDIR)$(PREFIX)/bin/ketch-tui
	rm -f $(DESTDIR)$(PREFIX)/share/applications/ketch.desktop
	rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/ketch.svg
	for n in $(ICON_SIZES); do \
		rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/$${n}x$$n/apps/ketch.png; \
	done
	@if [ -z "$(DESTDIR)" ]; then $(REFRESH); fi

clean:
	rm -f ketch ketch-tui proto_test key_test src/*.o

.PHONY: all install install-gui install-tui uninstall clean
