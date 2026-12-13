# Measuring the capture path

Read the existing PicCap status on the TV while the service is running.

```sh
luna-send -n 1 luna://org.webosbrew.piccap.service/status '{}'
```

Each sample covers 60 prepared frames. Wait for a new `deliveries` count before recording another sample. The first sample includes startup. Delivery counts include attempts that can be skipped during registration. Check the HyperHDR input, skip and error counters separately.

The fields ending in `AverageUs` report mean microseconds per prepared frame. In order, they measure waiting for a tick, video acquisition, video blank detection and fallback selection, UI acquisition, ARGB transparency testing, conversion, composition, sending and release. `uiReadsLast60` counts UI acquisition attempts. `overBudgetLast60` counts frames whose work after the tick exceeds one configured frame period. The budget uses 30 Hz if the configured rate is zero. A driver may pace the source differently. Buffer rotations, prepared frames and distinct pictures can all have different rates.

The ARM NEON path examines all 16 alpha bytes per block. It retains the original scalar tail and skips row padding. It only runs when the UI and video planes are both available. A transparent fallback plane still requires a complete scan. Test this case separately from ordinary video, captions, and a visible menu.

Run the host test after configuring and building the capture service. To check ARM code, cross-compile the test and run it as a standalone executable on a compatible target. It uses synthetic data and never opens a capture device.

```sh
bash tests/alpha.sh /path/to/build
CC=arm-webos-linux-gnueabi-gcc bash tests/alpha.sh /path/to/build /tmp/test-alpha
python3 tests/test_piccap_host.py
bash tests/frame_transport.sh /path/to/build
```

## Parallel transparency scan

On surfaces of at least 320 × 180 pixels by area and at least 16 rows, the capture thread checks the first row, then shares the remaining rows with one persistent helper. Both check the same borrowed surface. Each reader stops within eight rows after the other detects a visible pixel. Only the capture thread acquires and releases surfaces. If the helper cannot start, the original single-thread check still examines every active pixel.

On one LG C1, 16 alternating comparisons of the same transparent 640 × 360 HAL_GAL surface measured a median of 26.56 ms with the serial NEON scan and 15.69 ms with two readers. This isolates the scan and excludes acquisition, transmission and tick waits. Compare whole-service throughput separately. The synthetic test also covers both halves, padded and odd rows, worker reuse, shutdown, restart and the serial fallback.
