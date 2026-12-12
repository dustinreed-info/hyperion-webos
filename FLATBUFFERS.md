# Flatbuffers

Flatcc: https://github.com/dvidelabs/flatcc

This document describes how to update included flatbuffer files
(library & auto generated packet definitions)

## Preparation

```sh
# TODO: Adjust to your setup
export TOOLCHAIN_FILE=<TOOLCHAIN_DIR>/arm-webos-linux-gnueabi_sdk-buildroot/share/buildroot/toolchainfile.cmake
export HYPERION_WEBOS_DIR=<CHANGE ME>

git clone https://github.com/dvidelabs/flatcc
cd flatcc/
```

## Building the library

```
mkdir -p build/xbuild
pushd ./build/xbuild

cmake ../.. \
 -DBUILD_SHARED_LIBS=off \
 -DCMAKE_BUILD_TYPE=Release \
 -DFLATCC_TEST=off \
 -DCMAKE_TOOLCHAIN_FILE=${TOOLCHAIN_FILE}
make

popd

# Copy built library
cp ./lib/libflatccrt.a ${HYPERION_WEBOS_DIR}/flatccrt/lib/

# Remove old and copy new headers
rm -rf ${HYPERION_WEBOS_DIR}/flatccrt/include/flatcc
cp -r ./include/flatcc ${HYPERION_WEBOS_DIR}/flatccrt/include/
```

## Generating the header files

```sh
mkdir -p build
pushd build

cmake .. -DCMAKE_BUILD_TYPE=Release
make

popd

# Generate headers
./bin/flatcc ${HYPERION_WEBOS_DIR}/fbs/hyperion_request.fbs -w --common_reader --common_builder
./bin/flatcc ${HYPERION_WEBOS_DIR}/fbs/hyperion_reply.fbs -w --common_reader --common_builder

# Overwrite existing headers
cp *.h ${HYPERION_WEBOS_DIR}/fbs/
```

## Measuring video delivery

On a running PicCap service, use `luna-send -n 1 luna://org.webosbrew.piccap.service/status '{}'`. The service updates the following fields every 60 deliveries.

- `framerate` counts deliveries per second, including repeated reads. `videoReadFps` counts acquired video buffers per second. UI-only output can continue without video reads.
- `bufferChangeFps` counts changes of the borrowed video plane address. A different buffer can contain identical pixels. An in-place backend can update pixels at the same address. Treat this as a cadence diagnostic on rotating backends.
- Compare deltas of `deliveries`, `videoReads`, `bufferChanges` and `repeatReads` within a session. The first video buffer after a missing input counts as a change. `sendAverageUs` measures time in the send step per delivery.
- The optional Image fields `capture_buffer_fps_milli` and `capture_repeat_reads` carry buffer cadence and same-address reads to HyperHDR. Older readers can ignore both. No buffer address or new pixel data crosses the interface.

Run `bash tests/frame_transport.sh <PicCap-build>` with the generated host tools. On the TV, keep source mode fixed, warm up the stream, and compare buffer changes with the rate of changed JPEGs and the source frame rate. A higher capture request can increase repeat reads alone.

## Input profiles

The optional R10 Image fields carry the current webOS video range and game flag on sampled frames. The four reported values follow SDR (1), HDR10 (2), Dolby Vision (3) and HLG (4). Zero means unavailable. A missing value during a mode switch leaves the last known video range intact. The game flag is independent of video range.

HLG retains the existing HDR lookup table path. The separate identifier allows a different LED mixer profile. Game picture modes keep the existing low-latency smoothing request. On systems that disable HDR detection, use manual calibration profiles when no range is reported. Earlier readers ignore the appended fields.

Run `python3 tests/test_piccap_host.py` for mode recognition and `bash tests/frame_transport.sh <build>` for the sender. The matching HyperHDR repository contains the cross-version RGB and NV12 reader tests.
