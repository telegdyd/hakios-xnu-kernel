#!/bin/bash
# The Metal plug-in for iOS 26/27, arm64e, into $OBJ (darwin/userland/env.sh): $OBJ/ArcturusEngine, the executable of
# ArcturusEngine.bundle, which root26-darwin.sh puts into the small image as /hakios/lib/ArcturusEngine.bundle, with
# HakiosMetal.bundle linked to it: the name the system image's /System/Library/Extensions asks for (mkimage26.py). Metal loads it in every program that asks for
# a device once the kernel names it (boot-arg metal=1), CoreAnimation's renderer in backboardd first.
#
# It is graphics/arcturus/runtime/ArcturusEngineCA.m, the plug-in that serves CoreAnimation (with runtime/ca_paths.c), over graphics/arcturus/'s driver built with its
# compiler (make ios MESA=1) and Mesa's compiler archives (graphics/arcturus/tools/mk-mesa.sh). Like the other libraries:
# pacstrip, then ldid; root26-darwin.sh signs it ad hoc with the rest.
set -e
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
M=$IOS_REPO/graphics/arcturus
export IOS_ARCH=arm64e
# (linked by ld64.lld, env.sh: everything built as arm64 and the bundle's header named arm64e by pac_strip, as the
# other libraries are; an arm64e driver and Mesa archive would not link into it)
[ "${DARWIN_LLD:-0}" = 1 ] && IOS_ARCH=arm64
# (every time: it copies the front end in again and ninja rebuilds what changed, so an edit of graphics/arcturus/tools/mesa/air
# is in this plug-in)
mkdir -p "$OBJ"
# Bash times the entire pipeline, including redirections and shell functions.
TIMEFORMAT='arcturus: mesa %3R s'
time "$M/tools/mk-mesa.sh" > "$OBJ/mk-mesa.log" 2>&1 || { tail -20 "$OBJ/mk-mesa.log" >&2; exit 1; }
TIMEFORMAT='arcturus: driver %3R s'
time make -s -C "$M" ios MESA=1 IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" -j"$(nproc)"
# the archives the driver's compiler links, as graphics/arcturus/tools/compiler.mk lists them (ARCTURUS_ENGINE_IOS_MESA_LIBS)
TIMEFORMAT='arcturus: archives %3R s'
time MESA_LIBS=$(make -s -C "$M" -f /dev/stdin IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" print <<'MK'
include tools/compiler.mk
print:
	@echo $(ARCTURUS_ENGINE_IOS_MESA_LIBS)
MK
)
# Metal on Vulkan (boot-arg metal_m2v=1) is not built here: the plug-in imports its five functions weakly and
# finds them NULL, so the linker is told they may stay undefined
M2V_LEFT=
for f in open first_problem status formats variant_hook; do
	M2V_LEFT="$M2V_LEFT -Wl,-U,_native_bridge_metal_$f"
done
TIMEFORMAT='arcturus: bundle %3R s'
# shellcheck disable=SC2086  # (DYN, MESA_LIBS and M2V_LEFT are lists of words)
time $DYN -bundle -framework Foundation -framework IOKit -framework IOSurface -framework Metal -lobjc \
	-I"$M/include" -I"$M/runtime" -o "$OBJ/ArcturusEngine" "$M/runtime/ArcturusEngineCA.m" "$M/runtime/ca_paths.c" "$M/out/ios/libarcturus-engine.a" $MESA_LIBS -lc++ \
	$M2V_LEFT
TIMEFORMAT='arcturus: pac_strip %3R s'
time pac_strip "$OBJ/ArcturusEngine"
TIMEFORMAT='arcturus: sign %3R s'
time "$LDID" -S "$OBJ/ArcturusEngine"
if [ "$(uname -s)" = Darwin ]; then SIZE=$(stat -f %z "$OBJ/ArcturusEngine"); else SIZE=$(stat -c %s "$OBJ/ArcturusEngine"); fi
echo "  ArcturusEngine: $(file -b "$OBJ/ArcturusEngine" | cut -c1-60), $SIZE bytes"
