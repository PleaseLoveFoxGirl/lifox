CC ?= cc
PREFIX ?= /opt/lifox-desktop
DESTDIR ?=
CFLAGS ?= -O2
CPPFLAGS ?=
LDFLAGS ?=
WARNINGS = -Wall -Wextra -Wpedantic -Werror

.PHONY: all check install clean
all: lifox-desktopd

lifox-desktopd: lifox-desktopd.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $(LDFLAGS) -o $@ $<

check: lifox-desktopd
	./lifox-desktopd --check
	python3 -m py_compile desktop-test.py lightdm-test.py supervisor-negative-test.py
	bash -n lifox-xvfb.sh

install: lifox-desktopd
	install -D -m 0755 lifox-desktopd $(DESTDIR)$(PREFIX)/bin/lifox-desktopd
	install -D -m 0755 lifox-desktop $(DESTDIR)$(PREFIX)/bin/lifox-desktop
	install -D -m 0755 lifox-dbus $(DESTDIR)$(PREFIX)/libexec/lifox-dbus
	install -D -m 0755 lifox-xvfb.sh $(DESTDIR)$(PREFIX)/libexec/lifox-xvfb.sh
	install -D -m 0644 lightdm-xvfb.conf $(DESTDIR)$(PREFIX)/share/lifox/lightdm-xvfb.conf

clean:
	rm -f lifox-desktopd
	rm -rf __pycache__
