#include "service.h"
#include "hyperion_client.h"
#include "json_rpc_client.h"
#include "log.h"
#include "pthread.h"
#include "quirks.h"
#include "settings.h"
#include "unicapture.h"
#include "version.h"
#include <errno.h>
#include <luna-service2/lunaservice.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define HYPERHDR_SYNC_RETRY_US (10 * G_USEC_PER_SEC)
#define VIDEO_RETRY_SECONDS 10
#define VIDEO_RETRY_LIMIT 6

// This is a deprecated symbol present in meta-lg-webos-ndk but missing in
// latest buildroot NDK. It is required for proper public service registration
// before webOS 3.5.
//
// SECURITY_COMPATIBILITY flag present in CMakeList disables deprecation notices, see:
// https://github.com/webosose/luna-service2/blob/b74b1859372597fcd6f0f7d9dc3f300acbf6ed6c/include/public/luna-service2/lunaservice.h#L49-L53
extern bool LSRegisterPubPriv(const char* name, LSHandle** sh,
    bool public_bus,
    LSError* lserror) __attribute__((weak));

static bool is_vtcapture_backend_name(const char* name)
{
    return name != NULL && strstr(name, "vtcapture") != NULL;
}

static int effective_video_quirks(int configured_quirks, bool is_vtcapture, bool no_hdr, bool has_hdr, int desired_hdr)
{
    // On webOS vtcapture, SCALER_OUTPUT (0x4) and SCALER_INPUT (0x8) tap
    // before the Dolby Vision composer and corrupt Dolby Vision frames.
    // Fall back to DISPLAY_OUTPUT while Dolby Vision is active, while
    // preserving unrelated flags such as QUIRK_VTCAPTURE_FORCE_CAPTURE.
    if (is_vtcapture && !no_hdr && has_hdr && desired_hdr == DOLBYVISION) {
        return configured_quirks & ~(QUIRK_ALTERNATIVE_DUMP_LOCATION | QUIRK_ALTERNATIVE_DUMP_LOCATION_2);
    }
    return configured_quirks;
}

static void service_snapshot_hdr_state(service_t* service, bool* has_hdr, int* desired_hdr)
{
    *has_hdr = false;
    *desired_hdr = SDR;
    if (!service || !service->rpc_sync_lock_initialized) {
        return;
    }
    pthread_mutex_lock(&service->rpc_sync_lock);
    *has_hdr = service->has_desired_hdr;
    *desired_hdr = service->desired_hdr;
    pthread_mutex_unlock(&service->rpc_sync_lock);
}

static int service_sync_video_quirks(service_t* service)
{
    if (!service || !service->settings || !service->video_backend_initialized
        || !is_vtcapture_backend_name(service->video_backend.name)) {
        return 0;
    }

    bool has_hdr = false;
    int desired_hdr = SDR;
    service_snapshot_hdr_state(service, &has_hdr, &desired_hdr);

    int target_quirks = effective_video_quirks(service->settings->quirks, true,
        service->settings->no_hdr, has_hdr, desired_hdr);
    if (target_quirks == service->active_video_quirks) {
        return 0;
    }

    INFO("Switching vtcapture quirks %d -> %d for dynamic range %d",
        service->active_video_quirks, target_quirks, desired_hdr);

    const bool was_running = service->running;
    if (was_running) {
        unicapture_stop(&service->unicapture);
    }

    if (service->video_backend.cleanup && service->video_backend.state) {
        service->video_backend.cleanup(service->video_backend.state);
        service->video_backend.state = NULL;
    }

    cap_backend_config_t config;
    config.resolution_width = service->settings->width;
    config.resolution_height = service->settings->height;
    config.fps = service->settings->fps;
    config.quirks = target_quirks;

    if (!service->video_backend.init
        || service->video_backend.init(&config, &service->video_backend.state) != 0) {
        ERR("Failed to reinitialize %s with quirks %d", service->video_backend.name, target_quirks);
        service->video_backend_initialized = false;
        service->unicapture.video_capture = NULL;
        if (was_running && unicapture_start(&service->unicapture) != 0) {
            service_stop(service);
        }
        return -1;
    }

    service->active_video_quirks = target_quirks;

    if (was_running && unicapture_start(&service->unicapture) != 0) {
        ERR("Failed to restart unicapture after switching vtcapture quirks");
        service_stop(service);
        return -1;
    }

    return 0;
}

static char* service_rpc_host(const service_t* service)
{
    return service->settings->unix_socket ? "127.0.0.1" : service->settings->address;
}

