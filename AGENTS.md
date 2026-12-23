# For agents working in this repository

What goes on a phone is built one way, and checked before it is used. These rules are guidance; `tools/build-image`,
`tools/check-build`, the installer and `tools/check-private.py` are what enforce them.

## Images

- Build what goes on a phone only with `tools/build-image BOARD`. It builds the firmware, loader, kernel, small image,
  payload, `boot_a` and system image from committed trees and the inputs named in `~/.config/hakios/inputs/BOARD`,
  into `~/ncommon/images/<commit>-<package commit>/` with `build.json`. Commit first: it refuses uncommitted changes.
- When `~/.config/hakios/build-host` names a faster machine, `tools/build-image` builds there by itself and brings the
  checked build back to the same folder; when that machine does not answer, it builds here and says so. The command is
  the same: never build on that machine by hand or copy a build from it. `--local` builds here (only when something
  about that machine is what fails).
- `--kernel` by default: a kernel, loader or small-image change is built with `tools/build-image BOARD --kernel` (no
  system image) and tried, tested and measured by RAM run (the run boots the system already on the flash). Once it is
  done, the same build is installed as a kernel install (`install-boot-a.ps1 -KernelOnly`: `boot_a` alone, over the
  system image a full build put on the flash; `check-build --for kernel --system SYSBUILD`). A full build only for a
  system-image change; never a full build and an install just to test.
- Never copy, repack or hand-edit an image, a small image (ramdisk), a payload or a command line, and never make one
  from an earlier one. A change goes into the code or the board's `board.dts`, then into a new build.
- A part of the system that the phone needs as a phone is always built in. It has no switch, and it goes on
  `darwin/image-contents`, which `tools/check-build` checks. Switches are for diagnosis only
  (`tools/build-image BOARD --diagnostic NAME=VALUE`), and a diagnostic build is never installed.
- RAM runs stage the build's own payload with a run's words added (`tools/run-payload`; `RUN_WORDS` in
  `tools/boards.py`). Installs and runs check the build with `tools/check-build` first.
- Putting a file on a phone by hand to try something (a library, a binary, a settings file) is fine: it saves a build
  and a flash. It is a test, never the result. Once it works, the change goes into the repositories and into a build,
  and the hand-placed copy comes off the phone: a copy left behind can hide the image's own and makes the phone differ
  from what a build gives. Something is done only when a build, with nothing placed by hand, has it working.

## Private data and Apple's files

Nothing private and nothing of Apple's enters a repository:
- no Mach-O, IPSW, APFS image or firmware blob, and nothing from Apple's paths;
- no `credentials.bin`, token or identity file;
- no real MAC address, Wi-Fi password, unit identity or e-mail address.

`tools/check-private.py` refuses them as the commit hook (`core.hooksPath .githooks`) and in CI. Never get around it.
