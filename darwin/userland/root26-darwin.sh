#!/bin/bash
# The small image (/hakios) for an iOS 26/27 boot towards SpringBoard, and the launchd jobs.
#
# The image is made here from the first generation's sources (darwin/userland/env.sh: US): its init and stage0,
# our arm64e libraries (inj26.sh, in $OBJ), the template of /private/var (darwin/tools/unpack.sh's var.skel)
# and the phone's own firmware (firmware/BOARD/fw/, never published). The jobs are made from iOS's own
# plists (US/mkjobs.py: the named jobs as they are, every other job with Mach services on demand only) into
# $IOS/jobs26, for the system image (LAUNCHDAEMONS=$IOS/jobs26 mkimage26.py): iOS 26's launchd takes a job
# for a system service only when its plist is on the system volume.
# Writes $IOS/root26-darwin.apfs, $IOS/jobs26, $OBJ/stage0 (the system image's /sbin/launchd) and $IOS/flashboot.apfs
# (the RAM part of a boot whose system image is on the flash).
# Everything the phone needs as a phone is always in: there is no switch for a part of the system (the App Store and
# its signer's start, Apple ID sign-in, battery usage, the setup assistant on a new data volume). What a board has
# (the Dynamic Island) is read from its board.dts. The switches below are diagnostics, for RAM runs only.
# JOBS="label ..." replaces the named jobs; OSLOG as for mkjobs.py; RC_JOBS=FILE: what com.hakios.demo runs.
# SHARE=1: an image that is going to somebody else, without the Wi-Fi network and this machine's ssh keys.
# FROM_COMMIT=1 (tools/build-image): nothing that only lies in $OBJ from earlier (ssh.sh's server, a pulled Metal cache).
# (pipefail: mkapfs.py's output goes through tail, which would otherwise hide a failed image)
set -eo pipefail
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
sed_inplace() {
	if [ "$(uname -s)" = Darwin ]; then sed -i '' "$@"; else sed -i "$@"; fi
}
T=$IOS/root26-darwin-tree
JOBS=${JOBS-"
	com.apple.notifyd com.apple.cfprefsd.xpc.daemon com.apple.cfprefsd.xpc.daemon.system com.apple.logd
	com.apple.syslogd com.apple.distnoted.xpc.daemon com.apple.diagnosticd com.apple.fseventsd
	com.apple.containermanagerd com.apple.containermanagerd.system com.apple.runningboardd
	com.apple.backboardd com.apple.mobile.usermanagerd com.apple.mobilegestalt.xpc com.apple.lsd
	com.apple.powerd com.apple.analyticsd com.apple.logd_helper
	com.apple.iconservices.iconservicesagent com.apple.pluginkit.pkd
	com.apple.SpringBoard
	com.apple.wifid
	com.apple.mobile.lockdown
"}
# (wifid: iOS's Wi-Fi daemon, which Settings shows Wi-Fi through; the kernel answers its Apple80211 requests,
# bsd/dev/board/apple80211.c. Where there is no radio it starts, finds none and waits.)
# (lockdownd: the keeper of the device's name -- Settings > General > About's name is set through it, it writes the
# system configuration's ComputerName, which bluetoothd follows and names its radio by; it has no Mach service, only
# its sockets, so it is named here rather than left to mkjobs.py --rest. devname_test sets and reads the name.)
[ -f "$OBJ/.inj26.made" ] || { echo "root26-darwin.sh: no libraries in $OBJ: darwin/userland/inj26.sh first" >&2; exit 1; }
[ -s "$IOS/var.skel" ] || { echo "root26-darwin.sh: no $IOS/var.skel: darwin/tools/unpack.sh makes it" >&2; exit 1; }

# --- our programs ------------------------------------------------------------------------------------
# process 1 and the job runner (init), and the system image's /sbin/launchd (stage0, which mounts this
# image on /hakios and starts init): static, without libc or dyld (libmini)
CC="xnu-clang -arch arm64 -Os -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -Wall -Wextra"
LD="-Wl,-e,_start -Wl,-pagezero_size,0x100000000"
$CC -I"$RN/../lib/libmini" -c "$RN/../lib/libmini/mini.c" -o "$OBJ/mini.o"
$CC -c "$RN/../lib/libmini/start.S" -o "$OBJ/start.o"
for prog in init stage0 stage0dsu child var_store to_bench; do
	$CC -I"$RN/../lib/libmini" $LD -o "$OBJ/$prog" "$RN/../init/$prog.c" "$OBJ/mini.o" "$OBJ/start.o"
done
# what the default job list asks the network (net_test waitaddr), as the libraries are: arm64e, pacstrip
$DYN -fobjc-arc -framework Foundation -framework SystemConfiguration -framework Network -o "$OBJ/net_test" "$US/src/net_test.m"
pac_strip "$OBJ/net_test"
# touches, buttons and notifications for job lists (RC_JOBS=...; usage in its source): a swipe up unlocks, as a finger does
$DYN -o "$OBJ/rwtouch" "$US/src/rwtouch.c"
pac_strip "$OBJ/rwtouch"
# the screen driven through a list of steps, each checked and measured (uibench run /hakios/share/uibench.steps)
$DYN -o "$OBJ/uibench" "$US/src/uibench.c"
pac_strip "$OBJ/uibench"
# what the panel shows, as a PNG (kern.hakios.screen; sweet-sh.py /hakios/bin/screencap > screen.png)
$DYN -framework CoreFoundation -framework CoreGraphics -framework ImageIO -o "$OBJ/screencap" "$US/src/screencap.c"
pac_strip "$OBJ/screencap"
# what the Metal device answers to capability questions (components/metal/src/metal_caps.m; `metal_caps N`: feature
# profile N in that process; boot-arg metal_caps=1 shows it the device)
$DYN -framework Foundation -framework Metal -lobjc -o "$OBJ/metal_caps" "$RN/../components/metal/src/metal_caps.m"
pac_strip "$OBJ/metal_caps"
# OpenGL ES 1.1, 2.0 and 3.0 as an app gets them, drawn off the screen and read back (components/metal/src/gles_test.m)
$DYN -Wno-deprecated-declarations -framework Foundation -framework OpenGLES -framework QuartzCore -framework CoreGraphics -lobjc \
  -o "$OBJ/gles_test" "$RN/../components/metal/src/gles_test.m"
pac_strip "$OBJ/gles_test"
# MPSGraph on the GPU against the processor (components/metal/src/graph_test.m)
$DYN -Wno-deprecated-declarations -fobjc-arc -framework Foundation -framework Metal -framework MetalPerformanceShaders \
  -framework MetalPerformanceShadersGraph -framework IOSurface -lobjc -o "$OBJ/graph_test" "$RN/../components/metal/src/graph_test.m"
pac_strip "$OBJ/graph_test"
# the command runner on the USB Ethernet link (usb_net=1: TCP 5143 of en2; the job list starts it; the client is the
# OnePlus 10 Pro package's tools/sweet-sh.py). SWEETD=0: not in the image
# (IOKit: the worker keeps the system awake while it serves a request, IOPMAssertionCreateWithProperties)
if [ "${SWEETD-1}" != 0 ]; then
	$DYN -framework CoreFoundation -framework IOKit -o "$OBJ/sweetd" "$US/src/sweetd.c"
	pac_strip "$OBJ/sweetd"
fi
# the read-write APFS volume tried through the system calls against a model (userland/src/apfsrw_test.c)
$DYN -o "$OBJ/apfsrw_test" "$US/src/apfsrw_test.c"
pac_strip "$OBJ/apfsrw_test"
# XTRA, Qualcomm's predicted orbits, fetched for the modem's GNSS receiver and given to the kernel (darwin/userland/xtra_fetch.m)
$DYN -fobjc-arc -framework Foundation -o "$OBJ/xtra_fetch" "$RN/userland/xtra_fetch.m"
pac_strip "$OBJ/xtra_fetch"
# the system's sleep from a shell (darwin/userland/pm_test.c: what keeps it awake, sleep now, a wake asked for)
$DYN -Wall -Wextra -framework CoreFoundation -framework IOKit -o "$OBJ/pm_test" "$RN/userland/pm_test.c"
pac_strip "$OBJ/pm_test"
# a core's clock, timer reads, load latency by working-set size, copy bandwidth, objc_msgSend (darwin/userland/cpu_test.c)
$DYN -lobjc -o "$OBJ/cpu_test" "$RN/userland/cpu_test.c"
pac_strip "$OBJ/cpu_test"
# the flashlight as an application reaches it, through AVFlashlight (rc.jobs.torch; darwin/userland/torch_test.c)
$DYN -framework CoreFoundation -lobjc -o "$OBJ/torch_test" "$RN/userland/torch_test.c"
pac_strip "$OBJ/torch_test"
# the cameras as applications are given them, AVFoundation's devices, formats and flash (components/camera/src/camera_avtest.m)
$DYN -fobjc-arc -framework Foundation -framework AVFoundation -o "$OBJ/camera_avtest" "$RN/../components/camera/src/camera_avtest.m"
pac_strip "$OBJ/camera_avtest"
# movies read several at once and written again as HEVC, as programs do it (components/camera/src/movie_test.m)
$DYN -fobjc-arc -framework Foundation -framework AVFoundation -framework CoreMedia -framework CoreVideo -o "$OBJ/movie_test" "$RN/../components/camera/src/movie_test.m"
pac_strip "$OBJ/movie_test"
# the camera without an application: /dev/hakios-camera's frames, cadence, exposure and focus (components/camera/src/camera_test.c)
$DYN -O2 -o "$OBJ/camera_test" "$RN/../components/camera/src/camera_test.c" "$RN/../components/camera/src/camera_isp.c"
pac_strip "$OBJ/camera_test"
# the microphone as an application records from it, through AVAudioRecorder (components/audio/record_test.c: SECONDS; no
# sound is played), with the entitlement TCC asks of a recorder
$DYN -framework CoreFoundation -framework Foundation -framework AVFAudio -lobjc -o "$OBJ/record_test" "$RN/../components/audio/record_test.c"
pac_strip "$OBJ/record_test"
"$LDID" -S"$RN/../components/audio/record_test.entitlements" "$OBJ/record_test"
# the speakers as a program plays to them: audio queue tones, system sounds, the route (components/audio/sound_test.c)
$DYN -framework CoreFoundation -framework AudioToolbox -framework AVFAudio -lobjc -o "$OBJ/sound_test" "$RN/../components/audio/sound_test.c"
pac_strip "$OBJ/sound_test"
"$LDID" -S "$OBJ/sound_test"
# the device's name as Settings > General > About sets it, through lockdownd, and read back from its keepers
# (darwin/userland/devname_test.c: devname_test [NAME]), with the entitlements lockdownd asks of a client that sets it and
# configd of one that reads it
$DYN -framework CoreFoundation -framework SystemConfiguration -o "$OBJ/devname_test" "$RN/userland/devname_test.c"
pac_strip "$OBJ/devname_test"
"$LDID" -S"$RN/userland/devname_test.entitlements" "$OBJ/devname_test"
# Bluetooth LE as an application reaches it, through CoreBluetooth (darwin/userland/blue_test.m: blue_test adv | scan |
# connect UUID), with the entitlement TCC asks of it
$DYN -fobjc-arc -framework Foundation -framework CoreBluetooth -o "$OBJ/blue_test" "$RN/userland/blue_test.m"
pac_strip "$OBJ/blue_test"
"$LDID" -S"$RN/userland/blue_test.entitlements" "$OBJ/blue_test"
# seed-store-acct: seeds an authenticated iTunesStore ACAccount from a local session JSON
$DYN -fobjc-arc -framework Foundation -framework Accounts -o "$OBJ/seed-store-acct" "$RN/../components/apple-id/src/seed_store_acct.m"
pac_strip "$OBJ/seed-store-acct"
"$LDID" -S"$RN/../components/apple-id/src/seed_store_acct.ent" "$OBJ/seed-store-acct"
# the system's log as it is written (darwin/userland/oslog/oslog.m: oslog [PREDICATE]; oslog --boot, a line of rc.jobs, with
# boot-arg oslog=NAME,...): XPC services and extensions are heard only this way, their stderr goes nowhere
$DYN -fobjc-arc -framework Foundation -o "$OBJ/oslog" "$RN/userland/oslog/oslog.m"
pac_strip "$OBJ/oslog"
"$LDID" -S"$RN/userland/oslog/oslog.entitlements" "$OBJ/oslog"

# --- the tree ----------------------------------------------------------------------------------------
rm -rf "$T"
mkdir -p "$T/sbin" "$T/bin" "$T/etc" "$T/lib" "$T/share" "$T/LaunchDaemons"
cp "$OBJ/init" "$T/sbin/init"
# a payload with this image as its only RAM disk (md0): the kernel's first program is its /sbin/launchd, stage0dsu,
# which mounts the system volume from the flash on /flash, makes it the root and this image /hakios (init/stage0dsu.c).
# Without it the kernel looks for a root elsewhere for minutes first. A boot with flashboot.apfs as md0 runs that
# one's stage0 instead and never reads this.
cp "$OBJ/stage0dsu" "$T/sbin/launchd"
mkdir -p "$T/dev" "$T/flash"
cp "$OBJ/child" "$T/bin/child"          # (init execs it and collects its exit status: one of its checks)
# /private/var between boots (init/var_store.c): init unpacks the last one with boot-arg var_store=1, and the
# job list's first line saves it when the run ends (ufs_write=1 lets it write darwin past the system's volumes)
cp "$OBJ/var_store" "$T/bin/var_store"
# files for the bench through /dev/hakios-out, boot-arg out_mb=N (init/to_bench.c; "bench out" on the host)
cp "$OBJ/to_bench" "$T/bin/to_bench"
cp "$OBJ/net_test" "$T/bin/net_test"
cp "$OBJ/devname_test" "$T/bin/devname_test"
cp "$OBJ/oslog" "$T/bin/oslog"
[ -f "$OBJ/seed-store-acct" ] && cp "$OBJ/seed-store-acct" "$T/bin/seed-store-acct"
cp "$OBJ/blue_test" "$T/bin/blue_test"
# EXTRA_BIN="FILE ...": more programs of ours for a job list (a probe), into /hakios/bin, through pacstrip as the others
for f in ${EXTRA_BIN:-}; do
	pac_strip "$f" "$T/bin/$(basename "$f")"
	chmod 755 "$T/bin/$(basename "$f")"
done
cp "$OBJ/rwtouch" "$T/bin/rwtouch"
cp "$OBJ/uibench" "$T/bin/uibench"
cp "$US/uibench.steps" "$T/share/uibench.steps"
cp "$OBJ/screencap" "$T/bin/screencap"
cp "$OBJ/metal_caps" "$T/bin/metal_caps"
cp "$OBJ/gles_test" "$T/bin/gles_test"
cp "$OBJ/graph_test" "$T/bin/graph_test"
# sweetd and its token: SWEETD_TOKEN=FILE, else $OBJ/sweetd.token, made here once (never in git; the client reads the
# same file). Not with SHARE=1: an image for somebody else gets no token of ours, and sweetd then runs nothing
if [ -f "$OBJ/sweetd" ] && [ "${SWEETD-1}" != 0 ]; then
	cp "$OBJ/sweetd" "$T/bin/sweetd"
	TOKEN=${SWEETD_TOKEN:-$OBJ/sweetd.token}
	if [ ! -s "$TOKEN" ] && [ -z "$SWEETD_TOKEN" ]; then
		(umask 077; od -An -N24 -tx1 /dev/urandom | tr -d ' \n' > "$TOKEN")
		echo "  sweetd: made $TOKEN (for sweetd and sweet-sh.py)"
	fi
	if [ -z "$SHARE" ] && [ -s "$TOKEN" ]; then
		cp "$TOKEN" "$T/etc/sweetd.token"
		chmod 600 "$T/etc/sweetd.token"
	fi
fi
cp "$OBJ/cpu_test" "$T/bin/cpu_test"
cp "$OBJ/apfsrw_test" "$T/bin/apfsrw_test"
"$LDID" -S "$T/bin/apfsrw_test"
cp "$OBJ/torch_test" "$T/bin/torch_test"
cp "$OBJ/camera_test" "$T/bin/camera_test"
cp "$OBJ/camera_avtest" "$T/bin/camera_avtest"
cp "$OBJ/movie_test" "$T/bin/movie_test"
cp "$OBJ/xtra_fetch" "$T/bin/xtra_fetch"
cp "$OBJ/pm_test" "$T/bin/pm_test"
"$LDID" -S "$T/bin/pm_test"
cp "$OBJ/record_test" "$T/bin/record_test"
cp "$OBJ/sound_test" "$T/bin/sound_test"
# the SSH server and its shell, when darwin/userland/ssh.sh has built them (rc.jobs.ssh starts the server); the keys of
# this machine's ../ssh/ with them, unless SHARE=1 (an image for somebody else: no host key of ours in it). dropbear
# refuses keys whose file or directory anyone but their owner may write: 600 and 700
for p in dropbear scp sh; do
	[ -z "${FROM_COMMIT:-}" ] && [ -f "$OBJ/$p" ] && cp "$OBJ/$p" "$T/bin/$p"
done
if [ -z "$SHARE" ] && [ -d "$OBJ/ssh-keys" ] && [ -f "$T/bin/dropbear" ]; then
	mkdir -p "$T/etc/ssh"
	cp "$OBJ/ssh-keys/authorized_keys" "$OBJ/ssh-keys/dropbear_ed25519_host_key" "$T/etc/ssh/"
	chmod 700 "$T/etc/ssh"
	chmod 600 "$T/etc/ssh/"*
	echo "  ssh: the server, its shell and this machine's keys"
fi
# Metal's compiled stages from an earlier boot (darwin/tools/arcturus-cache-pull.sh takes them off a running phone into
# $OBJ/metal-cache-seed): /private/var starts empty at every boot here, and without them every pipeline and every
# specialisation of CoreAnimation's uber shader is compiled again the first time a frame needs it, mid-gesture. The
# plug-in looks in /hakios/share/arcturus-engine-cache after its own cache (ArcturusEngineCA.m: HM_CACHE_SEED). Only what
# this plug-in can find goes in: the files whose names begin with its generation (src/cache_build.cpp, read out of it
# here). Those of another build of the compiler are never found again: 326 of them went into every image for weeks.
SEED=${ARCTURUS_CACHE_SEED:-${METAL_CACHE_SEED:-$OBJ/metal-cache-seed}}
if [ -z "${FROM_COMMIT:-}" ] && [ -d "$SEED" ] && [ -f "$OBJ/ArcturusEngine" ]; then
	GENERATION=$(LC_ALL=C grep -a -o 'arcturus-cache-generation:[0-9a-f]\{8\}' "$OBJ/ArcturusEngine" | head -1 | cut -d: -f2)
	[ -n "$GENERATION" ] || { echo "root26-darwin.sh: $OBJ/ArcturusEngine does not say its cache's generation (src/cache_build.cpp)" >&2; exit 1; }
	mkdir -p "$T/share/arcturus-engine-cache"
	find "$SEED" -maxdepth 1 -type f \( -name "$GENERATION-*.stage" -o -name "$GENERATION-*.kernel" -o -name "$GENERATION-*.fold" \) \
		-exec cp {} "$T/share/arcturus-engine-cache/" \;
	SEEDED=$(find "$T/share/arcturus-engine-cache" -type f | wc -l)
	echo "  Arcturus: $SEEDED compiled cache entries from an earlier boot, of generation $GENERATION; $(($(find "$SEED" -maxdepth 1 -type f | wc -l) - SEEDED)) of other builds left out"
	[ "$SEEDED" -gt 0 ] || rmdir "$T/share/arcturus-engine-cache"
fi
# our libraries: those inj26.sh has just made, by name, never whatever lies in $OBJ. One that INJECT_MORE names (a probe,
# for a diagnostic image) may be put there by hand
for f in "$OBJ"/*.dylib; do
	name=${f##*/}
	if grep -Fxq "$name" "$OBJ/.inj26.made" || [ "${INJECT_MORE%% *}" = "/hakios/lib/$name" ]; then
		cp "$f" "$T/lib/"
	else
		echo "  left out, not made by this build: $f"
	fi