static void service_sync_hyperhdr_state(service_t* service, bool force)
{
    if (!service || !service->settings || !service->rpc_sync_lock_initialized) {
        return;
    }

    char* rpc_host = service_rpc_host(service);

    bool do_hdr = false;
    int hdr_val = 0;
    bool do_game = false;
    int game_val = 0;
    bool do_scale = false;
    int scale_val = 0;

    pthread_mutex_lock(&service->rpc_call_lock);

    pthread_mutex_lock(&service->rpc_sync_lock);
    if (force) {
        service->applied_hdr = -1;
        service->applied_game_mode = -1;
        service->applied_scale_pct = -1;
    }

    if (!service->settings->no_hdr && service->has_desired_hdr && service->desired_hdr != service->applied_hdr) {
        do_hdr = true;
        hdr_val = service->desired_hdr;
    }
    if (service->has_desired_game_mode
        && ((service->applied_game_mode == -1 && service->desired_game_mode == 1)
            || (service->applied_game_mode != -1 && service->desired_game_mode != service->applied_game_mode))) {
        do_game = true;
        game_val = service->desired_game_mode;
    }
    if (service->settings->brightness_sync && service->has_desired_scale_pct
        && service->desired_scale_pct != service->applied_scale_pct) {
        do_scale = true;
        scale_val = service->desired_scale_pct;
    }
    pthread_mutex_unlock(&service->rpc_sync_lock);

    if (do_hdr) {
        int ret = set_hdr_state(rpc_host, RPC_PORT, (DynamicRange)hdr_val);
        if (ret == 0) {
            pthread_mutex_lock(&service->rpc_sync_lock);
            service->applied_hdr = hdr_val;
            pthread_mutex_unlock(&service->rpc_sync_lock);
        } else {
            WARN("service_sync_hyperhdr_state: set_hdr_state(%d) failed, ret: %d", hdr_val, ret);
        }
    }

    if (do_game) {
        int ret = set_smoothing_time(rpc_host, RPC_PORT, game_val ? 30 : 0);
        if (ret == 0) {
            pthread_mutex_lock(&service->rpc_sync_lock);
            service->applied_game_mode = game_val;
            pthread_mutex_unlock(&service->rpc_sync_lock);
        } else {
            WARN("service_sync_hyperhdr_state: set_smoothing_time(%d) failed, ret: %d", game_val ? 30 : 0, ret);
        }
    }

    if (do_scale) {
        double scale = scale_val / 100.0;
        int ret = set_brightness_scale(rpc_host, RPC_PORT, scale);
        if (ret == 0) {
            pthread_mutex_lock(&service->rpc_sync_lock);
            service->applied_scale_pct = scale_val;
            pthread_mutex_unlock(&service->rpc_sync_lock);
        } else {
            WARN("service_sync_hyperhdr_state: set_brightness_scale(%.2f) failed, ret: %d", scale, ret);
        }
    }

    pthread_mutex_unlock(&service->rpc_call_lock);
}

void* connection_loop(void* data)
{
    service_t* service = (service_t*)data;
    DBG("Starting connection loop");
    while (__atomic_load_n(&service->connection_loop_running, __ATOMIC_ACQUIRE)) {
        INFO("Connecting hyperion-client..");
        if ((hyperion_client("webos", service->settings->address, service->settings->port,
                service->settings->unix_socket, service->settings->priority))
            != 0) {
            ERR("Error! hyperion_client.");
        } else {
            INFO("hyperion-client connected!");
            __atomic_store_n(&service->connected, true, __ATOMIC_RELEASE);
            service_sync_hyperhdr_state(service, true);
            gint64 synced_at = g_get_monotonic_time();
            while (__atomic_load_n(&service->connection_loop_running, __ATOMIC_ACQUIRE)) {
                if (hyperion_read() < 0) {
                    ERR("Error! Connection timeout.");
                    break;
                }
                // Sends only what did not arrive, for example because the web port opened later than this one.
                if (g_get_monotonic_time() - synced_at > HYPERHDR_SYNC_RETRY_US) {
                    service_sync_hyperhdr_state(service, false);
                    synced_at = g_get_monotonic_time();
                }
            }
            __atomic_store_n(&service->connected, false, __ATOMIC_RELEASE);
        }

        hyperion_destroy();

        if (__atomic_load_n(&service->connection_loop_running, __ATOMIC_ACQUIRE)) {
            INFO("Connection destroyed, waiting...");
            sleep(1);
        }
    }

    INFO("Ending connection loop");
    DBG("Connection loop exiting");
    return 0;
}

int service_feed_frame(void* data, int width, int height, uint8_t* rgb_data)
{
    int ret;
    if ((ret = hyperion_set_image(&((service_t*)data)->unicapture, rgb_data, width, height)) < 0) {
        WARN("Frame sending failed: %d", ret);
    }

    return ret;
}

int service_feed_nv12_frame(void* data, int width, int height, uint8_t* y, uint8_t* uv, int stride_y, int stride_uv)
{
    int ret;
    if ((ret = hyperion_set_nv12_image(&((service_t*)data)->unicapture, y, uv, width, height, stride_y, stride_uv)) < 0) {
        WARN("Frame sending failed: %d", ret);
    }

    return ret;
}

