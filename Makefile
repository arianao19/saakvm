.POSIX:

# POSIX make defaults CC to c99, whose wrapper on the BSDs rejects -std and -W flags.
CC = cc
CFLAGS = -O2 -std=c99 -Wall -Wextra -Werror -pedantic
INCLUDES = -Isrc -Ivendor
MAC_FRAMEWORKS = -framework ApplicationServices -framework CoreFoundation

CORE = src/core.c src/config.c src/keymap.c src/wire.c src/net.c vendor/monocypher.c
CORE_H = src/config.h src/keymap.h src/plat.h src/wire.h src/net.h vendor/monocypher.h

test: test-wire test-net test-config test-keymap test-core
	./test-wire
	./test-net
	./test-config
	./test-keymap
	./test-core

# Unit tests and the fuzzer under AddressSanitizer and UndefinedBehaviorSanitizer (gcc or clang).
SANITIZE = -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all
sanitize:
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(SANITIZE) $(LDFLAGS) -o san-wire tests/test-wire.c src/wire.c
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(SANITIZE) $(LDFLAGS) -o san-net tests/test-net.c src/net.c src/wire.c vendor/monocypher.c
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(SANITIZE) $(LDFLAGS) -o san-config tests/test-config.c src/config.c
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(SANITIZE) $(LDFLAGS) -o san-fuzz tests/fuzz.c src/config.c src/net.c src/wire.c vendor/monocypher.c
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(SANITIZE) $(LDFLAGS) -o san-keymap tests/test-keymap.c src/keymap.c
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(SANITIZE) $(LDFLAGS) -o san-core tests/test-core.c $(CORE_LIBS)
	./san-wire
	./san-net
	./san-config
	./san-fuzz
	./san-keymap
	./san-core

# Vendored Monocypher against the hashes in vendor/README.
vendor-check:
	cd vendor && if command -v sha256sum >/dev/null; then c=sha256sum; else c='shasum -a 256'; fi; \
	    grep '  monocypher\.[ch]$$' README | $$c -c -

test-config: tests/test-config.c src/config.c src/config.h
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o $@ tests/test-config.c src/config.c

test-wire: tests/test-wire.c src/wire.c src/wire.h
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o $@ tests/test-wire.c src/wire.c

test-keymap: tests/test-keymap.c src/keymap.c src/keymap.h
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o $@ tests/test-keymap.c src/keymap.c

# core.c is #included by the test, which stands in for the platform layer.
CORE_LIBS = src/config.c src/keymap.c src/wire.c src/net.c vendor/monocypher.c
test-core: tests/test-core.c $(CORE) $(CORE_H)
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o $@ tests/test-core.c $(CORE_LIBS) $(LDLIBS)

test-net: tests/test-net.c src/net.c src/wire.c vendor/monocypher.c src/net.h src/wire.h vendor/monocypher.h
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o $@ tests/test-net.c src/net.c src/wire.c vendor/monocypher.c $(LDLIBS)

# Needs libei-dev and libeis-dev: ei.c against a scripted compositor.
test-ei: tests/test-ei.c src/ei.c src/ei.h src/portal.h src/keymap.c src/wire.h src/plat.h
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $$(pkg-config --cflags libeis-1.0) $(LDFLAGS) -o $@ \
	    tests/test-ei.c src/ei.c src/keymap.c \
	    $$(pkg-config --libs libeis-1.0) $$(test "$$(uname)" = Linux && echo -ldl)
	./test-ei

# Needs Xvfb: what a password manager marks stays out of the shared clipboard, on X11 and Wayland.
test-clip: tests/test-clip.c src/x11.c src/evdev.c src/ei.c src/ei.h src/portal.c src/portal.h src/keymap.c src/plat.h
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -DX11 -o $@ tests/test-clip.c src/x11.c src/keymap.c $(X11_LIBS)
	xvfb-run -a ./test-clip
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o $@ tests/test-clip.c src/evdev.c src/ei.c src/portal.c \
	    src/keymap.c $$(test "$$(uname)" = Linux && echo -ldl)
	./test-clip

# What Save in the X11 and Wayland windows does to the config, with the core already built.
test-gui: tests/test-gui.c $(GUI) $(GUI_H)
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o $@ tests/test-gui.c $(GUI) $(LDLIBS)
	./test-gui

