# Contributing

Bug reports with steps to reproduce, the OS and version, and the output of `saakvm run` help
the most.

## Code

- C99 with the POSIX.1-2008 API in the core. Platform code stays in its backend file behind
  `src/plat.h`. No new dependencies; libraries a backend needs only on some systems are
  loaded at run time, as `src/ei.c` does with libei.
- Match the surrounding style: four spaces, braces on the same line except for functions, short
  names, comments that say why rather than what.
- The build uses `-Wall -Wextra -Werror -pedantic`. Keep it clean with gcc and clang.
- The hot path (capture, frame, seal, send) must not allocate or block.

## Tests

Run `make test` and `make sanitize` before sending a change. Add a test to `tests/` for any change to the wire
format, the transport, the config parser or held-key tracking. Changes to a backend need a
note saying which OS versions you ran it on.

## Commits

One logical change per commit, with a short subject line and a body that explains why.
