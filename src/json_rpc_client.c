#include "json_rpc_client.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#define MAX_RESPONSE_BUF_SZ (1024 * 8)
#define MAX_HTTP_RAW_SZ (MAX_RESPONSE_BUF_SZ + 2048)
#define LUT_FILENAME_SDR "lut_lin_tables.3d"
#define LUT_FILENAME_HDR "lut_lin_tables_hdr.3d"
#define LUT_FILENAME_DOLBYVISION "lut_lin_tables_dv.3d"

AmbientLightingDaemon daemon_flavor = DAEMON_NOT_SET;

const char* daemon_to_string(AmbientLightingDaemon flavor)
{
    switch (flavor) {
    case DAEMON_INVALID:
        return "INVALID";
    case DAEMON_NOT_SET:
        return "NOT SET";
    case DAEMON_HYPERION_NG:
        return "Hyperion.NG";
    case DAEMON_HYPERHDR:
        return "HyperHDR";
    default:
        return "<UNKNOWN>";
    }
}

DynamicRange get_dynamic_range(const char* range)
{
    // webOS can publish a placeholder while switching inputs. Only an explicit
    // mode should replace the last usable LUT. Dolby HDR takes priority over HDR.
    if (!range || !*range) {
        return RANGE_UNKNOWN;
    }
    if (strcasecmp(range, "sdr") == 0 || strcasecmp(range, "none") == 0
        || strcasecmp(range, "nonHDR") == 0 || strcasecmp(range, "noHDR") == 0) {
        return SDR;
    }
    DynamicRange result = RANGE_UNKNOWN;
    for (const char* p = range; *p; ++p) {
        if (strncasecmp(p, "dolby", 5) == 0) {
            return DOLBYVISION;
        }
        if (strncasecmp(p, "hlg", 3) == 0) {
            result = HLG;
        } else if (result != HLG && strncasecmp(p, "hdr", 3) == 0) {
            result = HDR10;
        }
    }
    return result;
}

static int parse_http_url(const char* url, char* host_out, size_t host_sz, char* port_out, size_t port_sz, char* path_out, size_t path_sz)
{
    if (!url || strncmp(url, "http://", 7) != 0) {
        return -1;
    }

    const char* host_start = url + 7;
    const char* path_start = strchr(host_start, '/');
    const char* host_end = path_start ? path_start : (host_start + strlen(host_start));
    const char* colon = NULL;

    for (const char* p = host_start; p < host_end; p++) {
        if (*p == ':') {
            colon = p;
            break;
        }
    }

    size_t host_len = colon ? (size_t)(colon - host_start) : (size_t)(host_end - host_start);
    if (host_len == 0 || host_len >= host_sz) {
        return -1;
    }
    memcpy(host_out, host_start, host_len);
    host_out[host_len] = '\0';

    if (colon) {
        size_t port_len = (size_t)(host_end - (colon + 1));
        if (port_len == 0 || port_len >= port_sz) {
            return -1;
        }
        memcpy(port_out, colon + 1, port_len);
        port_out[port_len] = '\0';
    } else {
        snprintf(port_out, port_sz, "%s", "80");
    }

    if (path_start && *path_start != '\0') {
        size_t path_len = strlen(path_start);
        if (path_len >= path_sz) {
            return -1;
        }
        memcpy(path_out, path_start, path_len + 1);
    } else {
        snprintf(path_out, path_sz, "%s", "/");
    }

    return 0;
}

static bool header_has_chunked_encoding(const char* headers, size_t headers_len)
{
    const char* cur = headers;
    const char* end = headers + headers_len;
    while (cur < end) {
        const char* eol = memchr(cur, '\n', (size_t)(end - cur));
        size_t line_len = eol ? (size_t)(eol - cur) : (size_t)(end - cur);
        if (line_len >= 18 && strncasecmp(cur, "Transfer-Encoding:", 18) == 0) {
            const char* p = cur + 18;
            const char* line_end = cur + line_len;
            while (p + 7 <= line_end) {
                if (strncasecmp(p, "chunked", 7) == 0) {
                    return true;
                }
                p++;
            }
        }
        if (!eol) {
            break;
        }
        cur = eol + 1;
    }
    return false;
}

