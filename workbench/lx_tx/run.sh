#!/bin/bash
# Host test of what is done about frames the radio never answers for (kernel/lx/src/lx_tx.c), with ath11k's rings and its
# table of frames made up here (include/core.h). Under the address and undefined-behaviour sanitizers. workbench/run.sh
# runs this.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
B=$(mktemp -d)
trap 'rm -rf "$B"' EXIT
CC=${CC:-$(command -v clang || echo cc)}
# shellcheck disable=SC2054  # (address,undefined is one argument)
FLAGS=(-std=gnu17 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer
	-fno-sanitize-recover=undefined)
"$CC" "${FLAGS[@]}" -I"$HERE/include" -o "$B/test" "$HERE/test.c" "$ROOT/kernel/lx/src/lx_tx.c"
"$B/test"
