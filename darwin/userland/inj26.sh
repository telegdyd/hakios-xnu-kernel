#!/bin/bash
# Our libraries for iOS 26/27, arm64e, into $OBJ (darwin/userland/env.sh): the ones the kernel inserts into
# a few processes (etc/inject.conf of the small image), and the audio server's output device.
# BUILD: the iOS build they are for (23G90 = 26.6.2, 24B119 = 27.2); default: the unpacked IPSW's.
set -e
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
sed_inplace() {
	if [ "$(uname -s)" = Darwin ]; then sed -i '' "$@"; else sed -i "$@"; fi
}
BUILD=${BUILD:-$(python3 -c "import plistlib, sys; print(plistlib.load(open(sys.argv[1], 'rb'))['ProductBuildVersion'])" "$IOS/BuildManifest.plist")}
O=$OBJ
mkdir -p "$O" "$O/src"
# $O is kept between builds, so a library that an earlier commit or a try made may still lie there. What this run makes
# is written down in .inj26.made, once all of it is made: root26-darwin.sh puts those libraries into the image, no others
MADE=$O/.inj26.made
rm -f "$MADE" "$MADE.new"
made() { while [ $# -gt 1 ]; do if [ "$1" = -o ]; then printf '%s\n' "${2##*/}" >> "$MADE.new"; fi; shift; done; }
compile() { made "$@"; "$@"; }
inj_cache=
if [ "${HAKIOS_INJ_CACHE:-0}" = 1 ]; then
	inj_cache="$RN/../tools/component_cache.py"
	: > "$O/.inj26.commands"
	queue_compile() { made "$@"; printf '%s\0' "$@" '' >> "$O/.inj26.commands"; }
	DYN="queue_compile $DYN"
else
	DYN="compile $DYN"
fi
cp "$US"/src/*.c "$O/src/"
cp "$US"/src/*.h "$O/src/"
cp -R "$US/src/board" "$O/src/"    # (the headers the libraries share with the kernel's drivers: board/input.h, ...)
# SpringBoard's methods that are replaced, at the build's addresses: only those whose code was read and
# found to do the same as on 16.5 (inject_sb.c checks each against the address it expects and leaves a
# method alone otherwise).
#   -[SBLockdownManager _setupActivationState]: the activation state an int at +8, 2 = activated
#   -[SBSetupManager _setSetupRequiredReason:]: the reason kept at +8, 0 = no setup assistant
#   +[XBApplicationSnapshotManifestImpl _outputFormatForSnapshot:]: 0 PNG, 1 ATX (ASTC, compressed on the processor),
#     3 JPEG, chosen by two flags of the device and the snapshot's opacity, as on 16.5
#   -[SBLockHardwareButton longPress:]: the side button's long press (Siri), given the gesture recognizer, as on 16.5
#   -[SBPolicyAggregator _allowsCapabilityPosterSwitcherWithExplanation:] (16.5's SBMainDisplayPolicyAggregator): a BOOL
#     and the explanation through its pointer, as on 16.5; on 27.2 the switcher is offered (HAKIOS_POSTER_SWITCHER=1):
#     with PosterBoard a launch angel again (mkimage26.py) it opens, where 16.5's is black
#   -[SBTelephonyManager _serverConnectionDidError:]: schedules _handleTelephonyDaemonRestart after 1.0 s (same
#     Mach retry loop resetting the idle timer when CommCenter is denied), verified on 24B119
SB_DEFS=()
case $BUILD in
23G90)	SB_ACTIVATION=0x22450fdc0 SB_SETUP=0x224675b68 SB_SNAPSHOT_FORMAT='' SB_LONG_PRESS='' SB_POSTER='' SB_TELEPHONY_ERROR='' ;;
24B119)	SB_ACTIVATION=0x2274356b8 SB_SETUP=0x22757d3fc SB_SNAPSHOT_FORMAT=0x2b42c8d38 SB_LONG_PRESS=0x227922350 SB_POSTER=0x2272817c4 SB_TELEPHONY_ERROR=0x227364f44 SB_DEFS=(-DHAKIOS_IOS27) ;;   # 27.2: the reason at +0x38 now; the hook passes 0 on
*)	echo "inj26.sh: no SpringBoard addresses for $BUILD: those hooks will be left alone" >&2
	SB_ACTIVATION='' SB_SETUP='' SB_SNAPSHOT_FORMAT='' SB_LONG_PRESS='' SB_POSTER='' SB_TELEPHONY_ERROR='' ;;
esac
[ -z "$SB_ACTIVATION" ] || sed_inplace -e "s/0x1c4bc8dfcUL/${SB_ACTIVATION}UL/" -e "s/0x1c4cdd3a4UL/${SB_SETUP}UL/" "$O/src/inject_sb.c"
[ -z "$SB_SNAPSHOT_FORMAT" ] || sed_inplace -e "s/0x1f1c91480UL/${SB_SNAPSHOT_FORMAT}UL/" "$O/src/inject_sb.c"
[ -z "$SB_LONG_PRESS" ] || sed_inplace -e "s/0x1c4f6ab44UL/${SB_LONG_PRESS}UL/" "$O/src/inject_sb.c"
[ -z "$SB_POSTER" ] || sed_inplace -e "s/0x1c507e0fcUL/${SB_POSTER}UL/" -e 's/"SBMainDisplayPolicyAggregator"/"SBPolicyAggregator"/' "$O/src/inject_sb.c"
[ -z "$SB_TELEPHONY_ERROR" ] || sed_inplace -e "s/0x1c4b278dcUL/${SB_TELEPHONY_ERROR}UL/" "$O/src/inject_sb.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios.dylib -framework CoreFoundation -framework IOKit -lobjc -o "$O/libhakios.dylib" "$O/src/inject.c"
# the status bar's clock past the hole punch: components/statusbar/inject_statusbar.c (16.5's statusbar.c checks 16.5's addresses)
# (what it knows of each board, user_boards.h, is made from the device packages that are there now)
"$RN/../tools/boards.py" gen --out "$O/boards" > /dev/null
$DYN "${SB_DEFS[@]}" -DHAKIOS_POSTER_SWITCHER=1 -dynamiclib -install_name /hakios/lib/libhakios-sb.dylib -framework CoreFoundation -framework IOKit -lobjc -F"$SDK/System/Library/PrivateFrameworks" -weak_framework CMPhoto -o "$O/libhakios-sb.dylib" "$O/src/inject_sb.c" -I"$O/boards" "$RN/../components/statusbar/inject_statusbar.c" "$RN/userland/heic_vt.c"
# Camera.app's preview given a size where AVFoundation leaves it none (components/camera/src/inject_camera_app.c)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-camapp.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-camapp.dylib" "$RN/../components/camera/src/inject_camera_app.c"
# (libhakios-statusbar.dylib, in every application, also names an uncaught exception on the console: darwin/userland/uncaught.c,
# and has HEIC pictures decoded by VideoToolbox rather than its tile decoder, which fails here: darwin/userland/heic_vt.c --
# in SpringBoard too, through libhakios-sb.dylib), and has CoreBluetooth's barrier wait 100 ms at most, not for ever for
# a bluetoothd that does not answer (darwin/userland/cb_barrier.c: Settings stopped as it went to the background)
# the App Store's SAP (Mescal) signature, made by sapd on the phone (tools/sapd), and the storefront it answers with
# (components/apple-id/src/inject_mescal.m and inject_store.c; root26-darwin.sh injects them into the store daemons)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-mescal.dylib -framework Foundation -framework CoreGraphics -lobjc -fobjc-arc -o "$O/libhakios-mescal.dylib" "$RN/../components/apple-id/src/inject_mescal.m"
# ... and the one keychain class Apple ID sign-in cannot store on a phone with no passcode
# (components/apple-id/src/inject_kc.c, 16.5's: it needs the prefix's MSHookFunction)
$DYN -O2 -fblocks -dynamiclib -install_name /hakios/lib/libhakios-kc.dylib -framework CoreFoundation \
	-framework Security -lobjc -o "$O/libhakios-kc.dylib" "$RN/../components/apple-id/src/inject_kc.c"
# StoreAMD + volumeStoreDownloadProduct + akd piggybacking/APS shim
# (components/apple-id/src/inject_anisette.m; talks to on-device sapd at 127.0.0.1:8099)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-anisette.dylib -framework Foundation -framework CoreGraphics -lobjc -lz -fobjc-arc \
	-o "$O/libhakios-anisette.dylib" "$RN/../components/apple-id/src/inject_anisette.m"
# iCloud NAC/Absinthe, BAA/cdpd guards, Settings sign-in & clean Sign-Out
# (components/apple-id/src/inject_icloud.m; talks to on-device sapd at 127.0.0.1:8099/absinthe-sign)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-icloud.dylib -framework Foundation -lobjc -fobjc-arc \
	-o "$O/libhakios-icloud.dylib" "$RN/../components/apple-id/src/inject_icloud.m"
$DYN -fblocks -dynamiclib -install_name /hakios/lib/libhakios-store.dylib -framework CoreFoundation -lobjc -lc++abi -framework Foundation -o "$O/libhakios-store.dylib" "$RN/../components/apple-id/src/inject_store.c"
# hactivation: inside mobileactivationd, make MobileGestalt read as a development-fused part so the daemon
# short-circuits activation state to "Activated" (ported from 16.5; unblocked the App Store there). The
# never-set-up device is otherwise Unactivated, which a real browsing iPhone never is. (root26 INJECT_MORE)
$DYN -fblocks -dynamiclib -install_name /hakios/lib/libhakios-mad.dylib -framework CoreFoundation -lobjc -Wl,-undefined,dynamic_lookup -o "$O/libhakios-mad.dylib" "$RN/../components/apple-id/src/inject_mad.c"
# profiled: an OTA-profile-service profile (appdb and the like) installs. profiled signs the machine info
# it posts with MCLockdownCopyBuiltInIdentity(), the identity Apple issues at activation; this phone has
# none, so that returns NULL and profiled says "not activated". We give profiled a self-signed device
# identity of our own to sign with (prof_identity.h, generated here), and force the recertify gate YES.
# (src: components/apple-id/src/inject_profiled.c). The identity is a throwaway, regenerated every build.
openssl req -x509 -newkey rsa:2048 -keyout "$O/prof.key" -out "$O/prof.crt" -days 3650 -nodes \
	-subj "/CN=iPhone" -sha256 >/dev/null 2>&1
openssl pkcs12 -export -inkey "$O/prof.key" -in "$O/prof.crt" -out "$O/prof.p12" \
	-passout pass:hakios -name iPhone >/dev/null 2>&1
{ echo 'static const unsigned char prof_p12[] = {'
  od -An -v -tx1 "$O/prof.p12" | awk '{for(i=1;i<=NF;i++)printf "0x%s,",$i}'; echo
  echo '};'
  echo 'static const unsigned int prof_p12_len = sizeof(prof_p12);'
  echo '#define PROF_P12_PW "hakios"'; } > "$O/prof_identity.h"
rm -f "$O/prof.key" "$O/prof.crt" "$O/prof.p12"
$DYN -fblocks -I"$O" -dynamiclib -install_name /hakios/lib/libhakios-prof.dylib -framework CoreFoundation \
	-framework Security -Wl,-undefined,dynamic_lookup -o "$O/libhakios-prof.dylib" "$RN/../components/apple-id/src/inject_profiled.c"
# fairplayd.H2 declines to serve FairPlay on this SEP-less device and exits at once, so an AMS thread
# blocks for ever on a FairPlay MIG RPC and the App Store bootstrap stalls behind it. Injected into
# fairplayd.H2, this takes com.apple.fairplayd over and answers every routine with
# a MIG error, so every AMS FairPlay call fails fast and the catalog proceeds
# (components/apple-id/first-generation/inject_fairplay.c).
$DYN -fblocks -dynamiclib -install_name /hakios/lib/libhakios-fairplay.dylib -framework CoreFoundation -framework IOKit -lobjc -Wl,-undefined,dynamic_lookup -o "$O/libhakios-fairplay.dylib" "$RN/../components/apple-id/first-generation/inject_fairplay.c"
# the layer tree of any application on the notification com.hakios.layers (rwtouch notify): inject_sb.c alone, which in a
# program that is not SpringBoard does only that (root26-darwin.sh LAYERS="NAME ...")
$DYN -dynamiclib -install_name /hakios/lib/libhakios-layers.dylib -framework CoreFoundation -framework IOKit -lobjc -o "$O/libhakios-layers.dylib" "$O/src/inject_sb.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-statusbar.dylib -framework CoreFoundation -framework IOKit -lobjc -F"$SDK/System/Library/PrivateFrameworks" -weak_framework CMPhoto -o "$O/libhakios-statusbar.dylib" -I"$O/boards" "$RN/../components/statusbar/inject_statusbar.c" "$RN/userland/uncaught.c" "$RN/userland/heic_vt.c" "$RN/userland/cb_barrier.c" "$RN/userland/cm_fusion.c"
# the audio server's output device (AudioServerPlugIn, arm64e: the audio server is): the speaker route and its
# volume, Control Center's slider included; the samples go to /dev/hakios-audio when the kernel has it
$DYN -DHAKIOS_IOS27 -bundle -framework CoreFoundation -o "$O/HakiosAudio" "$RN/../components/audio/audio_plugin.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-app.dylib -lobjc -o "$O/libhakios-app.dylib" "$O/src/inject_app.c"
# the tweak loader of the package manager's prefix (components/tweaks/inject_tweaks.c, as on 16.5): SpringBoard's library
# opens it when there is a /var/jb (inject_sb.c, load_tweaks), and etc/inject.conf names it for Settings
$DYN -dynamiclib -install_name /hakios/lib/libhakios-tweaks.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-tweaks.dylib" "$RN/../components/tweaks/inject_tweaks.c"
# ... and a tweak to check that path with (components/tweaks/tweak_test.c: Settings, hooked through ElleKit)
$DYN -dynamiclib -install_name /var/jb/usr/lib/TweakInject/hakios-tweaktest.dylib -lobjc -o "$O/hakios-tweaktest.dylib" "$RN/../components/tweaks/tweak_test.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-console.dylib -o "$O/libhakios-console.dylib" "$RN/userland/console_log.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-poster.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-poster.dylib" "$RN/../components/wallpaper/inject_poster.c"
# (WALLPAPER_PNG=FILE: that picture built into it, shown over the poster: inject_wallpaper.m's own_picture)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-wallpaper.dylib -framework Foundation -framework QuartzCore -framework CoreGraphics -lobjc \
	${WALLPAPER_PNG:+-Wl,-sectcreate,__DATA,__hakios_wall,"$WALLPAPER_PNG"} -o "$O/libhakios-wallpaper.dylib" "$RN/../components/wallpaper/inject_wallpaper.m"
# Setup: its Wi-Fi pane left out while the phone has no Wi-Fi (src: darwin/userland/inject_setup.c)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-setup.dylib -lobjc -o "$O/libhakios-setup.dylib" "$RN/userland/inject_setup.c"
# BlueTool: bluetoothd's "boot" and "init" answered by what the kernel did with the WCN6750's Bluetooth
# (darwin/userland/inject_bluetool.c)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-bluetool.dylib -o "$O/libhakios-bluetool.dylib" "$RN/userland/inject_bluetool.c"
# the Dynamic Island in SpringBoard: MobileGestalt's DeviceSupportsDynamicIsland answered yes, the island drawn black and
# placed round the camera's hole (components/island/inject_island.c)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-island.dylib -framework CoreFoundation -lobjc -Wl,-undefined,dynamic_lookup -o "$O/libhakios-island.dylib" "$RN/../components/island/inject_island.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-backlight.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-backlight.dylib" "$RN/../components/brightness/inject_backlight.c"
# the flashlight and the camera in cameracaptured, iOS 27's camera daemon: the kernel's /dev/hakios-torch and
# /dev/hakios-camera (components/camera/src/inject_capture.c; the capture device and its picture processor are 16.5's,
# components/camera/src/camera_device.c and camera_isp.c, with the iPhone 11's formats: HAKIOS_IOS27; iris_tiles.c puts
# the photograph's HEIC tiles on the phone's video encoder where the kernel has /dev/hakios-iris)
$DYN -O2 -DHAKIOS_IOS27 -dynamiclib -install_name /hakios/lib/libhakios-capture.dylib -framework CoreFoundation \
	-framework CoreMedia -framework CoreVideo -framework IOSurface -framework Foundation -framework CoreGraphics -framework Metal -lobjc -o "$O/libhakios-capture.dylib" \
	"$RN/../components/camera/src/inject_capture.c" "$RN/../components/camera/src/camera_device.c" "$RN/../components/camera/src/camera_isp.c" "$RN/../components/camera/src/camera_merge.c" "$RN/../components/camera/src/camera_blend.c" "$RN/../components/camera/src/camera_motion.c" "$RN/../components/camera/src/camera_still.c" "$RN/../components/camera/src/camera_scaler.c" "$RN/../components/camera/src/camera_depth.m" "$RN/../components/camera/src/camera_follow.c" "$RN/../components/camera/src/camera_skin.m" "$RN/../components/camera/src/camera_face.m" "$RN/../components/camera/src/camera_fit.c" "$RN/../components/camera/src/camera_matte.m" "$RN/../components/camera/src/camera_rot.m" "$RN/../components/camera/src/iris_tiles.c" \
	"$RN/../components/camera/src/hevc_encoder.c"
# Iris2 hardware HEVC/H.264 decoder for VideoToolbox in videocodecd (/dev/hakios-iris)
$DYN -O2 -DHAKIOS_IOS27 -dynamiclib -install_name /hakios/lib/libhakios-irisdec.dylib -framework CoreFoundation \
	-framework CoreMedia -framework CoreVideo -framework IOSurface -o "$O/libhakios-irisdec.dylib" \
	"$RN/../components/camera/src/iris_decoder.c"
# the HEVC encoder every program has from VideoToolbox: a plug-in of its own (components/camera/src/hevc_plugin.c)
$DYN -O2 -DHAKIOS_IOS27 -dynamiclib -install_name /hakios/lib/H264H7.videoencoder -framework CoreFoundation \
	-framework CoreMedia -framework CoreVideo -framework IOSurface -o "$O/H264H7.videoencoder" \
	"$RN/../components/camera/src/hevc_plugin.c" "$RN/../components/camera/src/iris_tiles.c" "$RN/../components/camera/src/hevc_encoder.c"
# locationd's Mescal signer given up before it waits on fairplayd for good (components/location/inject_locationd.c)
$DYN -dynamiclib -install_name /hakios/lib/liblocationd-silo.dylib -lobjc -o "$O/liblocationd-silo.dylib" "$RN/../components/location/inject_locationd.c"
# the brightness slider and Auto-Brightness to the kernel's hw.backlight (any device: components/brightness/inject_brightness.c)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-brightness.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-brightness.dylib" "$RN/../components/brightness/inject_brightness.c"
# Weather's saved state written in the order it is read (WeatherCore's AppConfiguration and five pieces of
# Weather's forecasts), so it reads back at launch with the city's sky (24B119 only: darwin/userland/inject_weather.c
# checks every word first and leaves another build alone)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-weather.dylib -o "$O/libhakios-weather.dylib" "$RN/userland/inject_weather.c"
# gpsd's GNSS device, in place of the iPhone 11's libolaf on the baseband's PCIe (components/location/gnss_device.cpp: C++,
# gnss::Device's 62-slot vtable; linked two-level to the two system libraries whose calls it interposes in gpsd)
${DYN/xnu-clang/xnu-clang++} -std=c++17 -fvisibility=hidden -dynamiclib -install_name /hakios/lib/libhakios-gnss.dylib \
	-o "$O/libhakios-gnss.dylib" "$RN/../components/location/gnss_device.cpp" "$RN/../components/location/tbd/libPCITransport.tbd" \
	"$RN/../components/location/tbd/libTelephonyUtilDynamic.tbd"
# locationd: a dead client's registration, CoreGPS's transport choice, a nil bundle path, fairplayd's lookup, the
# compass and the device's motion on the application processor, the phone's step counter
# (components/location/inject_locationd_gnss.c; linked two-level to CoreGPS for the one Swift function it replaces)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-locationd.dylib -framework CoreFoundation -o "$O/libhakios-locationd.dylib" \
	"$RN/../components/location/inject_locationd_gnss.c" "$RN/../components/location/tbd/CoreGPS.tbd"
if [ -n "$inj_cache" ]; then
	python3 "$inj_cache" compile "$XNUDEPS" "$PACSTRIP" < "$O/.inj26.commands" > "$O/.inj26.hits"
	echo "inj26: $(wc -l < "$O/.inj26.hits") verified signed outputs reused"
fi
while read -r name; do
	f=$O/$name
	if [ -n "$inj_cache" ] && grep -Fxq "$name" "$O/.inj26.hits"; then continue; fi
	pac_strip "$f"
	"$LDID" -S "$f"
	echo "  $(basename "$f"): $(file -b "$f" | cut -c1-60)"
done < "$MADE.new"
if [ -n "$inj_cache" ]; then python3 "$inj_cache" signed; fi
mv "$MADE.new" "$MADE"
