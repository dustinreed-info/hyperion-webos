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
    printf("PASS %u alpha checks on transparent, padded and one-code ARGB frames\n", checks);
    return 0;
}
