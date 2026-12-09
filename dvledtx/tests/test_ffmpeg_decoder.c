/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright 2026 Intel Corporation
 *
 * Unit tests for src/ffmpeg/ffmpeg_decoder.c using cmocka.
 *
 * Covered
 * -------
 *   is_raw_yuv()          — pure extension check
 *   load_video_source()   — branch logic (empty url, raw YUV, missing files, video)
 *   close_ffmpeg_source() — null-guard + use_ffmpeg==false path
 *   close_shared_ffmpeg() — null-guard safety, av_image_alloc and
 *                           reference-counted yuv_frame cleanup
 *   ffmpeg_resolve_sws_threads() — auto-selected range and determinism
 *
 * send_video_frame(), open_ffmpeg_output(), close_ffmpeg_output(), and
 * ffmpeg_decode_and_send() were removed (legacy dead code).
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <stdatomic.h>
#include <stdbool.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Pull in FFmpeg types before dvledtx_context.h which uses AVPixelFormat */
#include <libavutil/pixfmt.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>

/* Provide accessor function stubs that ffmpeg_decoder.c uses
 * (session_manager.c is not linked into this test). */
static _Atomic bool g_test_exit = false;
bool session_manager_should_exit(void) { return g_test_exit; }
void session_manager_request_exit(void) { g_test_exit = true; }
void session_manager_reset_exit(void) { g_test_exit = false; }

#include "app_context.h"
#include "ffmpeg/ffmpeg_decoder.h"
#include "ffmpeg/ffmpeg_frame_handler.h"

/* ==========================================================================
 * is_raw_yuv
 * ========================================================================== */

static void test_is_raw_yuv_dot_yuv_lowercase(void **state)
{
    (void)state;
    assert_true(is_raw_yuv("video.yuv"));
}

static void test_is_raw_yuv_dot_raw_lowercase(void **state)
{
    (void)state;
    assert_true(is_raw_yuv("video.raw"));
}

static void test_is_raw_yuv_dot_yuv_uppercase(void **state)
{
    (void)state;
    assert_true(is_raw_yuv("video.YUV"));
}

static void test_is_raw_yuv_dot_raw_uppercase(void **state)
{
    (void)state;
    assert_true(is_raw_yuv("video.RAW"));
}

static void test_is_raw_yuv_dot_yuv_mixed_case(void **state)
{
    (void)state;
    assert_true(is_raw_yuv("video.Yuv"));
}

static void test_is_raw_yuv_full_path_yuv(void **state)
{
    (void)state;
    assert_true(is_raw_yuv("/home/intel/data/frame_1920x1080.yuv"));
}

static void test_is_raw_yuv_full_path_raw(void **state)
{
    (void)state;
    assert_true(is_raw_yuv("/home/intel/data/frame_1920x1080.raw"));
}

static void test_is_raw_yuv_mp4_returns_false(void **state)
{
    (void)state;
    assert_false(is_raw_yuv("video.mp4"));
}

static void test_is_raw_yuv_h264_returns_false(void **state)
{
    (void)state;
    assert_false(is_raw_yuv("video.h264"));
}

static void test_is_raw_yuv_mkv_returns_false(void **state)
{
    (void)state;
    assert_false(is_raw_yuv("video.mkv"));
}

static void test_is_raw_yuv_no_extension_returns_false(void **state)
{
    (void)state;
    assert_false(is_raw_yuv("videofile"));
}

static void test_is_raw_yuv_empty_string_returns_false(void **state)
{
    (void)state;
    assert_false(is_raw_yuv(""));
}

static void test_is_raw_yuv_yuv_not_at_end_returns_false(void **state)
{
    (void)state;
    /* .yuv is not the final extension here */
    assert_false(is_raw_yuv("video.yuv.bak"));
}

static void test_is_raw_yuv_dot_only_returns_false(void **state)
{
    (void)state;
    assert_false(is_raw_yuv("."));
}

static void test_is_raw_yuv_just_extension_yuv(void **state)
{
    (void)state;
    /* Filename is just ".yuv" — extension IS .yuv */
    assert_true(is_raw_yuv(".yuv"));
}