static int decode_chunked_body(const char* src, size_t src_len, char* dst, size_t dst_sz)
{
    size_t pos = 0;
    size_t out_len = 0;
    while (pos < src_len) {
        const char* line_end = memchr(src + pos, '\n', src_len - pos);
        if (!line_end) {
            break;
        }
        char* endptr = NULL;
        unsigned long chunk_sz = strtoul(src + pos, &endptr, 16);
        if (endptr == src + pos) {
            return -1;
        }
        pos = (size_t)(line_end - src) + 1;
        if (chunk_sz == 0) {
            break;
        }
        if (pos + chunk_sz > src_len) {
            return -1;
        }
        size_t copy_len = chunk_sz;
        if (out_len + copy_len >= dst_sz) {
            copy_len = (dst_sz > out_len + 1) ? (dst_sz - out_len - 1) : 0;
        }
        if (copy_len > 0) {
            memcpy(dst + out_len, src + pos, copy_len);
            out_len += copy_len;
        }
        pos += chunk_sz;
        if (pos < src_len && src[pos] == '\r') {
            pos++;
        }
        if (pos < src_len && src[pos] == '\n') {
            pos++;
        }
    }
    dst[out_len] = '\0';
    return 0;
}

static int send_all_iov(int fd, struct iovec* iov, int iovcnt)
{
    int idx = 0;
    while (idx < iovcnt) {
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov[idx];
        msg.msg_iovlen = (size_t)(iovcnt - idx);
        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        size_t rem = (size_t)n;
        while (idx < iovcnt && rem >= iov[idx].iov_len) {
            rem -= iov[idx].iov_len;
            idx++;
        }
        if (idx < iovcnt && rem > 0) {
            iov[idx].iov_base = (uint8_t*)iov[idx].iov_base + rem;
            iov[idx].iov_len -= rem;
        }
    }
    return 0;
}

int do_http_post(char* url, const char* post_body, char** response_body, int out_buf_sz)
{
    if (!url || !post_body || !response_body || !*response_body || out_buf_sz <= 1) {
        return -1;
    }

    char host[256];
    char port[16];
    char path[256];
    if (parse_http_url(url, host, sizeof(host), port, sizeof(port), path, sizeof(path)) != 0) {
        ERR("do_http_post: invalid URL: %s", url);
        return -1;
    }

    struct addrinfo hints;
    struct addrinfo* res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    int gai = getaddrinfo(host, port, &hints, &res);
    if (gai != 0 || !res) {
        ERR("do_http_post: getaddrinfo(%s:%s) failed: %s", host, port, gai_strerror(gai));
        return -2;
    }

    int fd = -1;
    for (struct addrinfo* ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }

        struct timeval timeout;
        timeout.tv_sec = 1;
        timeout.tv_usec = 500000;
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

        int nodelay = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        WARN("do_http_post: connect to %s:%s failed: %s", host, port, strerror(errno));
        return -3;
    }

    size_t body_len = strlen(post_body);
    char req_hdr[512];
    int hdr_len = snprintf(req_hdr, sizeof(req_hdr),
        "POST %s HTTP/1.1\r\n"
        "Host: %s:%s\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n",
        path, host, port, body_len);
    if (hdr_len <= 0 || (size_t)hdr_len >= sizeof(req_hdr)) {
        close(fd);
        return -1;
    }

    struct iovec iov[2];
    iov[0].iov_base = req_hdr;
    iov[0].iov_len = (size_t)hdr_len;
    iov[1].iov_base = (void*)post_body;
    iov[1].iov_len = body_len;

    if (send_all_iov(fd, iov, 2) != 0) {
        WARN("do_http_post: send to %s:%s failed: %s", host, port, strerror(errno));
        close(fd);
        return -3;
    }

    char* raw = (char*)malloc(MAX_HTTP_RAW_SZ);
    if (!raw) {
        close(fd);
        return -1;
    }

    size_t raw_len = 0;
    while (raw_len < MAX_HTTP_RAW_SZ - 1) {
        ssize_t n = recv(fd, raw + raw_len, (MAX_HTTP_RAW_SZ - 1) - raw_len, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            WARN("do_http_post: recv from %s:%s failed: %s", host, port, strerror(errno));
            free(raw);
            close(fd);
            return -3;
        }
        if (n == 0) {
            break;
        }
        raw_len += (size_t)n;
    }
    raw[raw_len] = '\0';
    close(fd);

    // Verify HTTP 2xx status
    int http_status = 0;
    if (sscanf(raw, "HTTP/%*d.%*d %d", &http_status) != 1 || http_status < 200 || http_status >= 300) {
        WARN("do_http_post: HTTP status %d from %s:%s", http_status, host, port);
        free(raw);
        return -3;
    }

    const char* sep = strstr(raw, "\r\n\r\n");
    if (!sep) {
        WARN("do_http_post: malformed HTTP response from %s:%s", host, port);
        free(raw);
        return -3;
    }

    size_t hdr_bytes = (size_t)(sep - raw);
    const char* body_ptr = sep + 4;
    size_t resp_body_len = raw_len - (size_t)(body_ptr - raw);

    if (header_has_chunked_encoding(raw, hdr_bytes)) {
        if (decode_chunked_body(body_ptr, resp_body_len, *response_body, (size_t)out_buf_sz) != 0) {
            free(raw);
            return -3;
        }
    } else {
        size_t copy_len = resp_body_len;
        if (copy_len >= (size_t)out_buf_sz) {
            copy_len = (size_t)out_buf_sz - 1;
        }
        memcpy(*response_body, body_ptr, copy_len);
        (*response_body)[copy_len] = '\0';
    }

    free(raw);
    return 0;
}

