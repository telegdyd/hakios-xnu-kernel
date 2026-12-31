#!/bin/bash
# Mesa's shader compiler for the driver on the phone: the AIR front end (tools/mesa/air) and ir3 with the
# patches in tools/mesa, cross-built for iOS with the kernel's compiler. What `make ios MESA=1` links
# (tools/compiler.mk: ARCTURUS_ENGINE_IOS_MESA_LIBS) and nothing else: the archives of the front end, ir3,
# NIR and Mesa's utilities. No driver of Mesa's and no OpenGL comes out of it.
#
#   tools/mk-mesa.sh            into $XNUDEPS/build/mesa: mesa-VERSION/ (the sources, patched) and
#                               build-$IOS_ARCH/ (the archives)
#
#   XNUDEPS     where the kernel's build keeps what it needs (kernel/env.sh sets it): the cross compiler is
#               $XNUDEPS/host/bin/xnu-clang
#   IOS_ARCH    arm64e (the default: iOS 26 and 27 load nothing else into their processes) or arm64 (16.5)
#   THEOS       theos, for iPhoneOS16.5.sdk
#
# Mesa's release archive is taken from $XNUDEPS/build/mesa when it is there, else fetched from
# archive.mesa3d.org; either way it is checked against the hash below. The sources are unpacked and patched
# again whenever a patch changes (one added at the end of the list just goes on top); the front end is synchronized
# by content on every run.
# Needs rsync, meson, ninja, bison, flex, python3 with venv (Mako and PyYAML go into a
# private environment), llvm-ar.
set -euo pipefail
VERSION=25.0.7
SHA256=592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
: "${XNUDEPS:?set XNUDEPS (source kernel/env.sh)}"
: "${THEOS:?set THEOS (source kernel/env.sh)}"
IOS_ARCH=${IOS_ARCH:-arm64e}
CC=$XNUDEPS/host/bin/xnu-clang
SDK=${DARWIN_SDK:-$THEOS/sdks/iPhoneOS16.5.sdk}   # (DARWIN_SDK: as kernel/build.sh takes it)
[ -x "$CC" ] || { echo "mk-mesa.sh: no $CC: build the kernel first (kernel/build.sh)" >&2; exit 1; }
[ -d "$SDK" ] || { echo "mk-mesa.sh: no $SDK" >&2; exit 1; }
B=$XNUDEPS/build/mesa
mkdir -p "$B"
cd "$B"

hash256() {
	if [ "$(uname -s)" = Darwin ]; then shasum -a 256 "$@"; else sha256sum "$@"; fi
}
check_hash256() {
	if [ "$(uname -s)" = Darwin ]; then shasum -a 256 -c -s; else sha256sum -c --quiet; fi
}

# the patches of a build of the compiler; ir3-dump.patch is not one of them (it is the host's fixture writer,
# applied by tools/kernels.mk to a copy of ir3_cmdline.c)
PATCHES=(air-frontend.patch air-ir3.patch freedreno-darwin.patch darwin-sdk.patch ir3-round-default.patch
	ir3-shift-split.patch ir3-ssbo-subdword.patch ir3-alias-numbers.patch ir3-phi-bytes.patch
	ir3-fold-one-size.patch)
