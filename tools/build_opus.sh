#!/bin/sh
#
# Cross-compiles libopus (FIXED-POINT decoder, no FPU needed) + libopusfile
# into libs/opus/lib/libopus.a for the DSi build. Sources are vendored in
# libs/opus/src, so no download is needed.
#
# Fixed point is not a compromise here so much as the requirement: the
# ARM9E has no FPU, and libopus's floating-point build would be several
# times slower in software. With -DFIXED_POINT the SILK/CELT paths are all
# integer.
#
# Usage:  ./tools/build_opus.sh          (run once, then `make`)
#
set -eu

TOPDIR=$(cd "$(dirname "$0")/.." && pwd)
SRC="${TOPDIR}/libs/opus/src"
PREFIX="${TOPDIR}/libs/opus"

: "${DEVKITARM:=/opt/devkitpro/devkitARM}"
CC="${DEVKITARM}/bin/arm-none-eabi-gcc"
AR="${DEVKITARM}/bin/arm-none-eabi-ar"
RANLIB="${DEVKITARM}/bin/arm-none-eabi-ranlib"

if [ ! -x "$CC" ]; then
    echo "error: $CC not found - set DEVKITARM to your devkitARM install" >&2
    exit 1
fi

# -marm: the fixed-point MAC loops are the hot path and ARM mode has the
# real three-operand multiply. -DVAR_ARRAYS: libopus' preferred stack mode
# (no alloca); the decode worker's stack is sized for it (see decoder.c).
CFLAGS="-O2 -marm -march=armv5te -mtune=arm946e-s -mthumb-interwork \
        -ffunction-sections -fdata-sections -fomit-frame-pointer \
        -DFIXED_POINT -DOPUS_BUILD -DOPUS_EXPORT= -DVAR_ARRAYS \
        -DHAVE_LRINT -DHAVE_LRINTF -DNDEBUG -w"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# Everything except the floating-point SILK path and opusfile's http bits.
SRCS=$(ls "${SRC}"/*.c "${SRC}"/fixed/*.c)
for s in $SRCS; do
    o="${WORK}/$(basename "$s" .c).o"
    $CC $CFLAGS -I"${SRC}" -I"${SRC}/fixed" -I"${SRC}/silk_float" -I"${PREFIX}/include" -I"${TOPDIR}/libs/tremor/include" \
        -c "$s" -o "$o" || exit 1
done

$AR rcs "${WORK}/libopus.a" "${WORK}"/*.o
$RANLIB "${WORK}/libopus.a"

mkdir -p "${PREFIX}/lib"
cp "${WORK}/libopus.a" "${PREFIX}/lib/"

echo ">> installed:"
echo "   ${PREFIX}/lib/libopus.a"
