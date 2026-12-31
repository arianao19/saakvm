# Saakvm

Saakvm shares one keyboard and mouse across computers on a network. Push the pointer off
the edge of your screen and it appears on the next machine; type, click, and copy text there,
then push it back. It is one C program that needs only the platform's own input and window
libraries.

- One single-threaded C program per machine. The X11 backend forks a helper only to own the
  clipboard.
- Input goes over TCP with `TCP_NODELAY` as 28-byte encrypted records, one write per event.
- Every network connection is authenticated and encrypted: a shared 32-byte key, an X25519
  handshake and XChaCha20-Poly1305 records ([Monocypher](https://monocypher.org)).
- Backends for Windows (x86, x64, ARM64), macOS (Intel and Apple silicon), Linux on X11,
  Wayland or the console, FreeBSD and OpenBSD. CI runs the unit tests on Ubuntu 24.04,
  macOS 15 (Intel), FreeBSD, Windows x64 (mingw-w64) and Windows 11 on ARM64 (clang, built
  there). Tested by hand on Windows XP SP3, Windows 11 (x64), Mac OS X 10.6.8 and
  macOS 27, FreeBSD 13 and 15, OpenBSD 8.0, and Debian Linux under Xvfb and a headless GNOME
  compositor. Other versions are untested.
- One `name = value` configuration file, read and written by the command line and the GUIs
  through the same code.

## Download

[Releases](https://github.com/arianao19/saakvm/releases) carry Windows and macOS packages
built by CI, with `SHA256SUMS` and build provenance (`gh attestation verify FILE -R
arianao19/saakvm`). They are not code-signed: Windows SmartScreen warns on first start, and on
macOS run `xattr -dr com.apple.quarantine Saakvm.app` once. The macOS package needs macOS 11
or later; on older Macs, and on Linux and the BSDs, build from source.

## Build

The core needs a C99 compiler and `make`. Each platform builds one backend:

| Platform | Command | Needs |
| --- | --- | --- |
| macOS | `make saakvm` | Xcode command line tools |
| macOS app with GUI | `make app` | the same |
| Linux, BSD on X11 | `make x11` | libX11, libXtst, libXext, libXi |
| Linux on Wayland or the console | `make evdev` | nothing at build time |
| Windows (cross) | `make win32 win64 gui-win32 gui-win64` | mingw-w64 |
| Windows on ARM64 (cross) | `make win-arm64 gui-win-arm64` | llvm-mingw |
| Windows on ARM64 (native) | `make win-arm64 gui-win-arm64 ARM64_CC=clang` | MSYS2 CLANGARM64 |

Optional GUIs for Linux and the BSDs: `make saakvm-gui-x11` (libX11) and
`make saakvm-gui-wayland` (libwayland-client 1.20+, libxkbcommon, libdbus-1). Install with
`make install` (`PREFIX` and `DESTDIR` work as usual).

On OpenBSD add `CPPFLAGS=-I/usr/X11R6/include LDFLAGS=-L/usr/X11R6/lib`; on FreeBSD
`CPPFLAGS=-I/usr/local/include LDFLAGS=-L/usr/local/lib`.

Run the tests with `make test`, and `make sanitize` to run them and a fuzzer under
AddressSanitizer and UndefinedBehaviorSanitizer. On macOS also `make test-mac`; on Linux with
libeis-dev, `make test-ei`; with `./saakvm` built, `make test-gui`. End-to-end tests need a
desktop to drive: `tests/e2e/` runs a server and clients on Xvfb (one server with 200 clients in
`e2e-load.sh`), and `tests/wayland/run.sh` runs both directions against a headless GNOME
compositor.

## Use

Make a key and copy the file to every machine over a channel you trust (scp, a USB stick):

```sh
saakvm keygen ~/.config/saakvm/key
```

On the machine with the keyboard and mouse, place two clients, one to the right and one
above, and start the server:

```sh
saakvm config -w -m server -k ~/.config/saakvm/key -s 'laptop 1 0' -s 'tv 0 -1'
saakvm run
```

On each client:

```sh
saakvm config -w -m client -k ~/.config/saakvm/key -c server.lan:24801 -n laptop
saakvm run
```

F8 moves control between the server and the last client. F12 stops the server. Both keys can
be changed with `-t` and `-q`. The GUIs (`Saakvm.app`, `saakvm-gui64.exe`, `saakvm-gui-x11`,
`saakvm-gui-wayland`) edit the same settings, including the screen grid, and start the same
core. Only one `run` uses a configuration file at a time, and a GUI will not save over a change
made from the shell without asking. The Windows and macOS GUIs live in the tray and menu bar;
the X11 GUI docks in an XEmbed tray and the Wayland GUI shows a StatusNotifierItem over D-Bus,
when the desktop has such a tray. Without one, the window is the whole program. See [saakvm(1)](docs/saakvm.1) for every option.

## Permissions

| Platform | What Saakvm needs |
| --- | --- |
| macOS | Accessibility (and Input Monitoring on the server) for the program running Saakvm. |
| Windows | Nothing. To control windows of elevated programs, run the client elevated too. |
| X11 | Nothing. |
| Linux, kernel input | Membership of the `input` group and write access to `/dev/uinput`. |
| Wayland without kernel input | libei, liboeffis and libdbus at run time. The desktop asks once per start (RemoteDesktop portal on clients, InputCapture portal on servers). Tested with headless Mutter 48 and a stand-in portal. |

Clipboard sharing on Wayland uses `wl-copy` and `wl-paste` from wl-clipboard.

## How it works

The server captures local input. While the pointer is on another screen, it swallows input
locally and sends each event as a 12-byte frame: a version byte, a kind, a 16-bit code and two
32-bit values, big-endian. Keys travel as USB HID usages, so every operating system maps them
the same way. Each frame is sealed into a 28-byte record. See [docs/protocol.md](docs/protocol.md).

Clients release every held key and button when the stream stalls for one second, also inside
a record, and drop the session after five. They reconnect on their own. A client that stops
reading is disconnected rather than allowed to block the server.

The core (`core.c`, `config.c`, `net.c`, `wire.c`, `keymap.c`) uses POSIX.1-2008, and on
Windows Winsock and a few Win32 calls. Input and windows are not in POSIX, so each platform's capture and injection live in
one backend file behind `src/plat.h`, and the GUIs are separate programs that run the core.

## Layout

```
src/        the program: core, network, config, platform backends, GUIs
tests/      unit and fixture tests
tools/      key map generator
vendor/     Monocypher and generated Wayland protocol code
dist/       platform packaging (macOS Info.plist)
docs/       manual page, protocol
```

## Limits

- Text clipboard only (UTF-8, up to 256 KB). No file transfer. Text that a password manager marks
  as secret (see [SECURITY.md](SECURITY.md)) is not shared, so it cannot be pasted elsewhere.
- Windows 11 was tested with `saakvm64.exe` from the 0.1.0 release and a macOS 27 peer. As a
  client: pointer crossing, typing, and clipboard from Windows to macOS, by hand. As a server:
  pointer crossing and clipboard both ways, driven by `SendInput` mouse moves instead of a
  physical mouse. The 32-bit and GUI builds, and release of held keys, were not tested there.
- Windows on ARM64 runs the unit tests, including a server and client over loopback, in CI.
  Its backend and GUI were not tried with a real keyboard, mouse or desktop.
- Bad networks are tested only through a proxy in `tests/test-core.c`: 20 to 60 ms of delay,
  64 KB/s for input and 128 KB/s for the clipboard, writes cut at any byte, stalls of 200 ms
  to 2 s as TCP shows a resent segment, a 5-second dead route, and a reset inside a record.
  No real lossy network was tried.
- A clipboard takes 3.5 times its size on the wire, and input sent after it waits behind it:
  the longest text takes about 7 seconds at 128 KB/s.
- Not tested yet: monitors with mixed DPI, the real GNOME consent dialog for the InputCapture
  portal, sleep and wake, and keyboard layouts other than US.
- Wi-Fi adds latency spikes. Measured from the server's input to the client's pointer moving,
  over three rounds of 3000 moves on one home network, a wired client answered in about 1 ms
  (1.3 to 1.8 ms at the 99th percentile), a Wi-Fi client in about 5 ms (33 to 38 ms at the
  99th percentile). Use a cable where that matters.
- On a Wayland server that uses the InputCapture portal, F8 works only while the pointer is
  on a client. Push the pointer across an edge to leave the server.
- Kernel input on Linux cannot see the desktop size. Set `SAAKVM_SCREEN=WIDTHxHEIGHT` when the
  guess from `/sys/class/drm` is wrong. The guess follows a monitor that is plugged in, but not
  a change of resolution.

## License

ISC. See [LICENSE](LICENSE). Monocypher is CC0 or BSD-2-Clause; the generated Wayland
protocol files are MIT. The key table in `src/keymap.c` is generated from Chromium's
`dom_code_data.inc`, BSD-3-Clause ([tools/CHROMIUM-LICENSE](tools/CHROMIUM-LICENSE)).
