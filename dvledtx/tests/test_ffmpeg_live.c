/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright 2026 Intel Corporation
 *
 * Unit tests for the live RTSP source in src/ffmpeg/ffmpeg_decoder.c.
 *
 * ffmpeg_decoder.c is included directly so the static live_* helpers can be
 * tested without widening the module's API (same approach as test_main.c).
 *
 * Covered
 * -------
 *   live_pct_encode / live_build_url   credential encoding and env override
 *   live_next_backoff_ms               reconnect backoff and cap
 *   live_should_log_failure            log throttling while a camera is down
 *   live_interrupt_cb / live_sleep_ms  shutdown and read-deadline aborts
 *   live_alloc_black_frame             black start frame per pixel format
 *   live_publish_frame / live_read_once / live_source_take
 *                                      newest-frame hand-off, EOF and stall
 *                                      detection (driven by a generated file)
 *   open_ffmpeg_decoder (live params)  forced demuxer missing
 *   live_open_input                    refused and unresponsive servers
 *   live_source_start / stop           shutdown while blocked on the network
 *
 * Opt-in integration: set DVLED_TEST_RTSP_URL to a live rtsp:// stream to
 * check that real frames arrive; the test self-skips otherwise.
 */

#define _GNU_SOURCE
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/socket.h>

static _Atomic bool g_test_exit = false;
bool session_manager_should_exit(void) { return g_test_exit; }
void session_manager_request_exit(void) { g_test_exit = true; }
void session_manager_reset_exit(void) { g_test_exit = false; }

#include "../src/ffmpeg/ffmpeg_decoder.c"

#define TEST_W 16
#define TEST_H 16

/* =========================================================================
 * Fixtures
 * ========================================================================= */

static char g_video_path[64] = "/tmp/dvledtx_test_liveXXXXXX";

/* Tiny MPEG-2 clip (mpeg container) whose frames the live path decodes. */
static int generate_test_video(int nframes) {
  mode_t old_mask = umask(077);
  int fd = mkstemp(g_video_path);
  umask(old_mask);
  if (fd < 0) return -1;
  close(fd);

  int ret = -1;
  const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
  AVCodecContext* enc = codec ? avcodec_alloc_context3(codec) : NULL;
  AVFormatContext* fmt = NULL;
  AVFrame* frame = av_frame_alloc();
  AVPacket* pkt = av_packet_alloc();
  if (enc == NULL || frame == NULL || pkt == NULL) goto out;

  enc->width = TEST_W;
  enc->height = TEST_H;
  enc->time_base = (AVRational){1, 25};
  enc->framerate = (AVRational){25, 1};
  enc->pix_fmt = AV_PIX_FMT_YUV420P;
  enc->max_b_frames = 0;
  if (avcodec_open2(enc, codec, NULL) < 0) goto out;
  if (avformat_alloc_output_context2(&fmt, NULL, "mpeg", g_video_path) < 0) goto out;
  AVStream* st = avformat_new_stream(fmt, codec);
  if (st == NULL) goto out;
  avcodec_parameters_from_context(st->codecpar, enc);
  st->time_base = enc->time_base;
  if (avio_open(&fmt->pb, g_video_path, AVIO_FLAG_WRITE) < 0) goto out;
  if (avformat_write_header(fmt, NULL) < 0) goto out;

  frame->format = AV_PIX_FMT_YUV420P;
  frame->width = TEST_W;
  frame->height = TEST_H;
  if (av_frame_get_buffer(frame, 32) < 0) goto out;
  for (int i = 0; i <= nframes; i++) {
    if (i < nframes) {
      av_frame_make_writable(frame);
      memset(frame->data[0], 40 + i * 20, (size_t)frame->linesize[0] * TEST_H);
      memset(frame->data[1], 128, (size_t)frame->linesize[1] * (TEST_H / 2));
      memset(frame->data[2], 128, (size_t)frame->linesize[2] * (TEST_H / 2));
      frame->pts = i;
    }
    avcodec_send_frame(enc, i < nframes ? frame : NULL);
    while (avcodec_receive_packet(enc, pkt) == 0) {
      pkt->stream_index = st->index;
      av_interleaved_write_frame(fmt, pkt);
    }
  }
  av_write_trailer(fmt);
  ret = 0;

out:
  if (fmt != NULL) {
    if (fmt->pb != NULL) avio_closep(&fmt->pb);
    avformat_free_context(fmt);
  }
  av_packet_free(&pkt);
  av_frame_free(&frame);
  avcodec_free_context(&enc);
  return ret;
}