done
# (the test tweak's filter beside it: a scenario copies both into /var/jb/usr/lib/TweakInject, components/tweaks/tweak_test.c)
cp "$RN/../components/tweaks/tweak_test.plist" "$T/lib/hakios-tweaktest.plist"
cp "$US/rc.launchd" "$T/etc/rc"
# /etc/hosts: pin the App Store catalog hosts to their IPv4. amp-api is served ONLY by Fastly (146.75.x);
# the device, offered the IPv6 h3 edge first, sends a SYN that never comes back and the Today feed stays
# empty (task status 0). Forcing the IPv4 A record here skips the IPv6/HTTPS-record path so the device
# connects over plain TCP/HTTP2, the way the host reaches it. is*-ssl (image CDN) is Apple's own 17.253.x.
cat > "$T/etc/hosts" <<'HOSTS'
127.0.0.1	localhost
255.255.255.255	broadcasthost
::1		localhost
146.75.119.6	amp-api.apps.apple.com
146.75.119.6	amp-api-edge.apps.apple.com
146.75.119.6	amp-api-search-edge.apps.apple.com
17.253.39.131	is1-ssl.mzstatic.com
17.253.39.131	is2-ssl.mzstatic.com
17.253.39.133	is3-ssl.mzstatic.com
17.253.39.134	is4-ssl.mzstatic.com
17.253.39.131	is5-ssl.mzstatic.com
HOSTS
# (init reads it back and looks for "Darwin" at its start: one of its checks)
python3 -c "import plistlib, sys; m = plistlib.load(open(sys.argv[1], 'rb')); print('Darwin with iOS', m['ProductVersion'], m['ProductBuildVersion'], 'user space, HakiOS')" \
	"$IOS/BuildManifest.plist" > "$T/etc/motd"
