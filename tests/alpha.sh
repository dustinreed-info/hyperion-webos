#!/usr/bin/env bash
# Pass a webOS cross compiler through CC to build the device test.
set -eu
build=$(realpath "${1:?pass the configured PicCap build directory}")
shift
cd "$(dirname "$0")/.."
flags=(-std=gnu11 -pthread -O2 -Isrc -Iunicapture -I"$build/libyuv/include" -ffunction-sections -fdata-sections -Wl,--gc-sections)
if [[ $# == 1 ]]; then
    "${CC:-cc}" "${flags[@]}" -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=softfp tests/alpha.c -o "$1"
else
    work=$(mktemp -d)
    trap 'rm -rf "$work"' EXIT
    "${CC:-cc}" "${flags[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer tests/alpha.c -o "$work/test"
    "$work/test"
fi
