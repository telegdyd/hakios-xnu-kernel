#!/bin/bash
# apfs-grow against what is not ours: volumes of several sizes are filled by apfs-wtest, grown, and then
#   - apfsck (apfsprogs) finds them sound, before anything else is written and after
#   - what depends on the size is what mkapfs gives a new container of that size
#   - every file and attribute is as it was (apfs-tool census, with a sum of the contents)
#   - the grown volume takes a further round of random operations, checked against apfs-wtest's model
# usage: tools/apfs/test-grow.sh DIR_WITH_APFSPROGS [WORK]      (sparse images: a few hundred MB written)
set -eu
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROGS=$1
W=${2:-$(mktemp -d)}
mkdir -p "$W"
bash "$HERE/build-grow.sh" "$W/apfs-grow"
APFS_SRC="$HERE/../../fs/apfs" bash "$HERE/build-wtest.sh" "$W/apfs-wtest"
SRC=$HERE/../../fs/apfs
cc -std=c11 -O2 -w -I"$HERE/host-shim" -c -o "$W/deflate.o" "$SRC/apfs_deflate.c"
cc -std=c11 -D_DEFAULT_SOURCE -O2 -w -I"$SRC" -I"$HERE" -o "$W/apfs-tool" "$HERE/apfs-tool.c" "$SRC/apfs_lib.c" "$SRC/apfs_write.c" \
	"$SRC/apfs_store.c" "$SRC/apfs_zbitmap.c" "$W/deflate.o" -lz -lcrypto -pthread
one() {
	local from=$1 to=$2 seed=$3 i="$W/$1-$2.img" new="$W/$1-$2.new"

	rm -f "$i"* "$new"
	truncate -s $((from * 4096)) "$i"
	truncate -s $((to * 4096)) "$new"
	"$PROGS/mkapfs/mkapfs" -s -L Data "$i" > /dev/null
	"$PROGS/mkapfs/mkapfs" -s -L Data "$new" > /dev/null
	"$W/apfs-wtest" ops2 "$i" 4000 "$seed" > /dev/null
	"$PROGS/apfsck/apfsck" -cuw "$i"
	"$W/apfs-tool" census "$i" > "$i.before"
	truncate -s $((to * 4096)) "$i"
	"$W/apfs-grow" grow "$i" "$to" > "$i.grow"
	"$PROGS/apfsck/apfsck" -cuw "$i"
	"$W/apfs-tool" census "$i" > "$i.after"
	cmp "$i.before" "$i.after"
	# (the free count and where the pool lies are the volume's own. The checkpoint rings stay as they were made: a commit
	# takes half the free queues' node limit at most, some 260 blocks, three times over, of the 5904 an 8 GiB volume has)
	sizes() { "$W/apfs-grow" info "$1" | sed -E 's/, free [0-9]+//; s/ from [0-9]+//g; s/; next xid.*//; s/rings: [^;]*; //'; }
	diff <(sizes "$i") <(sizes "$new")
	"$W/apfs-wtest" commit "$i" 40 > /dev/null
	"$W/apfs-wtest" files "$i" 200 "$seed" > /dev/null
	"$PROGS/apfsck/apfsck" -cuw "$i"
	echo "PASS $from -> $to blocks: $(wc -l < "$i.before") entries the same; $(tail -4 "$i.grow" | head -1)"
	rm -rf "$i"* "$new"
}
one 65536 131072 1 &
one 262143 1048579 2 &
one 2097147 13300219 3 &
one 2097659 13300219 4 &
fails=0
for j in $(jobs -p); do wait "$j" || fails=$((fails + 1)); done
[ $fails = 0 ] && echo "test-grow: all passed" || { echo "test-grow: $fails FAILED (left in $W)"; exit 1; }