# 300000 bytes, byte i = (i*31 + (i>>8)) & 0xff; init verifies it through read() and mmap()
python3 -c "import sys; sys.stdout.buffer.write(bytes((i*31 + (i>>8)) & 0xff for i in range(300000)))" > "$T/share/pattern.bin"
# the template of /private/var, which init makes at every boot; the time zone's links point at the data the
# system ships (the template's go in a circle until the time zone daemon has run), in this machine's zone
cp "$IOS/var.skel" "$T/etc/var.skel"
# the empty data volume on the flash (var_apfs=1): what init writes into /dev/rufs_darwin_var the first time
# (tools/apfs/mkvarapfs.py: apfsprogs' mkapfs, the blocks it writes; MKAPFS=, or the one on the PATH). Its size is
# darwin's from block 3145728 (board/ufs.c, UFS_VAR_FIRST) to its end, as the board's storage { } has it; VAR_BLOCKS=
# another. A volume smaller than the stretch works, and Settings shows it as the phone's free space.
MKAPFS=${MKAPFS:-$(command -v mkapfs || echo mkapfs)}
board_dts="$IOS_REPO/arch/arm64/boot/dts/${BOARD:-none}/board.dts"
if [ -z "${VAR_BLOCKS:-}" ] && [ -f "$board_dts" ]; then
	first=$(sed -n 's/.*first-lba = <\([0-9]*\)>.*/\1/p' "$board_dts")
	last=$(sed -n 's/.*last-lba = <\([0-9]*\)>.*/\1/p' "$board_dts")
	[ -n "$first" ] && [ -n "$last" ] && VAR_BLOCKS=$((last - first + 1 - 3145728))
fi
VAR_BLOCKS=${VAR_BLOCKS:-2097147}
if [ -x "$MKAPFS" ]; then
	python3 "$IOS_REPO/tools/apfs/mkvarapfs.py" "$T/etc/var-apfs.tmpl" "$VAR_BLOCKS" "$MKAPFS"
else
	echo "root26-darwin.sh: no mkapfs ($MKAPFS): no empty data volume in the image (var_apfs=1 keeps the memory filesystem)" >&2
fi
zone=$(timedatectl show -p Timezone --value 2> /dev/null || readlink /etc/localtime 2> /dev/null | sed 's#.*/zoneinfo/##' || true)
zone=${zone:-UTC}
sed_inplace -e 's|^l\t/usr/share/zoneinfo\t/private/var/db/timezone/zoneinfo$|l\t/usr/share/zoneinfo.default\t/private/var/db/timezone/zoneinfo|' \
	-e "s|^l\t/var/db/timezone/zoneinfo/[^\t]*\t/private/var/db/timezone/localtime\$|l\t/var/db/timezone/zoneinfo/$zone\t/private/var/db/timezone/localtime|" "$T/etc/var.skel"
