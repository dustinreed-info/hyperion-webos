#include "unicapture.h"
#include "converter.h"
#include "log.h"
#include "rate_check.h"
#include "utils.h"
#include <dlfcn.h>
#include <libyuv.h>
#include <inttypes.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VIDEO_FAILURE_RESTART_US 2000000ULL

#define DLSYM_ERROR_CHECK()                         \
    if ((error = dlerror()) != NULL) {              \
        ERR("Error! dlsym failed, msg: %s", error); \
        return -2;                                  \
    }

static int reserve_buffer(uint8_t** buffer, size_t* capacity, size_t size)
{
    if (*capacity >= size) {
        return 0;
    }

    uint8_t* new_buffer = realloc(*buffer, size);
    if (!new_buffer) {
        return -1;
    }

    *buffer = new_buffer;
    *capacity = size;
    return 0;
}

static void borrow_frame(frame_info_t* output, const frame_info_t* input)
{
    *output = *input;
}

// In PIXFMT_ARGB (libyuv little-endian layout: B, G, R, A), byte 3 of each pixel is alpha.
static bool argb_has_nonzero_alpha(const frame_info_t* frame)
{
    const int width = frame->width;
    const int height = frame->height;
    const int stride = frame->planes[0].stride;
    const uint8_t* row = frame->planes[0].buffer;
    if (!row || width <= 0 || height <= 0 || stride < width * 4) {
        return true;
    }

    for (int y = 0; y < height; y++, row += stride) {
        const uint8_t* p = row;
        int x = 0;
#ifdef __ARM_NEON
        // Read 16 BGRA pixels together from the mapped graphics surface.
        // Test every alpha byte, including isolated one-code overlays.
        for (; x + 15 < width; x += 16, p += 64) {
            const uint8x16_t alpha = vld4q_u8(p).val[3];
            const uint8x8_t mask = vorr_u8(vget_low_u8(alpha), vget_high_u8(alpha));
            if (vget_lane_u64(vreinterpret_u64_u8(mask), 0)) {
                return true;
            }
        }
#endif
        for (; x + 1 < width; x += 2, p += 8) {
            uint64_t pair;
            memcpy(&pair, p, sizeof(pair));
            if (pair & UINT64_C(0xFF000000FF000000)) {
                return true;
            }
        }
        if (x < width && p[3] != 0) {
            return true;
        }
    }

    return false;
}

// HAL_GAL memory is expensive to read on the C1. Read one complete
// 64-byte burst at a time into ordinary RAM before libyuv revisits it for
// luma, chroma and alpha. Fuse non-zero alpha detection into the same pass
// so cached overlays never need a second 921 KB scan.
static bool cache_row(uint8_t* dst, const uint8_t* src, size_t bytes)
{
    uint64_t alpha_or = 0;
#if defined(__arm__) && defined(__ARM_NEON)
    if ((((uintptr_t)src | (uintptr_t)dst) & 3) == 0) {
        // VLD1 and VLD4 split these mapped reads into smaller transactions.
        // VFP load-multiple needs word alignment and eight D registers.
        uint32x4_t acc = vdupq_n_u32(0);
        while (bytes >= 64) {
            __asm__ volatile("vldmia %0!, {d0-d7}\n\t"
                             "vstmia %1!, {d0-d7}\n\t"
                             "vorr q0, q0, q1\n\t"
                             "vorr q2, q2, q3\n\t"
                             "vorr %q2, %q2, q0\n\t"
                             "vorr %q2, %q2, q2"
                : "+&r"(src), "+&r"(dst), "+w"(acc)
                :
                : "memory", "q0", "q1", "q2", "q3");
            bytes -= 64;
        }
        uint32x2_t folded = vorr_u32(vget_low_u32(acc), vget_high_u32(acc));
        alpha_or |= vget_lane_u64(vreinterpret_u64_u32(folded), 0);
    }
#endif
    while (bytes >= 8) {
        uint64_t pair;
        memcpy(&pair, src, sizeof(pair));
        memcpy(dst, &pair, sizeof(pair));
        alpha_or |= pair;
        src += 8;
        dst += 8;
        bytes -= 8;
    }
    if (bytes) {
        memcpy(dst, src, bytes);
        for (size_t i = 3; i < bytes; i += 4) {
            if (dst[i] != 0)
                return true;
        }
    }
    return (alpha_or & UINT64_C(0xFF000000FF000000)) != 0;
}

// With uncached UI surfaces the slowest reader determines the frame time.
// Hand out short runs of complete rows. The caller takes work immediately
// and can finish on its own if a helper hasn't started running yet.
enum { MAX_ALPHA_HELPERS = 2 };
typedef struct {
    pthread_t threads[MAX_ALPHA_HELPERS];
    pthread_mutex_t mutex;
    pthread_cond_t ready, idle;
    bool unavailable, stop, found, copy_alpha;
    unsigned started, active, next_row, limit;
    uint8_t* copy;
    const frame_info_t* frame;
} alpha_scanner_t;

