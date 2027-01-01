#!/bin/bash
# Transactions that free or allocate more than a commit's own limits hold, against what is not ours: the node limits of the
# free queues (functions of the volume's size: apfsck holds a volume to them) and the checkpoint rings. apfs-wtest frees
# works as the kernel does (deferred commits, by apfs_rw.c's rule); apfsck finds the volume sound after each.
#   - a phone's data volume (13300219 blocks, 406 chunks: the internal pool's queue has 3 nodes, and a commit that changes
#     every chunk's bitmap would need 4), its blocks freed all over it, and allocated all over it
#   - the same volume nearly full and its free blocks in short runs: files and attributes made on it get the longest runs
#     there are, and none is searched for so long that the rest of the system waits (phone-full)
#   - files of 20,000 runs removed and cut, in steps with others' work and commits in between, no step long (phone-big);
#     and the power going in the middle of a cut (phone-big-stop)
#   - small volumes (the main queue has 15 nodes), one file of more runs than that queue holds: removed, cut, and removed
#     with the power going in the middle
# usage: tools/apfs/test-frees.sh DIR_WITH_APFSPROGS [WORK]      (sparse images; under a minute)
set -eu
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROGS=$1
W=${2:-$(mktemp -d)}
mkdir -p "$W"
APFS_SRC=${APFS_SRC:-$HERE/../../fs/apfs} bash "$HERE/build-wtest.sh" "$W/apfs-wtest"
SRC=${APFS_SRC:-$HERE/../../fs/apfs}
cc -std=c11 -O2 -w -I"$HERE/host-shim" -c -o "$W/deflate.o" "$SRC/apfs_deflate.c"
cc -std=c11 -D_DEFAULT_SOURCE -O2 -w -I"$SRC" -I"$HERE" -o "$W/apfs-tool" "$HERE/apfs-tool.c" "$SRC/apfs_lib.c" "$SRC/apfs_write.c" \
	"$SRC/apfs_store.c" "$SRC/apfs_zbitmap.c" "$W/deflate.o" -lz -lcrypto -pthread
sound() { "$PROGS/apfsck/apfsck" -cuw "$1"; }
one() {
	local name=$1 blocks=$2 files=$3 runs=$4 how=${5:-} i="$W/$1.img"

	rm -f "$i"
	truncate -s $((blocks * 4096)) "$i"
	"$PROGS/mkapfs/mkapfs" -s -L Data "$i" > /dev/null
	if [ "$how" = full ]; then set -- full "$i" "$files" "$runs"; elif [ "${how%-stop}" = big ]; then set -- big "$i" "$runs" $([ "$how" = big ] || echo stop); else set -- frees "$i" "$files" "$runs" "$how"; fi
	"$W/apfs-wtest" "$@" > "$i.log" 2>&1 || { echo "FAIL $name: $(tail -1 "$i.log")"; return 1; }
	sound "$i" > "$i.fsck" 2>&1 || { echo "FAIL $name: apfsck: $(tail -1 "$i.fsck")"; return 1; }
	[ ! -s "$i.fsck" ] || { echo "FAIL $name: apfsck: $(tail -1 "$i.fsck")"; return 1; }
	if [ "$how" = stop ]; then
		"$W/apfs-wtest" purge "$i" >> "$i.log" 2>&1 || { echo "FAIL $name: $(tail -1 "$i.log")"; return 1; }
		sound "$i" > "$i.fsck" 2>&1 && [ ! -s "$i.fsck" ] || { echo "FAIL $name: apfsck: $(tail -1 "$i.fsck")"; return 1; }
	fi
	if [ "$how" = big-stop ]; then
		"$W/apfs-wtest" big "$i" "$runs" after >> "$i.log" 2>&1 || { echo "FAIL $name: $(tail -1 "$i.log")"; return 1; }
		sound "$i" > "$i.fsck" 2>&1 && [ ! -s "$i.fsck" ] || { echo "FAIL $name: apfsck: $(tail -1 "$i.fsck")"; return 1; }
	fi
	echo "PASS $name: $(tail -1 "$i.log")"
	rm -f "$i"*
}
# random operations against apfs-wtest's model, their blocks anywhere on a phone's volume, up to 400 to a transaction; read
# back by the reader (apfs-tool), or the power going before a commit goes out
mixed() {
	local seed=$1 crash=${2:-} i="$W/mixed-$1.img" name="mixed $1${2:+, stopped at commit $2}"

	rm -f "$i"*
	truncate -s $((13300219 * 4096)) "$i"
	"$PROGS/mkapfs/mkapfs" -s -L Data "$i" > /dev/null
	APFS_WTEST_DEFER=1 APFS_WTEST_SCATTER=1 ${crash:+env APFS_WTEST_CRASH=$crash} "$W/apfs-wtest" ops2 "$i" 6000 "$seed" 400 > "$i.log" 2>&1 ||
		{ echo "FAIL $name: $(tail -1 "$i.log")"; return 1; }
	sound "$i" > "$i.fsck" 2>&1 && [ ! -s "$i.fsck" ] || { echo "FAIL $name: apfsck: $(tail -1 "$i.fsck")"; return 1; }
	if [ -n "$crash" ]; then
		grep -q 'stopped before' "$i.log" || { echo "FAIL $name: there was no commit $crash"; return 1; }
		"$W/apfs-wtest" purge "$i" >> "$i.log" 2>&1 || { echo "FAIL $name: $(tail -1 "$i.log")"; return 1; }
		sound "$i" > "$i.fsck" 2>&1 && [ ! -s "$i.fsck" ] || { echo "FAIL $name: apfsck: $(tail -1 "$i.fsck")"; return 1; }
	else
		python3 "$HERE/verify-ops.py" "$W/apfs-tool" "$i" > "$i.diff" || { echo "FAIL $name: read back: $(head -1 "$i.diff")"; return 1; }
	fi
	echo "PASS $name: $(tail -1 "$i.log")"
	rm -f "$i"*
}
jobs=()        # (jobs -p leaves out one that has ended already)
one phone-frees 13300219 4 406 & jobs+=($!)
one phone-frees-many 13300219 3 4000 & jobs+=($!)
one phone-allocates 13300219 4 406 allocate & jobs+=($!)
one phone-full 13300219 24 8 full & jobs+=($!)
one phone-big 13300219 2 20000 big & jobs+=($!)
one phone-big-stop 13300219 2 6000 big-stop & jobs+=($!)
one small-purge 65536 1 6000 & jobs+=($!)
one small-truncate 65536 1 6000 truncate & jobs+=($!)
one small-stop 65536 1 6000 stop & jobs+=($!)
mixed 1 & jobs+=($!)
mixed 2 & jobs+=($!)
mixed 3 7 & jobs+=($!)
mixed 4 11 & jobs+=($!)
fails=0
for j in "${jobs[@]}"; do wait "$j" || fails=$((fails + 1)); done
[ $fails = 0 ] && echo "test-frees: all passed" || { echo "test-frees: $fails FAILED (left in $W)"; exit 1; }