# ... and our files there (US/var): those under mobile/ are the user mobile's. No purplebuddy state: a new data
# volume starts with the setup assistant, as an iPhone does (the board's boot-arg setup=1 lets SpringBoard show it,
# userland/userland/src/inject_sb.c); a data volume that has been through it keeps its own.
cp -r "$US/var" "$T/var"
rm -f "$T/var/mobile/Library/Preferences/com.apple.purplebuddy.plist"
# ... nor the iOS 16 port's wirelessdisplay_max_count=0 (com.apple.coremedia): with it backboardd never starts its
# virtual display service (com.apple.backboardd.virtualframebuffer), and the setup assistant's screen in SpringBoard
# waits for that service forever, holding a lock its main thread needs ("Setting Language..." froze)
rm -f "$T/var/mobile/Library/Preferences/com.apple.coremedia.plist"
printf 'd\t755\t0\t0\t/private/var/root/Library/Preferences/ByHost\nd\t755\t501\t501\t/private/var/mobile/Library/Preferences/ByHost\n' >> "$T/etc/var.skel"
(cd "$T/var" && find . -type f | sed 's|^\./||' | sort) | while read -r f; do
	case $f in mobile/*) owner=501 ;; *) owner=0 ;; esac
	printf 'f\t644\t%s\t%s\t/private/var/%s\t/var/%s\n' $owner $owner "$f" "$f"
done >> "$T/etc/var.skel"
printf 'd\t700\t501\t501\t/private/var/mobile/tmp\n' >> "$T/etc/var.skel"
# arcturus-engine's cache of compiled stages (ArcturusEngineCA.m: HM_CACHE_DIR), written by every process that draws with
# the GPU, kept across boots by var_store. The plug-in's own mkdir fails in the window server, which may not write in
# /private/var/db: without this line its cache went to /var/tmp, empty at every boot, and backboardd compiled its 200
# and more stages anew each time -- most of its processor time in ir3 while the interface moved (hakios_prof=backboardd,
# 25.11: ir3_legalize, merge_sets_interfere, ir3_spill at the top). Root's, open to all and sticky: each user keeps
# its stages in a directory of its own inside it, HM_CACHE_DIR/UID, 0700 (hm_shared_cache_parent)
printf 'd\t1777\t0\t0\t/private/var/db/arcturus-engine-cache\n' >> "$T/etc/var.skel"
# the libraries the kernel inserts (kern.exec_inject, set by init): LIBRARY NAME..., one line each; @apps is
# every application (below). VARIABLE=VALUE NAME...: a variable in the environment of these programs, * all of them.
# CA_DISPLAY_COMPAT_QUANTA_MODE=1: CoreAnimation's own switch for a display that shows a picture for whole refreshes only.
# On an iPhone with adaptive timing (fb_apt=1) it asks for 80 and 48 a second too, one and a half and two and a half
# refreshes of 120, which the iPhone's panel can do; ours refreshes itself 120 times a second. With this 120, 60, 40, 30.
# Each program that draws asks for itself, so all of them have it.
# (libhakios-setup: the setup assistant without the panes that cannot finish here, darwin/userland/inject_setup.c)
cat > "$T/etc/inject.conf" <<'CONF'
/hakios/lib/libhakios.dylib backboardd containermanagerd containermanagerd_system
/hakios/lib/libhakios-sb.dylib SpringBoard
/hakios/lib/libhakios-statusbar.dylib @apps
/hakios/lib/libhakios-tweaks.dylib Preferences
/hakios/lib/libhakios-app.dylib Sileo
/hakios/lib/libhakios-setup.dylib Setup
CA_DISPLAY_COMPAT_QUANTA_MODE=1 *
CONF
# (libhakios-tweaks: the package manager's tweaks, in Settings, where a tweak's own pane belongs; SpringBoard's
# library opens it by itself. libhakios-app: what killed Sileo, the prefix's application. As on 16.5.)
# INJECT_MORE="LIBRARY NAME ...": one more line of etc/inject.conf, as it is (a library of $OBJ under /hakios/lib, for a probe)
[ -z "${INJECT_MORE:-}" ] || echo "$INJECT_MORE" >> $T/etc/inject.conf
# LAYERS="NAME ...": these applications write down their layer tree on the notification com.hakios.layers
[ -z "${LAYERS:-}" ] || echo "/hakios/lib/libhakios-layers.dylib $LAYERS" >> $T/etc/inject.conf
# WAITSTACK_SB=1: sample UI client main run loops with boot-arg waitstack=sb (inject.c).
[ -z "${WAITSTACK_SB:-}" ] || echo "/hakios/lib/libhakios.dylib SpringBoard Preferences WidgetRenderer WidgetRenderer_Default iconservicesagent" >> "$T/etc/inject.conf"
# the phone's own firmware, where it was taken from that phone (firmware/BOARD/fw/: the GPU's, the Wi-Fi
# DSP's, the network to join), uncompressed in the image: the drivers read it where it lies in memory
PLAIN=()
if [ -n "$BOARD" ] && [ -d "$IOS_REPO/firmware/$BOARD/fw" ]; then
	cp -r "$IOS_REPO/firmware/$BOARD/fw" "$T/fw"
	# the network the radio is to join (its name, then its passphrase) is a secret, as userland/userland/build.sh
	# treats it: left out with SHARE=1, and otherwise readable by its owner alone
	rm -f "$T/fw/network"
	if [ -f "$IOS_REPO/firmware/$BOARD/fw/network" ]; then
		if [ -z "${SHARE:-}" ]; then
			install -m 0600 "$IOS_REPO/firmware/$BOARD/fw/network" "$T/fw/network"
		else
			echo "  SHARE=1: fw/network left out"
		fi
	fi
	PLAIN=(--plain fw)
	# the iPhone's own FairPlay driver, out of its kernel, with which adid makes the phone's identity for an Apple
	# Account: ours reads it here and runs it (drivers/iokit/FairPlayKext.cpp)
	python3 "$RN/tools/fairplay_kext.py" "$IOS" "$T/fw/FairPlayIOKit" | sed 's/^/  /'
	# (compressed, unlike the rest: read once, and much smaller so -- the still photograph's settings by thirty times)
	PLAIN+=(--pack fw/FairPlayIOKit --pack fw/BPS_REPLAY.bin)
	echo "  firmware of $BOARD: $(find "$T/fw" -type f | wc -l) files"
	# a board's other firmware directories, where its board.dts names one as a section's firmware (gpu { firmware =
	# "fw-gpu"; }: the OnePlus 10 Pro's A730 files), beside fw/ and as plain
	for dir in "$IOS_REPO/firmware/$BOARD"/fw-*/; do
		[ -d "$dir" ] || continue
		name=$(basename "$dir")
		rm -rf "${T:?}/$name"
		cp -r "$dir" "$T/$name"
		PLAIN+=(--plain "$name")
		echo "  firmware of $BOARD: $name, $(find "$T/$name" -type f | wc -l) files"
	done
else
	echo "root26-darwin.sh: no phone's firmware in the image (board: ${BOARD:-none}; firmware/BOARD/fw/): no GPU, no Wi-Fi" >&2
fi
# the audio server's output device (inj26.sh): arm64e, in place of 16.5's arm64 one, which the audio server cannot load;
# the system image links /System/Library/Audio/Plug-Ins/HAL/HakiosAudio.driver to it (mkimage26.py)
mkdir -p "$T/lib/HakiosAudio.driver"
cp "$OBJ/HakiosAudio" "$T/lib/HakiosAudio.driver/HakiosAudio"
cp "$RN/../components/audio/audio_plugin.plist" "$T/lib/HakiosAudio.driver/Info.plist"
# VideoToolbox's HEVC encoder (inj26.sh); the system image links /System/Library/VideoEncoders/H264H7.videoencoder to it
cp "$OBJ/H264H7.videoencoder" "$T/lib/H264H7.videoencoder"
# Arcturus Engine plug-in (darwin/userland/arcturus.sh): installed as /hakios/lib/ArcturusEngine.bundle, with
# HakiosMetal.bundle symlinked to it so flashed system images (/System/Library/Extensions/HakiosMetal.bundle)
# resolve directly to ArcturusEngine.
if [ -f "$OBJ/ArcturusEngine" ]; then
	mkdir -p "$T/lib/ArcturusEngine.bundle"
	cp "$OBJ/ArcturusEngine" "$T/lib/ArcturusEngine.bundle/ArcturusEngine"
	cp "$IOS_REPO/graphics/arcturus/runtime/ArcturusEngine.plist" "$T/lib/ArcturusEngine.bundle/Info.plist"
	ln -sfn ArcturusEngine.bundle "$T/lib/HakiosMetal.bundle"
	echo "  Arcturus Engine: lib/ArcturusEngine.bundle (HakiosMetal.bundle -> ArcturusEngine.bundle)"
fi

# mkjobs.py looks for the cryptexes beside the root filesystem, as ios165/ has them
S=$IOS/jobsrc
rm -rf "$S"; mkdir -p "$S"
ln -s "$IOS/rootfs" "$S/rootfs"
ln -s "$IOS/cryptex/os" "$S/cryptex"
ln -s "$IOS/cryptex/app" "$S/cryptex-app"

J=$IOS/jobs26
rm -rf "$J"
mkdir -p "$J"
cp "$US/launchd/demo.plist" "$J/"
# iOS 26's launchd, on a normal boot, refuses to start a job whose program is not a platform binary
# ("unexpected exec of non-platform binary: /hakios/sbin/init"); the kernel's AMFI stand-in takes a
# signature marked ad hoc (CodeDirectory flag CS_ADHOC) for one. Our programs are either unsigned or
# signed by ldid -S, which leaves the flags 0: every Mach-O here is signed again with -Cadhoc, keeping the
# entitlements it has.
ENT=$(mktemp)
python3 - "$T" <<'PY' | while read -r f; do
import os, struct, sys
for d, _, names in os.walk(sys.argv[1]):
    for n in names:
        p = os.path.join(d, n)
        if os.path.islink(p) or not os.path.isfile(p):
            continue
        with open(p, 'rb') as f:
            h = f.read(4)
        if len(h) == 4 and struct.unpack('<I', h)[0] == 0xfeedfacf:
            print(p)
