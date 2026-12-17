# For agents working in this repository

What goes on a phone is built one way, and checked before it is used. These rules are guidance; `tools/build-image`,
`tools/check-build`, the installer and `tools/check-private.py` are what enforce them.

## Images

- Build what goes on a phone only with `tools/build-image BOARD`. It builds the firmware, loader, kernel, small image,
  payload, `boot_a` and system image from committed trees and the inputs named in `~/.config/hakios/inputs/BOARD`,
  into `~/ncommon/images/<commit>-<package commit>/` with `build.json`. Commit first: it refuses uncommitted changes.
- Never copy, repack or hand-edit an image, a small image (ramdisk), a payload or a command line, and never make one
  from an earlier one. A change goes into the code or the board's `board.dts`, then into a new build.
- A part of the system that the phone needs as a phone is always built in. It has no switch, and it goes on
  `darwin/image-contents`, which `tools/check-build` checks. Switches are for diagnosis only
  (`tools/build-image BOARD --diagnostic NAME=VALUE`), and a diagnostic build is never installed.
- RAM runs stage the build's own payload with a run's words added (`tools/run-payload`; `RUN_WORDS` in
  `tools/boards.py`). Installs and runs check the build with `tools/check-build` first.
- Never place system files on a phone by hand, on the data volume or anywhere else. If the system needs a file, the
  image carries it.

## Private data and Apple's files

Nothing private and nothing of Apple's enters a repository:
- no Mach-O, IPSW, APFS image or firmware blob, and nothing from Apple's paths;
- no `credentials.bin`, token or identity file;
- no real MAC address, Wi-Fi password, unit identity or e-mail address.

`tools/check-private.py` refuses them as the commit hook (`core.hooksPath .githooks`) and in CI. Never get around it.