/* ==========================================================================
 * load_video_source — branch logic
 * ========================================================================== */

static void test_load_video_source_empty_url_is_noop(void **state)
{
    (void)state;
    struct dvledtx_context app;
    memset(&app, 0, sizeof(app));
    app.fmt = AV_PIX_FMT_YUV422P10LE;
    app.width = 1920; app.height = 1080;

    struct st20p_tx_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.app = &app;

    /* Empty filename -> returns 0 and ctx stays unchanged */
    int ret = load_video_source(&ctx, "");
    assert_int_equal(ret, 0);
    assert_false(ctx.use_ffmpeg);
    assert_null(ctx.source_buffer);
}

static void test_load_video_source_null_url_is_noop(void **state)
{
    (void)state;
    struct dvledtx_context app;
    memset(&app, 0, sizeof(app));
    app.fmt = AV_PIX_FMT_YUV422P10LE;
    app.width = 1920; app.height = 1080;

    struct st20p_tx_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.app = &app;

    int ret = load_video_source(&ctx, NULL);
    assert_int_equal(ret, 0);
    assert_false(ctx.use_ffmpeg);
}

static void test_load_video_source_nonexistent_yuv_returns_minus1(void **state)
{
    (void)state;
    /* A missing .yuv file is treated as "no source" (returns 0, no crash).
     * The real implementation opens the file; if it fails it returns 0. */
    struct dvledtx_context app;
    memset(&app, 0, sizeof(app));
    app.fmt = AV_PIX_FMT_YUV422P10LE;
    app.width = 1920; app.height = 1080;

    struct st20p_tx_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.app = &app;

    int ret = load_video_source(&ctx, "/tmp/dvledtx_nonexistent_12345.yuv");
    assert_int_equal(ret, -1);
    assert_false(ctx.use_ffmpeg);
    assert_null(ctx.source_buffer);
}

static void test_load_video_source_nonexistent_raw_returns_minus1(void **state)
{
    (void)state;
    /* A missing .raw file: is_raw_yuv() returns true, fopen fails → returns 0 */
    struct dvledtx_context app;
    memset(&app, 0, sizeof(app));
    app.fmt = AV_PIX_FMT_YUV422P10LE;
    app.width = 1920; app.height = 1080;

    struct st20p_tx_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.app = &app;

    int ret = load_video_source(&ctx, "/tmp/dvledtx_nonexistent_12345.raw");
    assert_int_equal(ret, -1);
    assert_false(ctx.use_ffmpeg);
    assert_null(ctx.source_buffer);
}

static void test_load_video_source_nonexistent_mp4_returns_minus1(void **state)
{
    (void)state;
    /* A missing non-YUV file goes through open_ffmpeg_source which calls
     * avformat_open_input. That fails → open_ffmpeg_source returns -1 →
     * load_video_source propagates -1. */
    struct dvledtx_context app;
    memset(&app, 0, sizeof(app));
    app.fmt = AV_PIX_FMT_YUV422P10LE;
    app.width = 1920; app.height = 1080;

    struct st20p_tx_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.app = &app;

    int ret = load_video_source(&ctx, "/tmp/dvledtx_nonexistent_12345.mp4");
    assert_int_equal(ret, -1);
    assert_false(ctx.use_ffmpeg);
    assert_null(ctx.fmt_ctx);
}