# the stamp of the first N of them
stamp() { (cd "$HERE/mesa" && cat "${PATCHES[@]:0:$1}" | hash256 | cut -d' ' -f1); }
STAMP=$(stamp ${#PATCHES[@]})
HAVE=$(cat mesa-$VERSION/.hakios-patches 2>/dev/null || true)
if [ "$HAVE" != "$STAMP" ]; then
	# patches added at the end of the list go onto the tree there is; any other change starts from the sources again
	n=$((${#PATCHES[@]} - 1))
	while [ $n -gt 0 ] && [ "$(stamp $n)" != "$HAVE" ]; do n=$((n - 1)); done
	if [ $n = 0 ]; then
		[ -f mesa-$VERSION.tar.xz ] || curl -sL --fail -o mesa-$VERSION.tar.xz https://archive.mesa3d.org/mesa-$VERSION.tar.xz
		echo "$SHA256  mesa-$VERSION.tar.xz" | check_hash256
		rm -rf mesa-$VERSION build-*
		tar xJf mesa-$VERSION.tar.xz
	fi
	rm -f mesa-$VERSION/.hakios-patches   # (a tree half patched is none of these)
	for p in "${PATCHES[@]:$n}"; do
		patch -s --no-backup-if-mismatch -d mesa-$VERSION -p1 < "$HERE/mesa/$p"
	done
	echo "$STAMP" > mesa-$VERSION/.hakios-patches
fi
# No -t: give even a reverted edit a fresh timestamp. Only these two trees are ours.
rsync -rlc --delete "$HERE/mesa/air/" mesa-$VERSION/src/compiler/air/
rsync -rlc --delete "$HERE/mesa/hakios-drm/" mesa-$VERSION/src/hakios-drm/

if [ ! -x venv/bin/python3 ]; then
	python3 -m venv venv
	venv/bin/pip -q install mako pyyaml packaging
fi
export PATH=$B/venv/bin:$PATH
CROSS=cross-$IOS_ARCH.ini
trap 'rm -f "$CROSS.tmp"' EXIT
cat > "$CROSS.tmp" <<INI
[binaries]
c = ['$CC', '-arch', '$IOS_ARCH', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE']
cpp = ['$CC++', '-arch', '$IOS_ARCH', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE', '-fuse-cxa-atexit']
objc = ['$CC', '-arch', '$IOS_ARCH', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE']
ar = 'llvm-ar'
ranlib = 'llvm-ranlib'
strip = 'llvm-strip'
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = '$IOS_ARCH'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI
if ! cmp -s "$CROSS.tmp" "$CROSS"; then
	mv "$CROSS.tmp" "$CROSS"
fi
# set up as the OpenGL build of the first generation was (softpipe and freedreno behind OSMesa), which is the
# configuration known to set up on this target; only the compiler's archives are built from it
BUILD=build-$IOS_ARCH
# Meson caches compiler detection. Reconfigure from scratch if the machine
# file or compiler changes, even if the command path stayed the same.
CONFIG=$({
	hash256 "$CROSS" "$CC" "$CC++" "$SDK/SDKSettings.plist" &&
	"$CC" --version &&
	"$CC++" --version &&
	llvm-ar --version &&
	echo "${XNU_SDK_VERSION:-16.5}"
} | hash256 | cut -d' ' -f1)
if [ ! -f "$BUILD/build.ninja" ] || [ "$(cat "$BUILD/.hakios-config" 2>/dev/null)" != "$CONFIG" ]; then
	setup=()
	if [ -f "$BUILD/build.ninja" ]; then setup=(--wipe); fi
	meson setup "${setup[@]}" "$BUILD" mesa-$VERSION --cross-file "$CROSS" --wrap-mode=nofallback \
	--prefix=/hakios --libdir=lib --buildtype=release -Db_ndebug=true \
	-Dplatforms= -Dgallium-drivers=softpipe,freedreno -Dfreedreno-kmds=msm -Dvulkan-drivers= -Dglx=disabled \
	-Degl=disabled -Dgbm=disabled -Dosmesa=true -Dllvm=disabled -Dshared-glapi=enabled -Dgles1=disabled \
	-Dgles2=enabled -Dopengl=true -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=disabled \
	-Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools= -Dgallium-vdpau=disabled \
	-Dgallium-va=disabled -Dgallium-xa=disabled -Dlmsensors=disabled -Dbuild-tests=false > meson-setup-$IOS_ARCH.log
	echo "$CONFIG" > "$BUILD/.hakios-config"
fi
# the archives tools/compiler.mk links, in its order (MESA_ARCHIVE_PATHS of tools/kernels.mk)
ARCHIVES="src/compiler/air/libair.a $(awk '/^MESA_ARCHIVE_PATHS *=/ { on = 1; next }
	on { line = $0; more = line ~ /\\[ \t]*$/; sub(/\\[ \t]*$/, "", line); print line; if (!more) exit }' \
	"$HERE/kernels.mk" | tr -s ' \t\n' ' ')"
ninja -d explain -C $BUILD $ARCHIVES > ninja-$IOS_ARCH.log 2>&1 || { tail -30 ninja-$IOS_ARCH.log >&2; exit 1; }
for a in $ARCHIVES; do
	[ -s $BUILD/$a ] || { echo "mk-mesa.sh: $BUILD/$a was not made (ninja-$IOS_ARCH.log)" >&2; exit 1; }
done
echo "mk-mesa.sh: Mesa $VERSION's compiler for $IOS_ARCH iOS: $(echo $ARCHIVES | wc -w) archives in $B/$BUILD"
