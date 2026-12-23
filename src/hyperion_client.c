#include "hyperion_client.h"
#include "log.h"
#include "utils.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include "hyperion_reply_reader.h"
#include "hyperion_request_builder.h"

static int _connect_unix_socket(const char* hostname);
static int _connect_inet_socket(const char* hostname, int port);
static int _read_exact(int fd, uint8_t* dst, size_t len);
static int _send_message(const void* buffer, size_t size);
static int _write_message(const void* buffer, size_t size);
static bool _parse_reply(hyperionnet_Reply_table_t reply);

static pthread_mutex_t _tx_lock = PTHREAD_MUTEX_INITIALIZER;
static int sockfd = -1;
static bool _registered = false;
static int _priority = 0;
static const char* _origin = NULL;
static bool _connected = false;
static uint64_t _last_register_us = 0;
unsigned char recvBuff[1024];

// Reusable frame serializer state (accessed only on the capture thread).
static flatbuffers_builder_t _frame_builder;
static bool _frame_builder_initialized = false;
static uint8_t* _tx_buf = NULL;
static size_t _tx_cap = 0;

static void _reset_frame_builder(void)
{
    if (!_frame_builder_initialized) {
        flatcc_builder_init(&_frame_builder);
        _frame_builder_initialized = true;
    } else {
        flatcc_builder_reset(&_frame_builder);
    }
}

static int _send_frame_builder(void)
{
    size_t size = 0;
    void* direct_buf = flatcc_builder_get_direct_buffer(&_frame_builder, &size);
    if (direct_buf && size > 0) {
        return _send_message(direct_buf, size);
    }

    size = flatcc_builder_get_buffer_size(&_frame_builder);
    if (size == 0) {
        return -1;
    }
    if (_tx_cap < size) {
        uint8_t* new_buf = realloc(_tx_buf, size);
        if (!new_buf) {
            return -1;
        }
        _tx_buf = new_buf;
        _tx_cap = size;
    }
    if (!flatcc_builder_copy_buffer(&_frame_builder, _tx_buf, size)) {
        return -1;
    }
    return _send_message(_tx_buf, size);
}

static int _maybe_register(void)
{
    uint64_t now = getticks_us();
    uint64_t last = __atomic_load_n(&_last_register_us, __ATOMIC_RELAXED);
    if (last != 0 && (now - last) < 250000) {
        return 0;
    }
    __atomic_store_n(&_last_register_us, now, __ATOMIC_RELAXED);
    return hyperion_set_register(_origin, _priority);
}

static int _read_exact(int fd, uint8_t* dst, size_t len)
{
    size_t offset = 0;
    while (offset < len) {
        ssize_t n = read(fd, dst + offset, len - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            WARN("Connection closed by server");
            return -1;
        }
        offset += (size_t)n;
    }
    return 0;
}

int hyperion_client(const char* origin, const char* hostname, int port, bool unix_socket, int priority)
{
    _origin = origin;
    _priority = priority;
    __atomic_store_n(&_connected, false, __ATOMIC_RELEASE);
    __atomic_store_n(&_registered, false, __ATOMIC_RELEASE);
    __atomic_store_n(&_last_register_us, 0, __ATOMIC_RELAXED);

    pthread_mutex_lock(&_tx_lock);
    sockfd = -1;
    pthread_mutex_unlock(&_tx_lock);

    int ret = unix_socket ? _connect_unix_socket(hostname) : _connect_inet_socket(hostname, port);
    if (ret == 0) {
        __atomic_store_n(&_last_register_us, getticks_us(), __ATOMIC_RELAXED);
        (void)hyperion_set_register(_origin, _priority);
    }
    return ret;
}

