// Run against the same libyuv as the service. No capture backend is needed.
#include <assert.h>
#include <string.h>
#include "unicapture.c"

static void compose(converter_t* converter, frame_info_t* ui, uint8_t* video, uint8_t* dst, uint8_t* alpha)
{
    frame_info_t converted = { 0 };
    const int w = ui->width, h = ui->height;
    assert(!converter_run(converter, ui, &converted, PIXFMT_YUV420_SEMI_PLANAR));
    assert(!ARGBExtractAlpha(ui->planes[0].buffer, ui->planes[0].stride, alpha, w, w, h));
    for (int i = 0; i < 2; ++i) {
        const int offset = i * w * h;
        assert(!BlendPlane(converted.planes[i].buffer, converted.planes[i].stride, video + offset,
            w, alpha, w << i, dst + offset, w, w, h >> i));
    }
}

int main(void)
{
    alpha_scanner_t scanner = { 0 };
    converter_t original = { 0 }, cached = { 0 };
    uint8_t* memory = NULL;
    size_t size = 0;
    const int widths[] = { 640, 322, 638, 640, 656 };
    const int h = 360;
    for (int test = 0; test < 40; ++test) {
        const int w = widths[test % 5], n = w * h, pitch = w * 4 + (test % 3) * 12;
        uint8_t* argb = malloc(pitch * h);
        uint8_t* video = malloc(n * 3 / 2);
        uint8_t* alpha = malloc(n * 2);
        uint8_t* dst = malloc(n * 3);
        assert(argb && video && alpha && dst);
        for (int i = 0; i < n * 3 / 2; ++i)
            video[i] = (i * 163 + i / w + test) & 255;
        memset(argb, 255, pitch * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                uint8_t* pixel = argb + pitch * y + 4 * x;
                pixel[0] = x + test;
                pixel[1] = y - test;
                pixel[2] = x + y;
                pixel[3] = test % 4 == 0 ? 0 : test % 4 == 1 ? 255
                    : test % 4 == 2 ? (x == w - 1 && y == h - 1) : x * 71 + y;
            }
        }
        frame_info_t ui = { .pixel_format = PIXFMT_ARGB, .width = w, .height = h,
            .planes = { { argb, pitch } } }, view;
        assert(cache_overlay(&scanner, &ui, &view, &memory, &size));
        assert(argb_has_nonzero_alpha(&view) == (test % 4 != 0));
        compose(&original, &ui, video, dst, alpha);
        compose(&cached, &view, video, dst + n * 3 / 2, alpha + n);
        assert(!memcmp(original.buffers[0], cached.buffers[0], n));
        assert(!memcmp(original.buffers[1], cached.buffers[1], n / 2));
        assert(!memcmp(alpha, alpha + n, n));
        assert(!memcmp(dst, dst + n * 3 / 2, n * 3 / 2));
        free(dst);
        free(alpha);
        free(video);
        free(argb);
    }
    close_scanner(&scanner);
    converter_release(&original);
    converter_release(&cached);
    free(memory);
    puts("PASS 40 overlays, exact NV12, alpha, luma and chroma blend");
    return 0;
}
