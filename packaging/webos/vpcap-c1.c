// LG webOS 6 capture helper. Same VPCF wire format as vpcap.c.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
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
  if (!L) return -1;
  int (*err_init)(LSErr *) = dlsym(L, "LSErrorInit");
  void (*err_free)(LSErr *) = dlsym(L, "LSErrorFree");
  int (*reg)(const char *, void **, LSErr *) = dlsym(L, "LSRegister");
  int (*unreg)(void *, LSErr *) = dlsym(L, "LSUnregister");
  if (!err_init || !reg || !unreg) return -1;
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
static int opt_w = 1920, opt_h = 1080, opt_fps = 60, opt_dump = 2, opt_bench = 0, opt_no_throttle = 0;
static unsigned opt_bitrate = 20000000;
static double opt_seconds = 0;
static const char *opt_out = NULL;

static volatile sig_atomic_t g_quit = 0;
static volatile sig_atomic_t g_force_idr = 1;
static int g_out_fd = 1;
#include <x264.h>
static int write_all(int fd, const void *p, size_t n) {
  const uint8_t *b = p;
  while (n) {
    ssize_t r = write(fd, b, n);
    if (r < 0) { if (errno == EINTR) continue; return -1; }
    b += r; n -= r;
  }
  return 0;
}

static void on_signal(int s) { (void)s; g_quit = 1; }