int hyperion_read(void)
{
    int fd = __atomic_load_n(&sockfd, __ATOMIC_ACQUIRE);
    if (fd < 0)
        return -1;
    uint8_t headbuff[4];
    if (_read_exact(fd, headbuff, sizeof(headbuff)) != 0)
        return -1;
    uint32_t messageSize = ((uint32_t)headbuff[0] << 24)
        | ((uint32_t)headbuff[1] << 16)
        | ((uint32_t)headbuff[2] << 8)
        | (uint32_t)headbuff[3];
    if (messageSize == 0 || messageSize > sizeof(recvBuff))
        return -1;
    if (_read_exact(fd, recvBuff, messageSize) != 0)
        return -1;
    _parse_reply(hyperionnet_Reply_as_root(recvBuff));
    return 0;
}

void hyperion_shutdown(void)
{
    pthread_mutex_lock(&_tx_lock);
    int fd = sockfd;
    __atomic_store_n(&_connected, false, __ATOMIC_RELEASE);
    __atomic_store_n(&_registered, false, __ATOMIC_RELEASE);
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&_tx_lock);
}

int hyperion_destroy(void)
{
    pthread_mutex_lock(&_tx_lock);
    int fd = sockfd;
    __atomic_store_n(&sockfd, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&_connected, false, __ATOMIC_RELEASE);
    __atomic_store_n(&_registered, false, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&_tx_lock);

    if (fd < 0)
        return 0;
    shutdown(fd, SHUT_RDWR);
    close(fd);
    return 0;
}

void hyperion_cleanup(void)
{
    hyperion_destroy();
    if (_frame_builder_initialized) {
        flatcc_builder_clear(&_frame_builder);
        _frame_builder_initialized = false;
    }
    free(_tx_buf);
    _tx_buf = NULL;
    _tx_cap = 0;
}

// Registration can succeed without sending the pending image.
static int frame_status(void)
{
    if (__atomic_load_n(&sockfd, __ATOMIC_ACQUIRE) < 0 || !__atomic_load_n(&_connected, __ATOMIC_ACQUIRE))
        return UNICAPTURE_SKIPPED;
    if (!__atomic_load_n(&_registered, __ATOMIC_ACQUIRE)) {
        _maybe_register();
        return UNICAPTURE_SKIPPED;
    }
    return 0;
}

