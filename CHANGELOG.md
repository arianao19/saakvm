# Changelog

Notable changes to Saakvm. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/)
and versions follow [Semantic Versioning](https://semver.org/). Before 1.0 the wire protocol and
the configuration file may change between minor versions; such changes are listed here.

## [Unreleased]

### Added

- The X11 GUI docks an icon in the system tray when one is running (the XEmbed protocol).
  Left click shows or hides the window, right click opens Start/Stop, Settings and Quit, and
  closing the window leaves it in the tray, as on Windows.
- The Wayland GUI shows the same icon and menu as a StatusNotifierItem over D-Bus, the tray
  protocol of KDE, waybar and GNOME's AppIndicator extension. Tested on KDE Plasma 6.6, GNOME 50
  with AppIndicator 66 and waybar 0.12. On GNOME a left click opens the menu as well. Building it
  now needs libdbus-1.

### Fixed

- `saakvm run` started from the shell and from a GUI with the same configuration file both
  drove the input of one machine. A second `run` on one file now exits with "already running".
- Save in a GUI overwrote settings changed from the shell while the window was open. It now
  says so and saves only when pressed again.

- A client whose stream stalls inside a record, as when TCP resends a lost segment, releases
  held keys after 1 second and keeps the session for 5, as for any other silence. It used to
  drop the session after 1 second.
- On links slower than about 180 KB/s the server dropped a client as silent while the client
  received a long clipboard, and sent the text again after each reconnect. The client now sends
  a PING each second while frames arrive.
- A server whose socket to a client was full dropped that client at its next record, though
  the client was reading. Windows fills the socket in one send of a whole clipboard, so a
  Windows server dropped any client on a slow link after sending it a long text. The record
  now waits in the queue.

### Changed

- On Windows 8 and later a client sees a closed server port at once, not after the 2 seconds
  Windows spends sending its SYN again after a reset. Older Windows keeps the 2 seconds.

## [0.1.0] - 2026-12-17

First public release.

### Added

- Server and client modes: the server's keyboard and mouse move to a client when the pointer
  crosses a screen edge, or with F8. Clients are placed on a grid around the server.
- Text clipboard in both directions, UTF-8 up to 256 KB.
- Authenticated and encrypted transport: shared 32-byte key, X25519 handshake,
  XChaCha20-Poly1305 records.
- Held keys and buttons are released when the pointer leaves a client, when the server goes
  silent for 1 second, or when the connection ends.
- Backends for Windows, macOS, Linux (X11, Wayland through libei and the portals, console
  through evdev and uinput), FreeBSD and OpenBSD.
- GUIs for Windows (Win32), macOS (Cocoa), X11 and Wayland.
- `saakvm config` to print or write the configuration, `saakvm keygen` to create a key,
  `saakvm version`.
- Pipe modes `send`, `receive` and `trace` for use over SSH (unencrypted, not on Windows).

[Unreleased]: https://github.com/arianao19/saakvm/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/arianao19/saakvm/releases/tag/v0.1.0