static void check_rows(alpha_scanner_t* scanner, const frame_info_t* frame)
{
    const unsigned rows = 4;
    frame_info_t band = *frame;
    while (!__atomic_load_n(&scanner->found, __ATOMIC_RELAXED)) {
        const unsigned first = __atomic_fetch_add(&scanner->next_row, rows, __ATOMIC_RELAXED);
        if (first >= (unsigned)frame->height)
            break;
        const unsigned remaining = frame->height - first;
        band.height = remaining < rows ? remaining : rows;
        band.planes[0].buffer = frame->planes[0].buffer + (size_t)first * frame->planes[0].stride;
        if (scanner->copy) {
            const size_t pitch = (size_t)frame->width * 4;
            bool row_alpha = false;
            for (int y = 0; y < band.height; ++y) {
                if (cache_row(scanner->copy + (first + y) * pitch,
                        band.planes[0].buffer + (size_t)y * band.planes[0].stride, pitch))
                    row_alpha = true;
            }
            if (row_alpha)
                __atomic_store_n(&scanner->copy_alpha, true, __ATOMIC_RELAXED);
        } else if (argb_has_nonzero_alpha(&band)) {
            __atomic_store_n(&scanner->found, true, __ATOMIC_RELAXED);
            break;
        }
    }
}

static void* alpha_worker(void* arg)
{
    alpha_scanner_t* scanner = arg;
    pthread_mutex_lock(&scanner->mutex);
    while (!scanner->stop) {
        const frame_info_t* frame = scanner->frame;
        if (!frame || scanner->active >= scanner->limit || __atomic_load_n(&scanner->found, __ATOMIC_RELAXED)
            || __atomic_load_n(&scanner->next_row, __ATOMIC_RELAXED) >= (unsigned)frame->height) {
            pthread_cond_wait(&scanner->ready, &scanner->mutex);
            continue;
        }

        ++scanner->active;
        pthread_mutex_unlock(&scanner->mutex);
        check_rows(scanner, frame);
        pthread_mutex_lock(&scanner->mutex);
        if (--scanner->active == 0)
            pthread_cond_signal(&scanner->idle);
    }
    pthread_mutex_unlock(&scanner->mutex);
    return NULL;
}

static void close_scanner(alpha_scanner_t* scanner)
{
    if (!scanner->started)
        return;
    pthread_mutex_lock(&scanner->mutex);
    scanner->stop = true;
    pthread_cond_broadcast(&scanner->ready);
    pthread_mutex_unlock(&scanner->mutex);
    for (unsigned i = 0; i < scanner->started; ++i)
        pthread_join(scanner->threads[i], NULL);
    pthread_cond_destroy(&scanner->idle);
    pthread_cond_destroy(&scanner->ready);
    pthread_mutex_destroy(&scanner->mutex);
    *scanner = (alpha_scanner_t){ 0 };
}

static bool start_scanner(alpha_scanner_t* scanner)
{
    if (scanner->started || scanner->unavailable)
        return scanner->started != 0;
    scanner->unavailable = true;
    // Limit scans to three readers on four-core TVs to leave room for other services.
    // Keep the two-reader path for smaller TVs or unknown CPU counts.
    const long cores = sysconf(_SC_NPROCESSORS_ONLN);
    if (cores == 1)
        return false;
    const unsigned target = cores >= 4 ? MAX_ALPHA_HELPERS : 1;
    if (pthread_mutex_init(&scanner->mutex, NULL))
        return false;
    if (pthread_cond_init(&scanner->ready, NULL)) {
        pthread_mutex_destroy(&scanner->mutex);
        return false;
    }
    if (pthread_cond_init(&scanner->idle, NULL)) {
        pthread_cond_destroy(&scanner->ready);
        pthread_mutex_destroy(&scanner->mutex);
        return false;
    }
    while (scanner->started < target) {
        if (pthread_create(&scanner->threads[scanner->started], NULL, alpha_worker, scanner))
            break;
        ++scanner->started;
    }
    if (!scanner->started) {
        pthread_cond_destroy(&scanner->idle);
        pthread_cond_destroy(&scanner->ready);
        pthread_mutex_destroy(&scanner->mutex);
        return false;
    }
    scanner->unavailable = false;
    return true;
}

static bool share_rows(alpha_scanner_t* scanner, const frame_info_t* frame, uint8_t* copy, unsigned limit)
{
    pthread_mutex_lock(&scanner->mutex);
    scanner->frame = frame;
    scanner->copy = copy;
    scanner->limit = limit;
    __atomic_store_n(&scanner->found, false, __ATOMIC_RELAXED);
    __atomic_store_n(&scanner->next_row, copy ? 0 : 1, __ATOMIC_RELAXED);
    pthread_cond_broadcast(&scanner->ready);
    pthread_mutex_unlock(&scanner->mutex);

    check_rows(scanner, frame);
    // Close admission before waiting. Only helpers that borrowed this exact
    // surface can delay the capture thread. No pointers outlive the call.
    pthread_mutex_lock(&scanner->mutex);
    scanner->frame = NULL;
    while (scanner->active)
        pthread_cond_wait(&scanner->idle, &scanner->mutex);
    scanner->copy = NULL;
    pthread_mutex_unlock(&scanner->mutex);
    return __atomic_load_n(&scanner->found, __ATOMIC_RELAXED);
}

static bool overlay_visible(alpha_scanner_t* scanner, const frame_info_t* frame)
{
    if (!frame->planes[0].buffer || frame->width <= 0 || frame->height <= 0
        || frame->width > frame->planes[0].stride / 4)
        return true;
    if (frame->height < 16 || (uint64_t)frame->width * frame->height < 320 * 180)
        return argb_has_nonzero_alpha(frame);

    frame_info_t first = *frame;
    first.height = 1;
    if (argb_has_nonzero_alpha(&first))
        return true;
    if (!start_scanner(scanner))
        return argb_has_nonzero_alpha(frame);

    return share_rows(scanner, frame, NULL, MAX_ALPHA_HELPERS);
}

