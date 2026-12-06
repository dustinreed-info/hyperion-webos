#include "hyperion_client.h"
#include "log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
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

static int sockfd;
static bool _registered = false;
static int _priority = 0;
static const char* _origin = NULL;
static bool _connected = false;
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
    size_t size = flatcc_builder_get_buffer_size(&_frame_builder);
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
    _connected = false;
    _registered = false;
    sockfd = 0;

    if (unix_socket) {
        return _connect_unix_socket(hostname);
    } else {
        return _connect_inet_socket(hostname, port);
    }
}

int hyperion_read()
{
    int fd = sockfd;
    if (fd <= 0)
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

int hyperion_destroy()
{
    int fd = sockfd;
    _connected = false;
    _registered = false;
    sockfd = 0;
    if (fd <= 0)
        return 0;
    close(fd);
    return 0;
}

int hyperion_set_image(const unsigned char* image, int width, int height)
{
    if (sockfd <= 0 || !_connected)
        return 0;
    if (!_registered)
        return hyperion_set_register(_origin, _priority);

    _reset_frame_builder();
    flatbuffers_uint8_vec_ref_t imgData = flatcc_builder_create_type_vector(&_frame_builder, image, (size_t)width * (size_t)height * 3);
    hyperionnet_RawImage_ref_t rawImg = hyperionnet_RawImage_create(&_frame_builder, imgData, width, height);
    hyperionnet_Image_ref_t imageReq = hyperionnet_Image_create(&_frame_builder, hyperionnet_ImageType_as_RawImage(rawImg), -1);
    hyperionnet_Request_create_as_root(&_frame_builder, hyperionnet_Command_as_Image(imageReq));
    return _send_frame_builder();
}

int hyperion_set_nv12_image(const uint8_t* y, const uint8_t* uv, int width, int height, int stride_y, int stride_uv)
{
    if (sockfd <= 0 || !_connected)
        return 0;
    if (!_registered)
        return hyperion_set_register(_origin, _priority);

    _reset_frame_builder();
    flatbuffers_uint8_vec_ref_t yData = flatcc_builder_create_type_vector(&_frame_builder, y, (size_t)stride_y * (size_t)height);
    flatbuffers_uint8_vec_ref_t uvData = flatcc_builder_create_type_vector(&_frame_builder, uv, (size_t)stride_uv * (size_t)height / 2);
    hyperionnet_RawImage_ref_t nv12Img = hyperionnet_NV12Image_create(&_frame_builder, yData, uvData, width, height, stride_y, stride_uv);
    hyperionnet_Image_ref_t imageReq = hyperionnet_Image_create(&_frame_builder, hyperionnet_ImageType_as_NV12Image(nv12Img), -1);
    hyperionnet_Request_create_as_root(&_frame_builder, hyperionnet_Command_as_Image(imageReq));
    return _send_frame_builder();
}

int hyperion_set_register(const char* origin, int priority)
{
    if (!sockfd)
        return 0;
    flatbuffers_builder_t B;
    flatcc_builder_init(&B);
    hyperionnet_Register_ref_t registerReq = hyperionnet_Register_create(&B, flatcc_builder_create_string_str(&B, origin), priority);
    hyperionnet_Request_create_as_root(&B, hyperionnet_Command_as_Register(registerReq));

    size_t size;
    void* buf = flatcc_builder_finalize_buffer(&B, &size);
    int ret = _write_message(buf, size);

    free(buf);
    flatcc_builder_clear(&B);
    return ret;
}

int _write_message(const void* buffer, size_t size)
{
    int fd = sockfd;
    if (fd <= 0)
        return -1;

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
    while (iov_idx < 2) {
        ssize_t written = writev(fd, &iov[iov_idx], 2 - iov_idx);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (written == 0) {
            return -1;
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

    return 0;
}

int _send_message(const void* buffer, size_t size)
{
    if (!sockfd)
        return 0;
    if (!_connected)
        return 0;

    if (!_registered) {
        return hyperion_set_register(_origin, _priority);
    }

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
            _registered = true;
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

    if ((sockfd = socket(AF_INET, SOCK_STREAM, 0)) == -1) {
        WARN("Could not create socket: %s", strerror(errno));
        return 1;
    }
    struct timeval timeout;
    timeout.tv_sec = 1;
    timeout.tv_usec = 0;

    if (setsockopt(sockfd, SOL_SOCKET, SO_SNDTIMEO, (char*)&timeout,
            sizeof(timeout))
        < 0) {
        WARN("setsockopt(SO_SNDTIMEO) failed: %s", strerror(errno));
        return 1;
    }

    if (setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout,
            sizeof(timeout))
        < 0) {
        WARN("setsockopt(SO_RCVTIMEO) failed: %s", strerror(errno));
        return 1;
    }

    int nodelay = 1;
    if (setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)) < 0) {
        WARN("setsockopt(TCP_NODELAY) failed: %s", strerror(errno));
    }

    memset(&serv_addr_in, 0, sizeof(serv_addr_in));

    serv_addr_in.sin_family = AF_INET;
    serv_addr_in.sin_port = htons(port);

    if (inet_pton(AF_INET, hostname, &serv_addr_in.sin_addr) <= 0) {
        WARN("inet_pton error occured (hostname: %s): %s", hostname, strerror(errno));
        return 1;
    }

    if (connect(sockfd, (struct sockaddr*)&serv_addr_in, sizeof(serv_addr_in)) < 0) {
        WARN("connect() to %s:%d failed: %s", hostname, port, strerror(errno));
        return 1;
    }
    _connected = true;

    return 0;
}

int _connect_unix_socket(const char* hostname)
{
    struct sockaddr_un serv_addr_un;

    if ((sockfd = socket(AF_UNIX, SOCK_STREAM, 0)) == -1) {
        WARN("Could not create socket: %s", strerror(errno));
        return 1;
    }
    struct timeval timeout;
    timeout.tv_sec = 1;
    timeout.tv_usec = 0;

    if (setsockopt(sockfd, SOL_SOCKET, SO_SNDTIMEO, (char*)&timeout,
            sizeof(timeout))
        < 0) {
        WARN("setsockopt(SO_SNDTIMEO) failed: %s", strerror(errno));
        return 1;
    }

    if (setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout,
            sizeof(timeout))
        < 0) {
        WARN("setsockopt(SO_RCVTIMEO) failed: %s", strerror(errno));
        return 1;
    }

    int nodelay = 1;
    if (setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)) < 0) {
        WARN("setsockopt(TCP_NODELAY) failed: %s", strerror(errno));
    }

    memset(&serv_addr_un, 0, sizeof(serv_addr_un));

    serv_addr_un.sun_family = AF_LOCAL;
    strcpy(serv_addr_un.sun_path, hostname);

    if (connect(sockfd, (struct sockaddr*)&serv_addr_un, sizeof(serv_addr_un)) < 0) {
        WARN("connect() to unix socket %s failed: %s", hostname, strerror(errno));
        return 1;
    }
    _connected = true;

    return 0;
}
