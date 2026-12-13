#!/usr/bin/env bash
set -eu
build=$(realpath "${1:?pass the configured PicCap build directory}")
out=$(realpath "${2:?pass the output executable path}")
cd "$(dirname "$0")/.."
"${CC:-cc}" -std=gnu11 -O2 -pthread -Isrc -Iunicapture -I"$build/libyuv/include" \
    -ffunction-sections -fdata-sections -Wl,--gc-sections "${@:3}" \
    tests/overlay.c unicapture/converter.c "$build/libyuv/lib/libyuv.a" -lstdc++ -lm -o "$out"
