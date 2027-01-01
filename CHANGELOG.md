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

- The pointer no longer flickers between two screens at their border: to go back over an edge that
  it just came over it has to be pushed on for about 10 pixels (not when it leaves the screen of
  a Wayland portal server), and on macOS and Windows so after a drag that ended there.
- The pointer of a client that is left, and that of a macOS server, waits at the right edge of its
  screen, so that the one in use is the one in sight.
- On a macOS server the pointer came back with a jump and was then dead for a quarter of a second,
  and the jump could send it straight to the client again.
- `saakvm run` started from the shell and from a GUI with the same configuration file both
  drove the input of one machine. A second `run` on one file now exits with "already running".
- Save in a GUI overwrote settings changed from the shell while the window was open. It now
  says so and saves only when pressed again.
- A modifier held on a client that dropped stayed held for the next client the server crossed to.
- A session that broke in the middle of a clipboard spoiled the first clipboard of the next one.
- SIGHUP, as when the terminal closes, ended the core without releasing held keys. It now ends
  like SIGTERM. Closing the console window on Windows waits for the release as well.
- X11 server: holding F8 to come back switched to the client again. The clipboard owner process
  ignored SIGTERM.
- macOS and Windows servers: a mouse button pressed locally before F8 stayed pressed, since its
  release went to nobody. Key releases missed while macOS had the event tap off are made up for.
- Linux kernel input: a keyboard or mouse plugged in while the server runs is now used, and
  unplugging one releases the keys it held.
- Wayland server: Ctrl-C and Stop work while the portal waits for consent, a second monitor
  change during the first is no longer missed, and losing the compositor is reported as a failure.
- X11 GUI: a tray that exited took the GUI with it, and the mouse wheel pressed Start.
- Wayland GUI: closing its window from the title bar could crash. A malformed tray menu event
  from another program on the session bus could too.
- Start from the tray that fails now opens the window, which says why.

- A monitor plugged in or removed, or another resolution, on the server or a client went unseen
  until a restart: the pointer crossed in the middle of a grown screen and could not leave a
  shrunken one. Both sides now look every 2 seconds. A server of 0.1.0 drops a newer client that
  reports a new size once, and the client connects again with it.
- The client that the pointer had left last could replace the server's clipboard at any later
  time. It now has 10 seconds, enough for a text copied there to follow the pointer.
- macOS server: mouse buttons beyond the third and keys that Saakvm does not know, such as some
  function keys, worked on the Mac while the pointer was on a client. They go nowhere now.
- Someone without the key who opened some 300 connections a second kept every new client out. A
  flood from one address, tried up to 4000 a second, no longer keeps out clients at others.
  On macOS, peers that hung up before they were accepted held up the rest too.
- Saving replaced a configuration file that is a symbolic link, as dotfile managers make it, by a
  plain file. The file behind the link is written now, and a link that leads nowhere is an error.
- Wayland server: after a monitor change with the pointer on a client the server took it to be
  there still, and keys held there stayed held. The pointer comes back to the server now.
- Two programs that wrote the configuration file at once, as a GUI and the shell, could leave it
  cut short.
- A client whose server vanished within 2 seconds of the connection, before its first PING, never
  noticed and never reconnected. It now gives up after 5 seconds, as at any later time.
- A client sending a long clipboard to a server that had gone away hung until TCP gave up, and
  ignored Ctrl-C and SIGTERM meanwhile. It now gives up after 10 seconds in which not one
  more record could be sent, and on those signals at once.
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

- Text that a password manager marks as secret stays on its machine. Before, a copied password
  went to every client the pointer entered.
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
