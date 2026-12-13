# Measuring the capture path

Read the existing PicCap status on the TV while the service is running.

```sh
luna-send -n 1 luna://org.webosbrew.piccap.service/status '{}'
```

Each sample covers 60 prepared frames. Wait for a new `deliveries` count before recording another sample. The first sample includes startup. Delivery counts include attempts that can be skipped during registration. Check the HyperHDR input, skip and error counters separately.

The fields ending in `AverageUs` report mean microseconds per prepared frame. In order, they measure waiting for a tick, video acquisition, video blank detection and fallback selection, UI acquisition, ARGB transparency testing, conversion, composition, sending and release. `uiReadsLast60` counts UI acquisition attempts. `overBudgetLast60` counts frames whose work after the tick exceeds one configured frame period. `frameBudgetUs` gives that period in whole microseconds. The budget uses 30 Hz if the configured rate is zero. `alphaChecksLast60` counts frames where an ARGB overlay was tested over video. `transparentLast60` counts checks that found a fully transparent overlay and skipped UI processing. A driver may pace the source differently. Buffer rotations, prepared frames and distinct pictures can all have different rates.

The ARM NEON path examines all 16 alpha bytes per block. It retains the original scalar tail and skips row padding. It only runs when the UI and video planes are both available. A transparent fallback plane still requires a complete scan. Test this case separately from ordinary video, captions, and a visible menu.

Run the host test after configuring and building the capture service. To check ARM code, cross-compile the test and run it as a standalone executable on a compatible target. It uses synthetic data and never opens a capture device.

```sh
bash tests/alpha.sh /path/to/build
CC=arm-webos-linux-gnueabi-gcc bash tests/alpha.sh /path/to/build /tmp/test-alpha
python3 tests/test_piccap_host.py
bash tests/frame_transport.sh /path/to/build
```

## Parallel transparency scan

For surfaces of at least 320 × 180 pixels by area and at least 16 rows, the capture thread first checks row zero. If needed, it then shares the remaining rows with persistent helpers. Readers claim four consecutive rows at a time and stop taking work when a reader detects a visible pixel. The capture thread closes the frame to new readers and waits for every active reader before releasing the surface.

The scanner starts up to two helpers on systems with at least four online CPUs, one on smaller multicore or unknown systems and none on a single core. If thread creation fails, any running helpers remain usable and the capture thread can process all rows by itself. The synthetic test exercises each of these cases, including failure to create a second helper.

On one LG C1, 32 interleaved comparisons on one transparent 640 × 360 HAL_GAL surface measured a median of 14.39 ms for a fixed two-way split and 8.80 ms with three readers claiming four rows at a time. Mean process CPU times were 24.36 and 23.53 ms per scan. This excludes acquisition, transmission and tick waits. The regular capture service was also running. Compare whole-service throughput separately.
