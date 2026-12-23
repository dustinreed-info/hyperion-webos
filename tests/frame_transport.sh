#!/usr/bin/env bash
# Build the production client with the native flatcc runtime from a PicCap build.
set -eu
build=$(realpath "${1:?pass the configured PicCap build directory}")
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cat > "$work/client.c" <<'C'
#include <assert.h>
#include "hyperion_client.c"

void log_printf(LogLevel level, const char* module, const char* fmt, ...) {}

static uint8_t buf[1024];
static hyperionnet_Request_table_t receive_request(int fd)
{
    uint32_t size;
    assert(!_read_exact(fd, (uint8_t*)&size, sizeof(size)));
    size = ntohl(size);
    assert(size > 0 && size <= sizeof(buf));
    assert(!_read_exact(fd, buf, size));
    return hyperionnet_Request_as_root(buf);
}

int main(void)
{
    unicapture_state_t capture = {0};
    uint8_t data[12] = {0};
    assert(hyperion_set_image(&capture, data, 2, 2) == UNICAPTURE_SKIPPED);
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    sockfd = pair[0];
    _origin = "host";
    _connected = true;
    assert(hyperion_set_nv12_image(&capture, data, data, 2, 2, 2, 2) == UNICAPTURE_SKIPPED);
    assert(hyperionnet_Request_command_type(receive_request(pair[1])) == hyperionnet_Command_Register);
    _registered = true;
    capture.metrics.source = 1;
    capture.picture_range = 4;
    capture.picture_game = 1;
    capture.metrics.session = 37;
    capture.metrics.skipped = 2;
    capture.metrics.last_wait_ms = 67;
    capture.metrics.peak_ms = 2500;
    capture.metrics.peak_age_ms = 940;
    capture.metrics.video_reads = 180;
    capture.metrics.buffer_changes = 60;
    capture.metrics.buffer_change_fps = 20.5;
    assert(!hyperion_set_image(&capture, data, 2, 2));
    hyperionnet_Image_table_t image = hyperionnet_Request_command(receive_request(pair[1]));
    assert(hyperionnet_Image_capture_session(image) == 37);
    assert(hyperionnet_Image_capture_skipped(image) == 2);
    assert(hyperionnet_Image_capture_last_wait_ms(image) == 67);
    assert(hyperionnet_Image_capture_peak_ms(image) == 2500);
    assert(hyperionnet_Image_capture_peak_age_ms(image) == 940);
    assert(hyperionnet_Image_capture_buffer_fps_milli(image) == 20500);
    assert(hyperionnet_Image_capture_repeat_reads(image) == 120);
    assert(hyperionnet_Image_capture_range(image) == 4 && hyperionnet_Image_capture_game(image));
    capture.metrics.source = 0;
    assert(!hyperion_set_nv12_image(&capture, data, data, 2, 2, 2, 2));
    image = hyperionnet_Request_command(receive_request(pair[1]));
    assert(!hyperionnet_Image_capture_session(image));
    assert(!hyperionnet_Image_capture_skipped(image));
    close(pair[1]);
    assert(hyperion_set_image(&capture, data, 2, 2) < 0);

    // A message that times out halfway must end the connection, or the next one would be read as its rest.
    static uint8_t big[1 << 22];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    struct timeval timeout = {0, 50000};
    assert(!setsockopt(pair[0], SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)));
    sockfd = pair[0];
    assert(_write_message(big, sizeof(big)) < 0);
    ssize_t got;
    size_t total = 0;
    while ((got = recv(pair[1], big, sizeof(big), MSG_DONTWAIT)) > 0) total += (size_t)got;
    assert(got == 0 && total > 0 && total < sizeof(big));
    close(pair[1]);
    hyperion_cleanup();
    puts("PASS disconnected, registering, RGB sample, unsampled NV12, failed write and half sent message");
}
C
gcc -O1 -g -pthread -fsanitize=address,undefined -fno-omit-frame-pointer -Isrc -Iunicapture \
    -I"$build/fbs" -I"$build/fbs/native/include" "$work/client.c" src/utils.c \
    "$build/fbs/native/lib/libflatccrt.a" -o "$work/client"
timeout 10 "$work/client"