static hyperionnet_Image_ref_t create_image(const unicapture_state_t* capture, hyperionnet_ImageType_union_ref_t image)
{
    if (!capture->metrics.source)
        return hyperionnet_Image_create(&_frame_builder, image, -1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    return hyperionnet_Image_create(&_frame_builder, image, -1,
        capture->metrics.source, (uint32_t)(capture->metrics.framerate * 1000),
        capture->metrics.restarts, capture->metrics.send_errors, capture->metrics.session,
        capture->metrics.skipped, capture->metrics.waits, capture->metrics.last_wait_ms,
        capture->metrics.gaps, capture->metrics.last_gap_ms,
        capture->metrics.peak_ms, capture->metrics.peak_age_ms,
        (uint32_t)(capture->metrics.buffer_change_fps * 1000),
        capture->metrics.video_reads - capture->metrics.buffer_changes,
        __atomic_load_n(&capture->picture_range, __ATOMIC_RELAXED),
        __atomic_load_n(&capture->picture_game, __ATOMIC_RELAXED));
}

int hyperion_set_image(const unicapture_state_t* capture, const unsigned char* image, int width, int height)
{
    if (frame_status()) return UNICAPTURE_SKIPPED;

    _reset_frame_builder();
    flatbuffers_uint8_vec_ref_t imgData = flatcc_builder_create_type_vector(&_frame_builder, image, (size_t)width * (size_t)height * 3);
    hyperionnet_RawImage_ref_t rawImg = hyperionnet_RawImage_create(&_frame_builder, imgData, width, height);
    hyperionnet_Image_ref_t imageReq = create_image(capture, hyperionnet_ImageType_as_RawImage(rawImg));
    hyperionnet_Request_create_as_root(&_frame_builder, hyperionnet_Command_as_Image(imageReq));
    return _send_frame_builder();
}

int hyperion_set_nv12_image(const unicapture_state_t* capture, const uint8_t* y, const uint8_t* uv, int width, int height, int stride_y, int stride_uv)
{
    if (frame_status()) return UNICAPTURE_SKIPPED;

    _reset_frame_builder();
    flatbuffers_uint8_vec_ref_t yData = flatcc_builder_create_type_vector(&_frame_builder, y, (size_t)stride_y * (size_t)height);
    flatbuffers_uint8_vec_ref_t uvData = flatcc_builder_create_type_vector(&_frame_builder, uv, (size_t)stride_uv * (size_t)height / 2);
    hyperionnet_RawImage_ref_t nv12Img = hyperionnet_NV12Image_create(&_frame_builder, yData, uvData, width, height, stride_y, stride_uv);
    hyperionnet_Image_ref_t imageReq = create_image(capture, hyperionnet_ImageType_as_NV12Image(nv12Img));
    hyperionnet_Request_create_as_root(&_frame_builder, hyperionnet_Command_as_Image(imageReq));
    return _send_frame_builder();
}

int hyperion_set_register(const char* origin, int priority)
{
    if (__atomic_load_n(&sockfd, __ATOMIC_ACQUIRE) < 0)
        return 0;
    flatbuffers_builder_t B;
    flatcc_builder_init(&B);
    hyperionnet_Register_ref_t registerReq = hyperionnet_Register_create(&B, flatcc_builder_create_string_str(&B, origin), priority);
    hyperionnet_Request_create_as_root(&B, hyperionnet_Command_as_Register(registerReq));

    size_t size = 0;
    void* buf = flatcc_builder_get_direct_buffer(&B, &size);
    bool owned = false;
    if (!buf || size == 0) {
        buf = flatcc_builder_finalize_buffer(&B, &size);
        owned = true;
    }
    int ret = (buf && size > 0) ? _write_message(buf, size) : -1;

    if (owned) {
        free(buf);
    }
    flatcc_builder_clear(&B);
    return ret;
}

int _write_message(const void* buffer, size_t size)
{
    pthread_mutex_lock(&_tx_lock);
    int fd = sockfd;
    if (fd < 0) {
        pthread_mutex_unlock(&_tx_lock);
        return -1;
    }

    uint8_t header[4] = {
        (uint8_t)((size >> 24) & 0xFF),
        (uint8_t)((size >> 16) & 0xFF),
        (uint8_t)((size >> 8) & 0xFF),
        (uint8_t)(size & 0xFF)
    };
    struct iovec iov[2];
    iov[0].iov_base = header;
    iov[0].iov_len = sizeof(header);
    iov[1].iov_base = (void*)buffer;
    iov[1].iov_len = size;

    int iov_idx = 0;
    int ret = 0;
    while (iov_idx < 2) {
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov[iov_idx];
        msg.msg_iovlen = (size_t)(2 - iov_idx);
        ssize_t written = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            ret = -1;
            break;
        }
        if (written == 0) {
            ret = -1;
            break;
        }
        size_t rem = (size_t)written;
        while (iov_idx < 2 && rem >= iov[iov_idx].iov_len) {
            rem -= iov[iov_idx].iov_len;
            iov_idx++;
        }
        if (iov_idx < 2 && rem > 0) {
            iov[iov_idx].iov_base = (uint8_t*)iov[iov_idx].iov_base + rem;
            iov[iov_idx].iov_len -= rem;
        }
    }

    // The server would read the next message as the rest of this one. Reconnecting is the only way to get in step again.
    if (ret != 0 && (iov_idx > 0 || iov[0].iov_len != sizeof(header))) {
        WARN("Message was sent only partly, closing the connection.");
        shutdown(fd, SHUT_RDWR);
    }

    pthread_mutex_unlock(&_tx_lock);
    return ret;
}

int _send_message(const void* buffer, size_t size)
{
    if (frame_status()) return UNICAPTURE_SKIPPED;
    return _write_message(buffer, size);
}