static int group_setup(void** state) {
  (void)state;
  logger_init_default();
  return generate_test_video(8);
}

static int group_teardown(void** state) {
  (void)state;
  unlink(g_video_path);
  logger_cleanup();
  return 0;
}

static int env_teardown(void** state) {
  (void)state;
  unsetenv(LIVE_ENV_USERNAME);
  unsetenv(LIVE_ENV_PASSWORD);
  session_manager_reset_exit();
  return 0;
}

static void init_app(struct dvledtx_context* app, enum AVPixelFormat fmt) {
  memset(app, 0, sizeof(*app));
  app->fmt = fmt;
  app->width = TEST_W;
  app->height = TEST_H;
  app->fps = 30;
  app->use_rtsp = true;
  app->rtsp_tcp = true;
  app->rtsp_timeout_ms = 500;
  app->rtsp_reconnect_ms = 100;
  snprintf(app->tx_url, sizeof(app->tx_url), "rtsp://127.0.0.1:1/none");
}

/* A live_source with no capture thread, for driving the internals directly. */
static struct live_source* new_bare_source(const struct dvledtx_context* app) {
  struct live_source* ls = calloc(1, sizeof(*ls));
  assert_non_null(ls);
  assert_int_equal(pthread_mutex_init(&ls->lock, NULL), 0);
  ls->app = app;
  ls->video_stream_idx = -1;
  ls->hw_pix_fmt = AV_PIX_FMT_NONE;
  snprintf(ls->log_prefix, sizeof(ls->log_prefix), "test");
  ls->ready = live_alloc_black_frame(app);
  assert_non_null(ls->ready);
  return ls;
}

/* Open the generated clip through the same decoder path the RTSP input uses. */
static void open_test_clip(struct live_source* ls) {
  const struct dvledtx_context* app = ls->app;
  assert_int_equal(open_ffmpeg_decoder(
      g_video_path, ls->log_prefix, false, NULL, 0, 0, 0,
      app->fmt, (int)app->width, (int)app->height, false, NULL,
      &ls->fmt_ctx, &ls->codec_ctx, &ls->sws_ctx, &ls->av_frame, &ls->back,
      &ls->av_packet, &ls->hw_device_ctx, &ls->hw_pix_fmt, &ls->sw_frame,
      &ls->video_stream_idx), 0);
  ls->last_frame_us = av_gettime_relative();
}

static void free_bare_source(struct live_source* ls) {
  live_close_input(ls);
  av_frame_free(&ls->ready);
  pthread_mutex_destroy(&ls->lock);
  free(ls->url);
  free(ls);
}

static int64_t mono_ms(void) {
  return av_gettime_relative() / 1000;
}