int service_init(service_t* service, settings_t* settings)
{
    service->settings = settings;

    if (!service->rpc_sync_lock_initialized) {
        pthread_mutex_init(&service->rpc_sync_lock, NULL);
        pthread_mutex_init(&service->rpc_call_lock, NULL);
        service->rpc_sync_lock_initialized = true;
        service->applied_hdr = -1;
        service->applied_game_mode = -1;
        service->applied_scale_pct = -1;
        service->last_backlight = 100;
        service->screen_off_active = false;
    }

    // Also called when settings change; the TV only tells the rate when it changes.
    const double source_fps = service->unicapture.source_fps;
    unicapture_init(&service->unicapture);
    service->unicapture.source_fps = source_fps;
    service->unicapture.vsync = settings->vsync;
    service->unicapture.fps = settings->fps;
    service->unicapture.target_format = settings->send_nv12 ? PIXFMT_YUV420_SEMI_PLANAR : PIXFMT_RGB;
    service->unicapture.callback = &service_feed_frame;
    service->unicapture.callback_nv12 = &service_feed_nv12_frame;
    service->unicapture.callback_data = (void*)service;
    service->unicapture.dump_frames = settings->dump_frames;
    service->unicapture.ui_fallback = settings->ui_fallback;

    pthread_mutex_lock(&service->rpc_sync_lock);
    if (service->has_desired_hdr && service->desired_hdr >= SDR) {
        __atomic_store_n(&service->unicapture.picture_range, (uint8_t)(service->desired_hdr + 1), __ATOMIC_RELAXED);
    }
    if (service->has_desired_game_mode) {
        __atomic_store_n(&service->unicapture.picture_game, (uint8_t)(service->desired_game_mode ? 1 : 0), __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&service->rpc_sync_lock);

    service_init_backends(service);

    return 0;
}

void service_init_backends(service_t* service)
{
    settings_t* settings = service->settings;

    cap_backend_config_t config;
    config.resolution_width = settings->width;
    config.resolution_height = settings->height;
    config.fps = settings->fps;
    config.quirks = settings->quirks;

    const char* const ui_backends[] = { "libgm_backend.so", "libhalgal_backend.so", NULL };
    char backend_name[FILENAME_MAX] = { 0 };

    if (!service->ui_backend_initialized) {
        service->unicapture.ui_capture = NULL;

        if (settings->no_gui) {
            INFO("UI capture disabled");
        } else {
            if (settings->ui_backend == NULL || settings->ui_backend[0] == '\0' || strcmp(settings->ui_backend, "auto") == 0) {
                INFO("Autodetecting UI backend...");
                if (unicapture_try_backends(&config, &service->ui_backend, ui_backends) == 0) {
                    service->unicapture.ui_capture = &service->ui_backend;
                    service->ui_backend_initialized = true;
                }
            } else {
                snprintf(backend_name, sizeof(backend_name), "%s_backend.so", settings->ui_backend);
                if (unicapture_init_backend(&config, &service->ui_backend, backend_name) == 0) {
                    service->unicapture.ui_capture = &service->ui_backend;
                    service->ui_backend_initialized = true;
                }
            }
        }
    }

    if (!service->video_backend_initialized) {
        service->unicapture.video_capture = NULL;

        if (settings->no_video) {
            INFO("Video capture disabled");
        } else {
            bool has_hdr = false;
            int desired_hdr = SDR;
            service_snapshot_hdr_state(service, &has_hdr, &desired_hdr);

            if (settings->video_backend == NULL || settings->video_backend[0] == '\0' || strcmp(settings->video_backend, "auto") == 0) {
                INFO("Autodetecting video backend...");
                int vt_quirks = effective_video_quirks(settings->quirks, true, settings->no_hdr, has_hdr, desired_hdr);
                config.quirks = vt_quirks;
                if (unicapture_init_backend(&config, &service->video_backend, "libvtcapture_backend.so") == 0) {
                    service->unicapture.video_capture = &service->video_backend;
                    service->video_backend_initialized = true;
                    service->video_worked = true;
                    service->video_retries = 0;
                    service->active_video_quirks = vt_quirks;
                } else {
                    config.quirks = settings->quirks;
                    if (unicapture_init_backend(&config, &service->video_backend, "libdile_vt_backend.so") == 0) {
                        service->unicapture.video_capture = &service->video_backend;
                        service->video_backend_initialized = true;
                        service->video_worked = true;
                        service->video_retries = 0;
                        service->active_video_quirks = settings->quirks;
                    }
                }
            } else {
                snprintf(backend_name, sizeof(backend_name), "%s_backend.so", settings->video_backend);
                int video_quirks = effective_video_quirks(settings->quirks, is_vtcapture_backend_name(backend_name),
                    settings->no_hdr, has_hdr, desired_hdr);
                config.quirks = video_quirks;
                if (unicapture_init_backend(&config, &service->video_backend, backend_name) == 0) {
                    service->unicapture.video_capture = &service->video_backend;
                    service->video_backend_initialized = true;
                    service->video_worked = true;
                    service->video_retries = 0;
                    service->active_video_quirks = video_quirks;
                }
            }
        }
    }
}

void service_destroy_backends(service_t* service)
{
    if (service->ui_backend_initialized && service->ui_backend.cleanup) {
        DBG("Cleaning up UI backend...");
        DBG("Result: %d", service->ui_backend.cleanup(service->ui_backend.state));
        service->ui_backend_initialized = false;
    }

    if (service->video_backend_initialized && service->video_backend.cleanup) {
        DBG("Cleaning up video backend...");
        DBG("Result: %d", service->video_backend.cleanup(service->video_backend.state));
        service->video_backend_initialized = false;
    }
}

int service_destroy(service_t* service)
{
    service_stop(service);
    service_destroy_backends(service);
    pthread_cond_destroy(&service->unicapture.vsync_cond);
    pthread_mutex_destroy(&service->unicapture.vsync_lock);
    hyperion_cleanup();
    return 0;
}

int service_start(service_t* service)
{
    if (service->running) {
        return 1;
    }

    service->power_paused = false; // also after a manual start in standby, so the next standby pauses again
    service_init_backends(service);

    service->running = true;
    int res = unicapture_start(&service->unicapture);

    if (res != 0) {
        service->running = false;
        return res;
    }

    __atomic_store_n(&service->connection_loop_running, true, __ATOMIC_RELEASE);
    if (pthread_create(&service->connection_thread, NULL, connection_loop, service) != 0) {
        unicapture_stop(&service->unicapture);
        __atomic_store_n(&service->connection_loop_running, false, __ATOMIC_RELEASE);
        service->running = false;
        return -1;
    }
    return 0;
}

int service_stop(service_t* service)
{
    if (!service->running) {
        return 1;
    }

    __atomic_store_n(&service->connection_loop_running, false, __ATOMIC_RELEASE);
    hyperion_shutdown();
    unicapture_stop(&service->unicapture);
    pthread_join(service->connection_thread, NULL);
    service->running = false;

    service_destroy_backends(service);

    return 0;
}

// The video driver may not be ready right after standby or a change of the picture mode. Runs in the main loop like the Luna callbacks.
static gboolean service_retry_video(gpointer data)
{
    service_t* service = (service_t*)data;
    if (service->running && !service->video_backend_initialized && service->video_worked
        && !service->settings->no_video && service->video_retries < VIDEO_RETRY_LIMIT) {
        service->video_retries++;
        INFO("Video capture is missing, trying again (%d of %d)", service->video_retries, VIDEO_RETRY_LIMIT);
        service_stop(service);
        service_start(service);
    }
    return G_SOURCE_CONTINUE;
}

bool service_method_start(LSHandle* sh, LSMessage* msg, void* data)
{
    service_t* service = (service_t*)data;
    LSError lserror;
    LSErrorInit(&lserror);

    jvalue_ref jobj = jobject_create();

    jobject_set(jobj, j_cstr_to_buffer("returnValue"), jboolean_create(service_start(service) == 0));

    LSMessageReply(sh, msg, jvalue_tostring_simple(jobj), &lserror);

    j_release(&jobj);
    return false;
}

bool service_method_stop(LSHandle* sh, LSMessage* msg, void* data)
{
    service_t* service = (service_t*)data;
    LSError lserror;
    LSErrorInit(&lserror);

    jvalue_ref jobj = jobject_create();

    jobject_set(jobj, j_cstr_to_buffer("returnValue"), jboolean_create(service_stop(service) == 0));

    LSMessageReply(sh, msg, jvalue_tostring_simple(jobj), &lserror);

    j_release(&jobj);
    return false;
}

// Serialize the snapshot after releasing the capture thread's status lock.
static jvalue_ref capture_incident(const capture_history_t* history)
{
    jvalue_ref report = jobject_create();
    jvalue_ref windows = jarray_create(NULL);
    jobject_set(report, j_cstr_to_buffer("events"), jnumber_create_f64(history->events));
    jobject_set(report, j_cstr_to_buffer("trigger"), jnumber_create_f64(history->trigger));
    for (unsigned i = 0; i < history->count; ++i) {
        const capture_window_t* w = &history->incident[i];
        const capture_timing_t* t = &w->timing;
        jvalue_ref row = jobject_create();
        jobject_set(row, j_cstr_to_buffer("deliveries"), jnumber_create_f64(w->deliveries));
        jobject_set(row, j_cstr_to_buffer("framerate"), jnumber_create_f64(w->fps));
        jobject_set(row, j_cstr_to_buffer("longestGapUs"), jnumber_create_f64(w->longest_gap_us));
        jobject_set(row, j_cstr_to_buffer("restarts"), jnumber_create_f64(w->restarts));
        jobject_set(row, j_cstr_to_buffer("source"), jnumber_create_f64(w->source));
        jobject_set(row, j_cstr_to_buffer("range"), jnumber_create_f64(w->range));
        jobject_set(row, j_cstr_to_buffer("game"), jnumber_create_f64(w->game));
        jobject_set(row, j_cstr_to_buffer("frameBudgetUs"), jnumber_create_f64(t->budget_us));
        jobject_set(row, j_cstr_to_buffer("overBudgetLast60"), jnumber_create_f64(t->over_budget));
        jobject_set(row, j_cstr_to_buffer("uiReadsLast60"), jnumber_create_f64(t->ui_reads));
        jobject_set(row, j_cstr_to_buffer("alphaChecksLast60"), jnumber_create_f64(t->alpha_checks));
        jobject_set(row, j_cstr_to_buffer("transparentLast60"), jnumber_create_f64(t->transparent));
        jobject_set(row, j_cstr_to_buffer("sendAverageUs"), jnumber_create_f64(w->send_us));
        jobject_set(row, j_cstr_to_buffer("waitAverageUs"), jnumber_create_f64(t->wait_us));
        jobject_set(row, j_cstr_to_buffer("videoAverageUs"), jnumber_create_f64(t->video_us));
        jobject_set(row, j_cstr_to_buffer("blankAverageUs"), jnumber_create_f64(t->blank_us));
        jobject_set(row, j_cstr_to_buffer("uiAverageUs"), jnumber_create_f64(t->ui_us));
        jobject_set(row, j_cstr_to_buffer("alphaAverageUs"), jnumber_create_f64(t->alpha_us));
        jobject_set(row, j_cstr_to_buffer("convertAverageUs"), jnumber_create_f64(t->convert_us));
        jobject_set(row, j_cstr_to_buffer("processAverageUs"), jnumber_create_f64(t->process_us));
        jobject_set(row, j_cstr_to_buffer("releaseAverageUs"), jnumber_create_f64(t->release_us));
        jarray_append(windows, row);
    }
    jobject_set(report, j_cstr_to_buffer("windows"), windows);
    return report;
}

bool service_method_status(LSHandle* sh, LSMessage* msg, void* data)
{
    service_t* service = (service_t*)data;
    jvalue_ref jobj = jobject_create();
    LSError lserror;
    LSErrorInit(&lserror);

    jobject_set(jobj, j_cstr_to_buffer("returnValue"), jboolean_create(true));
    jobject_set(jobj, j_cstr_to_buffer("elevated"), jboolean_create(getuid() == 0));
    jobject_set(jobj, j_cstr_to_buffer("version"), jstring_create(HYPERION_WEBOS_VERSION));
    jobject_set(jobj, j_cstr_to_buffer("isRunning"), jboolean_create(service->running));
    jobject_set(jobj, j_cstr_to_buffer("connected"), jboolean_create(__atomic_load_n(&service->connected, __ATOMIC_ACQUIRE)));
    jobject_set(jobj, j_cstr_to_buffer("videoBackend"), service->video_backend.name ? jstring_create(service->video_backend.name) : jnull());
    jobject_set(jobj, j_cstr_to_buffer("videoRunning"), jboolean_create(__atomic_load_n(&service->unicapture.video_capture_running, __ATOMIC_ACQUIRE)));
    jobject_set(jobj, j_cstr_to_buffer("activeVideoQuirks"), jnumber_create_i32(service->active_video_quirks));
    jobject_set(jobj, j_cstr_to_buffer("uiBackend"), service->ui_backend.name ? jstring_create(service->ui_backend.name) : jnull());
    jobject_set(jobj, j_cstr_to_buffer("uiRunning"), jboolean_create(__atomic_load_n(&service->unicapture.ui_capture_running, __ATOMIC_ACQUIRE)));
    pthread_mutex_lock(&service->unicapture.vsync_lock);
    const capture_history_t history = service->unicapture.metrics.history;
    const double fps = service->unicapture.metrics.framerate;
    const double video_reads = service->unicapture.metrics.video_read_fps;
    const double buffer_changes = service->unicapture.metrics.buffer_change_fps;
    const double send_us = service->unicapture.metrics.send_average_us;
    const capture_timing_t timing = service->unicapture.metrics.timing;
    const uint32_t deliveries = service->unicapture.metrics.delivery_count;
    const uint32_t reads = service->unicapture.metrics.video_reads;
    const uint32_t changes = service->unicapture.metrics.buffer_changes;
    pthread_mutex_unlock(&service->unicapture.vsync_lock);
    if (history.count) jobject_set(jobj, j_cstr_to_buffer("lastSlowdown"), capture_incident(&history));
    jobject_set(jobj, j_cstr_to_buffer("framerate"), jnumber_create_f64(fps));
    jobject_set(jobj, j_cstr_to_buffer("videoReadFps"), jnumber_create_f64(video_reads));
    jobject_set(jobj, j_cstr_to_buffer("bufferChangeFps"), jnumber_create_f64(buffer_changes));
    jobject_set(jobj, j_cstr_to_buffer("sendAverageUs"), jnumber_create_f64(send_us));
    jobject_set(jobj, j_cstr_to_buffer("waitAverageUs"), jnumber_create_f64(timing.wait_us));
    jobject_set(jobj, j_cstr_to_buffer("videoAverageUs"), jnumber_create_f64(timing.video_us));
    jobject_set(jobj, j_cstr_to_buffer("blankAverageUs"), jnumber_create_f64(timing.blank_us));
    jobject_set(jobj, j_cstr_to_buffer("uiAverageUs"), jnumber_create_f64(timing.ui_us));
    jobject_set(jobj, j_cstr_to_buffer("alphaAverageUs"), jnumber_create_f64(timing.alpha_us));
    jobject_set(jobj, j_cstr_to_buffer("convertAverageUs"), jnumber_create_f64(timing.convert_us));
    jobject_set(jobj, j_cstr_to_buffer("processAverageUs"), jnumber_create_f64(timing.process_us));
    jobject_set(jobj, j_cstr_to_buffer("releaseAverageUs"), jnumber_create_f64(timing.release_us));
    jobject_set(jobj, j_cstr_to_buffer("uiReadsLast60"), jnumber_create_f64(timing.ui_reads));
    jobject_set(jobj, j_cstr_to_buffer("alphaChecksLast60"), jnumber_create_f64(timing.alpha_checks));
    jobject_set(jobj, j_cstr_to_buffer("transparentLast60"), jnumber_create_f64(timing.transparent));
    jobject_set(jobj, j_cstr_to_buffer("frameBudgetUs"), jnumber_create_f64(timing.budget_us));
    jobject_set(jobj, j_cstr_to_buffer("overBudgetLast60"), jnumber_create_f64(timing.over_budget));
    jobject_set(jobj, j_cstr_to_buffer("deliveries"), jnumber_create_f64(deliveries));
    jobject_set(jobj, j_cstr_to_buffer("videoReads"), jnumber_create_f64(reads));
    jobject_set(jobj, j_cstr_to_buffer("bufferChanges"), jnumber_create_f64(changes));
    jobject_set(jobj, j_cstr_to_buffer("repeatReads"), jnumber_create_f64(reads - changes));

    LSMessageReply(sh, msg, jvalue_tostring_simple(jobj), &lserror);

    j_release(&jobj);

    return true;
}

bool service_method_get_settings(LSHandle* sh, LSMessage* msg, void* data)
{
    service_t* service = (service_t*)data;
    LSError lserror;
    LSErrorInit(&lserror);

    jvalue_ref jobj = jobject_create();

    jobject_set(jobj, j_cstr_to_buffer("returnValue"), jboolean_create(true));
    settings_save_json(service->settings, jobj);

    LSMessageReply(sh, msg, jvalue_tostring_simple(jobj), &lserror);

    j_release(&jobj);

    return true;
}

bool service_method_set_settings(LSHandle* sh, LSMessage* msg, void* data)
{
    service_t* service = (service_t*)data;
    LSError lserror;
    LSErrorInit(&lserror);

    JSchemaInfo schema;
    jvalue_ref parsed;

    jschema_info_init(&schema, jschema_all(), NULL, NULL);
    parsed = jdom_parse(j_cstr_to_buffer(LSMessageGetPayload(msg)), DOMOPT_NOOPT, &schema);

    if (jis_null(parsed)) {
        j_release(&parsed);
        return false;
    }

    // Readers may still be using the connection address or backend names.
    // Stage the changes and retain the running configuration if persistence fails.
    settings_t next = *service->settings;
    next.video_backend = strdup(service->settings->video_backend);
    next.ui_backend = strdup(service->settings->ui_backend);
    next.address = strdup(service->settings->address);
    int res = -1;
    if (next.video_backend && next.ui_backend && next.address && settings_load_json(&next, parsed) == 0
        && next.video_backend && next.ui_backend && next.address) {
        res = settings_save_file(&next, SETTINGS_PERSISTENCE_PATH);
    }
    if (res == 0) {
        const bool was_running = service->running;
        service_destroy(service);
        settings_t previous = *service->settings;
        *service->settings = next;
        next = previous;
        service_init(service, service->settings);
        if (was_running) res = service_start(service);

        const char* startup_directory = "/var/lib/webosbrew/init.d";
        const char* startup_symlink = "/var/lib/webosbrew/init.d/piccapautostart";
        const char* startup_script = "/media/developer/apps/usr/palm/services/org.webosbrew.piccap.service/piccapautostart";

        if (unlink(startup_symlink) != 0 && errno != ENOENT) {
            WARN("Startup symlink removal failed: %s", strerror(errno));
        }

        if (service->settings->autostart) {
            mkdir(startup_directory, 0755);
            if (symlink(startup_script, startup_symlink) != 0) {
                WARN("Startup symlink creation failed: %s", strerror(errno));
            }
        }
    }

    free(next.address);
    free(next.ui_backend);
    free(next.video_backend);

    jvalue_ref jobj = jobject_create();
    jobject_set(jobj, j_cstr_to_buffer("returnValue"), jboolean_create(res == 0));

    LSMessageReply(sh, msg, jvalue_tostring_simple(jobj), &lserror);

    j_release(&parsed);
    j_release(&jobj);

    return true;
}

LSMethod methods[] = {
    { "start", service_method_start, LUNA_METHOD_FLAGS_NONE },
    { "stop", service_method_stop, LUNA_METHOD_FLAGS_NONE },
    { "status", service_method_status, LUNA_METHOD_FLAGS_NONE },
    { "getSettings", service_method_get_settings, LUNA_METHOD_FLAGS_NONE },
    { "setSettings", service_method_set_settings, LUNA_METHOD_FLAGS_NONE },
    { 0, 0, 0 }
};

static bool power_callback(LSHandle* sh __attribute__((unused)), LSMessage* msg, void* data)
{
    JSchemaInfo schema;
    jvalue_ref parsed;
    service_t* service = (service_t*)data;

    if (service->settings->no_powerstate) {
        return false;
    }

    INFO("Power status callback message: %s", LSMessageGetPayload(msg));

    jschema_info_init(&schema, jschema_all(), NULL, NULL);
    parsed = jdom_parse(j_cstr_to_buffer(LSMessageGetPayload(msg)), DOMOPT_NOOPT, &schema);

    // Parsing failed
    if (jis_null(parsed)) {
        j_release(&parsed);
        return true;
    }

    jvalue_ref state_ref = jobject_get(parsed, j_cstr_to_buffer("state"));
    if (!jis_valid(state_ref)) {
        DBG("power_callback: luna-reply does not contain 'state'");
        j_release(&parsed);
        return true;
    }

    raw_buffer state_buf = jstring_get(state_ref);
    const char* state_str = state_buf.m_str;
    bool target_state = strcmp(state_str, "Active") == 0;

    if (!service->running && target_state && service->power_paused) {
        INFO("Resuming after power pause...");
        service->power_paused = false;
        service_start(service);
    }

    if (service->running && !target_state && !service->power_paused) {
        INFO("Pausing due to power event...");
        service->power_paused = true;
        service_stop(service);
    }

    jstring_free_buffer(state_buf);
    j_release(&parsed);

    return true;
}

// Both sources can report an unknown mode while the HDMI signal settles.
static bool update_dynamic_range(service_t* service, DynamicRange range)
{
    if (range == RANGE_UNKNOWN) {
        return false;
    }
    pthread_mutex_lock(&service->rpc_sync_lock);
    bool changed = !service->has_desired_hdr || service->desired_hdr != (int)range
        || service->applied_hdr != (int)range;
    service->has_desired_hdr = true;
    service->desired_hdr = (int)range;
    __atomic_store_n(&service->unicapture.picture_range, (uint8_t)(range + 1), __ATOMIC_RELAXED);
    pthread_mutex_unlock(&service->rpc_sync_lock);
    return changed;
}

static bool videooutput_callback(LSHandle* sh __attribute__((unused)), LSMessage* msg, void* data)
{
    JSchemaInfo schema;
    jvalue_ref parsed;
    service_t* service = (service_t*)data;

    // INFO("Videooutput status callback message: %s", LSMessageGetPayload(msg));

    jschema_info_init(&schema, jschema_all(), NULL, NULL);
    parsed = jdom_parse(j_cstr_to_buffer(LSMessageGetPayload(msg)), DOMOPT_NOOPT, &schema);

    // Parsing failed
    if (jis_null(parsed)) {
        j_release(&parsed);
        return true;
    }

    // Get to the information we want (hdrType)
    jvalue_ref video_ref = jobject_get(parsed, j_cstr_to_buffer("video"));
    if (jis_null(video_ref) || !jis_valid(video_ref)) {
        j_release(&parsed);
        return true;
    }
    if (jis_array(video_ref) && jarray_size(video_ref) == 0) {
        // No video: the last rate says nothing about the next one.
        const double no_fps = 0;
        __atomic_store(&service->unicapture.source_fps, &no_fps, __ATOMIC_RELAXED);
        j_release(&parsed);
        return false;
    }
    jvalue_ref video_0_ref = jarray_get(video_ref, 0); // should always be index 0 = main screen ?!
    if (jis_null(video_0_ref) || !jis_valid(video_0_ref)) {
        j_release(&parsed);
        return true;
    }
    double source_fps = 0;
    jvalue_ref frame_rate_ref = jobject_get(video_0_ref, j_cstr_to_buffer("frameRate"));
    if (jis_number(frame_rate_ref)) {
        jnumber_get_f64(frame_rate_ref, &source_fps);
    }
    __atomic_store(&service->unicapture.source_fps, &source_fps, __ATOMIC_RELAXED);

    if (service->settings->no_hdr) {
        j_release(&parsed);
        return false;
    }

    jvalue_ref video_info_ref = jobject_get(video_0_ref, j_cstr_to_buffer("videoInfo"));
    if (jis_null(video_info_ref) || !jis_valid(video_info_ref)) {
        j_release(&parsed);
        return true;
    }
    jvalue_ref hdr_type_ref = jobject_get(video_info_ref, j_cstr_to_buffer("hdrType"));
    if (jis_null(hdr_type_ref) || !jis_valid(hdr_type_ref) || !jis_string(hdr_type_ref)) {
        j_release(&parsed);
        return true;
    }

    raw_buffer hdr_type_buf = jstring_get(hdr_type_ref);
    const char* hdr_type_str = hdr_type_buf.m_str;
    DynamicRange range = get_dynamic_range(hdr_type_str);

    if (update_dynamic_range(service, range)) {
        INFO("videooutput_callback: hdrType: %s", hdr_type_str);
        service_sync_video_quirks(service);
        service_sync_hyperhdr_state(service, false);
    } else if (range != RANGE_UNKNOWN) {
        service_sync_video_quirks(service);
    }

    jstring_free_buffer(hdr_type_buf);
    j_release(&parsed);

    return true;
}

static bool is_game_picture_mode(const char* mode)
{
    if (!mode) {
        return false;
    }
    for (const char* p = mode; *p != '\0'; p++) {
        if ((p[0] == 'g' || p[0] == 'G')
            && (p[1] == 'a' || p[1] == 'A')
            && (p[2] == 'm' || p[2] == 'M')
            && (p[3] == 'e' || p[3] == 'E')) {
            return true;
        }
    }
    return false;
}

static bool json_get_int_value(jvalue_ref val, int* out)
{
    if (jis_null(val) || !jis_valid(val)) {
        return false;
    }
    if (jis_number(val)) {
        int32_t num = 0;
        if (jnumber_get_i32(val, &num) == CONV_OK) {
            *out = (int)num;
            return true;
        }
        return false;
    }
    if (jis_string(val)) {
        raw_buffer buf = jstring_get(val);
        bool ok = false;
        if (buf.m_str && buf.m_len > 0) {
            char* end = NULL;
            long parsed = strtol(buf.m_str, &end, 10);
            if (end != buf.m_str && (*end == '\0' || (size_t)(end - buf.m_str) == buf.m_len)) {
                *out = (int)parsed;
                ok = true;
            }
        }
        jstring_free_buffer(buf);
        return ok;
    }
    return false;
}

static int oled_backlight_to_scale_pct(int backlight, bool screen_off)
{
    if (screen_off) {
        return 0;
    }
    if (backlight < 0) {
        backlight = 0;
    } else if (backlight > 100) {
        backlight = 100;
    }
    return 25 + (75 * backlight + 50) / 100;
}

static bool picture_callback(LSHandle* sh __attribute__((unused)), LSMessage* msg, void* data)
{
    JSchemaInfo schema;
    jvalue_ref parsed;
    service_t* service = (service_t*)data;

    // INFO("getSystemSettings/picture status callback message: %s", LSMessageGetPayload(msg));

    jschema_info_init(&schema, jschema_all(), NULL, NULL);
    parsed = jdom_parse(j_cstr_to_buffer(LSMessageGetPayload(msg)), DOMOPT_NOOPT, &schema);

    // Parsing failed
    if (jis_null(parsed)) {
        j_release(&parsed);
        return true;
    }

    // Switch HyperHDR smoothing between low-latency Game mode (30ms) and saved profile (0 = restore)
    jvalue_ref settings_ref = jobject_get(parsed, j_cstr_to_buffer("settings"));
    if (!jis_null(settings_ref) && jis_valid(settings_ref)) {
        jvalue_ref mode_ref = jobject_get(settings_ref, j_cstr_to_buffer("pictureMode"));
        if (!jis_null(mode_ref) && jis_valid(mode_ref) && jis_string(mode_ref)) {
            raw_buffer mode_buf = jstring_get(mode_ref);
            int is_game = is_game_picture_mode(mode_buf.m_str) ? 1 : 0;
            bool mode_changed = false;
            pthread_mutex_lock(&service->rpc_sync_lock);
            if (!service->has_desired_game_mode || service->desired_game_mode != is_game) {
                service->has_desired_game_mode = true;
                service->desired_game_mode = is_game;
                __atomic_store_n(&service->unicapture.picture_game, is_game, __ATOMIC_RELAXED);
                mode_changed = true;
            }
            pthread_mutex_unlock(&service->rpc_sync_lock);
            if (mode_changed) {
                INFO("picture_callback: pictureMode=%s -> %s smoothing", mode_buf.m_str, is_game ? "game (30ms)" : "default");
            }
            jstring_free_buffer(mode_buf);
        }

        if (service->settings->brightness_sync) {
            bool has_es = false;
            bool screen_off = false;
            jvalue_ref es_ref = jobject_get(settings_ref, j_cstr_to_buffer("energySaving"));
            if (!jis_null(es_ref) && jis_valid(es_ref) && jis_string(es_ref)) {
                raw_buffer es_buf = jstring_get(es_ref);
                has_es = (es_buf.m_str != NULL);
                screen_off = (es_buf.m_str && strcmp(es_buf.m_str, "screen_off") == 0);
                jstring_free_buffer(es_buf);
            }

            int backlight = 100;
            bool has_bl = json_get_int_value(jobject_get(settings_ref, j_cstr_to_buffer("backlight")), &backlight)
                || json_get_int_value(jobject_get(settings_ref, j_cstr_to_buffer("oledLight")), &backlight);

            if (has_es || has_bl) {
                int target_pct = 100;
                int effective_bl = 100;
                bool effective_off = false;
                bool scale_changed = false;
                pthread_mutex_lock(&service->rpc_sync_lock);
                if (has_bl) {
                    service->last_backlight = backlight;
                }
                if (has_es) {
                    service->screen_off_active = screen_off;
                }
                effective_bl = service->last_backlight;
                effective_off = service->screen_off_active;
                target_pct = oled_backlight_to_scale_pct(effective_bl, effective_off);
                if (!service->has_desired_scale_pct || service->desired_scale_pct != target_pct) {
                    service->has_desired_scale_pct = true;
                    service->desired_scale_pct = target_pct;
                    scale_changed = true;
                }
                pthread_mutex_unlock(&service->rpc_sync_lock);
                if (scale_changed) {
                    INFO("picture_callback: backlight=%d screen_off=%d -> scaleOutput=%.2f", effective_bl, effective_off ? 1 : 0, target_pct / 100.0);
                }
            }
        }
    }

    if (!service->settings->no_hdr) {
        jvalue_ref dimension_ref = jobject_get(parsed, j_cstr_to_buffer("dimension"));
        if (!jis_null(dimension_ref) && jis_valid(dimension_ref)) {
            jvalue_ref dynamic_range_ref = jobject_get(dimension_ref, j_cstr_to_buffer("dynamicRange"));
            if (!jis_null(dynamic_range_ref) && jis_valid(dynamic_range_ref) && jis_string(dynamic_range_ref)) {
                raw_buffer dynamic_range_buf = jstring_get(dynamic_range_ref);
                const char* dynamic_range_str = dynamic_range_buf.m_str;
                DynamicRange range = get_dynamic_range(dynamic_range_str);
                if (update_dynamic_range(service, range)) {
                    INFO("picture_callback: dynamicRange: %s", dynamic_range_str);
                }
                jstring_free_buffer(dynamic_range_buf);
            }
        }
    }

    service_sync_video_quirks(service);
    service_sync_hyperhdr_state(service, false);
    j_release(&parsed);

    return true;
}

int service_register(service_t* service, GMainLoop* loop)
{
    LSHandle* handle = NULL;
    LSHandle* handlelegacy = NULL;
    LSError lserror;

    LSErrorInit(&lserror);

    DBG("Try register with LSRegister");
    bool registered = LSRegister(SERVICE_NAME, &handle, &lserror);

    bool registeredLegacy = false;

    if (&LSRegisterPubPriv != NULL) {
        DBG("Try legacy register with LSRegisterPubPriv");
        registeredLegacy = LSRegisterPubPriv(SERVICE_NAME, &handlelegacy, true, &lserror);
    }

    if (!registered && !registeredLegacy) {
        ERR("Unable to register on Luna bus: %s", lserror.message);
        LSErrorFree(&lserror);
        return -1;
    }

    if (registered) {
        g_timeout_add_seconds(VIDEO_RETRY_SECONDS, service_retry_video, service);

        LSRegisterCategory(handle, "/", methods, NULL, NULL, &lserror);
        LSCategorySetData(handle, "/", service, &lserror);

        LSGmainAttach(handle, loop, &lserror);

        if (!LSCall(handle, "luna://com.webos.service.tvpower/power/getPowerState", "{\"subscribe\":true}", power_callback, (void*)service, NULL, &lserror)) {
            WARN("Power state monitoring call failed: %s", lserror.message);
        }

        if (!LSCall(handle, "luna://com.webos.service.videooutput/getStatus", "{\"subscribe\":true}", videooutput_callback, (void*)service, NULL, &lserror)) {
            WARN("videooutput/getStatus call failed: %s", lserror.message);
        }

        if (!LSCall(handle, "luna://com.webos.settingsservice/getSystemSettings", "{\"category\":\"picture\",\"subscribe\":true}", picture_callback, (void*)service, NULL, &lserror)) {
            WARN("settingsservice/getSystemSettings call failed: %s", lserror.message);
        }
    }

    if (registeredLegacy) {
        LSRegisterCategory(handlelegacy, "/", methods, NULL, NULL, &lserror);
        LSCategorySetData(handlelegacy, "/", service, &lserror);
        LSGmainAttach(handlelegacy, loop, &lserror);

        // Subscribe on legacy bus only if modern LSRegister did not already subscribe.
        if (!registered) {
            if (!LSCall(handlelegacy, "luna://com.webos.service.tvpower/power/getPowerState", "{\"subscribe\":true}", power_callback, (void*)service, NULL, &lserror)) {
                WARN("Power state monitoring call failed: %s", lserror.message);
            }

            if (!LSCall(handlelegacy, "luna://com.webos.service.videooutput/getStatus", "{\"subscribe\":true}", videooutput_callback, (void*)service, NULL, &lserror)) {
                WARN("videooutput/getStatus call failed: %s", lserror.message);
            }

            if (!LSCall(handlelegacy, "luna://com.webos.settingsservice/getSystemSettings", "{\"category\":\"picture\",\"subscribe\":true}", picture_callback, (void*)service, NULL, &lserror)) {
                WARN("settingsservice/getSystemSettings call failed: %s", lserror.message);
            }
        }
    }

    LSErrorFree(&lserror);
    return 0;
}