// Keep the backend's frame unchanged for release_frame. A cached view is
// valid until the next capture and includes every pixel, even with no video.
static bool cache_overlay(alpha_scanner_t* scanner, const frame_info_t* frame,
    frame_info_t* view, uint8_t** memory, size_t* capacity)
{
    if (!frame->planes[0].buffer || frame->pixel_format != PIXFMT_ARGB
        || frame->height <= 0 || frame->width <= 0 || frame->width > frame->planes[0].stride / 4)
        return false;
    const size_t pitch = (size_t)frame->width * 4;
    if ((size_t)frame->height > SIZE_MAX / (size_t)frame->planes[0].stride
        || reserve_buffer(memory, capacity, pitch * frame->height))
        return false;

    // A second helper saves little time on a 360p burst copy. Reserve it
    // for larger surfaces. Small copies avoid the worker wakeup entirely.
    __atomic_store_n(&scanner->copy_alpha, false, __ATOMIC_RELAXED);
    const size_t pixels = (size_t)frame->width * frame->height;
    if (pixels > 320 * 180 && frame->height >= 16 && start_scanner(scanner)) {
        share_rows(scanner, frame, *memory, pixels > 640 * 360 ? MAX_ALPHA_HELPERS : 1);
    } else {
        bool has_alpha = false;
        for (int y = 0; y < frame->height; ++y) {
            if (cache_row(*memory + y * pitch, frame->planes[0].buffer + (size_t)y * frame->planes[0].stride, pitch))
                has_alpha = true;
        }
        __atomic_store_n(&scanner->copy_alpha, has_alpha, __ATOMIC_RELAXED);
    }
    *view = *frame;
    view->planes[0].buffer = *memory;
    view->planes[0].stride = (int)pitch;
    return true;
}

// Returns true when an NV12 Y plane contains only black/near-black pixels (Y <= 20).
static bool nv12_frame_is_blank(const frame_info_t* frame)
{
    const int width = frame->width;
    const int height = frame->height;
    const int stride = frame->planes[0].stride;
    const uint8_t* row = frame->planes[0].buffer;
    if (!row || width <= 0 || height <= 0 || stride < width) {
        return true;
    }

    for (int y = 0; y < height; y++, row += stride) {
        const uint8_t* p = row;
        int x = 0;
        for (; x + 7 < width; x += 8, p += 8) {
            uint64_t chunk;
            memcpy(&chunk, p, sizeof(chunk));
            // Exact SWAR check for any byte > 20 in a single 64-bit load (avoids 8 extra uncached DMA reads):
            // high bits 0xE0 catch >= 32; adding 0x0B to remaining bytes in [0..31] sets bit 0x20 iff byte in [21..31].
            if ((chunk & UINT64_C(0xE0E0E0E0E0E0E0E0)) != 0
                || (((chunk + UINT64_C(0x0B0B0B0B0B0B0B0B)) & UINT64_C(0x2020202020202020)) != 0)) {
                return false;
            }
        }
        for (; x < width; x++, p++) {
            if (*p > 20) {
                return false;
            }
        }
    }

    return true;
}

int unicapture_init_backend(cap_backend_config_t* config, capture_backend_t* backend, const char* name)
{
    char* error;
    void* handle = dlopen(name, RTLD_LAZY);

    DBG("%s: loading...", name);

    if (handle == NULL) {
        WARN("Unable to load %s: %s", name, dlerror());
        return -1;
    }

    dlerror();

    *(void**)(&backend->init) = dlsym(handle, "capture_init");
    DLSYM_ERROR_CHECK();
    *(void**)(&backend->cleanup) = dlsym(handle, "capture_cleanup");
    DLSYM_ERROR_CHECK();

    *(void**)(&backend->start) = dlsym(handle, "capture_start");
    DLSYM_ERROR_CHECK();
    *(void**)(&backend->terminate) = dlsym(handle, "capture_terminate");
    DLSYM_ERROR_CHECK();

    *(void**)(&backend->acquire_frame) = dlsym(handle, "capture_acquire_frame");
    DLSYM_ERROR_CHECK();
    *(void**)(&backend->release_frame) = dlsym(handle, "capture_release_frame");
    DLSYM_ERROR_CHECK();

    *(void**)(&backend->wait) = dlsym(handle, "capture_wait");
    DLSYM_ERROR_CHECK();

    // Optional for older external capture backends.
    *(void**)(&backend->request_stop) = dlsym(handle, "capture_request_stop");
    dlerror();
    DBG("%s: loaded, initializing...", name);

    int ret = backend->init(config, &backend->state);

    if (ret == 0) {
        backend->name = strdup(name);
        DBG("%s: success", name);
    } else {
        ERR("%s: init failure, code: %d", name, ret);
    }

    return ret;
}

int unicapture_try_backends(cap_backend_config_t* config, capture_backend_t* backend, const char* const* candidates)
{
    int ret = 0;
    for (int i = 0; candidates[i] != NULL; i++) {
        ret = unicapture_init_backend(config, backend, candidates[i]);
        if (ret == 0) {
            DBG("try_backends: %s succeeded", candidates[i]);
            return 0;
        } else {
            WARN("try_backends: backend: %s failed with code: %d", candidates[i], ret);
        }
    }

    ERR("Try backends failed!");
    return -1;
}