# macOS: the built core against key and event fixtures, and mac.c against events never posted.
test-mac: saakvm test-mac-events
	./test-mac-events
	python3 tests/test-mac.py

test-mac-events: tests/test-mac.c src/mac.c src/keymap.c src/keymap.h src/plat.h src/wire.h
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o $@ tests/test-mac.c src/keymap.c $(MAC_FRAMEWORKS)

# ---- macOS ----

mac: saakvm
	@:

saakvm: src/mac.c $(CORE) $(CORE_H)
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o $@ src/mac.c $(CORE) $(MAC_FRAMEWORKS)

saakvm-gui: src/gui-mac.m
	$(CC) $(CPPFLAGS) -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations $(LDFLAGS) -o $@ src/gui-mac.m -framework Cocoa

# One app for every Mac: an Intel slice from the 10.6 SDK (runs on 10.6+) and an arm64
# slice from the installed SDK (11+). Point SDK106 at a MacOSX10.6.sdk.
SDK106 = build/sdk-10.6/MacOSX10.6.sdk

universal: src/mac.c src/gui-mac.m $(CORE) $(CORE_H)
	clang -target x86_64-apple-macosx10.6 -isysroot $(SDK106) $(INCLUDES) $(CFLAGS) -o saakvm-x86_64 src/mac.c $(CORE) $(MAC_FRAMEWORKS)
	clang -target arm64-apple-macosx11 $(INCLUDES) $(CFLAGS) -o saakvm-arm64 src/mac.c $(CORE) $(MAC_FRAMEWORKS)
	clang -target x86_64-apple-macosx10.6 -isysroot $(SDK106) -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations -o saakvm-gui-x86_64 src/gui-mac.m -framework Cocoa
	clang -target arm64-apple-macosx11 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations -o saakvm-gui-arm64 src/gui-mac.m -framework Cocoa
	lipo -create -output saakvm saakvm-x86_64 saakvm-arm64
	lipo -create -output saakvm-gui saakvm-gui-x86_64 saakvm-gui-arm64
	rm -f saakvm-x86_64 saakvm-arm64 saakvm-gui-x86_64 saakvm-gui-arm64

app: saakvm saakvm-gui dist/macos/Info.plist
	rm -rf Saakvm.app
	mkdir -p Saakvm.app/Contents/MacOS
	cp dist/macos/Info.plist Saakvm.app/Contents/
	cp saakvm saakvm-gui Saakvm.app/Contents/MacOS/

# ---- Linux and the BSDs ----

# X11 (Linux, FreeBSD, OpenBSD). Old glibc may also need LDLIBS=-lrt.
# X servers older than XInput 2.0 (2009): make x11 X11_LIBS='-lXtst -lXext -lX11' CPPFLAGS=-DNO_XI2
X11_LIBS = -lXtst -lXext -lXi -lX11

x11: src/x11.c $(CORE) $(CORE_H)
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o saakvm src/x11.c $(CORE) $(X11_LIBS) $(LDLIBS)

# Kernel input (evdev/uinput) for Wayland, X11 or the console, with libei and the
# input portals as the fallback. libei and libdbus are dlopen()ed, never linked;
# glibc before 2.34 keeps dlopen in libdl.
evdev: src/evdev.c src/ei.c src/ei.h src/portal.c src/portal.h $(CORE) $(CORE_H)
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o saakvm src/evdev.c src/ei.c src/portal.c $(CORE) $(LDLIBS) \
	    $$(test "$$(uname)" = Linux && echo -ldl)

# The two windows share gui.c.
GUI = src/gui.c src/config.c
GUI_H = src/gui.h src/config.h

saakvm-gui-x11: src/gui-x11.c $(GUI) $(GUI_H)
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(LDFLAGS) -o $@ src/gui-x11.c $(GUI) -lX11 $(LDLIBS)

# Native Wayland window: needs libwayland-client (1.20+), libxkbcommon and, for the tray
# icon, libdbus-1.
# Old glibc may also need LDLIBS=-lrt (shm_open).
WAYLAND_CFLAGS = `pkg-config --cflags wayland-client xkbcommon dbus-1`
WAYLAND_LIBS = `pkg-config --libs wayland-client xkbcommon dbus-1`
WAYLAND_SRC = vendor/xdg-shell-protocol.c vendor/xdg-decoration-unstable-v1-protocol.c
WAYLAND_H = vendor/xdg-shell-client-protocol.h vendor/xdg-decoration-unstable-v1-client-protocol.h

