// vpcap: webOS capture + hardware H.264 encode helper for Vibepollo.
//
// Captures the TV picture with libvtcapture (same API as hyperion-webos /
// PicCap use), encodes it with LG's BSP hardware encoder (GStreamer element
// "lxvideoenc") and writes framed Annex-B access units to stdout.
//
// stdout framing (little endian):  "VPCF" u32 size, u32 flags (bit0 = IDR),
//                                  u64 capture_time_us (CLOCK_MONOTONIC), payload
// stdin commands (one per line):    "I" force IDR, "Q" quit
//
// Built against the TV's own glibc/gstreamer (32-bit ARM EABI, soft-float).
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOG(...) do { fprintf(stderr, "[vpcap] " __VA_ARGS__); fputc('\n', stderr); } while (0)

// ---- libvtcapture (C API exported by /usr/lib/libvtcapture.so.1) ----
typedef struct { int16_t x, y; } VT_LOC;
typedef struct { int16_t w, h; } VT_RES;
typedef struct { int16_t a, b, c, d; } VT_REG;
typedef struct { int32_t dump; VT_LOC loc; VT_RES reg; int32_t buf_cnt; int32_t frm; } VT_PROPS;
typedef struct { int32_t stride; VT_REG plane; VT_REG active; } VT_PLANE;
typedef struct { char *a0, *a1; int32_t s0, s1; } VT_BUF;

static void *(*vt_create)(void);
static int (*vt_init)(void *, const char *, char *);
static int (*vt_pre)(void *, char *, VT_PROPS *);
static int (*vt_plane)(void *, char *, VT_PLANE *);
static int (*vt_proc)(void *, char *);
static int (*vt_cur)(void *, VT_BUF *);
static int (*vt_stop)(void *, char *);
static int (*vt_post)(void *, char *);
static int (*vt_fin)(void *, char *);
static int (*vt_rel)(void *);

static int load_vt(void) {
  void *L = dlopen("libvtcapture.so.1", RTLD_NOW);
  if (!L) { LOG("dlopen libvtcapture: %s", dlerror()); return -1; }
#define S(v, n) do { *(void **)&v = dlsym(L, n); if (!v) { LOG("missing %s", n); return -1; } } while (0)
  S(vt_create, "vtCapture_create"); S(vt_init, "vtCapture_init"); S(vt_pre, "vtCapture_preprocess");
  S(vt_plane, "vtCapture_planeInfo"); S(vt_proc, "vtCapture_process"); S(vt_cur, "vtCapture_currentCaptureBuffInfo");
  S(vt_stop, "vtCapture_stop"); S(vt_post, "vtCapture_postprocess"); S(vt_fin, "vtCapture_finalize");
  S(vt_rel, "vtCapture_release");
  return 0;
}

// libvtcapture throws a C++ exception (-> abort + crash report) when the process
// may not register on the luna bus. Check that first and fail cleanly instead.
typedef struct { int error_code; char *message; const char *file; int line; const char *func; void *pad; unsigned long magic; } LSErr;
static int ls2_precheck(void) {
  void *L = dlopen("libluna-service2.so.3", RTLD_NOW);
  if (!L) return 0;  // cannot check; let vtcapture try
  int (*err_init)(LSErr *) = dlsym(L, "LSErrorInit");
  void (*err_free)(LSErr *) = dlsym(L, "LSErrorFree");
  int (*reg)(const char *, void **, LSErr *) = dlsym(L, "LSRegister");
  int (*unreg)(void *, LSErr *) = dlsym(L, "LSUnregister");
  if (!err_init || !reg || !unreg) return 0;
  char name[96];
  snprintf(name, sizeof name, "com.webos.service.capture.client.vpcap%d", (int)getpid());
  LSErr e; err_init(&e);
  void *h = NULL;
  if (!reg(name, &h, &e)) {
    LOG("luna bus registration refused (%s). The LS2 role/manifest for this binary is missing: run the vibepollo init script.", e.message ? e.message : "?");
    if (err_free) err_free(&e);
    return -1;
  }
  LSErr e2; err_init(&e2);
  unreg(h, &e2);
  return 0;
}

static uint64_t now_us(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000ull + t.tv_nsec / 1000;
}

// ---- options ----
static int opt_w = 1920, opt_h = 1080, opt_fps = 60, opt_dump = 2, opt_bench = 0;
static unsigned opt_bitrate = 20000000;
static double opt_seconds = 0;
static const char *opt_out = NULL;

static volatile sig_atomic_t g_quit = 0;
static volatile sig_atomic_t g_force_idr = 1;
static pthread_mutex_t g_out_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_out_fd = 1;
static GstElement *g_pipe, *g_src, *g_enc, *g_sink;