int send_rpc_message(char* host, ushort rpc_port, jvalue_ref post_body_jval, jvalue_ref* response_body_jval)
{
    int ret = 0;
    bool command_success = false;
    jvalue_ref success_field;
    JSchemaInfo schema;

    char* url = (char*)calloc(1, PATH_MAX);
    char* response = (char*)calloc(1, MAX_RESPONSE_BUF_SZ);

    if (url == NULL) {
        ERR("send_rpc_message: alloc failed -> url");
        ret = -1;
        goto exit;
    }

    if (response == NULL) {
        ERR("send_rpc_message: alloc failed -> response");
        ret = -2;
        goto exit;
    }

    sprintf(url, "http://%s:%d/json-rpc", host, rpc_port);
    DBG("JSON-RPC target: %s", url);

    const char* post_body = jvalue_tostring_simple(post_body_jval);

    if ((ret = do_http_post(url, post_body, &response, MAX_RESPONSE_BUF_SZ)) != 0) {
        WARN("send_rpc_message: HTTP POST request failed, ret: %d", ret);
        ret = -3;
        goto exit;
    }

    jschema_info_init(&schema, jschema_all(), NULL, NULL);
    *response_body_jval = jdom_parse(j_cstr_to_buffer(response), DOMOPT_NOOPT, &schema);

    // Parsing failed
    if (!jis_valid(*response_body_jval) || jis_null(*response_body_jval)) {
        ERR("Failed to parse RPC response from %s:%d", host, rpc_port);
        ret = -4;
        goto exit;
    }

    // Check boolean field "success" in response
    success_field = jobject_get(*response_body_jval, j_cstr_to_buffer("success"));
    if (!jis_boolean(success_field) || jboolean_get(success_field, &command_success) || !command_success) {
        ERR("Invalid success status from %s:%d", host, rpc_port);
        ret = -5;
        goto exit;
    }

exit:
    if (response != NULL)
        free(response);
    if (url != NULL)
        free(url);

    return ret;
}

int get_daemon_flavor(char* host, ushort rpc_port, AmbientLightingDaemon* flavor)
{
    int ret = 0;

    jvalue_ref info_node;
    jvalue_ref daemon_node;
    jvalue_ref response_body_jval = jinvalid();
    jvalue_ref post_body = jobject_create();
    jobject_set(post_body, j_cstr_to_buffer("command"), jstring_create("sysinfo"));

    if ((ret = send_rpc_message(host, rpc_port, post_body, &response_body_jval)) != 0) {
        WARN("get_daemon_flavor: Failed to send RPC message, code: %d", ret);
        if (jis_valid(response_body_jval)) {
            j_release(&response_body_jval);
        }
        j_release(&post_body);
        return -1;
    }

    /*
     * Response difference between Hyperion.NG and HyperHDR
     * - Hyperion.NG: { "command" "info": { "hyperion" : {...} }, "success": true }
     * - HyperHDR: { "command" "info": { "hyperhdr" : {...} }, "success": true }
     */
    if ((info_node = jobject_get(response_body_jval, j_cstr_to_buffer("info"))) && jis_valid(info_node)) {
        if ((daemon_node = jobject_get(info_node, j_cstr_to_buffer("hyperion"))) && jis_valid(daemon_node)) {
            DBG("get_daemon_flavor: Detected Hyperion.NG");
            *flavor = DAEMON_HYPERION_NG;
        } else if ((daemon_node = jobject_get(info_node, j_cstr_to_buffer("hyperhdr"))) && jis_valid(daemon_node)) {
            DBG("get_daemon_flavor: Detected HyperHDR");
            *flavor = DAEMON_HYPERHDR;
        } else {
            WARN("get_daemon_flavor: Unknown daemon flavor!");
            *flavor = DAEMON_INVALID;
            ret = -2;
        }
    } else {
        WARN("Failed to fetch daemon flavor from JSON-RPC, no 'info' node");
        ret = -3;
    }

    if (jis_valid(response_body_jval)) {
        j_release(&response_body_jval);
    }
    j_release(&post_body);
    return ret;
}

