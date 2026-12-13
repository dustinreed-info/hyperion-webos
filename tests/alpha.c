// Compile with the same CPU flags as the capture service to exercise its vector path.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <unistd.h>

static int allowed_threads = 2;
static long online_cpus = 4;

static int test_create(pthread_t* id, const pthread_attr_t* attr, void* (*start)(void*), void* arg)
{
    if (allowed_threads == 0)
        return EAGAIN;
    --allowed_threads;
    return pthread_create(id, attr, start, arg);
}

#define sysconf(name) (online_cpus)
#define pthread_create test_create
#include "unicapture.c"
#undef pthread_create
#undef sysconf

int main(void)
{
    unsigned checks = 0;
    uint8_t storage[3 * (4 * 65 + 7) + 1];
    for (int width = 1; width <= 65; ++width) {
        const int pitch = width * 4 + 7;
        frame_info_t frame = { .pixel_format = PIXFMT_ARGB, .width = width, .height = 3,
            .planes = { { storage + 1, pitch } } };
        // Nonzero color and padding must be ignored, including on unaligned rows.
        memset(storage, 255, sizeof(storage));
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < width; ++x)
                storage[1 + pitch * y + x * 4 + 3] = 0;
        assert(!argb_has_nonzero_alpha(&frame));
        ++checks;
        for (int y = 0; y < 3; ++y) {
            for (int x = 0; x < width; ++x) {
                uint8_t* alpha = storage + 1 + pitch * y + x * 4 + 3;
                *alpha = 1;
                assert(argb_has_nonzero_alpha(&frame));
                *alpha = 0;
                ++checks;
            }
        }
    }
    // Exercise the last partial band, padded rows, early exits and re-use.
    enum { width = 321, height = 181, pitch = 4 * width + 5 };
    uint8_t* pixels = malloc(pitch * height + 1);
    assert(pixels);
    memset(pixels, 255, pitch * height + 1);
    frame_info_t f = { .pixel_format = PIXFMT_ARGB, .width = width, .height = height,
        .planes = { { pixels + 1, pitch } } };
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            pixels[1 + y * pitch + x * 4 + 3] = 0;
    alpha_scanner_t scanner = { 0 };
    alpha_scanner_t serial = { .unavailable = true };
    assert(!overlay_visible(&serial, &f));
    pixels[4] = 1;
    assert(overlay_visible(&scanner, &f) && !scanner.started);
    pixels[4] = 0;
    ++checks;
    assert(!overlay_visible(&scanner, &f) && scanner.started == 2);
    for (int y = 0; y < height; ++y) {
        for (int col = 0; col < 3; ++col) {
            int x = col == 0 ? 0 : col == 1 ? (y * 79) % width : width - 1;
            uint8_t* alpha = pixels + 1 + y * pitch + x * 4 + 3;
            *alpha = 1;
            assert(overlay_visible(&scanner, &f));
            *alpha = 0;
            assert(!overlay_visible(&scanner, &f));
            checks += 2;
        }
    }
    close_scanner(&scanner);
    const struct { int cores, allowed, expected; } cases[] = {
        { 4, 2, 2 }, { 4, 1, 1 }, { 4, 0, 0 }, { 2, 2, 1 }, { 1, 2, 0 }, { -1, 2, 1 }
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        alpha_scanner_t fresh = { 0 };
        allowed_threads = cases[i].allowed;
        online_cpus = cases[i].cores;
        uint8_t* last = pixels + 1 + pitch * (height - 1) + 4 * width - 1;
        for (unsigned n = 0; n < 128; ++n) {
            *last = n & 1;
            assert(overlay_visible(&fresh, &f) == !!*last);
            assert(fresh.started == (unsigned)cases[i].expected);
            assert(fresh.frame == NULL && !fresh.active);
            ++checks;
        }
        *last = 0;
        close_scanner(&fresh);
    }
    close_scanner(&serial);
    free(pixels);
    printf("PASS %u alpha checks on transparent, padded and one-code ARGB frames\n", checks);
    return 0;
}
