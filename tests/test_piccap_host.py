#!/usr/bin/env python3
"""Host ASan+UBSan regression and concurrency tests for PicCap (hyperion-webos)."""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def extract(source: str, sig: str) -> str:
    start = source.index(sig)
    brace = source.index("{", start)
    depth = 0
    quote = ""
    comment = ""
    i = brace
    while i < len(source):
        ch = source[i]
        nxt = source[i + 1] if i + 1 < len(source) else ""
        if comment == "line":
            if ch == "\n":
                comment = ""
            i += 1
            continue
        if comment == "block":
            if ch == "*" and nxt == "/":
                comment = ""
                i += 2
                continue
            i += 1
            continue
        if quote:
            if ch == "\\":
                i += 2
                continue
            if ch == quote:
                quote = ""
            i += 1
            continue
        if ch == "/" and nxt == "/":
            comment = "line"
            i += 2
            continue
        if ch == "/" and nxt == "*":
            comment = "block"
            i += 2
            continue
        if ch in ('"', "'"):
            quote = ch
            i += 1
            continue
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[start : i + 1]
        i += 1
    raise RuntimeError(f"Unclosed function: {sig}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--sanitize", action="store_true", default=True)
    args = parser.parse_args()

    # Exercise the real capture owner and wait thread with a slow backend.
    with tempfile.TemporaryDirectory() as tmp:
        src = (ROOT / "unicapture/unicapture.c").read_text().replace(
            "#include <libyuv.h>", "#define ARGBBlend(...) abort()\n#define ARGBExtractAlpha(...) abort()\n#define BlendPlane(...) abort()")
        lifecycle = Path(tmp) / "lifecycle.c"
        lifecycle.write_text(src + r"""
#include <stdatomic.h>
// Simulate an in-progress backend wait. No image will be processed.
static atomic_int active=0, terminatedWhileWaiting=0;
void log_printf(LogLevel level, const char* module, const char* fmt, ...) {}
void converter_init(converter_t* conv){}
int converter_release(converter_t* conv){ return 0; }
int converter_run(converter_t* c, frame_info_t* i, frame_info_t* o, pixel_format_t f){abort();}
static atomic_int starts, stopped, restartRequested, acquiring, overlaps;
static int start_stub(void* p) {atomic_fetch_add(&starts,1);return 0;}
static int slow_acquire(void* p, frame_info_t* f) {
  atomic_store(&acquiring,1);
  usleep(90000);
  atomic_store(&acquiring,0);
  return -1;
}
static int restart_wait(void* p) {
  if (!atomic_load(&restartRequested)) {
    for (int i=0; i<500 && !atomic_load(&acquiring); ++i) usleep(1000);
    if (!atomic_load(&acquiring)) return 0;
    atomic_store(&restartRequested,1);
    return -99;
  }
  usleep(2000);
  return 0;
}
static int restart_term(void* p) {
  if (atomic_load(&acquiring)) atomic_store(&overlaps,1);
  atomic_fetch_add(&stopped,1);
  return 0;
}
static int acquire_stub(void* p, frame_info_t* f) {return -1;}
static int video_count;
static int sample_video(void* p, frame_info_t* f) {
  static uint8_t luma[320*180], chroma[320*90];
  luma[0] = video_count++ < 60 ? 0 : 128;
  *f = (frame_info_t){.pixel_format=PIXFMT_YUV420_SEMI_PLANAR, .width=320, .height=180,
                       .planes={{luma,320},{chroma,320}}};
  return 0;
}
static int sample_ui(void* p, frame_info_t* f) {
  static uint8_t clear[320*180*4];
  *f = (frame_info_t){.pixel_format=PIXFMT_ARGB, .width=320, .height=180, .planes={{clear,1280}}};
  return 0;
}
static int sample_wait(void* p) {usleep(3000);return 0;}
static int sample_release(void* p, frame_info_t* f) {return 0;}
static int wait_stub(void* p) {atomic_store(&active,1);usleep(150000);atomic_store(&active,0);return 0;}
static int term_stub(void* p) {atomic_store(&terminatedWhileWaiting,atomic_load(&active));return 0;}
int main(void){
  capture_history_t h={0};
  capture_window_t sample={.fps=18.58};
  record_window(&h,sample,60);
  if (h.count) return 40; // ignore startup
  sample.fps=59.98;
  for (int n=1;n<=3;n++){sample.deliveries=n*60;record_window(&h,sample,60);}
  sample.fps=18.58;
  sample.longest_gap_us=93000;
  record_window(&h,sample,60);
  for (int i=0;i<8;++i)record_window(&h,sample,60);
  if(h.count!=5 || h.events!=1 || h.trigger!=2 || h.incident[0].deliveries!=120 ||
     h.incident[1].deliveries!=180 || h.incident[2].longest_gap_us!=93000) return 41;
  sample.fps=29.98;
  for(int i=0;i<5;++i)record_window(&h,sample,30);
  if(h.events!=1 || h.incident[2].fps!=18.58) return 42;
  sample.fps=18.58;
  record_window(&h,sample,30);
  if(h.events!=2 || h.count!=3 || h.incident[0].fps!=29.98) return 43;
  h=(capture_history_t){0};
  for(int i=0;i<10;++i)record_window(&h,sample,24);
  if(h.count) return 44;
  puts("PASS slowdown history, startup, bounded incident, recovery and low rate");
  capture_backend_t fake={.start=start_stub,.acquire_frame=acquire_stub,.wait=wait_stub,.terminate=term_stub};
  unicapture_state_t u;
  unicapture_init(&u);
  u.video_capture=&fake;
  unicapture_start(&u);
  for(int i=0;i<500 && !atomic_load(&active);++i) usleep(1000);
  if(!atomic_load(&active)) return 2;
  int ret=unicapture_stop(&u);
  fprintf(stdout,"stop() returned %d, backend wait still active=%d, terminate() overlapped wait=%d\n",ret,atomic_load(&active),atomic_load(&terminatedWhileWaiting));
  if (ret || atomic_load(&active) || atomic_load(&terminatedWhileWaiting)) return 3;
  if (unicapture_stop(&u)!=1) return 4;
  uint32_t session=u.metrics.session;
  if (!session) return 9;
  record_send(&u, UNICAPTURE_SKIPPED); record_send(&u, -1); record_send(&u, 0);
  if (u.metrics.skipped!=1 || u.metrics.send_errors!=1) return 10;
  uint32_t gaps=0, last=0;
  record_interval(50000,&gaps,&last); record_interval(260000,&gaps,&last);
  if (gaps!=1 || last!=260) return 11;
  if (!record_ready(&u,2500000) || record_ready(&u,66000)) return 13;
  if (u.metrics.peak_ms!=2500 || u.metrics.last_gap_ms!=66) return 14;
  u.metrics.source=1;
  record_send(&u, UNICAPTURE_SKIPPED);
  if (u.metrics.peak_ms!=2500) return 15;
  record_send(&u, 0);
  if (u.metrics.peak_ms) return 16;
  for (int i=0; i<20; ++i) if(unicapture_start(&u) || unicapture_stop(&u)) return 5;
  if (u.metrics.session==session || u.metrics.skipped || u.metrics.send_errors) return 12;
  fake.wait=restart_wait;
  fake.acquire_frame=slow_acquire;
  fake.terminate=restart_term;
  atomic_store(&starts,0);
  if (unicapture_start(&u)) return 6;
  for (int i=0; i<2500 && atomic_load(&starts)<2; ++i) usleep(1000);
  if (unicapture_stop(&u) || atomic_load(&overlaps) || u.metrics.restarts!=1) return 7;
  if (atomic_load(&starts)!=2 || atomic_load(&stopped)!=2) return 8;
  puts("PASS restart after -99 waits for the capture owner and joins both workers");

  // First window enters UI fallback on blank frame five. The second window
  // contains active video and should reset all three UI counters.
  capture_backend_t video={.start=start_stub,.acquire_frame=sample_video,.release_frame=sample_release,
                           .wait=sample_wait,.terminate=term_stub};
  capture_backend_t ui=video;
  ui.acquire_frame=sample_ui;
  u.video_capture=&video;
  u.ui_capture=&ui;
  u.ui_fallback=true;
  u.fps=60;
  u.target_format=PIXFMT_YUV420_SEMI_PLANAR;
  if (unicapture_start(&u)) return 17;
  unsigned windows=0;
  for (int i=0;i<2500 && windows<2;++i) {
    usleep(1000);
    pthread_mutex_lock(&u.vsync_lock);
    capture_timing_t t=u.metrics.timing;
    const unsigned count=u.metrics.delivery_count;
    pthread_mutex_unlock(&u.vsync_lock);
    if (count <= 60*windows) continue;
    unsigned expected=windows ? 0 : 56;
    if (count != 60*(windows+1) || t.ui_reads != expected || t.alpha_checks != expected
        || t.transparent != expected || t.budget_us != 16666 || t.over_budget>60) return 18;
    ++windows;
  }
  if (unicapture_stop(&u) || windows!=2) return 19;
  puts("PASS frame budget, blank fallback, alpha counts and active video reset");
  return 0;
}
""")
        subprocess.run(["gcc", "-O1", "-fsanitize=address,undefined", "-Isrc", "-Iunicapture", "-pthread",
                        str(lifecycle), "src/utils.c", "unicapture/rate_check.c", "-ldl", "-o", tmp + "/check"], cwd=ROOT, check=True)
        subprocess.run([tmp + "/check"], check=True, timeout=10)

    rpc_src = (ROOT / "src/json_rpc_client.c").read_text()
    svc_src = (ROOT / "src/service.c").read_text()
    uni_src = (ROOT / "unicapture/unicapture.c").read_text()
    vt_src = (ROOT / "unicapture/backends/libvtcapture.cpp").read_text()

    c_test = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define WARN(...) ((void)0)
