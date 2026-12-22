#!/bin/sh
#
# Cross-compiles Tremor (fixed-point Vorbis decoder) + libogg into
# libs/tremor/{include,lib} for the DSi build. Sources are vendored in
# libs/tremor/src, so no download is needed.
#
# Usage:  ./tools/build_tremor.sh          (run once, then `make`)
#
set -eu

TOPDIR=$(cd "$(dirname "$0")/.." && pwd)
SRC="${TOPDIR}/libs/tremor/src"
PREFIX="${TOPDIR}/libs/tremor"

: "${DEVKITARM:=/opt/devkitpro/devkitARM}"
CC="${DEVKITARM}/bin/arm-none-eabi-gcc"
AR="${DEVKITARM}/bin/arm-none-eabi-ar"
RANLIB="${DEVKITARM}/bin/arm-none-eabi-ranlib"

if [ ! -x "$CC" ]; then
    echo "error: $CC not found - set DEVKITARM to your devkitARM install" >&2
    exit 1
fi

# -marm: Tremor's MDCT/floor code has ARM assembly paths (asm_arm.h) and
# fixed-point MAC loops that are meaningfully faster in ARM mode; Thumb-1
# would also reject some of the wider instructions.
CFLAGS="-O2 -marm -march=armv5te -mtune=arm946e-s -mthumb-interwork \
        -ffunction-sections -fdata-sections -fomit-frame-pointer \
        -DNDEBUG -DVAR_ARRAYS -DHAVE_ALLOCA_H -w"

TREMOR="block.c codebook.c floor0.c floor1.c info.c mapping0.c mdct.c \
        registry.c res012.c sharedbook.c synthesis.c vorbisfile.c window.c"
OGG="bitwise.c framing.c"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

for s in $TREMOR $OGG; do
    $CC $CFLAGS -I"${SRC}" -I"${PREFIX}/include" -c "${SRC}/${s}" -o "${WORK}/${s%.c}.o"
done

$AR rcs "${WORK}/libtremor.a" $(for s in $TREMOR $OGG; do echo "${WORK}/${s%.c}.o"; done)
$RANLIB "${WORK}/libtremor.a"

mkdir -p "${PREFIX}/lib"
cp "${WORK}/libtremor.a" "${PREFIX}/lib/"

echo ">> installed:"
echo "   ${PREFIX}/lib/libtremor.a"