void* unicapture_vsync_handler(void* data)
{
    unicapture_state_t* this = (unicapture_state_t*)data;

    rate_check_t rate = { 0 };

    INFO("vsync thread starting...");

    uint64_t next_tick_us = 0;
    uint64_t failing_since = 0;

    while (__atomic_load_n(&this->running, __ATOMIC_ACQUIRE)) {
        bool restart = false, rate_restart = false;
        if (this->vsync && __atomic_load_n(&this->video_capture_running, __ATOMIC_ACQUIRE)
            && this->video_capture->wait) {
            next_tick_us = 0;
            const int ret = this->video_capture->wait(this->video_capture->state);
            restart = ret == -99;
            if (ret == 0 || restart) {
                failing_since = 0;
            } else if (failing_since == 0) {
                failing_since = getticks_us();
            } else if (getticks_us() - failing_since > VIDEO_FAILURE_RESTART_US) {
                // Without this the capture would count as running and never deliver a picture again.
                INFO("Video capture keeps failing with %d, restarting it.", ret);
                restart = true;
                failing_since = 0;
            }
            if (ret == 0 && this->video_capture->name != NULL
                && strstr(this->video_capture->name, "libvtcapture") != NULL) {
                // Only vtcapture is known to keep its frame divider (see rate_check.h).
                double source_fps;
                __atomic_load(&this->source_fps, &source_fps, __ATOMIC_RELAXED);
                if (rate_check_frame(&rate, getticks_us(), source_fps, this->fps)) {
                    INFO("Video capture rate does not fit a %.2f fps source, restarting it.", source_fps);
                    restart = rate_restart = true;
                }
            }
        } else {
            failing_since = 0;
            uint64_t period_us = 1000000ULL / (uint64_t)(this->fps == 0 ? 30 : this->fps);
            uint64_t now_us = getticks_us();
            if (next_tick_us == 0 || now_us > next_tick_us + period_us * 2ULL) {
                next_tick_us = now_us + period_us;
            } else {
                next_tick_us += period_us;
            }
            if (next_tick_us > now_us) {
                usleep((useconds_t)(next_tick_us - now_us));
            }
        }
        pthread_mutex_lock(&this->vsync_lock);
        this->vsync_pending = true;
        this->restart_pending = restart;
        if (rate_restart) this->video_capture_rate_restart = getticks_us();
        pthread_cond_broadcast(&this->vsync_cond);
        // The capture owner releases its borrowed frame before restarting.
        while (this->restart_pending && __atomic_load_n(&this->running, __ATOMIC_ACQUIRE)) {
            pthread_cond_wait(&this->vsync_cond, &this->vsync_lock);
        }
        pthread_mutex_unlock(&this->vsync_lock);
    }

    pthread_mutex_lock(&this->vsync_lock);
    pthread_cond_broadcast(&this->vsync_cond);
    pthread_mutex_unlock(&this->vsync_lock);

    INFO("vsync thread finished");

    return NULL;
}

// Keep timing in the capture thread and publish only on the existing sample frame.
static void record_interval(uint64_t us, uint32_t* count, uint32_t* last_ms)
{
    uint64_t ms = us / 1000;
    if (ms <= 50) return;
    ++*count;
    *last_ms = ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
}

// Keep the largest gap until its sample has actually been sent. Do not
// lose a long stall to a smaller interval before the next sample.
static bool record_ready(unicapture_state_t* state, uint64_t interval_us)
{
    record_interval(interval_us, &state->metrics.gaps, &state->metrics.last_gap_ms);
    uint64_t ms = interval_us / 1000;
    if (ms > 50 && ms >= state->metrics.peak_ms) {
        state->metrics.peak_ms = state->metrics.last_gap_ms;
        return true;
    }
    return false;
}

static void record_send(unicapture_state_t* state, int result)
{
    if (result == UNICAPTURE_SKIPPED) state->metrics.skipped++;
    else if (result != 0) state->metrics.send_errors++;
    else if (state->metrics.source) state->metrics.peak_ms = 0;
}

// Called under vsync_lock once per 60 prepared frames. Save a single
// incident, then require two healthy samples before a new one can replace it.
static void record_window(capture_history_t* history, capture_window_t sample, uint32_t rate)
{
    double threshold = (rate ? rate : 30) * 0.75;
    if (threshold > 30) threshold = 30;
    bool slow = sample.fps < threshold;
    if (history->count && history->count <= history->trigger + 2) {
        history->incident[history->count++] = sample;
    } else if (slow && history->previous_count && (!history->count || history->recovery >= 2)) {
        history->trigger = history->previous_count;
        for (unsigned i = 0; i < history->trigger; ++i)
            history->incident[i] = history->previous[i];
        history->incident[history->trigger] = sample;
        history->count = history->trigger + 1;
        ++history->events;
    }
    if (slow) history->recovery = 0;
    else if (history->recovery < 2) ++history->recovery;
    if (history->previous_count == 2) history->previous[0] = history->previous[1];
    else ++history->previous_count;
    history->previous[history->previous_count - 1] = sample;
}