/* TCP listener that completes the handshake but never answers RTSP. */
static int open_silent_listener(int* port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  assert_true(fd >= 0);
  struct sockaddr_in addr = { .sin_family = AF_INET,
                              .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
  assert_int_equal(bind(fd, (struct sockaddr*)&addr, sizeof(addr)), 0);
  assert_int_equal(listen(fd, 4), 0);
  socklen_t len = sizeof(addr);
  assert_int_equal(getsockname(fd, (struct sockaddr*)&addr, &len), 0);
  *port = ntohs(addr.sin_port);
  return fd;
}

/* =========================================================================
 * Credential encoding
 * ========================================================================= */

static void test_pct_encode_keeps_unreserved(void** state) {
  (void)state;
  char out[64];
  live_pct_encode("AZaz09-._~", out);
  assert_string_equal(out, "AZaz09-._~");
}

static void test_pct_encode_escapes_everything_else(void** state) {
  (void)state;
  char out[128];
  live_pct_encode("p@ss:w/rd#%$ ?", out);
  assert_string_equal(out, "p%40ss%3Aw%2Frd%23%25%24%20%3F");
  live_pct_encode("\xc3\xa9", out);
  assert_string_equal(out, "%C3%A9");
  live_pct_encode("", out);
  assert_string_equal(out, "");
}

static void test_build_url_without_env_is_unchanged(void** state) {
  (void)state;
  char* url = live_build_url("rtsp://cam:secret@10.0.0.5/live", "test");
  assert_string_equal(url, "rtsp://cam:secret@10.0.0.5/live");
  free(url);
}

static void test_build_url_empty_env_is_ignored(void** state) {
  (void)state;
  setenv(LIVE_ENV_USERNAME, "", 1);
  setenv(LIVE_ENV_PASSWORD, "", 1);
  char* url = live_build_url("rtsp://10.0.0.5/live", "test");
  assert_string_equal(url, "rtsp://10.0.0.5/live");
  free(url);
}

static void test_build_url_inserts_encoded_env_credentials(void** state) {
  (void)state;
  setenv(LIVE_ENV_USERNAME, "admin", 1);
  setenv(LIVE_ENV_PASSWORD, "p@ss:w/rd", 1);
  char* url = live_build_url("rtsp://10.0.0.5:554/live?ch=1", "test");
  assert_string_equal(url, "rtsp://admin:p%40ss%3Aw%2Frd@10.0.0.5:554/live?ch=1");

  char shown[128];
  url_redact(url, shown, sizeof(shown));
  assert_string_equal(shown, "rtsp://***@10.0.0.5:554/live?ch=1");
  free(url);
}

static void test_build_url_env_overrides_url_credentials(void** state) {
  (void)state;
  setenv(LIVE_ENV_USERNAME, "new", 1);
  setenv(LIVE_ENV_PASSWORD, "pw", 1);
  char* url = live_build_url("rtsp://old:old@cam.local/stream", "test");
  assert_string_equal(url, "rtsp://new:pw@cam.local/stream");
  free(url);
}

static void test_build_url_username_only(void** state) {
  (void)state;
  setenv(LIVE_ENV_USERNAME, "viewer", 1);
  char* url = live_build_url("rtsp://cam.local/stream", "test");
  assert_string_equal(url, "rtsp://viewer@cam.local/stream");
  free(url);
}

/* =========================================================================
 * Reconnect policy
 * ========================================================================= */

static void test_backoff_doubles_up_to_10s(void** state) {
  (void)state;
  const int expected[] = { 1000, 2000, 4000, 8000, 10000, 10000 };
  int backoff = 500;
  for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
    backoff = live_next_backoff_ms(backoff, 500);
    assert_int_equal(backoff, expected[i]);
  }
}

static void test_backoff_never_below_configured_delay(void** state) {
  (void)state;
  assert_int_equal(live_next_backoff_ms(6000, 6000), LIVE_MAX_BACKOFF_MS);
  assert_int_equal(live_next_backoff_ms(RTSP_MAX_RECONNECT_MS, RTSP_MAX_RECONNECT_MS),
                   RTSP_MAX_RECONNECT_MS);
  assert_int_equal(live_next_backoff_ms(RTSP_MIN_RECONNECT_MS, RTSP_MIN_RECONNECT_MS),
                   2 * RTSP_MIN_RECONNECT_MS);
}

static void test_failure_logging_is_throttled(void** state) {
  (void)state;
  for (int fails = 1; fails <= 3; fails++) assert_true(live_should_log_failure(fails));
  for (int fails = 4; fails < LIVE_LOG_EVERY_N_FAILS; fails++)
    assert_false(live_should_log_failure(fails));
  assert_true(live_should_log_failure(LIVE_LOG_EVERY_N_FAILS));
  assert_false(live_should_log_failure(LIVE_LOG_EVERY_N_FAILS + 1));
  assert_true(live_should_log_failure(2 * LIVE_LOG_EVERY_N_FAILS));
}

/* =========================================================================
 * Interrupt callback and interruptible sleep
 * ========================================================================= */

static void test_interrupt_cb_deadline_stop_and_exit(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  struct live_source* ls = new_bare_source(&app);

  ls->io_deadline_us = av_gettime_relative() + 10 * 1000 * 1000;
  assert_int_equal(live_interrupt_cb(ls), 0);

  ls->io_deadline_us = av_gettime_relative() - 1;
  assert_int_equal(live_interrupt_cb(ls), 1);

  ls->io_deadline_us = av_gettime_relative() + 10 * 1000 * 1000;
  session_manager_request_exit();
  assert_int_equal(live_interrupt_cb(ls), 1);
  session_manager_reset_exit();

  atomic_store(&ls->stop, true);
  assert_int_equal(live_interrupt_cb(ls), 1);
  free_bare_source(ls);
}

