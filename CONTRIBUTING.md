# Contributing

Everyone taking part follows the [code of conduct](CODE_OF_CONDUCT.md).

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

Run `make test` and `make sanitize` before sending a change. Add a test to `tests/` for any
change to the wire format, the transport, the config parser or held-key tracking. Changes to
a backend need a note saying which OS versions you ran it on.

## Changes

Open an issue first for anything larger than a fix, so the design can be agreed before the
work. Then:

1. Fork, and branch from `main`.
2. Make the change with its test, and add a line under Unreleased in `CHANGELOG.md` if users
   will notice it.
3. Open a pull request. CI must pass on Linux and macOS before it is merged. `main` takes
   squash or rebase merges only, so history stays linear.

## Commits

One logical change per commit. The subject is imperative and under about 60 characters,
optionally prefixed with the area (`x11:`, `server:`, `docs:`). The body explains why, with
measurements when the change is about speed or size.

## Releases

Maintainers only. Move the Unreleased entries in `CHANGELOG.md` under the new version and
date, set `SAAKVM_VERSION` in `src/core.c`, merge, then push an annotated tag `vX.Y.Z`. The release
workflow checks the tag against the source, builds the packages and publishes the release.
