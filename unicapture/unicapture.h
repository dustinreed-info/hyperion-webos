#pragma once
#include "common.h"
#include <pthread.h>
#include <stdint.h>

typedef enum _pixel_format {
    PIXFMT_INVALID = 0,
    PIXFMT_YUV420_PLANAR = 1,
    PIXFMT_YUV420_SEMI_PLANAR = 2,
    PIXFMT_YUV420_INTERLEAVED = 3,
    PIXFMT_YUV422_PLANAR = 4,
    PIXFMT_YUV422_SEMI_PLANAR = 5,
    PIXFMT_YUV422_INTERLEAVED = 6,
    PIXFMT_YUV444_PLANAR = 7,
    PIXFMT_YUV444_SEMI_PLANAR = 8,
    PIXFMT_YUV444_INTERLEAVED = 9,
    PIXFMT_RGB = 10,
    PIXFMT_ABGR = 11,
    PIXFMT_ARGB = 12,
} pixel_format_t;

#define MAX_PLANES 4
typedef struct _frame_info {
    pixel_format_t pixel_format;
    int width;
    int height;

    struct {
        uint8_t* buffer;
        int stride;
    } planes[MAX_PLANES];

    int internal_id;
} frame_info_t;

// Initialize capture backend - if this step succeeds, capture_cleanup **needs
// to be executed**. Otherwise, any allocated resources need to be freed by the
// backend itself.
typedef int (*capture_init_t)(cap_backend_config_t*, void**);

// Start capture - if this step succeeds, capture_terminate **needs to be
// executed**. Otherwise, the backend needs to be reinitialized.
typedef int (*capture_start_t)(void*);
typedef int (*capture_terminate_t)(void*);

// Wait for next video frame/vsync
typedef int (*capture_wait_t)(void*);

// Capture single video frame - if this step succeeds, capture_release_frame
// **needs to be executed**.
typedef int (*capture_acquire_frame_t)(void*, frame_info_t*);

// Called after frame processing has been finished
typedef int (*capture_release_frame_t)(void*, frame_info_t*);

typedef int (*capture_cleanup_t)(void*);

typedef struct _capture_backend {
    char* name;
    void* state;

    capture_init_t init;
    capture_cleanup_t cleanup;

    capture_start_t start;
    capture_terminate_t terminate;

    capture_wait_t wait;
    void (*request_stop)(void* state);

    capture_acquire_frame_t acquire_frame;
    capture_release_frame_t release_frame;
} capture_backend_t;

/*
 * Callback for submitting new image data to hyperion
 * To be called from capture backend implementation
 */
// A positive skip differs from an attempted write that returned an error.
enum { UNICAPTURE_SKIPPED = 1 };
typedef int (*unicapture_imagedata_callback_t)(void* data, int width, int height, uint8_t* rgb_data);
typedef int (*unicapture_imagedata_nv12_callback_t)(void* data, int width, int height, uint8_t* y, uint8_t* uv, int stride_y, int stride_uv);

// Averages cover the same 60 prepared frames as the capture FPS sample.
typedef struct {
    double wait_us, video_us, blank_us, ui_us, alpha_us, convert_us, process_us, release_us;
    uint32_t ui_reads, alpha_checks, transparent, over_budget, budget_us;
} capture_timing_t;

// Only aggregates. The previous two windows keep rotating after a dip.
typedef struct {
    capture_timing_t timing;
    double fps, send_us;
    uint32_t deliveries, longest_gap_us, restarts;
    uint8_t source, range, game;
} capture_window_t;

typedef struct {
    capture_window_t previous[2], incident[5];
    uint8_t previous_count, count, trigger, recovery;
    uint32_t events;
} capture_history_t;

typedef struct _unicapture_state {
    capture_backend_t* ui_capture;
    capture_backend_t* video_capture;

    bool vsync;
    uint32_t fps;
    pixel_format_t target_format;

    bool running;
    pthread_t main_thread;

    bool ui_capture_running;
    bool video_capture_running;
    uint64_t video_capture_rate_restart; // when it was last restarted for its frame rate, us
    double source_fps; // of the video playing, 0 when not known; set from any thread

    bool restart_pending;
    bool vsync_pending;
    pthread_t vsync_thread;
    pthread_mutex_t vsync_lock;
    pthread_cond_t vsync_cond;

    unicapture_imagedata_callback_t callback;
    unicapture_imagedata_nv12_callback_t callback_nv12;
    void* callback_data;

    // Written by Luna callbacks, sampled on the capture thread.
    uint8_t picture_range;
    uint8_t picture_game;

    bool dump_frames;
    bool ui_fallback;

    struct {
        double framerate;
        capture_timing_t timing;
        capture_history_t history;
        double video_read_fps, buffer_change_fps, send_average_us;
        uint32_t delivery_count, video_reads, buffer_changes;
        uint32_t restarts;
        uint32_t send_errors;
        uint32_t session, skipped;
        uint32_t waits, last_wait_ms;
        uint32_t gaps, last_gap_ms;
        uint32_t peak_ms, peak_age_ms;
        uint8_t source;
    } metrics;
} unicapture_state_t;

#ifdef __cplusplus
extern "C" {
#endif
void unicapture_init(unicapture_state_t* state);
int unicapture_try_backends(cap_backend_config_t* config, capture_backend_t* backend, const char* const* candidates);
int unicapture_init_backend(cap_backend_config_t* config, capture_backend_t* backend, const char* name);
int unicapture_start(unicapture_state_t* state);
int unicapture_stop(unicapture_state_t* state);
#ifdef __cplusplus
}
#endif