static void test_sleep_returns_early_when_stopped(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  struct live_source* ls = new_bare_source(&app);

  int64_t t0 = mono_ms();
  live_sleep_ms(ls, 150);
  assert_true(mono_ms() - t0 >= 140);

  atomic_store(&ls->stop, true);
  t0 = mono_ms();
  live_sleep_ms(ls, 30000);
  assert_true(mono_ms() - t0 < 200);
  free_bare_source(ls);
}

/* =========================================================================
 * Black start frame
 * ========================================================================= */

static void assert_plane_u16(const AVFrame* f, int plane, int w, int h, uint16_t value) {
  for (int y = 0; y < h; y++) {
    const uint16_t* row = (const uint16_t*)(f->data[plane] + (size_t)y * f->linesize[plane]);
    for (int x = 0; x < w; x++) assert_int_equal(row[x], value);
  }
}

static void test_black_frame_yuv422p10le_is_limited_range_black(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  AVFrame* f = live_alloc_black_frame(&app);
  assert_non_null(f);
  assert_non_null(f->buf[0]);
  assert_plane_u16(f, 0, TEST_W, TEST_H, 64);
  assert_plane_u16(f, 1, TEST_W / 2, TEST_H, 512);
  assert_plane_u16(f, 2, TEST_W / 2, TEST_H, 512);
  av_frame_free(&f);
}

static void test_black_frame_yuv444p12le_is_limited_range_black(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV444P12LE);
  AVFrame* f = live_alloc_black_frame(&app);
  assert_non_null(f);
  assert_plane_u16(f, 0, TEST_W, TEST_H, 256);
  assert_plane_u16(f, 1, TEST_W, TEST_H, 2048);
  av_frame_free(&f);
}

static void test_black_frame_gbrp12le_is_zero(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_GBRP12LE);
  AVFrame* f = live_alloc_black_frame(&app);
  assert_non_null(f);
  for (int p = 0; p < 3; p++) assert_plane_u16(f, p, TEST_W, TEST_H, 0);
  av_frame_free(&f);
}

static void test_black_frame_uses_scaled_size(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  app.scale_width = 32;
  app.scale_height = 8;
  AVFrame* f = live_alloc_black_frame(&app);
  assert_non_null(f);
  assert_int_equal(f->width, 32);
  assert_int_equal(f->height, 8);
  assert_int_equal(f->format, AV_PIX_FMT_YUV422P10LE);
  av_frame_free(&f);
}

/* =========================================================================
 * Newest-frame hand-off
 * ========================================================================= */

static void test_take_without_new_frame_repeats(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  struct live_source* ls = new_bare_source(&app);
  AVFrame* front = live_alloc_black_frame(&app);
  AVFrame* before = front;
  AVFrame* ready = ls->ready;

  assert_false(live_source_take(ls, &front));
  assert_false(live_source_take(ls, &front));
  assert_ptr_equal(front, before);
  assert_ptr_equal(ls->ready, ready);
  assert_int_equal(ls->repeated, 2);
  assert_int_equal(ls->taken, 0);

  av_frame_free(&front);
  free_bare_source(ls);
}

static void test_take_swaps_in_fresh_frame_once(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  struct live_source* ls = new_bare_source(&app);
  AVFrame* front = live_alloc_black_frame(&app);
  AVFrame* old_front = front;
  AVFrame* published = ls->ready;
  ls->fresh = true;

  assert_true(live_source_take(ls, &front));
  assert_ptr_equal(front, published);
  assert_ptr_equal(ls->ready, old_front);  /* old buffer recycled, not freed */
  assert_false(ls->fresh);
  assert_false(live_source_take(ls, &front));
  assert_int_equal(ls->taken, 1);
  assert_int_equal(ls->repeated, 1);

  av_frame_free(&front);
  free_bare_source(ls);
}

