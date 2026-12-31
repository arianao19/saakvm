# Security

Saakvm carries keystrokes, so a flaw in it can leak passwords or let someone type on your
machines.

## Reporting

Use GitHub's private vulnerability reporting ("Report a vulnerability" under the Security tab).
Please do not open a public issue for a security problem. Expect a first answer within a week.

## What Saakvm protects

- Only peers that hold the shared key can connect. Without it a peer gets no further than the
  handshake, which ends after 2 seconds. Peers in it share 32 places, and the address that holds
  the most gives one up to an address that holds fewer. In tests with 4000 connections a second
  from one address, for 30 seconds, clients at another connected within 2 seconds.
- Every record is encrypted and authenticated (XChaCha20-Poly1305) with a key fresh to the
  session (X25519). A recorded session cannot be decrypted later even with the shared key.
- Records carry an implicit counter, so replayed, reordered, dropped or reflected records end
  the session.
- The key file must be a regular file owned by the user, with no access for group or others
  (on Windows: an ACL that admits only the user, SYSTEM and Administrators). Saakvm refuses it
  otherwise.

## What it does not protect

- Anyone with the key file can act as a server and type on every client. Keep it as you would
  keep an SSH private key.
- A flood of connections can keep a client from connecting while it lasts, if it comes from the
  client's own address, from many addresses (one host can have many in IPv6), or so fast that
  the system's own queue is full. Clients that are connected stay.
- The traffic's timing and volume are visible on the network.
- A client accepts all input, and text for its clipboard, from its server.
- The clipboard is shared: the text copied last goes to each client the pointer enters, unless it
  carries a mark that password managers set: `org.nspasteboard.ConcealedType` or `TransientType`
  on macOS, `ExcludeClipboardContentFromMonitorProcessing`, `Clipboard Viewer Ignore` or
  `CanUploadToCloudClipboard` 0 on Windows, `x-kde-passwordManagerHint` `secret` on X11 and
  Wayland. A password copied without one is text like any other.
- A client can replace the server's clipboard while the pointer is on it and for 10 seconds
  after, or until a text begun by then is through, at 4 KB/s or faster. Any client that connects
  with the key and takes a name from the layout gets that place.
- `saakvm send`, `receive` and `trace` move bare frames over a pipe with no encryption. Use
  them only through a channel that protects itself, such as SSH.

Cryptography comes from Monocypher 4 (vendored in `vendor/`, checked against the release
checksum). Cure53 audited an earlier Monocypher version in 2020. Saakvm adds no primitives of
its own.