void* unicapture_run(void* data)
{
    unicapture_state_t* this = (unicapture_state_t*)data;
    capture_backend_t* ui_capture = this->ui_capture;
    capture_backend_t* video_capture = this->video_capture;

    uint64_t framecounter = 0;
    uint64_t framecounter_start = getticks_us();

    uint64_t last_video_start = 0;
    uint64_t last_ui_start = 0;

    converter_t ui_converter;
    converter_t video_converter;
    converter_t final_converter;

    converter_init(&ui_converter);
    converter_init(&video_converter);
    converter_init(&final_converter);

    alpha_scanner_t scanner = { 0 };
#if defined(__arm__) && defined(__ARM_NEON)
    const bool cache_mapped_ui = true;
#else
    const bool cache_mapped_ui = false;
#endif
    uint8_t* ui_cache = NULL;
    size_t ui_cache_size = 0;
    uint32_t blank_video_streak = 0;
    const uint32_t UI_FALLBACK_BLANK_FRAMES = 5;

    frame_info_t blended_frame = { PIXFMT_INVALID };
    frame_info_t final_frame = { PIXFMT_INVALID };
    size_t blended_frame_capacities[MAX_PLANES] = { 0 };
    uint8_t* blend_alpha_y = NULL;
    size_t blend_alpha_y_capacity = 0;

    uint64_t last_sample = 0, last_ready = 0, peak_at = 0;
    // A timer tick can read the same borrowed video buffer twice. Count
    // rotations separately from deliveries without retaining any video data.
    uintptr_t previous_buffer = 0;
    uint32_t reads = 0, changes = 0;
    uint64_t send_us = 0;
    uint32_t longest_gap_us = 0;
    capture_timing_t timing = { 0 };
    const uint32_t sample_frames = 60;
    const uint64_t frame_budget_us = 1000000ULL / (this->fps ? this->fps : 30);
    while (__atomic_load_n(&this->running, __ATOMIC_ACQUIRE)) {
        uint64_t now = getticks_us();

        if ((now - last_ui_start) > 1000000 && ui_capture != NULL && !this->ui_capture_running) {
            last_ui_start = now;
            DBG("Attempting UI capture init...");
            if (ui_capture->start(ui_capture->state) == 0) {
                INFO("UI capture started");
                __atomic_store_n(&this->ui_capture_running, true, __ATOMIC_RELEASE);
            }
        }

        if ((now - last_video_start) > 1000000 && video_capture != NULL && !this->video_capture_running) {
            last_video_start = now;
            DBG("Attempting video capture init...");
            if (video_capture->start(video_capture->state) == 0) {
                INFO("Video capture started");
                __atomic_store_n(&this->video_capture_running, true, __ATOMIC_RELEASE);
            }
        }

        int ret = 0;
        uint64_t frame_start = getticks_us();

        pthread_mutex_lock(&this->vsync_lock);
        while (__atomic_load_n(&this->running, __ATOMIC_ACQUIRE) && !this->vsync_pending) {
            pthread_cond_wait(&this->vsync_cond, &this->vsync_lock);
        }
        this->vsync_pending = false;
        bool restart = this->restart_pending;
        const uint64_t rate_restart = this->video_capture_rate_restart;
        pthread_mutex_unlock(&this->vsync_lock);
        if (!__atomic_load_n(&this->running, __ATOMIC_ACQUIRE)) break;
        if (restart) {
            video_capture->terminate(video_capture->state);
            __atomic_store_n(&this->video_capture_running, false, __ATOMIC_RELEASE);
            this->metrics.restarts++;
            pthread_mutex_lock(&this->vsync_lock);
            this->restart_pending = false;
            pthread_cond_broadcast(&this->vsync_cond);
            pthread_mutex_unlock(&this->vsync_lock);
            continue;
        }
        uint64_t frame_wait = getticks_us();
        record_interval(frame_wait - frame_start, &this->metrics.waits, &this->metrics.last_wait_ms);

        frame_info_t ui_frame = { PIXFMT_INVALID };
        frame_info_t ui_frame_converted = { PIXFMT_INVALID };
        frame_info_t video_frame = { PIXFMT_INVALID };
        frame_info_t video_frame_converted = { PIXFMT_INVALID };

        // Capture video first so ui_fallback can skip expensive UI readbacks while video is active.
        if (this->video_capture_running) {
            if ((ret = video_capture->acquire_frame(video_capture->state, &video_frame)) != 0) {
                DBG("video_capture acquire_frame failed: %d", ret);
                video_frame.pixel_format = PIXFMT_INVALID;
            }
        }

        if (video_frame.pixel_format != PIXFMT_INVALID && video_frame.planes[0].buffer) {
            uintptr_t address = (uintptr_t)video_frame.planes[0].buffer;
            ++reads;
            changes += previous_buffer != address;
            previous_buffer = address;
        } else {
            previous_buffer = 0;
        }

        uint64_t video_acquired = getticks_us();
        bool video_blank_known = false;
        bool video_blank = (video_frame.pixel_format == PIXFMT_INVALID);
        if (video_blank) {
            video_blank_known = true;
        } else if (this->ui_capture_running && this->ui_fallback) {
            video_blank = (video_frame.pixel_format == PIXFMT_YUV420_SEMI_PLANAR && nv12_frame_is_blank(&video_frame));
            video_blank_known = true;
        }

        if (this->ui_fallback) {
            if (video_blank) {
                if (blank_video_streak < UI_FALLBACK_BLANK_FRAMES) {
                    blank_video_streak++;
                }
            } else {
                blank_video_streak = 0;
            }
        } else {
            blank_video_streak = 0;
        }

        bool need_ui_capture = this->ui_capture_running
            && (!this->ui_fallback
                || video_frame.pixel_format == PIXFMT_INVALID
                || blank_video_streak >= UI_FALLBACK_BLANK_FRAMES);

        uint64_t blank_checked = getticks_us();
        if (need_ui_capture) {
            if ((ret = ui_capture->acquire_frame(ui_capture->state, &ui_frame)) != 0) {
                ui_frame.pixel_format = PIXFMT_INVALID;
            }
        }

        uint64_t frame_acquired = getticks_us();
        // Keep the last picture while capture restarts for its frame rate: without
        // the video, the lights would go dark for a moment.
        const bool hold = video_frame.pixel_format == PIXFMT_INVALID && rate_restart != 0
            && frame_acquired - rate_restart < 500000;
        pixel_format_t target_format = this->target_format;
        pixel_format_t blend_format = (target_format == PIXFMT_RGB || target_format == PIXFMT_ARGB) ? PIXFMT_ARGB : PIXFMT_YUV420_SEMI_PLANAR;

        frame_info_t view = ui_frame;
        const bool cached = cache_mapped_ui && cache_overlay(&scanner, &ui_frame, &view, &ui_cache, &ui_cache_size);
        // Skip UI conversion and blending when the ARGB UI overlay is completely transparent over video.
        const bool check_alpha = video_frame.pixel_format != PIXFMT_INVALID && ui_frame.pixel_format == PIXFMT_ARGB;
        const bool skip_transparent_ui = check_alpha
            && !(cached ? __atomic_load_n(&scanner.copy_alpha, __ATOMIC_RELAXED) : overlay_visible(&scanner, &view));

        uint64_t alpha_checked = getticks_us();
        // Convert frame to suitable video formats
        if (ui_frame.pixel_format != PIXFMT_INVALID && !skip_transparent_ui) {
            if (ui_frame.pixel_format == blend_format) {
                borrow_frame(&ui_frame_converted, &view);
            } else if (converter_run(&ui_converter, &view, &ui_frame_converted, blend_format) != 0) {
                ui_frame_converted.pixel_format = PIXFMT_INVALID;
            }
        }

        if (video_frame.pixel_format != PIXFMT_INVALID) {
            if (video_frame.pixel_format == blend_format) {
                borrow_frame(&video_frame_converted, &video_frame);
            } else {
                converter_run(&video_converter, &video_frame, &video_frame_converted, blend_format);
            }
        }

        uint64_t frame_converted = getticks_us();

        bool got_frame = true;
        uint8_t source = 3; // blended

        // Blend frames and prepare for sending (require matching dimensions for safe plane blending).
        // When ui_fallback is displaying UI over a blank black video plane, skip expensive ARGBExtractAlpha + BlendPlane.
        bool can_blend = (video_frame_converted.pixel_format != PIXFMT_INVALID
            && ui_frame_converted.pixel_format != PIXFMT_INVALID
            && video_frame_converted.width == ui_frame_converted.width
            && video_frame_converted.height == ui_frame_converted.height
            && !(this->ui_fallback && video_blank_known && video_blank));
        if (can_blend) {
            const int width = video_frame_converted.width;
            const int height = video_frame_converted.height;

            if (target_format == PIXFMT_RGB || target_format == PIXFMT_ARGB) {
                if (reserve_buffer(&blended_frame.planes[0].buffer, &blended_frame_capacities[0], width * height * 4) != 0) {
                    got_frame = false;
                    WARN("Unable to allocate ARGB blend buffer");
                } else {
                    blended_frame.planes[0].stride = width * 4;
                    blended_frame.pixel_format = PIXFMT_ARGB;
                    blended_frame.width = width;
                    blended_frame.height = height;

                    ARGBBlend(ui_frame_converted.planes[0].buffer,
                        ui_frame_converted.planes[0].stride,
                        video_frame_converted.planes[0].buffer,
                        video_frame_converted.planes[0].stride,
                        blended_frame.planes[0].buffer,
                        4 * width,
                        width,
                        height);
                }
            }

            if (got_frame && target_format == PIXFMT_YUV420_SEMI_PLANAR) {
                const int uv_height = height / 2;

                if (reserve_buffer(&blended_frame.planes[0].buffer, &blended_frame_capacities[0], width * height) != 0
                    || reserve_buffer(&blended_frame.planes[1].buffer, &blended_frame_capacities[1], width * height / 2) != 0
                    || reserve_buffer(&blend_alpha_y, &blend_alpha_y_capacity, width * height) != 0) {
                    got_frame = false;
                    WARN("Unable to allocate NV12 blend buffers");
                } else {
                    blended_frame.planes[0].stride = width;
                    blended_frame.planes[1].stride = width;
                    blended_frame.height = height;
                    blended_frame.width = width;
                    blended_frame.pixel_format = PIXFMT_YUV420_SEMI_PLANAR;

                    ARGBExtractAlpha(view.planes[0].buffer,
                        view.planes[0].stride,
                        blend_alpha_y,
                        width,
                        width,
                        height);

                    BlendPlane(ui_frame_converted.planes[0].buffer,
                        ui_frame_converted.planes[0].stride,
                        video_frame_converted.planes[0].buffer,
                        video_frame_converted.planes[0].stride,
                        blend_alpha_y,
                        width,
                        blended_frame.planes[0].buffer,
                        blended_frame.planes[0].stride,
                        width,
                        height);

                    BlendPlane(ui_frame_converted.planes[1].buffer,
                        ui_frame_converted.planes[1].stride,
                        video_frame_converted.planes[1].buffer,
                        video_frame_converted.planes[1].stride,
                        blend_alpha_y,
                        width * 2,
                        blended_frame.planes[1].buffer,
                        blended_frame.planes[1].stride,
                        width,
                        uv_height);
                }
            }
            if (got_frame) {
                if (blended_frame.pixel_format == target_format) {
                    final_frame = blended_frame;
                } else if (converter_run(&final_converter, &blended_frame, &final_frame, target_format) != 0) {
                    got_frame = false;
                }
            }
        } else if (video_frame_converted.pixel_format != PIXFMT_INVALID
            && (ui_frame_converted.pixel_format == PIXFMT_INVALID
                || !(video_blank_known ? video_blank : (video_frame.pixel_format == PIXFMT_YUV420_SEMI_PLANAR && nv12_frame_is_blank(&video_frame))))) {
            source = 1; // video
            if (video_frame_converted.pixel_format == target_format) {
                borrow_frame(&final_frame, &video_frame_converted);
            } else if (converter_run(&final_converter, &video_frame_converted, &final_frame, target_format) != 0) {
                got_frame = false;
            }
        } else if (ui_frame_converted.pixel_format != PIXFMT_INVALID) {
            source = this->ui_fallback ? 4 : 2; // fallback or UI only
            if (ui_frame_converted.pixel_format == target_format) {
                borrow_frame(&final_frame, &ui_frame_converted);
            } else if (converter_run(&final_converter, &ui_frame_converted, &final_frame, target_format) != 0) {
                got_frame = false;
            }
        } else {
            got_frame = false;
            WARN("No valid frame to send...");
        }

        uint64_t frame_processed = getticks_us();

        if (this->dump_frames && got_frame && framecounter % 30 == 0) {
            char filename[256];
            snprintf(filename, sizeof(filename), "/tmp/hyperion-webos-dump.%03d.data", (int)(framecounter / 30) % 10);
            FILE* fd = fopen(filename, "wb");
            if (target_format == PIXFMT_RGB)
                fwrite(final_frame.planes[0].buffer, 3 * final_frame.width * final_frame.height, 1, fd);
            if (target_format == PIXFMT_ARGB)
                fwrite(final_frame.planes[0].buffer, 4 * final_frame.width * final_frame.height, 1, fd);
            if (target_format == PIXFMT_YUV420_SEMI_PLANAR) {
                fwrite(final_frame.planes[0].buffer, final_frame.width * final_frame.height, 1, fd);
                fwrite(final_frame.planes[1].buffer, final_frame.width * final_frame.height / 2, 1, fd);
            }
            fclose(fd);
            INFO("Buffer dumped to: %s", filename);
        }

        if (got_frame) {
            if (last_ready) {
                const uint64_t gap = frame_processed - last_ready;
                if (record_ready(this, gap)) peak_at = frame_processed;
                if (gap > longest_gap_us) longest_gap_us = gap > UINT32_MAX ? UINT32_MAX : (uint32_t)gap;
            }
            last_ready = frame_processed;
        }
        this->metrics.source = 0;
        if (got_frame && (!last_sample || frame_processed - last_sample >= 1000000ULL)) {
            this->metrics.source = source;
            this->metrics.peak_age_ms = this->metrics.peak_ms ? (uint32_t)((frame_processed - peak_at) / 1000) : 0;
            last_sample = frame_processed;
        }
        if (got_frame && !hold && this->callback != NULL && (target_format == PIXFMT_RGB || target_format == PIXFMT_ARGB)) {
            record_send(this, this->callback(this->callback_data, final_frame.width, final_frame.height, final_frame.planes[0].buffer));
        }

        if (got_frame && !hold && this->callback_nv12 != NULL && target_format == PIXFMT_YUV420_SEMI_PLANAR) {
            record_send(this, this->callback_nv12(this->callback_data, final_frame.width, final_frame.height, final_frame.planes[0].buffer,
                final_frame.planes[1].buffer, final_frame.planes[0].stride, final_frame.planes[1].stride));
        }

        uint64_t frame_sent = getticks_us();

        if (ui_frame.pixel_format != PIXFMT_INVALID) {
            ui_capture->release_frame(ui_capture->state, &ui_frame);
        }

        if (video_frame.pixel_format != PIXFMT_INVALID) {
            video_capture->release_frame(video_capture->state, &video_frame);
        }

        uint64_t frame_released = getticks_us();

        if (got_frame) {
            // Keep clock reads outside the status lock. Wait is pacing time and
            // does not count against the work budget for a configured frame.
            timing.wait_us += frame_wait - frame_start;
            timing.video_us += video_acquired - frame_wait;
            timing.blank_us += blank_checked - video_acquired;
            timing.ui_us += frame_acquired - blank_checked;
            timing.alpha_us += alpha_checked - frame_acquired;
            timing.convert_us += frame_converted - alpha_checked;
            timing.process_us += frame_processed - frame_converted;
            timing.release_us += frame_released - frame_sent;
            timing.ui_reads += need_ui_capture;
            timing.alpha_checks += check_alpha;
            timing.transparent += skip_transparent_ui;
            timing.over_budget += frame_released - frame_wait > frame_budget_us;
            send_us += frame_sent - frame_processed;
            framecounter += 1;

            if (framecounter % sample_frames == 0) {
                double fps = (sample_frames * 1000000.0) / (getticks_us() - framecounter_start);
                timing.budget_us = (uint32_t)frame_budget_us;
                timing.wait_us /= sample_frames;
                timing.video_us /= sample_frames;
                timing.blank_us /= sample_frames;
                timing.ui_us /= sample_frames;
                timing.alpha_us /= sample_frames;
                timing.convert_us /= sample_frames;
                timing.process_us /= sample_frames;
                timing.release_us /= sample_frames;
                pthread_mutex_lock(&this->vsync_lock);
                this->metrics.framerate = fps;
                this->metrics.timing = timing;
                timing = (capture_timing_t){ 0 };
                this->metrics.video_read_fps = reads * fps / sample_frames;
                this->metrics.buffer_change_fps = changes * fps / sample_frames;
                this->metrics.send_average_us = send_us / (double)sample_frames;
                this->metrics.delivery_count += sample_frames;
                record_window(&this->metrics.history, (capture_window_t){
                    .timing = this->metrics.timing, .fps = fps, .send_us = this->metrics.send_average_us,
                    .deliveries = this->metrics.delivery_count, .longest_gap_us = longest_gap_us,
                    .restarts = this->metrics.restarts, .source = source,
                    .range = __atomic_load_n(&this->picture_range, __ATOMIC_ACQUIRE),
                    .game = __atomic_load_n(&this->picture_game, __ATOMIC_ACQUIRE)
                }, this->fps);
                longest_gap_us = 0;
                this->metrics.video_reads += reads;
                this->metrics.buffer_changes += changes;
                reads = changes = 0;
                send_us = 0;
                pthread_mutex_unlock(&this->vsync_lock);
                DBG("Framerate: %.6f FPS; timings - wait: %" PRIu64 "us, acquire: %" PRIu64 "us, convert: %" PRIu64 "us, process: %" PRIu64 "us, send: %" PRIu64 "us, release: %" PRIu64 "us",
                    fps, frame_wait - frame_start, frame_acquired - frame_wait, frame_converted - frame_acquired, frame_processed - frame_converted, frame_sent - frame_processed, frame_released - frame_sent);

                DBG("        UI: pixfmt: %d; %dx%d", ui_frame.pixel_format, ui_frame.width, ui_frame.height);
                DBG("     VIDEO: pixfmt: %d; %dx%d", video_frame.pixel_format, video_frame.width, video_frame.height);
                DBG("CONV    UI: pixfmt: %d; %dx%d", ui_frame_converted.pixel_format, ui_frame_converted.width, ui_frame_converted.height);
                DBG("CONV VIDEO: pixfmt: %d; %dx%d", video_frame_converted.pixel_format, video_frame_converted.width, video_frame_converted.height);

                framecounter_start = getticks_us();
            }
        }
    }

    INFO("Shutting down...");

    if (this->video_capture_running && video_capture->request_stop) {
        video_capture->request_stop(video_capture->state);
    }
    pthread_join(this->vsync_thread, NULL);
    close_scanner(&scanner);
    free(ui_cache);

    if (this->ui_capture_running) {
        DBG("Terminating UI capture...");
        ui_capture->terminate(ui_capture->state);
        __atomic_store_n(&this->ui_capture_running, false, __ATOMIC_RELEASE);
    }

    if (this->video_capture_running) {
        DBG("Terminating Video capture...");
        video_capture->terminate(video_capture->state);
        __atomic_store_n(&this->video_capture_running, false, __ATOMIC_RELEASE);
    }

    for (int i = 0; i < MAX_PLANES; i++) {
        if (blended_frame.planes[i].buffer != NULL) {
            free(blended_frame.planes[i].buffer);
            blended_frame.planes[i].buffer = NULL;
            blended_frame_capacities[i] = 0;
        }
    }
    free(blend_alpha_y);

    converter_release(&ui_converter);
    converter_release(&video_converter);
    converter_release(&final_converter);
    DBG("Done!");

    return NULL;
}