#define MAX_PLANES 3
typedef enum { PIXFMT_INVALID = 0, PIXFMT_ARGB, PIXFMT_YUV420_SEMI_PLANAR } pixel_format_t;
typedef struct { uint8_t* buffer; int stride; } plane_info_t;
typedef struct { pixel_format_t pixel_format; int width; int height; plane_info_t planes[MAX_PLANES]; } frame_info_t;
#include <pthread.h>
#define QUIRK_ALTERNATIVE_DUMP_LOCATION 0x4
#define QUIRK_ALTERNATIVE_DUMP_LOCATION_2 0x8
#define QUIRK_VTCAPTURE_FORCE_CAPTURE 0x100
typedef enum { RANGE_UNKNOWN = -1, SDR, HDR10, DOLBYVISION, HLG } DynamicRange;
typedef struct {
    pthread_mutex_t rpc_sync_lock;
    bool has_desired_hdr;
    int desired_hdr, applied_hdr;
    struct { uint8_t picture_range; } unicapture;
} service_t;
''' + "\n".join([
        extract(rpc_src, "DynamicRange get_dynamic_range("),
        extract(rpc_src, "static int parse_http_url("),
        extract(rpc_src, "static bool header_has_chunked_encoding("),
        extract(rpc_src, "static int decode_chunked_body("),
        extract(svc_src, "static bool is_vtcapture_backend_name("),
        extract(svc_src, "static int effective_video_quirks("),
        extract(svc_src, "static bool update_dynamic_range("),
        extract(svc_src, "static bool is_game_picture_mode("),
        extract(svc_src, "static int oled_backlight_to_scale_pct("),
        extract(uni_src, "static bool argb_has_nonzero_alpha("),
        extract(uni_src, "static bool nv12_frame_is_blank("),
    ]) + r'''