saakvm-gui-wayland: src/gui-wayland.c src/sni.c src/sni.h $(GUI) $(GUI_H) $(WAYLAND_SRC) $(WAYLAND_H)
	$(CC) $(CPPFLAGS) $(INCLUDES) $(CFLAGS) $(WAYLAND_CFLAGS) $(LDFLAGS) -o $@ src/gui-wayland.c src/sni.c $(GUI) $(WAYLAND_SRC) $(WAYLAND_LIBS) $(LDLIBS)

# The GUI, if built, goes beside the core because it runs the core from its own directory.
PREFIX = /usr/local
MANDIR = $(PREFIX)/share/man

install:
	mkdir -p $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(MANDIR)/man1
	cp saakvm $(DESTDIR)$(PREFIX)/bin/saakvm
	chmod 755 $(DESTDIR)$(PREFIX)/bin/saakvm
	cp docs/saakvm.1 $(DESTDIR)$(MANDIR)/man1/saakvm.1
	chmod 644 $(DESTDIR)$(MANDIR)/man1/saakvm.1
	for g in saakvm-gui-x11 saakvm-gui-wayland; do if [ -f $$g ]; then cp $$g $(DESTDIR)$(PREFIX)/bin/ && chmod 755 $(DESTDIR)$(PREFIX)/bin/$$g; fi; done

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/saakvm $(DESTDIR)$(PREFIX)/bin/saakvm-gui-x11 \
	    $(DESTDIR)$(PREFIX)/bin/saakvm-gui-wayland $(DESTDIR)$(MANDIR)/man1/saakvm.1

# ---- Windows: XP SP3 and later, cross-built with mingw-w64 (msvcrt runtime) ----

WIN_CFLAGS = $(CFLAGS) -D_WIN32_WINNT=0x0501
WIN_LIBS = -lws2_32 -ladvapi32 -luser32

win32: src/win.c $(CORE) $(CORE_H)
	i686-w64-mingw32-gcc $(INCLUDES) $(WIN_CFLAGS) -o saakvm32.exe src/win.c $(CORE) $(WIN_LIBS)

win64: src/win.c $(CORE) $(CORE_H)
	x86_64-w64-mingw32-gcc $(INCLUDES) $(WIN_CFLAGS) -o saakvm64.exe src/win.c $(CORE) $(WIN_LIBS)

# Tray and settings window; each finds its core (saakvm32.exe or saakvm64.exe) beside it.
gui-win32: src/gui-win.c src/config.c src/config.h
	i686-w64-mingw32-gcc $(WIN_CFLAGS) -mwindows -DCORE_EXE='"saakvm32.exe"' -o saakvm-gui32.exe src/gui-win.c src/config.c -lshell32

gui-win64: src/gui-win.c src/config.c src/config.h
	x86_64-w64-mingw32-gcc $(WIN_CFLAGS) -mwindows -DCORE_EXE='"saakvm64.exe"' -o saakvm-gui64.exe src/gui-win.c src/config.c -lshell32

# Windows 10/11 on ARM64 (llvm-mingw): make win-arm64 gui-win-arm64 ARM64_CC=/path/to/aarch64-w64-mingw32-clang
ARM64_CC = aarch64-w64-mingw32-clang

win-arm64: src/win.c $(CORE) $(CORE_H)
	$(ARM64_CC) $(INCLUDES) $(CFLAGS) -D_WIN32_WINNT=0x0A00 -o saakvm-arm64.exe src/win.c $(CORE) $(WIN_LIBS)

gui-win-arm64: src/gui-win.c src/config.c src/config.h
	$(ARM64_CC) $(CFLAGS) -D_WIN32_WINNT=0x0A00 -mwindows -DCORE_EXE='"saakvm-arm64.exe"' -o saakvm-gui-arm64.exe src/gui-win.c src/config.c -lshell32

clean:
	rm -f test-wire test-net test-config test-keymap test-core test-ei test-clip test-gui test-mac-events san-wire san-net san-config san-fuzz san-keymap san-core saakvm saakvm-gui saakvm-gui-x11 saakvm-gui-wayland \
	    saakvm32.exe saakvm64.exe saakvm-gui32.exe saakvm-gui64.exe saakvm-arm64.exe saakvm-gui-arm64.exe
	rm -rf Saakvm.app