bool _parse_reply(hyperionnet_Reply_table_t reply)
{
    if (!hyperionnet_Reply_error(reply)) {
        // no error set must be a success or registered or video
        int32_t videoMode = hyperionnet_Reply_video(reply);
        int32_t registered = hyperionnet_Reply_registered(reply);
        if (videoMode != -1) {
            // We got a video reply.
            // printf("set video mode %d\n", videoMode);
            return true;
        }

        // We got a registered reply.
        if (registered == _priority) {
            __atomic_store_n(&_registered, true, __ATOMIC_RELEASE);
        }

        return true;
    } else {
        flatbuffers_string_t error = hyperionnet_Reply_error(reply);
        WARN("Error received from server: %s", error);
    }

    return false;
}

int _connect_inet_socket(const char* hostname, int port)
{
    struct sockaddr_in serv_addr_in;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == -1) {
        WARN("Could not create socket: %s", strerror(errno));
        return 1;
    }
    struct timeval timeout;
    timeout.tv_sec = 1;
    timeout.tv_usec = 0;

    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (char*)&timeout, sizeof(timeout)) < 0) {
        WARN("setsockopt(SO_SNDTIMEO) failed: %s", strerror(errno));
        close(fd);
        return 1;
    }

    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout)) < 0) {
        WARN("setsockopt(SO_RCVTIMEO) failed: %s", strerror(errno));
        close(fd);
        return 1;
    }

    int nodelay = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)) < 0) {
        WARN("setsockopt(TCP_NODELAY) failed: %s", strerror(errno));
    }

    memset(&serv_addr_in, 0, sizeof(serv_addr_in));

    serv_addr_in.sin_family = AF_INET;
    serv_addr_in.sin_port = htons((uint16_t)port);

    if (inet_pton(AF_INET, hostname, &serv_addr_in.sin_addr) <= 0) {
        WARN("inet_pton error occured (hostname: %s): %s", hostname, strerror(errno));
        close(fd);
        return 1;
    }

    if (connect(fd, (struct sockaddr*)&serv_addr_in, sizeof(serv_addr_in)) < 0) {
        WARN("connect() to %s:%d failed: %s", hostname, port, strerror(errno));
        close(fd);
        return 1;
    }

    pthread_mutex_lock(&_tx_lock);
    __atomic_store_n(&sockfd, fd, __ATOMIC_RELEASE);
    __atomic_store_n(&_connected, true, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&_tx_lock);

    return 0;
}

int _connect_unix_socket(const char* hostname)
{
    struct sockaddr_un serv_addr_un;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd == -1) {
        WARN("Could not create socket: %s", strerror(errno));
        return 1;
    }
    struct timeval timeout;
    timeout.tv_sec = 1;
    timeout.tv_usec = 0;

    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (char*)&timeout, sizeof(timeout)) < 0) {
        WARN("setsockopt(SO_SNDTIMEO) failed: %s", strerror(errno));
        close(fd);
        return 1;
    }

    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout)) < 0) {
        WARN("setsockopt(SO_RCVTIMEO) failed: %s", strerror(errno));
        close(fd);
        return 1;
    }

    memset(&serv_addr_un, 0, sizeof(serv_addr_un));

    serv_addr_un.sun_family = AF_LOCAL;
    snprintf(serv_addr_un.sun_path, sizeof(serv_addr_un.sun_path), "%s", hostname);

    if (connect(fd, (struct sockaddr*)&serv_addr_un, sizeof(serv_addr_un)) < 0) {
        WARN("connect() to unix socket %s failed: %s", hostname, strerror(errno));
        close(fd);
        return 1;
    }

    pthread_mutex_lock(&_tx_lock);
    __atomic_store_n(&sockfd, fd, __ATOMIC_RELEASE);
    __atomic_store_n(&_connected, true, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&_tx_lock);

    return 0;
}