static void test_read_publishes_decoded_frames(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  struct live_source* ls = new_bare_source(&app);
  open_test_clip(ls);

  for (int i = 0; i < 100 && ls->published == 0; i++)
    assert_int_equal(live_read_once(ls, 1000 * 1000), 0);
  assert_true(ls->published >= 1);
  assert_true(ls->fresh);
  assert_int_equal(ls->ready->width, TEST_W);
  assert_int_equal(ls->ready->height, TEST_H);
  assert_int_equal(ls->ready->format, AV_PIX_FMT_YUV422P10LE);
  /* Decoded content, not the black start frame. */
  assert_int_not_equal(((const uint16_t*)ls->ready->data[0])[0], 64);

  AVFrame* front = live_alloc_black_frame(&app);
  AVFrame* published = ls->ready;
  assert_true(live_source_take(ls, &front));
  assert_ptr_equal(front, published);

  av_frame_free(&front);
  free_bare_source(ls);
}

static void test_unconsumed_frames_are_superseded(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  struct live_source* ls = new_bare_source(&app);
  open_test_clip(ls);

  for (int i = 0; i < 100 && ls->published < 3; i++)
    if (live_read_once(ls, 1000 * 1000) < 0) break;
  assert_true(ls->published >= 3);
  assert_int_equal(ls->overwritten, ls->published - 1);
  free_bare_source(ls);
}

static void test_read_reports_loss_at_end_of_stream(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  struct live_source* ls = new_bare_source(&app);
  open_test_clip(ls);

  int ret = 0;
  for (int i = 0; i < 200 && ret == 0; i++) ret = live_read_once(ls, 1000 * 1000);
  assert_int_equal(ret, -1);
  free_bare_source(ls);
}

static void test_read_detects_stream_without_video(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  struct live_source* ls = new_bare_source(&app);
  open_test_clip(ls);

  /* Every packet now counts as non-video and the last picture is stale. */
  ls->video_stream_idx = 99;
  ls->last_frame_us = av_gettime_relative() - 2 * 1000 * 1000;
  assert_int_equal(live_read_once(ls, 1000 * 1000), -1);
  assert_int_equal(ls->published, 0);
  free_bare_source(ls);
}

/* =========================================================================
 * Opening the network input
 * ========================================================================= */

static void test_open_with_unknown_demuxer_fails_cleanly(void** state) {
  (void)state;
  AVFormatContext* fmt_ctx = avformat_alloc_context();
  AVCodecContext* codec_ctx = NULL;
  struct SwsContext* sws_ctx = NULL;
  AVFrame* av_frame = NULL;
  AVFrame* yuv_frame = NULL;
  AVPacket* pkt = NULL;
  AVBufferRef* hw = NULL;
  enum AVPixelFormat hw_fmt = AV_PIX_FMT_NONE;
  AVFrame* sw_frame = NULL;
  int idx = -1;
  AVDictionary* opts = NULL;
  struct live_open_params params = { .format = "dvled_no_such_demuxer", .options = &opts };

  assert_int_equal(open_ffmpeg_decoder(
      "rtsp://127.0.0.1:1/none", "test", false, NULL, 0, 0, 0,
      AV_PIX_FMT_YUV422P10LE, TEST_W, TEST_H, false, &params,
      &fmt_ctx, &codec_ctx, &sws_ctx, &av_frame, &yuv_frame, &pkt,
      &hw, &hw_fmt, &sw_frame, &idx), -1);
  assert_null(fmt_ctx);
  assert_null(codec_ctx);
  assert_null(yuv_frame);
  av_dict_free(&opts);
}

static void test_open_refused_reports_reason(void** state) {
  (void)state;
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  struct live_source* ls = new_bare_source(&app);
  ls->url = strdup(app.tx_url);

  char err[128] = "";
  assert_int_equal(live_open_input(ls, err, sizeof(err)), -1);
  assert_null(ls->fmt_ctx);
  assert_non_null(strcasestr(err, "refused"));
  free_bare_source(ls);
}

static void test_open_unresponsive_server_times_out(void** state) {
  (void)state;
  int port = 0;
  int fd = open_silent_listener(&port);
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  snprintf(app.tx_url, sizeof(app.tx_url), "rtsp://127.0.0.1:%d/live", port);
  struct live_source* ls = new_bare_source(&app);
  ls->url = strdup(app.tx_url);

  char err[128] = "";
  int64_t t0 = mono_ms();
  assert_int_equal(live_open_input(ls, err, sizeof(err)), -1);
  int64_t elapsed = mono_ms() - t0;
  assert_true(elapsed >= app.rtsp_timeout_ms / 2);
  assert_true(elapsed < app.rtsp_timeout_ms + LIVE_ANALYZE_DURATION_US / 1000 + 1000);
  assert_null(ls->fmt_ctx);
  assert_true(err[0] != '\0');

  free_bare_source(ls);
  close(fd);
}