static void test_load_video_source_real_yuv_file_populates_buffer(void **state)
{
    (void)state;
    /* Write a small .yuv file (48 bytes = 4x4 YUV422 8-bit packed) and
     * verify that load_video_source reads it into source_buffer.  The .yuv
     * suffix makes is_raw_yuv() recognise it. */
    char yuv_path[] = "/tmp/dvledtx_test_XXXXXX.yuv";
    mode_t old_mask = umask(077);
    int fd = mkstemps(yuv_path, 4);
    umask(old_mask);
    if (fd < 0) fail_msg("mkstemps failed");
    const uint8_t dummy[48] = {0xAB};
    ssize_t written = write(fd, dummy, sizeof(dummy));
    close(fd);
    if (written != (ssize_t)sizeof(dummy)) {
        unlink(yuv_path);
        fail_msg("write to %s failed", yuv_path);
    }

    struct dvledtx_context app;
    memset(&app, 0, sizeof(app));
    app.fmt = AV_PIX_FMT_YUV422P10LE;
    app.width = 4; app.height = 4;

    struct st20p_tx_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.app = &app;

    int ret = load_video_source(&ctx, yuv_path);
    unlink(yuv_path);
    bool has_buffer = ctx.source_buffer != NULL;
    size_t size = ctx.source_size;
    free(ctx.source_buffer);
    assert_int_equal(ret, 0);
    assert_true(has_buffer);
    assert_true(size > 0);
    assert_false(ctx.use_ffmpeg);
    assert_true(ctx.loop_playback);
}

/* ==========================================================================
 * close_ffmpeg_source — null-guard and use_ffmpeg==false
 * ========================================================================== */

static void test_close_ffmpeg_source_noop_when_not_use_ffmpeg(void **state)
{
    (void)state;
    struct st20p_tx_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.use_ffmpeg = false;
    /* Must not crash even though all pointers are NULL */
    close_ffmpeg_source(&ctx);
}

/* ==========================================================================
 * close_shared_ffmpeg — null-guard safety
 * ========================================================================== */

static void test_close_shared_ffmpeg_all_null_no_crash(void **state)
{
    (void)state;
    struct shared_decode_ctx dec;
    memset(&dec, 0, sizeof(dec));
    /* All pointers NULL — must not crash */
    close_shared_ffmpeg(&dec);
}

/* ==========================================================================
 * close_shared_ffmpeg — with manually-allocated resources
 * ========================================================================== */

static void test_close_shared_ffmpeg_with_allocated_resources(void **state)
{
    (void)state;
    struct shared_decode_ctx dec;
    memset(&dec, 0, sizeof(dec));

    dec.av_frame  = av_frame_alloc();
    dec.av_packet = av_packet_alloc();

    /* yuv_frame needs av_image_alloc for data[0] so close_shared_ffmpeg
     * calls av_freep(&yuv_frame->data[0]) correctly */
    dec.yuv_frame = av_frame_alloc();
    dec.yuv_frame->format = AV_PIX_FMT_YUV422P10LE;
    dec.yuv_frame->width  = 16;
    dec.yuv_frame->height = 16;
    av_image_alloc(dec.yuv_frame->data, dec.yuv_frame->linesize,
                   16, 16, AV_PIX_FMT_YUV422P10LE, 32);

    dec.sws_ctx = sws_getContext(16, 16, AV_PIX_FMT_YUV420P,
                                 16, 16, AV_PIX_FMT_YUV422P10LE,
                                 SWS_FAST_BILINEAR, NULL, NULL, NULL);
    assert_non_null(dec.sws_ctx);

    /* Must free all resources without crashing */
    close_shared_ffmpeg(&dec);

    assert_null(dec.av_frame);
    assert_null(dec.yuv_frame);
    assert_null(dec.av_packet);
    assert_null(dec.sws_ctx);
}

/* ==========================================================================
 * ffmpeg_resolve_sws_threads
 * ========================================================================== */

static void test_resolve_sws_threads_auto_within_bounds(void **state)
{
    (void)state;
    /* The result must be usable as a libswscale thread count regardless of
     * the host CPU count. */
    int t = ffmpeg_resolve_sws_threads();
    assert_true(t >= 1);
    assert_true(t <= 8);
}

static void test_resolve_sws_threads_auto_is_deterministic(void **state)
{
    (void)state;
    assert_int_equal(ffmpeg_resolve_sws_threads(),
                     ffmpeg_resolve_sws_threads());
}

/* ==========================================================================
 * close_shared_ffmpeg — reference-counted yuv_frame (av_frame_get_buffer)
 * ========================================================================== */