// stats
static unsigned st_in, st_out, st_idr;
static uint64_t st_lat_sum, st_lat_max, st_bytes;

#define TSQ 64
static uint64_t tsq[TSQ]; static unsigned tsq_w, tsq_r;
static pthread_mutex_t tsq_lock = PTHREAD_MUTEX_INITIALIZER;
static GstPadProbeReturn enc_in_probe(GstPad *pad, GstPadProbeInfo *info, gpointer ud) {
  (void)pad; (void)ud;
  GstBuffer *b = GST_PAD_PROBE_INFO_BUFFER(info);
  pthread_mutex_lock(&tsq_lock);
  if (tsq_w - tsq_r < TSQ) tsq[tsq_w++ % TSQ] = b && GST_BUFFER_PTS_IS_VALID(b) ? GST_BUFFER_PTS(b) / 1000 : now_us();
  pthread_mutex_unlock(&tsq_lock);
  return GST_PAD_PROBE_OK;
}
static uint64_t tsq_pop(void) {
  uint64_t v = 0;
  pthread_mutex_lock(&tsq_lock);
  if (tsq_r != tsq_w) v = tsq[tsq_r++ % TSQ];
  pthread_mutex_unlock(&tsq_lock);
  return v ? v : now_us();
}
// Returns 1 if the access unit holds an IDR slice (NAL type 5).
static int au_is_idr(const uint8_t *d, size_t n) {
  for (size_t i = 0; i + 3 < n; i++) {
    if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
      int t = d[i + 3] & 0x1f;
      if (t == 5) return 1;
      if (t == 1) return 0;
      i += 2;
    }
  }
  return 0;
}

static int write_all(int fd, const void *p, size_t n) {
  const uint8_t *b = p;
  while (n) {
    ssize_t r = write(fd, b, n);
    if (r < 0) { if (errno == EINTR) continue; return -1; }
    b += r; n -= r;
  }
  return 0;
}

static void *output_thread(void *arg) {
  (void)arg;
  while (!g_quit) {
    GstSample *s = gst_app_sink_try_pull_sample(GST_APP_SINK(g_sink), 100 * GST_MSECOND);
    if (!s) { if (gst_app_sink_is_eos(GST_APP_SINK(g_sink))) break; continue; }
    GstBuffer *b = gst_sample_get_buffer(s);
    GstMapInfo m;
    if (b && gst_buffer_map(b, &m, GST_MAP_READ)) {
      int key = au_is_idr(m.data, m.size);
      uint64_t cap = tsq_pop();  // capture time of the frame that entered the encoder
      uint64_t lat = now_us() - cap;
      st_out++; st_bytes += m.size; st_lat_sum += lat; if (lat > st_lat_max) st_lat_max = lat;
      if (key) { st_idr++; if (opt_bench) LOG("idr at frame %u", st_out); }
      if (!opt_bench) {
        uint8_t hdr[20];
        memcpy(hdr, "VPCF", 4);
        uint32_t sz = m.size, fl = key ? 1 : 0;
        memcpy(hdr + 4, &sz, 4); memcpy(hdr + 8, &fl, 4); memcpy(hdr + 12, &cap, 8);
        pthread_mutex_lock(&g_out_lock);
        int bad = write_all(g_out_fd, hdr, sizeof hdr) || write_all(g_out_fd, m.data, m.size);
        pthread_mutex_unlock(&g_out_lock);
        if (bad) { LOG("output closed"); g_quit = 1; }
      }
      gst_buffer_unmap(b, &m);
    }
    gst_sample_unref(s);
  }
  return NULL;
}

static void *control_thread(void *arg) {
  (void)arg;
  char line[256];
  while (!g_quit && fgets(line, sizeof line, stdin)) {
    if (line[0] == 'I') g_force_idr = 1;
    else if (line[0] == 'Q') g_quit = 1;
  }
  if (!opt_bench && !opt_seconds) g_quit = 1;  // parent went away
  return NULL;
}

static void request_idr(void) {
  // Upstream force-key-unit event sent into the encoder's src pad.
  GstPad *pad = gst_element_get_static_pad(g_enc, "src");
  GstEvent *ev = gst_video_event_new_upstream_force_key_unit(GST_CLOCK_TIME_NONE, TRUE, 0);
  gst_pad_send_event(pad, ev);
  gst_object_unref(pad);
  // Also attach a downstream one to the next input buffer path.
  gst_element_send_event(g_src, gst_video_event_new_downstream_force_key_unit(
      GST_CLOCK_TIME_NONE, GST_CLOCK_TIME_NONE, GST_CLOCK_TIME_NONE, TRUE, 0));
}