static void test_stop_interrupts_blocked_connect(void** state) {
  (void)state;
  int port = 0;
  int fd = open_silent_listener(&port);
  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  app.rtsp_timeout_ms = RTSP_MAX_TIMEOUT_MS;  /* only the stop flag can end the wait */
  snprintf(app.tx_url, sizeof(app.tx_url), "rtsp://127.0.0.1:%d/live", port);

  AVFrame* frame = NULL;
  struct live_source* ls = live_source_start(&app, "test", &frame);
  assert_non_null(ls);
  usleep(300 * 1000);

  int64_t t0 = mono_ms();
  live_source_stop(ls);
  assert_true(mono_ms() - t0 < 1000);

  av_frame_free(&frame);
  close(fd);
}

/* =========================================================================
 * Opt-in: real RTSP stream (DVLED_TEST_RTSP_URL)
 * ========================================================================= */

static void test_live_stream_delivers_frames(void** state) {
  (void)state;
  const char* url = getenv("DVLED_TEST_RTSP_URL");
  if (url == NULL || url[0] == '\0') skip();

  struct dvledtx_context app;
  init_app(&app, AV_PIX_FMT_YUV422P10LE);
  app.width = 1920;
  app.height = 1080;
  app.rtsp_timeout_ms = 5000;
  snprintf(app.tx_url, sizeof(app.tx_url), "%s", url);

  AVFrame* frame = NULL;
  struct live_source* ls = live_source_start(&app, "test", &frame);
  assert_non_null(ls);

  int fresh = 0;
  for (int i = 0; i < 300 && fresh < 10; i++) {
    if (live_source_take(ls, &frame)) fresh++;
    usleep(33 * 1000);
  }
  live_source_stop(ls);
  assert_true(fresh >= 10);
  assert_int_equal(frame->width, 1920);
  assert_int_equal(frame->height, 1080);
  av_frame_free(&frame);
}

int main(void) {
  const struct CMUnitTest tests[] = {
    cmocka_unit_test_teardown(test_pct_encode_keeps_unreserved, env_teardown),
    cmocka_unit_test_teardown(test_pct_encode_escapes_everything_else, env_teardown),
    cmocka_unit_test_teardown(test_build_url_without_env_is_unchanged, env_teardown),
    cmocka_unit_test_teardown(test_build_url_empty_env_is_ignored, env_teardown),
    cmocka_unit_test_teardown(test_build_url_inserts_encoded_env_credentials, env_teardown),
    cmocka_unit_test_teardown(test_build_url_env_overrides_url_credentials, env_teardown),
    cmocka_unit_test_teardown(test_build_url_username_only, env_teardown),

    cmocka_unit_test(test_backoff_doubles_up_to_10s),
    cmocka_unit_test(test_backoff_never_below_configured_delay),
    cmocka_unit_test(test_failure_logging_is_throttled),

    cmocka_unit_test_teardown(test_interrupt_cb_deadline_stop_and_exit, env_teardown),
    cmocka_unit_test(test_sleep_returns_early_when_stopped),

    cmocka_unit_test(test_black_frame_yuv422p10le_is_limited_range_black),
    cmocka_unit_test(test_black_frame_yuv444p12le_is_limited_range_black),
    cmocka_unit_test(test_black_frame_gbrp12le_is_zero),
    cmocka_unit_test(test_black_frame_uses_scaled_size),

    cmocka_unit_test(test_take_without_new_frame_repeats),
    cmocka_unit_test(test_take_swaps_in_fresh_frame_once),
    cmocka_unit_test(test_read_publishes_decoded_frames),
    cmocka_unit_test(test_unconsumed_frames_are_superseded),
    cmocka_unit_test(test_read_reports_loss_at_end_of_stream),
    cmocka_unit_test(test_read_detects_stream_without_video),

    cmocka_unit_test(test_open_with_unknown_demuxer_fails_cleanly),
    cmocka_unit_test(test_open_refused_reports_reason),
    cmocka_unit_test(test_open_unresponsive_server_times_out),
    cmocka_unit_test(test_stop_interrupts_blocked_connect),

    cmocka_unit_test(test_live_stream_delivers_frames),
  };
  return cmocka_run_group_tests(tests, group_setup, group_teardown);
}
