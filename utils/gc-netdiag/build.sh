#!/usr/bin/env bash
# Build netdiag.dol. DEVKITPRO selects the libogc2 install to link: point it at
# the DoD GC network toolchain (dod-gc/out/network-toolchain/devkitpro) to test
# the same patched Ethernet drivers the game uses.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
engine="$here/../../engine"
out="${1:-$here/build}"
DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
DEVKITPPC="${DEVKITPPC:-$DEVKITPRO/devkitPPC}"
ogc="$DEVKITPRO/libogc2/gamecube"
[[ -f "$ogc/lib/libbba.a" ]] || { echo "no libogc2 under $DEVKITPRO" >&2; exit 1; }
mkdir -p "$out"
rev="$(git -C "$here" rev-parse --short=10 HEAD 2>/dev/null || echo unknown)"
[[ -z "$(git -C "$here" status --porcelain -- "$here" "$engine/platform/gamecube" 2>/dev/null)" ]] || rev="$rev-dirty"
"$DEVKITPPC/bin/powerpc-eabi-gcc" -O2 -g -Wall -Werror -DGEKKO -mogc -mcpu=750 -meabi -mhard-float \
	-DNETDIAG_VERSION="\"$rev\"" -DNETDIAG_PEER="\"${NETDIAG_PEER:-}\"" -I"$ogc/include" -I"$engine" "$here/netdiag.c" \
	-L"$ogc/lib" -lbba -lfat -logc -lm -o "$out/netdiag.elf"
"$DEVKITPRO/tools/bin/elf2dol" "$out/netdiag.elf" "$out/netdiag.dol"
echo "$out/netdiag.dol ($rev)"