/* The threaded conversion path requires yuv_frame to own an AVBuffer.
 * close_ffmpeg_decoder must then let av_frame_free() release the storage
 * instead of calling av_freep(&data[0]) on it, which would double-free. */
static void test_close_shared_ffmpeg_with_refcounted_yuv_frame(void **state)
{
    (void)state;
    struct shared_decode_ctx dec;
    memset(&dec, 0, sizeof(dec));

    dec.av_frame  = av_frame_alloc();
    dec.av_packet = av_packet_alloc();

    dec.yuv_frame = av_frame_alloc();
    dec.yuv_frame->format = AV_PIX_FMT_YUV444P12LE;
    dec.yuv_frame->width  = 64;
    dec.yuv_frame->height = 32;
    assert_int_equal(av_frame_get_buffer(dec.yuv_frame, 32), 0);
    assert_non_null(dec.yuv_frame->buf[0]);

    /* Built the same way ffmpeg_decoder.c builds it, so the threaded
     * sub-contexts are exercised by the free path too. */
    dec.sws_ctx = sws_alloc_context();
    assert_non_null(dec.sws_ctx);
    av_opt_set_int(dec.sws_ctx, "srcw",       64,                     0);
    av_opt_set_int(dec.sws_ctx, "srch",       32,                     0);
    av_opt_set_int(dec.sws_ctx, "src_format", AV_PIX_FMT_YUV420P,     0);
    av_opt_set_int(dec.sws_ctx, "dstw",       64,                     0);
    av_opt_set_int(dec.sws_ctx, "dsth",       32,                     0);
    av_opt_set_int(dec.sws_ctx, "dst_format", AV_PIX_FMT_YUV444P12LE, 0);
    av_opt_set_int(dec.sws_ctx, "sws_flags",  SWS_FAST_BILINEAR,      0);
    av_opt_set_int(dec.sws_ctx, "threads",    4,                      0);
    assert_true(sws_init_context(dec.sws_ctx, NULL, NULL) >= 0);

    close_shared_ffmpeg(&dec);

    assert_null(dec.av_frame);
    assert_null(dec.yuv_frame);
    assert_null(dec.av_packet);
    assert_null(dec.sws_ctx);
}

/* ==========================================================================
 * close_ffmpeg_source — use_ffmpeg=true with allocated resources
 * ========================================================================== */
static void test_close_ffmpeg_source_with_allocated_resources(void **state)
{
    (void)state;
    struct st20p_tx_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));

    ctx.use_ffmpeg = true;
    ctx.av_frame   = av_frame_alloc();
    ctx.av_packet  = av_packet_alloc();

    ctx.yuv_frame = av_frame_alloc();
    ctx.yuv_frame->format = AV_PIX_FMT_YUV422P10LE;
    ctx.yuv_frame->width  = 16;
    ctx.yuv_frame->height = 16;
    av_image_alloc(ctx.yuv_frame->data, ctx.yuv_frame->linesize,
                   16, 16, AV_PIX_FMT_YUV422P10LE, 32);

    ctx.sws_ctx = sws_getContext(16, 16, AV_PIX_FMT_YUV420P,
                                 16, 16, AV_PIX_FMT_YUV422P10LE,
                                 SWS_FAST_BILINEAR, NULL, NULL, NULL);
    assert_non_null(ctx.sws_ctx);

    /* codec_ctx and fmt_ctx remain NULL — the if-guards skip them */
    close_ffmpeg_source(&ctx);

    assert_null(ctx.av_frame);
    assert_null(ctx.yuv_frame);
    assert_null(ctx.av_packet);
    assert_null(ctx.sws_ctx);
}

/* ==========================================================================
 * ffmpeg_decode_next_frame — null-guard (line 477 in ffmpeg_decoder.c)
 *
 * Calling with a zero-initialised ctx (no fmt_ctx / codec_ctx / etc.) must
 * return false without crashing.
 * ========================================================================== */

