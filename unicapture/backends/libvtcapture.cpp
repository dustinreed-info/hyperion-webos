#include <stdexcept>
#include <stdint.h>
#include <stdio.h> // snprintf()
#include <stdlib.h> // calloc()
#include <unistd.h> // usleep()

#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h> //ioctl
#include <time.h>

static uint64_t vtcapture_monotonic_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

#include "log.h"
#include "quirks.h"
#include "unicapture.h"

extern "C" {
#include <vtcapture/vtCaptureApi_c.h>

#define FCI_MAGIC 'Z'
#define FC_K6HP _IO(FCI_MAGIC, 0)

typedef struct _vtcapture_backend_state {
    int width;
    int height;
    int stride;
    VT_DRIVER* driver; // = NULL;
    VT_CLIENTID_T client[128];
    _LibVtCaptureBufferInfo buff;
    _LibVtCaptureProperties props;
    char* curr_buff;
    bool buff_valid;
    bool terminate;
    bool quirk_force_capture;
    pthread_mutex_t buff_lock;
    bool buff_lock_initialized;
    uint64_t last_frame_us;
    uint64_t frame_interval_us;
    uint8_t instant_hit_streak;
} vtcapture_backend_state_t;

enum _vtcapture_dump_location {
    SCALER_INPUT,
    SCALER_OUTPUT,
    DISPLAY_OUTPUT,
    BLENDED_OUTPUT,
    OSD_OUTPUT,
    HISTOGRAM_OUTPUT
};

int capture_terminate(void* state);

int capture_init(cap_backend_config_t* config, void** state_p)
{
    int ret = 0;

    INFO("Starting vtcapture initialization.");

    vtcapture_backend_state_t* self = (vtcapture_backend_state_t*)calloc(1, sizeof(vtcapture_backend_state_t));

    try {
        if (!(self->driver = vtCapture_create())) {
            ERR("Could not create vtcapture driver.");
            ret = -1;
            goto err_destroy;
        }
    } catch (const std::runtime_error& err) {
        ERR("Could not create vtcapture driver: %s", err.what());
        ret = -1;
        goto err_destroy;
    }

    INFO("Driver created!");

    // Sorry, no unlimited fps for you.
    self->props.frm = config->fps == 0 ? 60 : config->fps;

    self->props.dump = DISPLAY_OUTPUT;
    if (HAS_QUIRK(config->quirks, QUIRK_ALTERNATIVE_DUMP_LOCATION))
        self->props.dump = SCALER_OUTPUT;
    if (HAS_QUIRK(config->quirks, QUIRK_ALTERNATIVE_DUMP_LOCATION_2))
        self->props.dump = SCALER_INPUT;
    if (HAS_QUIRK(config->quirks, QUIRK_ALTERNATIVE_DUMP_LOCATION_3))
        self->props.dump = BLENDED_OUTPUT;
    if (HAS_QUIRK(config->quirks, QUIRK_ALTERNATIVE_DUMP_LOCATION_4))
        self->props.dump = OSD_OUTPUT;
    if (HAS_QUIRK(config->quirks, QUIRK_ALTERNATIVE_DUMP_LOCATION_5))
        self->props.dump = HISTOGRAM_OUTPUT;

    self->props.loc.x = 0;
    self->props.loc.y = 0;
    self->props.reg.w = config->resolution_width;
    self->props.reg.h = config->resolution_height;
    self->props.buf_cnt = 3;

    if (HAS_QUIRK(config->quirks, QUIRK_VTCAPTURE_FORCE_CAPTURE)) {
        self->quirk_force_capture = true;
    }

    pthread_mutex_init(&self->buff_lock, NULL);
    self->buff_lock_initialized = true;

    *state_p = self;

    return 0;

err_destroy:
    if (self->driver) {
        vtCapture_release(self->driver);
    }
    free(self);

    return ret;
}

int capture_cleanup(void* state)
{
    vtcapture_backend_state_t* self = (vtcapture_backend_state_t*)state;

    vtCapture_postprocess(self->driver, self->client);
    vtCapture_finalize(self->driver, self->client);
    vtCapture_release(self->driver);
    if (self->buff_lock_initialized) {
        pthread_mutex_destroy(&self->buff_lock);
        self->buff_lock_initialized = false;
    }
    free(self);

    return 0;
}

int capture_start(void* state)
{
    int ret;
    const VT_CALLER_T* caller = "hyperion-webos_service";
    vtcapture_backend_state_t* self = (vtcapture_backend_state_t*)state;

    snprintf(self->client, sizeof(self->client), "%s", "00");

    if ((ret = vtCapture_init(self->driver, caller, self->client)) == 17) {

        ERR("vtCapture_init not ready yet return: %d", ret);
        // Quirk
        if (self->quirk_force_capture) {
            int fd;

            DBG("Quirk enabled. Open /dev/forcecapture");
            fd = open("/dev/forcecapture", O_RDWR);
            if (fd < 0) {
                ERR("Can't open /dev/forcecapture!");
                ret = -2;
                goto err_init;
            }

            INFO("QUIRK_VTCAPTURE_FORCE_CAPTURE: Calling interface with FC_K6HP");
            ioctl(fd, FC_K6HP);

            DBG("Closing /dev/forcecapture");
            close(fd);
        }
        ret = -2;
        goto err_init;
    } else if (ret == 11) {

        ERR("vtCapture_init failed: %d Permission denied!", ret);
        ret = -3;
        goto err_init;
    } else if (ret != 0) {

        ERR("vtCapture_init failed: %d", ret);
        ret = -4;
        goto err_init;
    }
    INFO("vtCapture_init done! Caller_ID: %s Client ID: %s", caller, self->client);

    if ((ret = vtCapture_preprocess(self->driver, self->client, &self->props)) == 1) {

        ERR("vtCapture_preprocess not ready yet return: %d", ret);
        ret = -5;
        goto err_preprocess;
    } else if (ret != 0) {
        ERR("vtCapture_preprocess failed: %d", ret);
        ret = -6;
        goto err_preprocess;
    }
    INFO("vtCapture_preprocess done!");

    _LibVtCapturePlaneInfo plane;
    if ((ret = vtCapture_planeInfo(self->driver, self->client, &plane)) != 0) {

        ERR("vtCapture_planeInfo failed: %d", ret);
        ret = -7;
        goto err_planeinfo;
    }

    self->width = plane.planeregion.c;
    self->height = plane.planeregion.d;
    self->stride = plane.stride;

    INFO("vtCapture_planeInfo done! stride: %d Region: x: %d, y: %d, w: %d, h: %d Active Region: x: %d, y: %d w: %d h: %d",
        plane.stride, plane.planeregion.a, plane.planeregion.b, plane.planeregion.c, plane.planeregion.d,
        plane.activeregion.a, plane.activeregion.b, plane.activeregion.c, plane.activeregion.d);

    pthread_mutex_lock(&self->buff_lock);
    self->terminate = false;
    self->buff_valid = false;
    self->curr_buff = NULL;
    self->last_frame_us = 0;
    self->frame_interval_us = 0;
    self->instant_hit_streak = 0;
    pthread_mutex_unlock(&self->buff_lock);

    INFO("vtcapture initialization finished.");

    if ((ret = vtCapture_process(self->driver, self->client)) != 0) {

        ERR("vtCapture_process failed: %d", ret);
        ret = -1;
        goto err_process;
    }
    INFO("vtCapture_process done!");

    return 0;

err_process:
    vtCapture_stop(self->driver, self->client);

err_planeinfo:
    vtCapture_postprocess(self->driver, self->client);

err_preprocess:
    vtCapture_finalize(self->driver, self->client);

err_init:
    return ret;
}

// Wake capture_wait without invalidating buffers still owned by the reader.
void capture_request_stop(void* state)
{
    auto* self = static_cast<vtcapture_backend_state_t*>(state);
    pthread_mutex_lock(&self->buff_lock);
    self->terminate = true;
    pthread_mutex_unlock(&self->buff_lock);
}

int capture_terminate(void* state)
{
    vtcapture_backend_state_t* self = (vtcapture_backend_state_t*)state;

    pthread_mutex_lock(&self->buff_lock);
    self->terminate = true;
    self->buff_valid = false;
    pthread_mutex_unlock(&self->buff_lock);

    vtCapture_stop(self->driver, self->client);
    vtCapture_postprocess(self->driver, self->client);
    vtCapture_finalize(self->driver, self->client);

    return 0;
}

int capture_acquire_frame(void* state, frame_info_t* frame)
{
    vtcapture_backend_state_t* self = (vtcapture_backend_state_t*)state;
    _LibVtCaptureBufferInfo local_buff;
    bool have_buff = false;

    pthread_mutex_lock(&self->buff_lock);
    if (self->buff_valid) {
        local_buff = self->buff;
        self->buff_valid = false;
        have_buff = true;
    }
    pthread_mutex_unlock(&self->buff_lock);

    if (!have_buff) {
        int ret = vtCapture_currentCaptureBuffInfo(self->driver, &local_buff);
        if (ret != 0) {
            ERR("vtCapture_currentCaptureBuffInfo() failed: %d", ret);
            return -1;
        }
        // A fallback read belongs only to this caller. The wait thread owns
        // curr_buff and may have published a new pair during the driver call.
    }

    frame->pixel_format = PIXFMT_YUV420_SEMI_PLANAR; // ToDo: I guess?!
    frame->width = self->width;
    frame->height = self->height;
    frame->planes[0].buffer = reinterpret_cast<uint8_t*>(local_buff.start_addr0);
    frame->planes[0].stride = self->stride;
    frame->planes[1].buffer = reinterpret_cast<uint8_t*>(local_buff.start_addr1);
    frame->planes[1].stride = self->stride;

    return 0;
}

int capture_release_frame(void* state __attribute__((unused)), frame_info_t* frame __attribute__((unused)))
{
    return 0;
}

int capture_wait(void* state)
{
    vtcapture_backend_state_t* self = (vtcapture_backend_state_t*)state;
    uint32_t attempt_count = 0;
    int ret = 0;
    _LibVtCaptureBufferInfo local_buff;

    // Adaptive pre-sleep: wait ~70% of the measured frame period (capped at 12ms so 24->60Hz transitions stay crisp),
    // then poll at 500us to halve arrival-detection jitter while cutting ioctl syscalls by ~4-5x.
    pthread_mutex_lock(&self->buff_lock);
    uint64_t last_us = self->last_frame_us;
    uint64_t interval_us = self->frame_interval_us;
    pthread_mutex_unlock(&self->buff_lock);

    if (last_us > 0 && interval_us >= 6000ULL) {
        uint64_t pre_target = (interval_us * 7ULL) / 10ULL;
        if (pre_target > 12000ULL) {
            pre_target = 12000ULL;
        }
        uint64_t now_us = vtcapture_monotonic_us();
        if (now_us > last_us && (now_us - last_us) < pre_target) {
            uint64_t rem = pre_target - (now_us - last_us);
            while (rem > 0) {
                pthread_mutex_lock(&self->buff_lock);
                bool stop = self->terminate;
                pthread_mutex_unlock(&self->buff_lock);
                if (stop) {
                    return 0;
                }
                uint64_t chunk = (rem > 4000ULL) ? 4000ULL : rem;
                usleep((useconds_t)chunk);
                rem -= chunk;
            }
        }
    }

    // wait until buffer address changed
    while (true) {
        pthread_mutex_lock(&self->buff_lock);
        bool stop = self->terminate;
        char* prev_buff = self->curr_buff;
        pthread_mutex_unlock(&self->buff_lock);
        if (stop) {
            return 0;
        }

        if ((ret = vtCapture_currentCaptureBuffInfo(self->driver, &local_buff)) == 17) {

            ERR("vtCapture_currentCaptureBuffInfo() failed: %d", ret);
            // Quirk
            if (self->quirk_force_capture) {
                int fd;

                DBG("Quirk enabled. Open /dev/forcecapture");
                fd = open("/dev/forcecapture", O_RDWR);
                if (fd < 0) {
                    ERR("Can't open /dev/forcecapture!");
                    return -2;
                }

                INFO("QUIRK_VTCAPTURE_FORCE_CAPTURE: Calling interface with FC_K6HP");
                ioctl(fd, FC_K6HP);

                DBG("Closing /dev/forcecapture");
                close(fd);

                return -99; // Restart video capture
            }
            usleep(100000); // like other errors, don't ask again at full speed
            return -1;
        } else if (ret == 12) {
            ERR("vtCapture_currentCaptureBuffInfo() failed: %d", ret);
            DBG("Returning with video capture stop (-99), to get restarted in next routine.");
            return -99; // Restart video capture
        } else if (ret != 0) {
            usleep(100000);
            ERR("vtCapture_currentCaptureBuffInfo() failed: %d", ret);
            return -1;
        }

        if (prev_buff != local_buff.start_addr0) {
            uint64_t now_us = vtcapture_monotonic_us();
            pthread_mutex_lock(&self->buff_lock);
            if (attempt_count == 0 && self->frame_interval_us > 0) {
                // Buffer already changed before our first poll: frame rate may have increased (e.g., 60Hz -> 120Hz).
                // Back off pre-sleep immediately so we never lock onto an outdated slower period.
                if (++self->instant_hit_streak >= 2) {
                    self->frame_interval_us = 0;
                    self->instant_hit_streak = 0;
                } else {
                    self->frame_interval_us = (self->frame_interval_us * 3ULL) / 4ULL;
                }
            } else {
                self->instant_hit_streak = 0;
                if (self->last_frame_us > 0 && now_us > self->last_frame_us) {
                    uint64_t delta = now_us - self->last_frame_us;
                    if (delta >= 4000ULL && delta <= 50000ULL) {
                        if (self->frame_interval_us == 0) {
                            self->frame_interval_us = delta;
                        } else {
                            self->frame_interval_us = (self->frame_interval_us * 3ULL + delta) / 4ULL;
                        }
                    }
                }
            }
            self->last_frame_us = now_us;
            self->buff = local_buff;
            self->curr_buff = local_buff.start_addr0;
            self->buff_valid = true;
            pthread_mutex_unlock(&self->buff_lock);
            break;
        }

        attempt_count += 1;
        if (attempt_count >= 20000U) {
            // Prevent hanging (~10 seconds at 500us poll)...
            WARN("captureCurrentBuffInfo() never returned a new plane!");
            return -99; // Restart video capture
        }
        usleep(500);
    }

    return 0;
}
}
