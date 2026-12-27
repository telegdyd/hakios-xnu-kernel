#!/bin/sh
# Build the native ARM64 on-device signer (sapd-ios) and prepare its macOS 27
# FairPlay/ADI assets offline on Linux, outside both source trees.
set -eu
src=$(cd "$(dirname "$0")" && pwd)
: "${SDK:?set SDK to the absolute path of the iPhoneOS16.5 SDK}"
: "${LD64:?set LD64 to the absolute path of the cctools linker}"
out=${1:?usage: build-ios.sh NEW-OUTPUT-DIRECTORY}
test -d "$SDK/System/Library/Frameworks" && test -x "$LD64" || { echo 'check SDK and LD64' >&2; exit 1; }
ldid_bin=${LDID:-$(dirname "$LD64")/ldid}
if [ ! -x "$ldid_bin" ]; then
    ldid_bin=$(command -v ldid 2>/dev/null || true)
fi
test -n "$ldid_bin" && test -x "$ldid_bin" || { echo 'check LDID (ldid not found)' >&2; exit 1; }

cache=${XDG_CACHE_HOME:-$HOME/.cache}
raw_assets="$cache/ipatool/sap/apple-assets-macos-27-26A434-arm64-v5"

test ! -e "$out" || { echo "$out already exists" >&2; exit 1; }
mkdir -p "$(dirname "$out")"
out=$(cd "$(dirname "$out")" && pwd)/$(basename "$out")
stage=$(mktemp -d "$(dirname "$out")/.sapd.XXXXXX")
work=$(mktemp -d)
trap 'rm -rf "$work" "$stage"' EXIT

# If the pinned raw macOS 27 assets are not cached yet, fetch them via ipatool.
if [ ! -f "$raw_assets/CoreFP" ] || [ ! -f "$raw_assets/FairPlayIOKit" ] || [ ! -f "$raw_assets/AppleAccount" ]; then
    cd "$work"
    module=github.com/majd/ipatool/v2@v2.8.1
    go mod download "$module"
    cp -R "$(go env GOMODCACHE)/$module" ipatool
    chmod -R u+w ipatool
    cp "$src/extract_aa.go.in" ipatool/internal/sap/assets/extract_aa.go
    mkdir -p ipatool/cmd/sap-assets
    cp "$src/cache.go.in" ipatool/cmd/sap-assets/main.go
    (cd ipatool && XDG_CACHE_HOME="$cache" go run ./cmd/sap-assets)
fi

# Cross-build the native ARM64 C/ObjC daemon without dirtying the source tree.
make -C "$src/native" \
    SDK="$SDK" \
    LD64="$LD64" \
    LDID="$ldid_bin" \
    BUILD_DIR="$work/build" \
    TARGET="$stage/sapd-ios" \
    all

# Strip ARM64e PAC instructions and emit .reloc sidecars offline.
mkdir -p "$stage/sap-cache"
python3 "$src/native/prep/prep_assets.py" \
    "$raw_assets" \
    "$stage/sap-cache/apple-assets-macos-27-26A434-arm64-v5"

mv -T "$stage" "$out"
echo "SAPD_DIR=$out"