static void test_ffmpeg_decode_next_frame_null_ctx_returns_false(void **state)
{
    (void)state;

    struct dvledtx_context app;
    memset(&app, 0, sizeof(app));
    app.fmt    = AV_PIX_FMT_YUV422P10LE;
    app.width  = 64;
    app.height = 16;

    struct st20p_tx_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.app = &app;

    /* All FFmpeg context pointers are NULL — null-guard must return false */
    bool result = ffmpeg_decode_next_frame(&ctx);
    assert_false(result);
}

/* ==========================================================================
 * Live RTSP source
 *
 * Port 1 on loopback refuses connections, so these exercise the black start
 * frame, the reconnect loop and a bounded shutdown without a real server.
 * ========================================================================== */

static void init_rtsp_app(struct dvledtx_context *app)
{
    memset(app, 0, sizeof(*app));
    app->fmt               = AV_PIX_FMT_YUV422P10LE;
    app->width             = 64;
    app->height            = 16;
    app->fps               = 30;
    app->use_rtsp          = true;
    app->rtsp_tcp          = true;
    app->rtsp_timeout_ms   = 500;
    app->rtsp_reconnect_ms = 100;
    strncpy(app->tx_url, "rtsp://127.0.0.1:1/none", sizeof(app->tx_url) - 1);
}

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void test_live_source_unreachable_sends_black_and_stops_fast(void **state)
{
    (void)state;
    struct dvledtx_context app;
    init_rtsp_app(&app);

    AVFrame *frame = NULL;
    struct live_source *ls = live_source_start(&app, "test", &frame);
    assert_non_null(ls);
    assert_non_null(frame);
    assert_int_equal(frame->width, 64);
    assert_int_equal(frame->height, 16);
    assert_int_equal(frame->format, AV_PIX_FMT_YUV422P10LE);
    /* 10-bit limited-range black */
    assert_int_equal(((const uint16_t *)frame->data[0])[0], 64);

    AVFrame *before = frame;
    usleep(300 * 1000);  /* several failed reconnects */
    assert_false(live_source_take(ls, &frame));
    assert_ptr_equal(frame, before);

    int64_t t0 = mono_ms();
    live_source_stop(ls);
    assert_true(mono_ms() - t0 < 1000);
    av_frame_free(&frame);
}

static void test_load_video_source_rtsp_starts_live_source(void **state)
{
    (void)state;
    struct dvledtx_context app;
    init_rtsp_app(&app);

    struct st20p_tx_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.app = &app;

    assert_int_equal(load_video_source(&ctx, app.tx_url), 0);
    assert_non_null(ctx.live);
    assert_true(ctx.use_ffmpeg);
    assert_non_null(ctx.yuv_frame);
    assert_null(ctx.source_buffer);

    /* No stream yet: the same frame is handed back for re-sending. */
    AVFrame *before = ctx.yuv_frame;
    assert_true(ffmpeg_decode_next_frame(&ctx));
    assert_ptr_equal(ctx.yuv_frame, before);

    close_ffmpeg_source(&ctx);
    assert_null(ctx.live);
    assert_null(ctx.yuv_frame);
}

static void test_load_video_source_rtsp_url_ending_raw_is_not_raw_yuv(void **state)
{
    (void)state;
    struct dvledtx_context app;
    init_rtsp_app(&app);
    strncpy(app.tx_url, "rtsp://127.0.0.1:1/cam.raw", sizeof(app.tx_url) - 1);

    struct st20p_tx_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.app = &app;

    assert_int_equal(load_video_source(&ctx, app.tx_url), 0);
    assert_non_null(ctx.live);
    close_ffmpeg_source(&ctx);
}

static void test_shared_rtsp_open_close(void **state)
{
    (void)state;
    struct dvledtx_context app;
    init_rtsp_app(&app);

    struct shared_decode_ctx dec;
    memset(&dec, 0, sizeof(dec));
    dec.app = &app;

    assert_int_equal(open_shared_ffmpeg(&dec, app.tx_url), 0);
    assert_non_null(dec.live);
    assert_non_null(dec.yuv_frame);
    assert_null(dec.fmt_ctx);

    close_shared_ffmpeg(&dec);
    assert_null(dec.live);
    assert_null(dec.yuv_frame);
}