PY
	"$LDID" -e "$f" > "$ENT" 2>/dev/null || : > "$ENT"
	if [ -s "$ENT" ]; then "$LDID" -Cadhoc -S"$ENT" "$f"; else "$LDID" -Cadhoc -S "$f"; fi
	echo "  signed ad hoc: ${f#$T/}"
done
rm -f "$ENT"
# The audio server (audiomxd, Darwin 26's) with its output device above: volume, the slider in Control Center and the
# sound of a timer depend on it. bluetoothd stays enabled: without it audiomxd asks for com.apple.bluetooth.xpc
# thousands of times a second.
# BTAudioHALPlugin.driver is in the system image (select-system.py AUDIO) and the audio server loads it beside
# HakiosAudio.driver: the two are separate HAL plug-ins, and no step here disables either. The plug-in's own
# XPC service, com.apple.BTAudioHALPlugin.xpc, is one of bluetoothd's Mach services, so no separate job is added.
# Name ScreenTimeAgent explicitly to preserve its app monitor and migration LaunchEvents.
# Older software-rendered builds saw sustained CPU load. Keep an opt-out for regression tests.
omit_jobs=()
if [ "$BOARD" = negroni ] && [ "${SCREENTIME:-1}" = 1 ]; then
	JOBS="$JOBS com.apple.ScreenTimeAgent"
else
	omit_jobs+=(com.apple.ScreenTimeAgent)
fi
# Battery usage (Settings > Battery): the power log, PerfPowerServices, as on an iPhone. A named job, so --rest
# neither strips its KeepAlive nor brings PerfPowerServicesExtended along (mkjobs.py restarts it if it exits while
# its databases are busy at start-up).
JOBS="$JOBS com.apple.PerfPowerServices"
# locationd is allowed out of mkjobs.py's DENY: without its job Location Services never start (the toggle in
# Settings does nothing, no app gets a position), and mkimage26 only puts /usr/libexec/locationd (40 MB) in the
# image when a job names it. Its Mach services stay on demand (--rest), so it runs only when an app asks.
# shellcheck disable=SC2086  # (JOBS is a list of labels)
(cd "$US" && ALLOW="audio bluetooth locationd ${ALLOW:-}" ./mkjobs.py --rest "$S/rootfs" "$J" $JOBS)
if [ "$BOARD" = negroni ] && { [ ! -s "$S/rootfs/usr/sbin/bluetoothd" ] || [ ! -s "$J/com.apple.bluetoothd.plist" ]; }; then
	echo "root26-darwin.sh: missing bluetoothd or its launch job. Extract usr/sbin/bluetoothd and System/Library/LaunchDaemons/com.apple.bluetoothd.plist from the matching restore image and rebuild the system image." >&2
	exit 1
