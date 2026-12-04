#!/bin/bash
# Builds hsreg (../src/hsreg.m) for the phone into bin/hsreg, where phoneapps.py takes it from:
# arm64e, PAC stripped, signed ad hoc with ../src/hsreg.ent.plist -- uicache's entitlements and the two
# of installd's that LaunchServices wants for an install's registration
# (com.apple.private.coreservices.can-register-install-results, ...can-perform-rebuild-registration).
# Run in WSL, with the Darwin 27 SDK and the userland toolchain (env.sh) the image is built with.
set -e
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../src
export DARWIN_LD=/nonexistent IOS=${IOS:-$HOME/darwin27}
# shellcheck disable=SC1090
source "${ENV_SH:-$HOME/ncommon/hakios/darwin/userland/env.sh}" >/dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp "$src/hsreg.m" "$src/hsreg.ent.plist" "$work/"
(cd "$work" && $DYN -fblocks -framework Foundation -framework CoreFoundation -lobjc -o hsreg hsreg.m &&
	pac_strip hsreg && $LDID -S"$work/hsreg.ent.plist" hsreg)
mkdir -p "$here/bin"
cp "$work/hsreg" "$here/bin/hsreg"
echo "hsreg: $here/bin/hsreg ($($LDID -e "$here/bin/hsreg" | grep -c '<key>') entitlements)"