static void test_live_source_stops_on_global_exit(void **state)
{
    (void)state;
    struct dvledtx_context app;
    init_rtsp_app(&app);
    app.rtsp_reconnect_ms = 30000;  /* would sleep for 30 s without the exit check */

    AVFrame *frame = NULL;
    struct live_source *ls = live_source_start(&app, "test", &frame);
    assert_non_null(ls);
    usleep(200 * 1000);

    session_manager_request_exit();
    int64_t t0 = mono_ms();
    live_source_stop(ls);
    session_manager_reset_exit();
    assert_true(mono_ms() - t0 < 1000);
    av_frame_free(&frame);
}

/* ==========================================================================
 * main
 * ========================================================================== */

int main(void)
{
    const struct CMUnitTest tests[] = {
        /* --- is_raw_yuv --- */
        cmocka_unit_test(test_is_raw_yuv_dot_yuv_lowercase),
        cmocka_unit_test(test_is_raw_yuv_dot_raw_lowercase),
        cmocka_unit_test(test_is_raw_yuv_dot_yuv_uppercase),
        cmocka_unit_test(test_is_raw_yuv_dot_raw_uppercase),
        cmocka_unit_test(test_is_raw_yuv_dot_yuv_mixed_case),
        cmocka_unit_test(test_is_raw_yuv_full_path_yuv),
        cmocka_unit_test(test_is_raw_yuv_full_path_raw),
        cmocka_unit_test(test_is_raw_yuv_mp4_returns_false),
        cmocka_unit_test(test_is_raw_yuv_h264_returns_false),
        cmocka_unit_test(test_is_raw_yuv_mkv_returns_false),
        cmocka_unit_test(test_is_raw_yuv_no_extension_returns_false),
        cmocka_unit_test(test_is_raw_yuv_empty_string_returns_false),
        cmocka_unit_test(test_is_raw_yuv_yuv_not_at_end_returns_false),
        cmocka_unit_test(test_is_raw_yuv_dot_only_returns_false),
        cmocka_unit_test(test_is_raw_yuv_just_extension_yuv),

        /* --- load_video_source --- */
        cmocka_unit_test(test_load_video_source_empty_url_is_noop),
        cmocka_unit_test(test_load_video_source_null_url_is_noop),
        cmocka_unit_test(test_load_video_source_nonexistent_yuv_returns_minus1),
        cmocka_unit_test(test_load_video_source_nonexistent_raw_returns_minus1),
        cmocka_unit_test(test_load_video_source_nonexistent_mp4_returns_minus1),
        cmocka_unit_test(test_load_video_source_real_yuv_file_populates_buffer),

        /* --- close_ffmpeg_source --- */
        cmocka_unit_test(test_close_ffmpeg_source_noop_when_not_use_ffmpeg),
        cmocka_unit_test(test_close_ffmpeg_source_with_allocated_resources),

        /* --- close_shared_ffmpeg --- */
        cmocka_unit_test(test_close_shared_ffmpeg_all_null_no_crash),
        cmocka_unit_test(test_close_shared_ffmpeg_with_allocated_resources),
        cmocka_unit_test(test_close_shared_ffmpeg_with_refcounted_yuv_frame),
        cmocka_unit_test(test_resolve_sws_threads_auto_within_bounds),
        cmocka_unit_test(test_resolve_sws_threads_auto_is_deterministic),

        /* --- ffmpeg_decode_next_frame --- */
        cmocka_unit_test(test_ffmpeg_decode_next_frame_null_ctx_returns_false),

        /* --- live RTSP source --- */
        cmocka_unit_test(test_live_source_unreachable_sends_black_and_stops_fast),
        cmocka_unit_test(test_load_video_source_rtsp_starts_live_source),
        cmocka_unit_test(test_load_video_source_rtsp_url_ending_raw_is_not_raw_yuv),
        cmocka_unit_test(test_shared_rtsp_open_close),
        cmocka_unit_test(test_live_source_stops_on_global_exit),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