int main(int argc, char **argv) {
  static struct option lo[] = {
      {"width", 1, 0, 'w'}, {"height", 1, 0, 'h'}, {"fps", 1, 0, 'f'}, {"bitrate", 1, 0, 'b'},
      {"dump", 1, 0, 'd'}, {"bench", 0, 0, 'B'}, {"no-throttle", 0, 0, 'T'},
      {"seconds", 1, 0, 's'}, {"out", 1, 0, 'o'}, {0, 0, 0, 0}};
  int c;
  while ((c = getopt_long(argc, argv, "w:h:f:b:d:BTs:o:", lo, NULL)) != -1) {
    switch (c) {
      case 'w': opt_w = atoi(optarg); break;
      case 'h': opt_h = atoi(optarg); break;
      case 'f': opt_fps = atoi(optarg); break;
      case 'b': opt_bitrate = (unsigned)strtoul(optarg, 0, 10); break;
      case 'd': opt_dump = atoi(optarg); break;
      case 'B': opt_bench = 1; break;
      case 'T': opt_no_throttle = 1; break;
      case 's': opt_seconds = atof(optarg); break;
      case 'o': opt_out = optarg; break;
    }
  }
  if (opt_w > 1920) opt_w = 1920;
  if (opt_h > 1080) opt_h = 1080;
  opt_w &= ~15; opt_h &= ~1;
  if (opt_bitrate < 10000) opt_bitrate = 10000;
  if (opt_bitrate > 40000000) opt_bitrate = 40000000;
  signal(SIGPIPE, SIG_IGN); signal(SIGTERM, on_signal); signal(SIGINT, on_signal);
  if (opt_out) { g_out_fd = open(opt_out, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (g_out_fd < 0) return 1; }

  if (opt_w < 16 || opt_h < 2 || opt_fps < 1 || opt_fps > 240) return 1;
  int flags = fcntl(STDIN_FILENO, F_GETFL);
  if (flags < 0 || fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK)) return 1;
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
      (cw & 1) || (ch & 1)) { r = 6; goto out_post; }
  size_t need_y = (size_t)(ch - 1) * (size_t)stride + (size_t)cw;
  size_t need_uv = (size_t)(ch / 2 - 1) * (size_t)stride + (size_t)cw;
  if ((r = vt_proc(drv, client))) goto out_post;

  x264_param_t p;
  r = 7;
  if (x264_param_default_preset(&p, "ultrafast", "zerolatency")) goto out_stop;
  p.i_csp = X264_CSP_NV12;
  p.i_width = cw;
  p.i_height = ch;
  p.i_fps_num = opt_fps;
  p.i_fps_den = 1;
  p.i_keyint_max = opt_fps * 2;
  p.i_threads = 2;
  p.i_bframe = 0;
  p.b_repeat_headers = 1;
  p.b_annexb = 1;
  p.b_vfr_input = 0;
  p.rc.i_rc_method = X264_RC_ABR;
  p.rc.i_bitrate = opt_bitrate / 1000;
  p.rc.i_vbv_max_bitrate = p.rc.i_bitrate;
  p.rc.i_vbv_buffer_size = p.rc.i_bitrate / 4;
  p.i_log_level = X264_LOG_ERROR;
  if (x264_param_apply_profile(&p, "baseline")) goto out_stop;
  x264_t *enc = x264_encoder_open(&p);
  if (!enc) goto out_stop;
  x264_picture_t pic, out;
  if (x264_picture_alloc(&pic, X264_CSP_NV12, cw, ch)) goto close_encoder;
  LOG("READY %dx%d", cw, ch);
  uint64_t start = now_us(), next = start, last_ok = start, last_push = 0;
  uint64_t st_out = 0, st_bytes = 0, st_lat_sum = 0, st_lat_max = 0;
  char *last_buf = NULL;
  int64_t seq = 0;
  r = 0;
  while (!g_quit) {
    char cmd[64];
    ssize_t n = read(STDIN_FILENO, cmd, sizeof cmd);
    if (!n && !opt_seconds && !opt_bench) break;
    if (n < 0 && errno != EAGAIN && errno != EINTR) { r = 8; break; }
    for (ssize_t i = 0; i < n; ++i) {
      if (cmd[i] == 'Q') g_quit = 1;
      if (cmd[i] == 'I') g_force_idr = 1;
    }
    uint64_t t = now_us();
    if (g_quit || (opt_seconds && t - start >= opt_seconds * 1e6)) break;
    if (t < next) { usleep(next - t > 2000 ? 2000 : next - t); continue; }
    VT_BUF b = {0};
    int err = vt_cur(drv, &b);
    if (err || !b.a0 || !b.a1 || b.s0 < 0 || b.s1 < 0 ||
        (size_t)b.s0 < need_y || (size_t)b.s1 < need_uv) {
      if (err == 12 || err == 17 || t - last_ok > 2000000) { r = 9; break; }
      usleep(5000);
      continue;
    }
    last_ok = t;
    int fresh = (b.a0 != last_buf);
    if (!opt_no_throttle && !fresh && !g_force_idr && last_push && (t - last_push) < 100000) {
      usleep(2000);
      continue;
    }
    last_buf = b.a0;
    last_push = t;
    next = t + 1000000 / opt_fps;
    if (stride == cw && pic.img.i_stride[0] == cw && pic.img.i_stride[1] == cw) {
      memcpy(pic.img.plane[0], b.a0, (size_t)cw * ch);
      memcpy(pic.img.plane[1], b.a1, (size_t)cw * (ch / 2));
    } else {
      for (int y = 0; y < ch; ++y)
        memcpy(pic.img.plane[0] + y * pic.img.i_stride[0], b.a0 + y * stride, cw);
      for (int y = 0; y < ch / 2; ++y)
        memcpy(pic.img.plane[1] + y * pic.img.i_stride[1], b.a1 + y * stride, cw);
    }
    pic.i_pts = seq++;
    pic.i_type = g_force_idr ? X264_TYPE_IDR : X264_TYPE_AUTO;
    g_force_idr = 0;
    x264_nal_t *nal;
    int count;
    int bytes = x264_encoder_encode(enc, &nal, &count, &pic, &out);
    if (bytes < 0) { r = 11; break; }
    if (!bytes) continue;
    uint64_t lat = now_us() - t;
    st_out++; st_bytes += (uint64_t)bytes; st_lat_sum += lat; if (lat > st_lat_max) st_lat_max = lat;
    if (opt_bench) continue;
    uint8_t header[20] = {'V','P','C','F'};
    uint32_t size = bytes, key = out.b_keyframe ? 1 : 0;
    memcpy(header + 4, &size, 4);
    memcpy(header + 8, &key, 4);
    memcpy(header + 12, &t, 8);
    if (write_all(g_out_fd, header, sizeof header) || write_all(g_out_fd, nal[0].p_payload, size)) break;
  }
  {
    double secs = (now_us() - start) / 1e6;
    if (secs > 0 && st_out > 0) {
      LOG("final: out %llu (%.1f fps), %.1f Mbps, enc latency avg %.1f ms max %.1f ms",
          (unsigned long long)st_out, st_out / secs, st_bytes * 8.0 / secs / 1e6,
          st_lat_sum / 1000.0 / st_out, st_lat_max / 1000.0);
    }
  }
  x264_picture_clean(&pic);
close_encoder:
  x264_encoder_close(enc);
out_stop:
  vt_stop(drv, client);
out_post:
  vt_post(drv, client);
  vt_fin(drv, client);
  vt_rel(drv);
  return r ? 1 : 0;
}
