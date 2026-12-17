# Saakvm

Saakvm shares one keyboard and mouse across computers on a network. Push the pointer off
the edge of your screen and it appears on the next machine; type, click, and copy text there,
then push it back. It covers the core of what Synergy, Barrier, Input Leap and Deskflow do,
in one small C program that needs only the platform's own input and window libraries.

- **Small.** One process, one thread. About 130 KB stripped on Linux. A server with 200 clients
  uses about 3 MB of memory.
- **Fast.** Input crosses the network as 28-byte encrypted records, one write each, with
  `TCP_NODELAY`.
- **Encrypted and authenticated.** A shared 32-byte key, an X25519 handshake, and
  XChaCha20-Poly1305 records ([Monocypher](https://monocypher.org)). There is no unauthenticated
  mode.
- **Portable.** Windows XP to 11 (x86, x64; ARM64 builds but is untested), Mac OS X 10.6 to current macOS (Intel and
  Apple silicon), Linux on X11, Wayland or the console, FreeBSD and OpenBSD.
- **Many screens.** One server and up to 1024 clients, placed on a grid around the server.
- **Plain configuration.** One `name = value` file. The command line and the GUIs read and
  write the same file through the same code.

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

Optional GUIs for Linux and the BSDs: `make saakvm-gui-x11` (libX11) and
`make saakvm-gui-wayland` (libwayland-client 1.20+, libxkbcommon). Install with
`make install` (`PREFIX` and `DESTDIR` work as usual).

On OpenBSD add `CPPFLAGS=-I/usr/X11R6/include LDFLAGS=-L/usr/X11R6/lib`; on FreeBSD
`CPPFLAGS=-I/usr/local/include LDFLAGS=-L/usr/local/lib`.

Run the tests with `make test`. On macOS also `make test-mac`; on Linux with libeis-dev,
`make test-ei`. End-to-end tests need a desktop to drive: `tests/e2e/` runs a server and
clients on Xvfb (one server with 200 clients in `e2e-load.sh`), and `tests/wayland/run.sh`
runs both directions against a headless GNOME compositor.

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
core. See [saakvm(1)](docs/saakvm.1) for every option.

## Permissions

| Platform | What Saakvm needs |
| --- | --- |
| macOS | Accessibility (and Input Monitoring on the server) for the program running Saakvm. |
| Windows | Nothing. To control windows of elevated programs, run the client elevated too. |
| X11 | Nothing. |
| Linux, kernel input | Membership of the `input` group and write access to `/dev/uinput`. |
| Wayland without kernel input | libei, liboeffis and libdbus at run time. The desktop asks once per start (RemoteDesktop portal on clients, InputCapture portal on servers). Tested with GNOME 48. |

Clipboard sharing on Wayland uses `wl-copy` and `wl-paste` from wl-clipboard.

## How it works

The server captures local input. While the pointer is on another screen, it swallows input
locally and sends each event as a 12-byte frame: a version byte, a kind, a 16-bit code and two
32-bit values, big-endian. Keys travel as USB HID usages, so every operating system maps them
the same way. Each frame is sealed into a 28-byte record. See [docs/protocol.md](docs/protocol.md).

Clients release every held key and button when the stream stalls for one second, and drop the
session after five. They reconnect on their own. A client that stops reading is disconnected
rather than allowed to block the server.

The core (`core.c`, `config.c`, `net.c`, `wire.c`, `keymap.c`) uses only POSIX.1-2008 and
Winsock. Input and windows are not in POSIX, so each platform's capture and injection live in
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

- Text clipboard only (UTF-8, up to 256 KB). No file transfer.
- Not tested yet: Windows on ARM64, monitors with mixed DPI, and the real GNOME consent
  dialog for the InputCapture portal (the tests use a stand-in portal).
- On a Wayland server that uses the InputCapture portal, F8 works only while the pointer is
  on a client. Push the pointer across an edge to leave the server.
- Kernel input on Linux cannot see the desktop size. Set `SAAKVM_SCREEN=WIDTHxHEIGHT` when the
  guess from `/sys/class/drm` is wrong.

## License

ISC. See [LICENSE](LICENSE). Monocypher is CC0 or BSD-2-Clause; the generated Wayland
protocol files are MIT. The key table in `src/keymap.c` is generated from Chromium's
`dom_code_data.inc`, BSD-3-Clause ([tools/CHROMIUM-LICENSE](tools/CHROMIUM-LICENSE)).