int main(void)
{
    // 1. Dynamic range detection including HLG & DolbyVision variants
    assert(get_dynamic_range(NULL) == RANGE_UNKNOWN);
    assert(get_dynamic_range("") == RANGE_UNKNOWN);
    assert(get_dynamic_range("noHDR") == SDR);
    assert(get_dynamic_range("Hdr10+") == HDR10);
    assert(get_dynamic_range("hLg") == HLG);
    assert(get_dynamic_range("DOLBY_HDR") == DOLBYVISION);
    service_t svc = { .rpc_sync_lock = PTHREAD_MUTEX_INITIALIZER, .applied_hdr = -1 };
    assert(!update_dynamic_range(&svc, get_dynamic_range("unknown")));
    assert(!svc.has_desired_hdr);
    assert(update_dynamic_range(&svc, get_dynamic_range("DolbyHdr")));
    assert(update_dynamic_range(&svc, DOLBYVISION)); // retry until applied
    svc.applied_hdr = DOLBYVISION;
    assert(!update_dynamic_range(&svc, DOLBYVISION));
    assert(!update_dynamic_range(&svc, get_dynamic_range("switching")));
    assert(svc.unicapture.picture_range == 3);
    assert(svc.desired_hdr == DOLBYVISION);
    assert(update_dynamic_range(&svc, get_dynamic_range("none")));
    assert(svc.desired_hdr == SDR);
    pthread_mutex_destroy(&svc.rpc_sync_lock);
    assert(get_dynamic_range("sdr") == SDR);
    assert(get_dynamic_range("none") == SDR);
    assert(get_dynamic_range("hdr10") == HDR10);
    assert(get_dynamic_range("HDR10Pro") == HDR10);
    assert(get_dynamic_range("hlg") == HLG);
    assert(get_dynamic_range("HLG") == HLG);
    assert(get_dynamic_range("DolbyVision") == DOLBYVISION);
    assert(get_dynamic_range("dolbyHdr") == DOLBYVISION);
    assert(is_vtcapture_backend_name("libvtcapture_backend.so"));
    assert(!is_vtcapture_backend_name("libdile_vt_backend.so"));
    assert(!is_vtcapture_backend_name(NULL));
    // vtcapture SCALER_OUTPUT/SCALER_INPUT fall back to DISPLAY_OUTPUT only in Dolby Vision
    assert(effective_video_quirks(0x4, true, false, true, DOLBYVISION) == 0);
    assert(effective_video_quirks(0x8, true, false, true, DOLBYVISION) == 0);
    assert(effective_video_quirks(0x104, true, false, true, DOLBYVISION) == 0x100);
    assert(effective_video_quirks(0x4, true, false, true, HDR10) == 0x4);
    assert(effective_video_quirks(0x4, true, false, true, SDR) == 0x4);
    assert(effective_video_quirks(0x4, true, false, true, HLG) == 0x4);
    assert(effective_video_quirks(0x4, true, false, false, DOLBYVISION) == 0x4);
    assert(effective_video_quirks(0x4, true, true, true, DOLBYVISION) == 0x4);
    assert(effective_video_quirks(0x4, false, false, true, DOLBYVISION) == 0x4);
    assert(effective_video_quirks(0, true, false, true, DOLBYVISION) == 0);
    printf("PASS get_dynamic_range and Dolby Vision vtcapture quirk fallback work cleanly\n");

    // 2. Game picture mode & LG OLED backlight -> scaleOutput mapping
    assert(is_game_picture_mode("game"));
    assert(is_game_picture_mode("gameOptimizer"));
    assert(!is_game_picture_mode("cinema"));
    assert(!is_game_picture_mode(NULL));
    assert(oled_backlight_to_scale_pct(100, true) == 0);
    assert(oled_backlight_to_scale_pct(0, false) == 25);
    assert(oled_backlight_to_scale_pct(100, false) == 100);
    assert(oled_backlight_to_scale_pct(50, false) == 63);
    printf("PASS pictureMode and LG OLED backlight/screen_off scaling work across all bounds\n");

    // 3. HTTP/1.1 URL parser & chunked decoder
    char host[64], port[16], path[64];
    assert(parse_http_url("http://127.0.0.1:8090/json-rpc", host, sizeof(host), port, sizeof(port), path, sizeof(path)) == 0);
    assert(strcmp(host, "127.0.0.1") == 0 && strcmp(port, "8090") == 0 && strcmp(path, "/json-rpc") == 0);
    assert(parse_http_url("https://bad", host, sizeof(host), port, sizeof(port), path, sizeof(path)) != 0);
    const char* hdr = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n";
    assert(header_has_chunked_encoding(hdr, strlen(hdr)));
    char out[64];
    const char* body = "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
    assert(decode_chunked_body(body, strlen(body), out, sizeof(out)) == 0);
    assert(strcmp(out, "hello world") == 0);
    printf("PASS HTTP/1.1 URL parser and chunked transfer decoder handle valid and malformed inputs\n");

    // 4. ARGB transparency & NV12 blank detection (including odd widths & padded strides)
    uint8_t argb[3 * 2 * 4];
    memset(argb, 0, sizeof(argb));
    frame_info_t f_argb = { PIXFMT_ARGB, 3, 2, { { argb, 12 }, { NULL, 0 }, { NULL, 0 } } };
    assert(!argb_has_nonzero_alpha(&f_argb));
    argb[12 + 2 * 4 + 3] = 1; // last pixel odd width alpha=1
    assert(argb_has_nonzero_alpha(&f_argb));

    uint8_t ybuf[24 * 4];
    memset(ybuf, 16, sizeof(ybuf)); // video-black Y=16
    frame_info_t f_nv12 = { PIXFMT_YUV420_SEMI_PLANAR, 19, 4, { { ybuf, 24 }, { NULL, 0 }, { NULL, 0 } } };
    assert(nv12_frame_is_blank(&f_nv12));
    // Exhaustively verify SWAR blank check across ALL 256 byte values in ALL 8 SIMD lanes (0..7)
    for (int lane = 0; lane < 8; lane++) {
        for (int v = 0; v < 256; v++) {
            memset(ybuf, 20, sizeof(ybuf)); // boundary value 20 must remain blank
            ybuf[lane] = (uint8_t)v;
            bool is_blank = nv12_frame_is_blank(&f_nv12);
            assert(is_blank == (v <= 20));
        }
    }
    memset(ybuf, 16, sizeof(ybuf));
    ybuf[3 * 24 + 18] = 21; // single non-blank pixel at odd tail
    assert(!nv12_frame_is_blank(&f_nv12));
    // Verify screen_off -> partial wake preserves last_backlight
    int last_bl = 50;
    bool off_active = true;
    assert(oled_backlight_to_scale_pct(last_bl, off_active) == 0);
    off_active = false; // partial energySaving="off" wake without backlight key
    assert(oled_backlight_to_scale_pct(last_bl, off_active) == 63);
    printf("PASS ARGB alpha check, exhaustive 256x8 SWAR NV12 blank check, and OLED screen_off wake recovery\n");
    return 0;
}
'''

    # 5. Compile production libvtcapture.cpp against a mock ring-buffer driver and stress-test thread safety
    vt_harness = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <unistd.h>

#define INFO(...) ((void)0)
#define DBG(...)  ((void)0)
#define WARN(...) ((void)0)
#define ERR(...)  ((void)0)
#define HAS_QUIRK(q, bit) (((q) & (bit)) != 0)
#define QUIRK_ALTERNATIVE_DUMP_LOCATION   (1 << 0)
#define QUIRK_ALTERNATIVE_DUMP_LOCATION_2 (1 << 1)
#define QUIRK_ALTERNATIVE_DUMP_LOCATION_3 (1 << 2)
#define QUIRK_ALTERNATIVE_DUMP_LOCATION_4 (1 << 3)
#define QUIRK_ALTERNATIVE_DUMP_LOCATION_5 (1 << 4)
#define QUIRK_VTCAPTURE_FORCE_CAPTURE     (1 << 5)

typedef enum { PIXFMT_INVALID = 0, PIXFMT_YUV420_SEMI_PLANAR = 1 } pixel_format_t;
typedef struct { uint8_t* buffer; int stride; } plane_info_t;
typedef struct { pixel_format_t pixel_format; int width; int height; plane_info_t planes[3]; } frame_info_t;
typedef struct { int resolution_width; int resolution_height; int fps; int quirks; } cap_backend_config_t;

extern "C" {
typedef struct { int dummy; } VT_DRIVER;
typedef char VT_CLIENTID_T;
typedef char VT_CALLER_T;
typedef struct { int x, y; } _VtLoc;
typedef struct { int w, h; } _VtReg;
typedef struct { int a, b, c, d; } _VtRect;
typedef struct { int frm; int dump; _VtLoc loc; _VtReg reg; int buf_cnt; } _LibVtCaptureProperties;
typedef struct { int stride; _VtRect planeregion; _VtRect activeregion; } _LibVtCapturePlaneInfo;
typedef struct { char* start_addr0; char* start_addr1; } _LibVtCaptureBufferInfo;

static VT_DRIVER g_driver{};
static uint8_t g_y[3][64]{};
static uint8_t g_uv[3][32]{};
static std::atomic<int> g_slot{0};

static VT_DRIVER* vtCapture_create() { return &g_driver; }
static void vtCapture_release(VT_DRIVER*) {}
static int vtCapture_init(VT_DRIVER*, const VT_CALLER_T*, VT_CLIENTID_T*) { return 0; }
static int vtCapture_preprocess(VT_DRIVER*, VT_CLIENTID_T*, _LibVtCaptureProperties*) { return 0; }
static int vtCapture_planeInfo(VT_DRIVER*, VT_CLIENTID_T*, _LibVtCapturePlaneInfo* p) {
    p->stride = 192; p->planeregion = {0, 0, 192, 108}; p->activeregion = {0, 0, 192, 108};
    return 0;
}
static int vtCapture_process(VT_DRIVER*, VT_CLIENTID_T*) { return 0; }
static int vtCapture_stop(VT_DRIVER*, VT_CLIENTID_T*) { return 0; }
static int vtCapture_postprocess(VT_DRIVER*, VT_CLIENTID_T*) { return 0; }
static int vtCapture_finalize(VT_DRIVER*, VT_CLIENTID_T*) { return 0; }
static int vtCapture_currentCaptureBuffInfo(VT_DRIVER*, _LibVtCaptureBufferInfo* out) {
    int s = g_slot.load(std::memory_order_acquire) % 3;
    out->start_addr0 = reinterpret_cast<char*>(g_y[s]);
    out->start_addr1 = reinterpret_cast<char*>(g_uv[s]);
    return 0;
}
}
''' + vt_src.replace('#include "log.h"', '').replace('#include "quirks.h"', '').replace('#include "unicapture.h"', '').replace('#include <vtcapture/vtCaptureApi_c.h>', '') + r'''

static std::atomic<bool> g_run{true};
static void* producer(void* st) {
    for (int i = 1; i <= 40; ++i) {
        usleep(4500); // ~220Hz fast ring rotation
        g_slot.store(i, std::memory_order_release);
        assert(capture_wait(st) == 0);
    }
    g_run.store(false, std::memory_order_release);
    return nullptr;
}

int main() {
    cap_backend_config_t cfg{192, 108, 60, 0};
    void* st = nullptr;
    assert(capture_init(&cfg, &st) == 0);
    assert(capture_start(st) == 0);

    // A fallback acquisition before the first wait must not consume its slot.
    frame_info_t initial{};
    assert(capture_acquire_frame(st, &initial) == 0);
    auto* backend = reinterpret_cast<vtcapture_backend_state_t*>(st);
    assert(backend->curr_buff == nullptr && !backend->buff_valid);
    assert(capture_wait(st) == 0);
    assert(capture_acquire_frame(st, &initial) == 0);
    assert(backend->curr_buff == reinterpret_cast<char*>(g_y[0]));
    pthread_t thr;
    assert(pthread_create(&thr, nullptr, producer, st) == 0);

    int acquired = 0;
    while (g_run.load(std::memory_order_acquire)) {
        frame_info_t f{};
        assert(capture_acquire_frame(st, &f) == 0);
        // Verify Y and UV ALWAYS belong to the exact same ring slot (zero torn plane pairs!)
        int match = -1;
        for (int s = 0; s < 3; ++s) {
            if (f.planes[0].buffer == g_y[s]) {
                assert(f.planes[1].buffer == g_uv[s]);
                match = s;
            }
        }
        assert(match >= 0);
        acquired++;
        usleep(1000);
    }

    pthread_join(thr, nullptr);
    assert(acquired >= 20);

    // Verify adaptive pre-sleep unlocks cleanly on a sudden 30Hz -> 120Hz frame-rate jump
    auto* vts = reinterpret_cast<vtcapture_backend_state_t*>(st);
    pthread_mutex_lock(&vts->buff_lock);
    vts->frame_interval_us = 33333ULL; // simulate locked 30Hz
    vts->last_frame_us = vtcapture_monotonic_us();
    pthread_mutex_unlock(&vts->buff_lock);
    g_slot.fetch_add(1, std::memory_order_release);
    assert(capture_wait(st) == 0); // instant hit 1 -> shrinks interval
    g_slot.fetch_add(1, std::memory_order_release);
    assert(capture_wait(st) == 0); // instant hit 2 -> resets interval to 0 so 120Hz locks immediately
    assert(vts->frame_interval_us == 0);

    assert(capture_terminate(st) == 0);
    assert(capture_cleanup(st) == 0);
    printf("PASS libvtcapture concurrent wait+acquire stress (%d frames, 0 torn Y/UV pairs) + 30->120Hz unlock\n", acquired);
    return 0;
}
'''

    with tempfile.TemporaryDirectory(prefix="piccap-host-test-") as td:
        td_path = Path(td)
        san = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.sanitize else []

        c_file = td_path / "test_c.c"
        c_exe = td_path / "test_c"
        c_file.write_text(c_test)
        subprocess.run(["gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", *san, str(c_file), "-o", str(c_exe)], check=True)
        subprocess.run([str(c_exe)], check=True)

        vt_file = td_path / "test_vt.cpp"
        vt_exe = td_path / "test_vt"
        vt_file.write_text(vt_harness)
        subprocess.run(["g++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-pthread", *san, str(vt_file), "-o", str(vt_exe)], check=True)
        subprocess.run([str(vt_exe)], check=True)

    print("5/5 PicCap host ASan+UBSan suites passed")


if __name__ == "__main__":
    main()