int set_hdr_state(char* host, ushort rpc_port, DynamicRange range)
{
    const char* lut_filename;
    switch (range) {
    case SDR:
        lut_filename = LUT_FILENAME_SDR;
        break;
    case HLG: // Retain the existing capture LUT while reporting HLG separately.
    case HDR10:
        lut_filename = LUT_FILENAME_HDR;
        break;
    case DOLBYVISION:
        lut_filename = LUT_FILENAME_DOLBYVISION;
        break;
    default:
        return -1;
    }
    int ret = 0;

    if (daemon_flavor == DAEMON_NOT_SET || daemon_flavor == DAEMON_INVALID) {
        DBG("set_hdr_state: Currently known daemon flavor: %d (%s) -> Fetching new state",
            daemon_flavor, daemon_to_string(daemon_flavor));
        if ((ret = get_daemon_flavor(host, rpc_port, &daemon_flavor)) != 0) {
            ERR("set_hdr_state: Failed to fetch daemon flavor, ret: %d", ret);
            return -1;
        }
        INFO("Detected daemon flavor: %d (%s)", daemon_flavor, daemon_to_string(daemon_flavor));
    }

    if (daemon_flavor != DAEMON_HYPERHDR) {
        WARN("set_hdr_state: Daemon is not HyperHDR -> Not submitting HDR state!");
        return -2;
    }

    jvalue_ref response_body_jval = jinvalid();
    jvalue_ref post_body = jobject_create();

    jobject_set(post_body, j_cstr_to_buffer("command"), jstring_create("videomodehdr"));
    jobject_set(post_body, j_cstr_to_buffer("HDR"), jnumber_create_i32(1));

    jobject_set(post_body, j_cstr_to_buffer("flatbuffers_user_lut_filename"), jstring_create(lut_filename));

    if ((ret = send_rpc_message(host, rpc_port, post_body, &response_body_jval)) != 0) {
        WARN("set_hdr_state: Failed to send RPC message, code: %d", ret);
        ret = -3;
    }

    if (jis_valid(response_body_jval)) {
        j_release(&response_body_jval);
    }
    j_release(&post_body);
    return ret;
}

int set_smoothing_time(char* host, ushort rpc_port, int time_ms)
{
    int ret = 0;

    if (daemon_flavor == DAEMON_NOT_SET || daemon_flavor == DAEMON_INVALID) {
        if ((ret = get_daemon_flavor(host, rpc_port, &daemon_flavor)) != 0) {
            ERR("set_smoothing_time: Failed to fetch daemon flavor, ret: %d", ret);
            return -1;
        }
        INFO("Detected daemon flavor: %d (%s)", daemon_flavor, daemon_to_string(daemon_flavor));
    }

    if (daemon_flavor != DAEMON_HYPERHDR) {
        return -2;
    }

    jvalue_ref response_body_jval = jinvalid();
    jvalue_ref post_body = jobject_create();

    jobject_set(post_body, j_cstr_to_buffer("command"), jstring_create("smoothing"));
    jobject_set(post_body, j_cstr_to_buffer("subcommand"), jstring_create("all"));
    jobject_set(post_body, j_cstr_to_buffer("time"), jnumber_create_i32(time_ms));

    if ((ret = send_rpc_message(host, rpc_port, post_body, &response_body_jval)) != 0) {
        WARN("set_smoothing_time: Failed to send RPC message, code: %d", ret);
        ret = -3;
    }

    if (jis_valid(response_body_jval)) {
        j_release(&response_body_jval);
    }
    j_release(&post_body);
    return ret;
}

int set_brightness_scale(char* host, ushort rpc_port, double scale)
{
    int ret = 0;

    if (scale < 0.0) {
        scale = 0.0;
    } else if (scale > 2.0) {
        scale = 2.0;
    }

    if (daemon_flavor == DAEMON_NOT_SET || daemon_flavor == DAEMON_INVALID) {
        if ((ret = get_daemon_flavor(host, rpc_port, &daemon_flavor)) != 0) {
            ERR("set_brightness_scale: Failed to fetch daemon flavor, ret: %d", ret);
            return -1;
        }
        INFO("Detected daemon flavor: %d (%s)", daemon_flavor, daemon_to_string(daemon_flavor));
    }

    if (daemon_flavor != DAEMON_HYPERHDR) {
        return -2;
    }

    jvalue_ref response_body_jval = jinvalid();
    jvalue_ref post_body = jobject_create();
    jvalue_ref adjustment = jobject_create();

    jobject_set(adjustment, j_cstr_to_buffer("scaleOutput"), jnumber_create_f64(scale));
    jobject_set(post_body, j_cstr_to_buffer("command"), jstring_create("adjustment"));
    jobject_set(post_body, j_cstr_to_buffer("subcommand"), jstring_create("all"));
    jobject_set(post_body, j_cstr_to_buffer("adjustment"), adjustment);

    if ((ret = send_rpc_message(host, rpc_port, post_body, &response_body_jval)) != 0) {
        WARN("set_brightness_scale: Failed to send RPC message, code: %d", ret);
        ret = -3;
    }

    if (jis_valid(response_body_jval)) {
        j_release(&response_body_jval);
    }
    j_release(&post_body);
    return ret;
}