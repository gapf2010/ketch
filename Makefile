# Ketch - FTP/SFTP client. Build with `make`, or `make NO_SFTP=1` to drop
# the libssh2 dependency (FTP only).
CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra
PREFIX  ?= /usr/local
PKG_CONFIG ?= pkg-config

PKGS    := gtk+-3.0
SRC     := src/main.c src/connections.c src/session.c src/ftp.c

ifndef NO_SFTP
PKGS    += libssh2
SRC     += src/sftp.c
CFLAGS  += -DHAVE_SFTP
endif

CFLAGS  += $(shell $(PKG_CONFIG) --cflags $(PKGS))
LDLIBS  += $(shell $(PKG_CONFIG) --libs $(PKGS))
OBJ     := $(SRC:.c=.o)
ICON_SIZES := 16 24 32 48 64 128 256
# Absolute, because ~/.local/bin isn't on every PATH. A shell may pass PREFIX
# with its ~ unexpanded.
BINPATH := $(patsubst ~/%,$(HOME)/%,$(PREFIX))/bin/ketch
# On Wayland the desktop finds the icon through its copy of the .desktop file.
REFRESH  = update-desktop-database -q $(PREFIX)/share/applications 2>/dev/null; \
	kbuildsycoca6 2>/dev/null || kbuildsycoca5 2>/dev/null; true

ketch: $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

$(OBJ): src/proto.h
src/main.o src/connections.o: src/connections.h
src/main.o: src/icon_data.h

proto_test: tests/proto_test.c src/session.o src/ftp.o $(if $(NO_SFTP),,src/sftp.o)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

key_test: tests/key_test.c src/session.o src/ftp.o src/sftp.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

install: ketch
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

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/ketch
	rm -f $(DESTDIR)$(PREFIX)/share/applications/ketch.desktop
	rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/ketch.svg
	for n in $(ICON_SIZES); do \
		rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/$${n}x$$n/apps/ketch.png; \
	done
	@if [ -z "$(DESTDIR)" ]; then $(REFRESH); fi

clean:
	rm -f ketch proto_test key_test $(OBJ)

.PHONY: install uninstall clean