fi
for job in "$J"/*audiomxd* "$J"/*bluetoothd*; do
	if [ -e "$job" ]; then echo "  job $(basename "$job")"; fi
done
# backboardd's job keeps com.apple.libEDR.Notification: libhakios.dylib starts libEDR's server inside backboardd
# (inject.c edr_server_start), as CoreBrightness does on an iPhone and cannot here (it has no display to run).
# Taken out of the job before that server existed: launchd kept the port, queued every request, and CoreAnimation
# waited out libEDR's timeout (about 40 s) holding the lock its display thread needs. Out of the job with no server,
# CoreAnimation asked libEDR for a client again each time it wanted the display's EDR state, 44 times a second.
# airplayd: it needs /System/Library/Audio/Plug-Ins/HAL/AirPlayHalogen.driver, which this firmware has not got;
# its endpoint manager fails, and stopping a UGL server that never started dies of a NULL (SIGSEGV), every 5 s.
# The feature that has it run, AirPlay/airplayd, is off below: the audio server keeps the routes itself.
# (airplayd stays: it died as it started for want of its audio plug-in, AirPlayHalogen.driver, which the system
# image now has (select-system.py AUDIO); without the job audiomxd looked its service up in a loop, a core and a
# half of audiomxd and launchd busy for nothing whenever anything looked for AirPlay routes.)
for job in "${omit_jobs[@]}"; do
	rm -f "$J/$job.plist" && echo "  no job $job"
done
# The last migration: the first generation's var/ says 20F66 (16.5), so iOS 26 took itself for just updated
# and ran DataMigrator, a progress bar on the screen in place of the lock screen. It is this build's own.
#
# MIGRATION_FROM=BUILD writes that build instead, which makes the system think it has just been updated
# FROM it and run the migration once. That is not a cosmetic difference: the account types this phone has
# none of -- ZACCOUNTTYPE is empty on every boot, so no client is ever authorized for the iTunes type, so
# AMS has no account, so the App Store never leaves its first launch phase -- are made by accountsd's own
# ACDDatabaseInitializer, and nothing ever asks it for them here (measured: its
# updateDefaultContentIfNecessary: is never entered). A migration is what asks.
python3 - "$T/var/mobile/Library/Preferences/com.apple.migration.plist" "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" "${MIGRATION_FROM:-}" <<'PY'
import plistlib, sys
build = plistlib.load(open(sys.argv[2], 'rb'))['ProductBuildVersion']
last = sys.argv[3] if len(sys.argv) > 3 and sys.argv[3] else build
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'LastSystemVersion': last, 'DMLastMigrationResults': {'success': True, 'buildVersion': last}}, f,
                  fmt=plistlib.FMT_BINARY)
PY
# Messages' banners: IMDPersistence posts no notification for a message while it believes a migration is under way,
# which it decides by kIMDPersistenceLastBuild in com.apple.imdsmsrecordstore against this build. Messages' own
# migration plug-in writes it after an install or an update, and none runs here, so this image's build is written
# for it. The domain is read for the current host: mobile's Preferences, and ByHost under the empty host id Darwin 26
# gives (as com.apple.migration is in userland/userland/build.sh), both written. After the idea of the OnePlus Nord 2
# port's 0277y (frxncyyy/ios-denniz), which found the check on its phone; not yet seen on ours.
python3 - "$T/var/mobile/Library/Preferences" "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" <<'PY'
import os, plistlib, sys
build = plistlib.load(open(sys.argv[2], 'rb'))['ProductBuildVersion']
os.makedirs(os.path.join(sys.argv[1], 'ByHost'), exist_ok=True)
for name in ('com.apple.imdsmsrecordstore.plist', 'ByHost/com.apple.imdsmsrecordstore..plist'):
    with open(os.path.join(sys.argv[1], name), 'wb') as f:
        plistlib.dump({'kIMDPersistenceLastBuild': build}, f, fmt=plistlib.FMT_BINARY)
print('root26-darwin.sh: Messages told its last build is ' + build)
PY
# (the walk that fills var.skel was earlier in this script: listed by hand)
for name in com.apple.imdsmsrecordstore.plist ByHost/com.apple.imdsmsrecordstore..plist; do
	rel=mobile/Library/Preferences/$name
	printf 'f\t600\t501\t501\t/private/var/%s\t/var/%s\n' "$rel" "$rel"
done >> "$T/etc/var.skel"
# appstored says "[Migrate] [Daemon] Migrations needed" at every launch and then "Attempting to load bag";
# two of its own Swift jobs then deadlock on one of its own unfair locks (measured: two threads in
# __os_unfair_lock_lock_slow whose frames land inside appstored itself), and the App Store's requests to it are
# cancelled one after another. Its own binary holds the other branch -- "[Daemon] No migration required for
# build: %{public}@" -- and what it compares against is LastOSBuildVersion in its preferences. Writing this build
# there is what takes that branch.
python3 - "$T/var/mobile/Library/Preferences/com.apple.appstored.plist" \
    "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" <<'APPSTORED_PY'
import plistlib, sys
build = plistlib.load(open(sys.argv[2], 'rb'))['ProductBuildVersion']
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'LastOSBuildVersion': build}, f, fmt=plistlib.FMT_BINARY)
print('root26-darwin.sh: appstored is told it has already migrated for build ' + build)
APPSTORED_PY
# (the walk that fills var.skel happens earlier in this script, so this one is listed by hand)
printf 'f\t644\t501\t501\t/private/var/mobile/Library/Preferences/com.apple.appstored.plist\t/var/mobile/Library/Preferences/com.apple.appstored.plist\n' >> $T/etc/var.skel

# The persona manifest. usermanagerd reads /private/var/keybags/persona.kb as it starts and aborts without
# it ("Daemon failed to load persona manifest."), and every daemon that asks it for the user's personas
# waits (runningboardd, so backboardd and SpringBoard). On an iPhone the file is left by the restore; this
# /private/var is new every boot. An empty manifest of the version Darwin 26 writes (1: a dictionary with
# UsePersonaManifestVersion, UsePersonaGenerationID and UserPersonaDictionary) has usermanagerd take its
# own way for a user without personas: "creating new set of default personas", in the kernel as well.
mkdir -p $T/var/keybags
python3 - "$T/var/keybags/persona.kb" <<'PY'
import plistlib, sys
manifest = {'UsePersonaManifestVersion': 1, 'UsePersonaGenerationID': 1, 'UserPersonaDictionary': {}}
with open(sys.argv[1], 'wb') as f:
    plistlib.dump(manifest, f, fmt=plistlib.FMT_BINARY)
PY
printf 'd\t700\t0\t0\t/private/var/keybags\nf\t600\t0\t0\t/private/var/keybags/persona.kb\t/var/keybags/persona.kb\n' >> $T/etc/var.skel
# Feature flags (/Library/Preferences/FeatureFlags is /private/var/preferences/FeatureFlags; Domain/NAME.plist,
# {feature: {Enabled: bool}}). MobileTimerFlags/core_data, on Darwin 26: off. With it, mobiletimerd keeps alarms
# and timers in a Core Data store that never finishes loading here, and answers every request "System isn't
# ready..." -- the Clock's start button and Control Center's timer do nothing. Off, it keeps them in its
# defaults, as before. On Darwin 27: on. There the timers have no other store: with core_data off
# -[MTTimerStorage coreDataReady] is always false, every request fails with MTTimerStorage error 4 and
# nothing is kept; on, the store loads (seen with 24B119: a 10-second timer ran and fired).
# AirPlay/airplayd: off. On, the audio server hands AirPlay's endpoint managers to airplayd
# (com.apple.coremedia.endpointmanager.xpc), which has no job here (above); each change of route discovery (Control
# Center, an application coming to the front) then retried that look-up about 1700 times a second for ~10 s: a core
# in audiomxd and half of one in launchd (UI-PERF-PLAN.md Task 10). Off, audiomxd keeps the endpoint managers in
# process. The table is made from these files at boot (com.apple.featureflags.shm): a change needs a restart.
# Measured with 24B119: per warm uibench pass audiomxd 0.3-1.1 s instead of 10-13 s, launchd 0.1-0.3 s instead of 4-6 s.
mkdir -p $T/var/preferences/FeatureFlags/Domain
python3 - "$T/var/preferences/FeatureFlags/Domain" "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" <<'PY'
import plistlib, sys
# (a version that cannot be read stops the build: taken for 26, Darwin 27's timers would have no store)
try:
    with open(sys.argv[2], 'rb') as f:
        major = int(plistlib.load(f)['ProductVersion'].split('.')[0])
except (OSError, KeyError, ValueError, plistlib.InvalidFileException) as e:
    raise SystemExit(f'root26-darwin.sh: the system version is not in {sys.argv[2]}: {e}')
flags = {'MobileTimerFlags': {'core_data': {'Enabled': major >= 27}}, 'AirPlay': {'airplayd': {'Enabled': False}}}
for domain, features in flags.items():
    with open(f'{sys.argv[1]}/{domain}.plist', 'wb') as f:
        plistlib.dump(features, f)
PY
printf 'd\t755\t0\t0\t/private/var/preferences/FeatureFlags\nd\t755\t0\t0\t/private/var/preferences/FeatureFlags/Domain\n' >> $T/etc/var.skel
for f in $T/var/preferences/FeatureFlags/Domain/*.plist; do
	printf 'f\t644\t0\t0\t/private/var/preferences/FeatureFlags/Domain/%s\t/var/preferences/FeatureFlags/Domain/%s\n' \
		"${f##*/}" "${f##*/}" >> $T/etc/var.skel
done
# PosterBoard: a first wallpaper that draws without Metal, the collections poster (src: components/wallpaper/inject_poster.c)
echo "/hakios/lib/libhakios-poster.dylib PosterBoard" >> $T/etc/inject.conf
# CollectionsPoster, the WallpaperKit extension that draws the collections poster (src: components/wallpaper/inject_wallpaper.m)
echo "/hakios/lib/libhakios-wallpaper.dylib CollectionsPoster" >> $T/etc/inject.conf
# BlueTool: the job bluetoothd asks to boot its controller, which here the kernel boots itself (the board's
# Bluetooth driver, bsd/dev/board/bt_qca6490.c on negroni: bt=2). Answered by kern.hakios.bt_state, and when the
# controller is down the kernel is asked to bring it up again through a write to /dev/btwake
# (src: darwin/userland/inject_bluetool.c)
echo "/hakios/lib/libhakios-bluetool.dylib BlueTool" >> $T/etc/inject.conf
# Bluetooth identity, keychain and preferences:
# - bluetoothd and BlueTool are Apple's binaries in the system image. The ad hoc re-signing above walks $T, this
#   small image, only: neither daemon is touched, so their signed identity, entitlements and keychain access
#   groups (bluetoothd's com.apple.bluetooth among them) stay as Apple signed them for securityd.
# - With var_apfs=1 (negroni's boot arguments) /private/var is the APFS data volume on the flash: Keychains/
#   (securityd's database, where bluetoothd keeps Classic link keys and BLE LTKs) and
#   preferences/SystemConfiguration/preferences.plist (SCPreferences/configd: the Bluetooth switch and the
#   device name) are kept between boots. var_store_keychain=1 is only for the archive path (var_store=1 without
#   var_apfs), which leaves /private/var/Keychains out unless asked for (src: init/var_store.c). Whether
#   bluetoothd reaches its keychain items at runtime is unverified until a pair/reboot test.
# Their jobs come from --rest like the other on-demand daemons (mkjobs.py's Darwin 26+/27 DENY no longer excludes
# bluetoothd); OSLOG="com.apple.bluetoothd com.apple.BlueTool" (the labels, exactly) adds their os_log to the console.
# SpringBoard: the Dynamic Island, round the camera's punch hole (src: components/island/inject_island.c), on a phone
# whose camera hole is in the middle of the top edge: a fact of the board, said by "island=1" among its board.dts
# boot { bootargs } (tools/boards.py show). The OnePlus 10 Pro's hole is at the left: none.
if [ -n "$BOARD" ] && python3 "$IOS_REPO/tools/boards.py" show "$BOARD" 2> /dev/null | grep -q '^[[:space:]]*bootargs = .*"island=1"'; then
	echo "/hakios/lib/libhakios-island.dylib SpringBoard" >> $T/etc/inject.conf
	echo "  the Dynamic Island (board $BOARD)"
fi
# SpringBoard: display mode changes that complete, there being no display driver to say so (src:
# components/brightness/inject_backlight.c)
echo "/hakios/lib/libhakios-backlight.dylib SpringBoard" >> $T/etc/inject.conf
# The brightness slider (Control Center in SpringBoard, Settings) and Auto-Brightness, to the kernel's
# hw.backlight; backboardd for CoreBrightness's own side (src: components/brightness/inject_brightness.c). It does
# nothing where the kernel has no backlight (boot-arg backlight=0).
echo "/hakios/lib/libhakios-brightness.dylib SpringBoard backboardd Preferences" >> $T/etc/inject.conf
# cameracaptured, iOS 27's camera daemon: the flashlight's server given the kernel's flashlight (src:
# components/camera/src/inject_capture.c). It does nothing where the kernel has none (boot-arg torch=3).
# nebulad makes and steadies Time-lapse's movies: the same stabilizer as cameracaptured's.
echo "/hakios/lib/libhakios-capture.dylib cameracaptured nebulad" >> $T/etc/inject.conf
echo "/hakios/lib/libhakios-irisdec.dylib videocodecd" >> $T/etc/inject.conf
# Camera.app: its preview's picture given a size where AVFoundation leaves it none, and HDR video offered, in Settings as well
# (components/camera/src/inject_camera_app.c)
echo "/hakios/lib/libhakios-camapp.dylib Camera Preferences" >> $T/etc/inject.conf
# locationd: its Mescal signer refused before it asks fairplayd, which never answers here and would hold one of
# locationd's silos, and every client behind it, for good (src: components/location/inject_locationd.c)
echo "/hakios/lib/liblocationd-silo.dylib locationd" >> $T/etc/inject.conf
# mobileactivationd: Apple's own hactivation path taken, so the phone reports Activated, which
# profile installation and the account layer insist on (src: components/apple-id/src/inject_mad.c)
echo "/hakios/lib/libhakios-mad.dylib mobileactivationd" >> $T/etc/inject.conf
# profiled: the device-recertify gate forced YES, so a profile from an OTA profile service (appdb and the
# like) installs; the posted machine info is self-signed by profiled (src: components/apple-id/src/inject_profiled.c)
echo "/hakios/lib/libhakios-prof.dylib profiled" >> $T/etc/inject.conf
# gpsd, the GNSS daemon locationd's GPS provider talks to: our GNSS device in place of libolaf, whose receiver is
# on the iPhone 11 baseband's PCIe and is not here (src: components/location/gnss_device.cpp). Without it gpsd's PCIe
# open fails, its queue watchdog ends it after ~70 s and launchd restarts it, for ever.
echo "/hakios/lib/libhakios-gnss.dylib gpsd" >> $T/etc/inject.conf
# locationd itself (src: components/location/inject_locationd_gnss.c): without it, it dies on clients that are gone before
# their registration, talks to gpsd in a protocol gpsd does not serve, and blocks every client behind its
# harvest controller's send to fairplayd, which exits as soon as it starts here.
echo "/hakios/lib/libhakios-locationd.dylib locationd" >> $T/etc/inject.conf
# Weather and the programs of its bundle that link WeatherCore (and the two others that do): the state Weather
# saves written in the order it is read, so it reads back at launch (darwin/userland/inject_weather.c; WeatherCore's
# part in every one of them, Weather's own only in Weather)
echo "/hakios/lib/libhakios-weather.dylib Weather WeatherWidget WeatherIntents WeatherAppIntents WeatherDiagnosticExtension WeatherPoster Fitness" >> $T/etc/inject.conf
# The App Store, Apple ID sign-in and every program that signs with AMS Mescal (components/apple-id/src/, tools/sapd/README.md):
# the store library in the store's processes, so the storefront-token request is signed and amp-api returns the
# catalog (inject_store.c; jetpackassetd fetches the packs that draw Today).
# STORE_FROM_VAR=1 (a diagnostic image) puts the store library in /var instead, with a copy of it in var.skel so it is
# always there at the first exec. /var is writable and kept across runs, so the library can be replaced over SSH
# between two launches of the App Store -- a change to it then costs a rebuild of one dylib and a kill, not a new
# image and a new boot (the difference is about eight minutes a question).
STORE_PROCS="appstored amsaccountsd AppStore accountsd jetpackassetd"
if [ -n "${STORE_FROM_VAR:-}" ]; then
	mkdir -p $T/var/hakios
	cp "$OBJ/libhakios-store.dylib" $T/var/hakios/libhakios-store.dylib
	printf 'd\t755\t0\t0\t/private/var/hakios\n' >> $T/etc/var.skel
	printf 'f\t644\t0\t0\t/private/var/hakios/libhakios-store.dylib\t/var/hakios/libhakios-store.dylib\n' >> $T/etc/var.skel
	echo "/var/hakios/libhakios-store.dylib $STORE_PROCS" >> $T/etc/inject.conf
else
	echo "/hakios/lib/libhakios-store.dylib $STORE_PROCS" >> $T/etc/inject.conf
fi
# ... and every process that signs with AMS Mescal, not only the App Store: Weather and its widget (their
# forecast requests are Mescal-signed the same way), WeatherKit's auth service (Maps' weather badge:
# WeatherKit in Maps asks com.apple.weatherkit.authservice for its token, and the service's AMS request
# for it is Mescal-signed; Maps itself signs nothing), and the media and store clients whose own CoreFP
# returns -42184 here -- the signature goes to sapd in all of them.
# (amsaccountsd/accountsd/jetpackassetd already carry libhakios-store, which covers their signing, so they
# are not listed again here.)
# EVERY background daemon that links AppleMediaServices, found by scanning the rootfs for the dependency:
# of the executables that link it, these are ALL the daemons (not one left out), plus the media apps. The
# rest of the AMS linkers are settings bundles and UI/engagement extensions that do not sign, and would not
# fit in the kernel's 4 KB exec_inject buffer. The library activates only where the AMS Mescal classes are
# present (components/apple-id/src/inject_mescal.m), so a daemon that links AMS for other reasons but has no Mescal
# class gets the library loaded yet takes no hook. IMPORTANT: loading the library is NOT free -- its
# constructor still runs at dlopen during the host's launch. In locationd this DEADLOCKS startup: a
# stackshot (24.11) showed libhakios-mescal.dylib loaded in locationd (image 0x103480000, UUID
# 02345c7a...) with ALL of locationd's service threads blocked on user locks (kThreadWaitUserLock), so
# locationd never serviced a single client request (every CLLocationManager query hung) and GPS could not
# work. locationd signs gs-loc by a different path (NOT the AMSMescalSession sapd hook), so it never needed
# this inject. => locationd is REMOVED from the list below. demod/momentsd are kept (no observed hang); if
# a non-signing daemon ever hangs the same way, drop it here too.
echo "/hakios/lib/libhakios-mescal.dylib appstored itunesstored itunescloudd storekitd storekitagent gamed musicd videosubscriptionsd bookassetd bookdatastored promotedcontentd sportsd watchlistd attributionkitd appinstallationmetricsd managedappdistributiond askpermissiond mediasetupd appconduitd appmanagedfeaturesd companiond demod momentsd networkserviceproxy AppStore MobileStore Music Books News Podcasts Weather WeatherWidget com.apple.weatherkit.authservice Stocks StocksWidget" >> $T/etc/inject.conf
# sapd, the SAP/Mescal signer the library above POSTs to at 127.0.0.1:8099: ipatool's engine -- Apple's macOS
# CoreFP run in a Unicorn x86 emulator -- cross-built for ios/arm64 (tools/sapd/build-ios.sh). It and its SAP asset
# files are too big for this image (the loader takes kernel and RAM disk in one download of at most 62 MB, which
# this image nearly fills), so they are in the system image on the flash: mkimage26.py puts them at /usr/local/sapd
# and /usr/local/sapd-home, and refuses to make a system image without them. The job list below starts it. Its
# state (the Apple ID session: /private/var/local/sapd/ipatool-keyring) is the user's, on the data volume, made
# by sapd itself. sapd does the small SAP setup handshake with Apple (fpinit/mzstatic) over the phone's own Wi-Fi.
# fairplayd.H2 declines to serve FairPlay here and exits at once, so an AMS thread blocks for ever on a
# FairPlay MIG RPC and the whole App Store bootstrap stalls behind it. Inside fairplayd.H2 this takes the
# com.apple.fairplayd service over and answers every routine with a MIG error, so each AMS FairPlay call
# fails fast and the catalog proceeds (components/apple-id/first-generation/inject_fairplay.c; HAKIOS_FP_WATCH_ONLY=1 reverts to watching).
echo "/hakios/lib/libhakios-fairplay.dylib fairplayd.H2" >> $T/etc/inject.conf
# The store library's settings, in the file it reads on the phone (/var/hakios-store.conf, from the image, so it is
# there before the daemons start; each process reads it once):
# - HAKIOS_MAKE_TYPES=1: accountsd builds its default content -- 55 account types, the iTunes Store among them --
#   which this phone has never had, and without which no client is authorized for a type and AMS has no account;
# - HAKIOS_FAKE_MEDIA_TOKEN=1: Today asks for a media token before it builds any request, which fails without a
#   Secure Enclave; the library answers with one it makes, and the request goes out;
# - HAKIOS_NO_APPSSO=1: CFNetwork's AppSSO check fails here (-1000), and jetpackassetd then never fetches Today's packs;
# - HAKIOS_FIX_ICONS=1: amp-api's placeholder iconArtwork pointed at the real artwork beside it.
printf '%s\n' HAKIOS_MAKE_TYPES=1 HAKIOS_FAKE_MEDIA_TOKEN=1 HAKIOS_NO_APPSSO=1 HAKIOS_FIX_ICONS=1 > $T/var/hakios-store.conf
printf 'f\t644\t0\t0\t/private/var/hakios-store.conf\t/var/hakios-store.conf\n' >> $T/etc/var.skel
# Apple ID sign-in and iCloud: the keychain class sign-in cannot store here (components/apple-id/src/inject_kc.c),
# the App Store / Setup / akd hooks (components/apple-id/src/inject_anisette.m; GSA Anisette itself now comes
# natively from adid + FairPlayIOKit), and iCloud NAC/Absinthe + BAA/cdpd/Sign-Out hooks (inject_icloud.m).
echo "/hakios/lib/libhakios-kc.dylib akd accountsd itunesstored appstored AppStore" >> $T/etc/inject.conf
echo "/hakios/lib/libhakios-anisette.dylib akd AppStore Setup itunesstored amsaccountsd accountsd appstored" >> $T/etc/inject.conf
echo "/hakios/lib/libhakios-icloud.dylib Preferences accountsd appleaccountd akd cdpd cloudd ind familycircled Setup" >> $T/etc/inject.conf
# The kernel matches executable names, not the build template's @apps token.
python3 - "$T/etc/inject.conf" "$IOS/rootfs" <<'PY'
import pathlib, plistlib, sys
conf, root = map(pathlib.Path, sys.argv[1:])
names = set()
for base in ('Applications', 'private/var/staged_system_apps'):
    for info in (root / base).glob('*.app/Info.plist'):
        with info.open('rb') as f:
            info = plistlib.load(f)
            name = info.get('CFBundleExecutable') if 'hidden' not in info.get('SBAppTags', []) else None
        if name and ' ' not in name:        # (names are separated by blanks in kern.exec_inject)
            names.add(name)
# (none found is a root file system that is not there: an image without the status bar in any application)
if not names:
    raise SystemExit(f'root26-darwin.sh: no applications in {root}/Applications: @apps would name none')
lines = []
for line in conf.read_text().splitlines():
    words = line.split()
    if '@apps' in words:
        words = [word for word in words if word != '@apps'] + sorted(names)
    lines.append(' '.join(words))
text = '\n'.join(lines) + '\n'
if len(text.encode()) >= 4096:
    raise SystemExit('inject.conf exceeds kern.exec_inject capacity')
conf.write_text(text)
PY
# SETTINGS_NUDE=1: Preferences gets none of our injected libraries, to tell a white Settings screen that is
# our doing from one that is the system's. Done after @apps is expanded, so it strips the explicit name too.
if [ -n "${SETTINGS_NUDE:-}" ]; then
	sed_inplace 's/ Preferences\b//g' "$T/etc/inject.conf"
	sed_inplace '/\.dylib[[:space:]]*$/d' "$T/etc/inject.conf"
	echo "root26-darwin.sh: Preferences gets none of our libraries (SETTINGS_NUDE)"
fi
# chronod's CoreDuet store cannot create its missing parent directories in the fresh RAM /var.
printf 'd\t755\t501\t501\t/private/var/mobile/Library/CoreDuet\nd\t755\t501\t501\t/private/var/mobile/Library/CoreDuet/Knowledge\n' >> $T/etc/var.skel
# CONSOLE_LOG="NAME ...": these programs get libhakios-console.dylib (standard error on the console; with
# boot-arg exec_env=NAME,...:OS_ACTIVITY_DT_MODE=1 their os_log as well)
if [ -n "${CONSOLE_LOG:-}" ]; then
	echo "/hakios/lib/libhakios-console.dylib $CONSOLE_LOG" >> $T/etc/inject.conf
fi
# PRIVATE_LOG=1: os_log's private arguments shown (com.apple.system.logging's Enable-Private-Data): what "<private>" hides,
# for a diagnostic image only
if [ -n "${PRIVATE_LOG:-}" ]; then
	mkdir -p $T/var/preferences/Logging
	python3 - "$T/var/preferences/Logging/com.apple.system.logging.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'Enable-Private-Data': True}, f)
PY
	printf 'f\t644\t0\t0\t/private/var/preferences/Logging/com.apple.system.logging.plist\t/var/preferences/Logging/com.apple.system.logging.plist\n' >> $T/etc/var.skel
fi
# LOGGING_DEBUG="SUBSYSTEM ...": os_log of those subsystems at every level, Debug included (on the console
# with boot-arg exec_env=NAME:OS_ACTIVITY_DT_MODE=1); /Library/Preferences is /private/var/preferences
for subsystem in ${LOGGING_DEBUG:-}; do
	mkdir -p $T/var/preferences/Logging/Subsystems
	python3 - "$T/var/preferences/Logging/Subsystems/$subsystem.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'DEFAULT-OPTIONS': {'Level': {'Enable': 'Debug', 'Persist': 'Debug'}}}, f)
PY
	printf 'f\t644\t0\t0\t/private/var/preferences/Logging/Subsystems/%s.plist\t/var/preferences/Logging/Subsystems/%s.plist\n' \
		"$subsystem" "$subsystem" >> $T/etc/var.skel
done
# what is running, at the start and twice later (net_test waits out its 60 s with no Wi-Fi);
# RC_JOBS=FILE: that file instead (e.g. gestures by rwtouch)
if [ -n "${RC_JOBS:-}" ]; then
	cp "$RC_JOBS" $T/etc/rc.jobs
else
cat > $T/etc/rc.jobs <<'EOF'
# iOS 26/27: towards SpringBoard
/bin/ps -A
# (with wifi=1: en0 configured by configd's own Wi-Fi service, or else DHCP asked for it; without, nothing)
/hakios/bin/net_test wifi
/hakios/bin/net_test waitaddr en0 60
/bin/ps -A
/hakios/bin/net_test waitaddr en0 60
/bin/ps -A
EOF
fi
# (first: /private/var saved as the run ends, with boot-arg var_store=1; without it var_store ends at once)
# (then the package manager's prefix made ready, as 16.5's job lists did: prep.sh runs usr/libexec/firmware, which puts
#  "firmware 27.2" and the cy+ packages into dpkg's database -- what most tweaks depend on ("Depends: firmware (>= 15.0)"),
#  and which no job of iOS 27 ran, so apt called every such package not installable -- and registers the prefix's own
#  applications; the prefix is in every system image, an input of tools/build-image)
# (the job runner, init.c run_command, is not a shell: a line is words and an optional final "&", with ">> FILE"
#  the one redirect; no "[ -x ]", no env prefix. sapd, the App Store's signer, is a plain program of the system image
#  whose output is appended to /var; it sets its own HOME to /usr/local/sapd-home beside it, since the runner forces
#  HOME=/var/mobile. xtra_fetch waits, at a minute's pace, for the modem's GNSS receiver, which is there with modem=1 alone.)
{ echo "/hakios/bin/var_store watch &"; echo "/var/jb/bin/sh /var/jb/prep.sh &"; echo "/usr/local/sapd >> /var/sapd.log &"; echo "/hakios/bin/xtra_fetch >> /var/xtra.log &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
# (and sweetd, when it is in the image, before everything else: it waits for en2 by itself, and the job list's
# job, com.hakios.demo, leaves its process group behind when it ends. From here rather than a job of its own: the
# jobs are in the system image, and this list is in the small one)
if [ -f "$T/bin/sweetd" ]; then
	{ echo "/hakios/bin/sweetd &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
fi
# The image is what somebody would be handed to run this on a second phone, and two of the things put in it
# are secrets: the Wi-Fi network's name and passphrase, and this machine's ssh keys. One small file each in
# an image of megabytes: said here, and the image is then readable by its owner alone.
secrets=
[ -f "$T/fw/network" ] && secrets="$secrets fw/network (the name and passphrase of your Wi-Fi)"
[ -f "$T/etc/ssh/dropbear_ed25519_host_key" ] && secrets="$secrets /etc/ssh/dropbear_ed25519_host_key (a private key)"
(
	if [ -n "$secrets" ]; then umask 077; fi
	python3 "$IOS_REPO/tools/apfs/mkapfs.py" -z "${PLAIN[@]}" -o "$IOS/root26-darwin.apfs" hakios="$T" | tail -1
)
if [ -n "$secrets" ]; then
	chmod 600 "$IOS/root26-darwin.apfs"
	echo "root26-darwin.sh: this image carries:$secrets"
	echo "root26-darwin.sh: do not pass it on as it is; SHARE=1 builds the same image without them."
fi
ls -la "$IOS/root26-darwin.apfs"

# The RAM part of a boot whose system image is on the phone's flash (boot-arg root_apfs=DEV): the kernel's first
# root, the resident RAM disk md0 -- stage0 as /sbin/launchd, which mounts this small image on /hakios, and the
# mount points it and init use. init gives it up for the system image on the flash (init/init.c,
# flash_root), and it stays under that one's /private/preboot.
F=$IOS/flashboot-tree
rm -rf "$F"
mkdir -p "$F/sbin" "$F/hakios" "$F/dev" "$F/flash"
cp "$OBJ/stage0" "$F/sbin/launchd"
python3 "$IOS_REPO/tools/apfs/mkapfs.py" -o "$IOS/flashboot.apfs" Boot="$F" | tail -1
# (said again last: the warning above scrolls by in the middle of the build, and an image without the GPU's firmware
# boots to the software renderer, a run's worth of measurements of nothing)
if [ ${#PLAIN[@]} = 0 ]; then
	echo "root26-darwin.sh: NO FIRMWARE in this image (board: ${BOARD:-none}; export HAKIOS_DEVICES?): no GPU, no Wi-Fi" >&2
fi
