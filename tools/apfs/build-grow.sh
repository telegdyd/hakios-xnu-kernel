#!/bin/bash
# Build apfs-grow (a container made larger) from the kernel's own files: tools/apfs/build-grow.sh [OUT]
set -eu
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
SRC=$HERE/../../fs/apfs
OUT=${1:-$HERE/../../apfs-work/apfs-grow}
mkdir -p "$(dirname "$OUT")"
OBJ=$(mktemp -d)
trap 'rm -rf "$OBJ"' EXIT
cc -std=c11 -O2 -w -I"$HERE/host-shim" -c -o "$OBJ/apfs_deflate.o" "$SRC/apfs_deflate.c"
# (apfs_w.c is taken into apfs-grow.c whole)
cc -std=c11 -D_DEFAULT_SOURCE -O2 -g -Wall -Wextra -Wno-unused-parameter -I"$SRC" -I"$HERE" ${TOOL_CFLAGS:-} -o "$OUT" \
	"$HERE/apfs-grow.c" "$SRC/apfs_node.c" "$SRC/apfs_bt.c" "$SRC/apfs_fsw.c" "$SRC/apfs_lib.c" "$SRC/apfs_zbitmap.c" \
	"$OBJ/apfs_deflate.o" -lz -lcrypto -pthread
echo "build-grow.sh: $OUT"
