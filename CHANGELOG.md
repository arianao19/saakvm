# Changelog

Notable changes to Saakvm. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/)
and versions follow [Semantic Versioning](https://semver.org/). Before 1.0 the wire protocol and
the configuration file may change between minor versions; such changes are listed here.

## [Unreleased]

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
