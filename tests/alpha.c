// Compile with the same CPU flags as the capture service to exercise its vector path.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "unicapture.c"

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
    // Force both bands, an odd split, padded rows, early exits and re-use.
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
    assert(!overlay_visible(&scanner, &f) && scanner.started);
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
    assert(!overlay_visible(&scanner, &f));
    close_scanner(&scanner);
    close_scanner(&serial);
    free(pixels);
    printf("PASS %u alpha checks on transparent, padded and one-code ARGB frames\n", checks);
    return 0;
}