void unicapture_init(unicapture_state_t* this)
{
    memset(this, 0, sizeof(unicapture_state_t));
    this->vsync = true;
    pthread_mutex_init(&this->vsync_lock, NULL);
    pthread_cond_init(&this->vsync_cond, NULL);
}

int unicapture_start(unicapture_state_t* this)
{
    if (__atomic_load_n(&this->running, __ATOMIC_ACQUIRE)) return 1;
    this->vsync_pending = false;
    this->restart_pending = false;
    memset(&this->metrics, 0, sizeof(this->metrics));
    this->metrics.session = (uint32_t)getticks_us() | 1U;
    __atomic_store_n(&this->running, true, __ATOMIC_RELEASE);
    if (pthread_create(&this->vsync_thread, NULL, unicapture_vsync_handler, this) != 0) {
        __atomic_store_n(&this->running, false, __ATOMIC_RELEASE);
        return -1;
    }
    if (pthread_create(&this->main_thread, NULL, unicapture_run, this) != 0) {
        __atomic_store_n(&this->running, false, __ATOMIC_RELEASE);
        pthread_join(this->vsync_thread, NULL);
        return -1;
    }
    return 0;
}

int unicapture_stop(unicapture_state_t* this)
{
    pthread_mutex_lock(&this->vsync_lock);
    bool running = __atomic_exchange_n(&this->running, false, __ATOMIC_ACQ_REL);
    pthread_cond_broadcast(&this->vsync_cond);
    pthread_mutex_unlock(&this->vsync_lock);
    if (!running) return 1;
    pthread_join(this->main_thread, NULL);
    return 0;
}