static int build_pipeline(int w, int h) {
  char desc[512];
  snprintf(desc, sizeof desc,
           "appsrc name=src is-live=true format=time do-timestamp=false block=false max-buffers=1 leaky-type=downstream "
           "caps=video/x-raw,format=NV12,width=%d,height=%d,framerate=%d/1 ! "
           "lxvideoenc name=enc target-bitrate=%u ! "
           "appsink name=sink sync=false max-buffers=8 drop=false emit-signals=false",
           w, h, opt_fps, opt_bitrate);
  GError *err = NULL;
  g_pipe = gst_parse_launch(desc, &err);
  if (!g_pipe) { LOG("pipeline: %s", err ? err->message : "?"); return -1; }
  g_src = gst_bin_get_by_name(GST_BIN(g_pipe), "src");
  g_enc = gst_bin_get_by_name(GST_BIN(g_pipe), "enc");
  g_sink = gst_bin_get_by_name(GST_BIN(g_pipe), "sink");
  GstPad *ep = gst_element_get_static_pad(g_enc, "sink");
  gst_pad_add_probe(ep, GST_PAD_PROBE_TYPE_BUFFER, enc_in_probe, NULL, NULL);
  gst_object_unref(ep);
  if (gst_element_set_state(g_pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) { LOG("PLAYING failed"); return -1; }
  return 0;
}

static void on_signal(int s) { (void)s; g_quit = 1; }

int main(int argc, char **argv) {
  static struct option lo[] = {
      {"width", 1, 0, 'w'}, {"height", 1, 0, 'h'}, {"fps", 1, 0, 'f'}, {"bitrate", 1, 0, 'b'},
      {"dump", 1, 0, 'd'}, {"bench", 0, 0, 'B'}, {"seconds", 1, 0, 's'}, {"out", 1, 0, 'o'}, {0, 0, 0, 0}};
  int c;
  while ((c = getopt_long(argc, argv, "w:h:f:b:d:Bs:o:", lo, NULL)) != -1) {
    switch (c) {
      case 'w': opt_w = atoi(optarg); break;
      case 'h': opt_h = atoi(optarg); break;
      case 'f': opt_fps = atoi(optarg); break;
      case 'b': opt_bitrate = (unsigned)strtoul(optarg, 0, 10); break;
      case 'd': opt_dump = atoi(optarg); break;
      case 'B': opt_bench = 1; break;
      case 's': opt_seconds = atof(optarg); break;
      case 'o': opt_out = optarg; break;
    }
  }
  if (opt_fps < 1 || opt_fps > 60) { LOG("invalid fps %d", opt_fps); return 1; }
  if (opt_w > 1920) opt_w = 1920;
  if (opt_h > 1080) opt_h = 1080;
  opt_w &= ~15; opt_h &= ~1;
  if (opt_w < 16 || opt_h < 2) { LOG("invalid size %dx%d", opt_w, opt_h); return 1; }
  if (opt_bitrate < 10000) opt_bitrate = 10000;
  if (opt_bitrate > 40000000) opt_bitrate = 40000000;
  signal(SIGPIPE, SIG_IGN); signal(SIGTERM, on_signal); signal(SIGINT, on_signal);
  if (opt_out) { g_out_fd = open(opt_out, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (g_out_fd < 0) return 1; }

  gst_init(NULL, NULL);
  if (load_vt()) return 2;
  if (ls2_precheck()) return 10;

  void *drv = vt_create();
  if (!drv) { LOG("vtCapture_create failed"); return 3; }
  char client[128] = "00";
  int r = vt_init(drv, "com.omegamalkior.vibepollo", client);
  if (r) { LOG("vtCapture_init=%d (11=permission denied, 17=busy)", r); vt_rel(drv); return 4; }
  VT_PROPS props = {opt_dump, {0, 0}, {(int16_t)opt_w, (int16_t)opt_h}, 3, opt_fps};
  if ((r = vt_pre(drv, client, &props))) { LOG("vtCapture_preprocess=%d", r); vt_fin(drv, client); vt_rel(drv); return 5; }
  VT_PLANE pl = {0};
  if ((r = vt_plane(drv, client, &pl))) { LOG("vtCapture_planeInfo=%d", r); goto out_post; }
  int cw = pl.plane.c, ch = pl.plane.d, stride = pl.stride;
  LOG("capture %dx%d stride %d (requested %dx%d @%d, dump %d)", cw, ch, stride, opt_w, opt_h, opt_fps, opt_dump);
  if (cw < 16 || ch < 2 || cw > 1920 || ch > 1080 || stride < cw || stride > 8192 ||
      (cw & 1) || (ch & 1)) { LOG("invalid capture plane %dx%d stride %d", cw, ch, stride); goto out_post; }
  if ((r = vt_proc(drv, client))) { LOG("vtCapture_process=%d", r); goto out_post; }

  // Encoder works on the capture size; keep it 16-aligned.
  int ew = cw & ~15, eh = ch & ~1;
  if (ew < 16 || eh < 2) { LOG("invalid aligned size %dx%d", ew, eh); goto out_stop; }
  size_t need_y = (size_t)(eh - 1) * (size_t)stride + (size_t)ew;
  size_t need_uv = (size_t)(eh / 2 - 1) * (size_t)stride + (size_t)ew;
  if (build_pipeline(ew, eh)) goto out_stop;
  fprintf(stderr, "[vpcap] READY %dx%d\n", ew, eh);

  pthread_t to, tc;
  pthread_create(&to, NULL, output_thread, NULL);
  pthread_create(&tc, NULL, control_thread, NULL);
  pthread_detach(tc);

  size_t ysz = (size_t)ew * eh, uvsz = ysz / 2;
  char *last = NULL;
  uint64_t t0 = now_us(), next_report = t0 + 5000000, last_push = 0;
  unsigned idle_polls = 0;
  uint64_t frame_interval = 1000000ull / opt_fps, next_due = 0;
  while (!g_quit) {
    if (opt_seconds && now_us() - t0 > opt_seconds * 1e6) break;
    VT_BUF b = {0};
    r = vt_cur(drv, &b);
    if (r || !b.a0 || !b.a1 || b.s0 < 0 || b.s1 < 0 ||
        (size_t)b.s0 < need_y || (size_t)b.s1 < need_uv) {
      if (r == 12 || r == 17) { LOG("capture lost (%d)", r); break; }
      usleep(5000); continue;
    }
    uint64_t t = now_us();
    int fresh = b.a0 != last;
    // vtcapture only produces new buffers when the picture changes path; resend at >= 10 fps
    // so the client keeps receiving frames on a static image.
    if (!fresh && (t - last_push) < 100000) { if (++idle_polls) usleep(1000); continue; }
    if (!fresh && (t - last_push) < frame_interval) { usleep(1000); continue; }
    // Pace to the requested rate: vtcapture runs at the panel rate regardless of "frm".
    if (fresh && t + 2000 < next_due) { last = b.a0; usleep(500); continue; }
    next_due = (next_due && t < next_due + frame_interval) ? next_due + frame_interval : t + frame_interval;
    last = b.a0; idle_polls = 0; last_push = t;

    GstBuffer *gb = gst_buffer_new_allocate(NULL, ysz + uvsz, NULL);
    GstMapInfo m;
    gst_buffer_map(gb, &m, GST_MAP_WRITE);
    if (stride == ew) {
      memcpy(m.data, b.a0, ysz);
      memcpy(m.data + ysz, b.a1, uvsz);
    } else {
      for (int y = 0; y < eh; y++) memcpy(m.data + (size_t)y * ew, b.a0 + (size_t)y * stride, ew);
      for (int y = 0; y < eh / 2; y++) memcpy(m.data + ysz + (size_t)y * ew, b.a1 + (size_t)y * stride, ew);
    }
    gst_buffer_unmap(gb, &m);
    GST_BUFFER_PTS(gb) = t * 1000;
    GST_BUFFER_DURATION(gb) = frame_interval * 1000;
    if (g_force_idr) { g_force_idr = 0; request_idr(); }
    st_in++;
    if (gst_app_src_push_buffer(GST_APP_SRC(g_src), gb) != GST_FLOW_OK) { LOG("push failed"); break; }

    if (t > next_report) {
      double secs = (t - t0) / 1e6;
      LOG("in %.1f fps, out %.1f fps, %.1f Mbps, idr %u, enc latency avg %.1f ms max %.1f ms",
          st_in / secs, st_out / secs, st_bytes * 8 / secs / 1e6, st_idr,
          st_out ? st_lat_sum / 1000.0 / st_out : 0, st_lat_max / 1000.0);
      next_report = t + 5000000;
    }
    usleep(1000);
  }
  g_quit = 1;
  gst_app_src_end_of_stream(GST_APP_SRC(g_src));
  pthread_join(to, NULL);
  {
    double secs = (now_us() - t0) / 1e6;
    LOG("final: in %u out %u (%.1f fps), %.1f Mbps, idr %u, enc latency avg %.1f ms max %.1f ms", st_in, st_out,
        st_out / secs, st_bytes * 8 / secs / 1e6, st_idr, st_out ? st_lat_sum / 1000.0 / st_out : 0, st_lat_max / 1000.0);
  }
  gst_element_set_state(g_pipe, GST_STATE_NULL);
out_stop:
  vt_stop(drv, client);
out_post:
  vt_post(drv, client);
  vt_fin(drv, client);
  vt_rel(drv);
  return 0;
}
