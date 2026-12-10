// Headless "decoder" for moonlight-embedded's fake platform: writes the received
// H.264 elementary stream to $ML_DUMP (default /tmp/ml.h264) and prints stats
// once per second: fps, IDRs, frame drops, Mbps, host processing latency and
// network receive time.
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/time.h>
#include "Limelight.h"

static FILE *out;
static int frames, idrs, last_num, drops, total_frames;
static uint64_t bytes, host_lat_sum, host_lat_n, host_lat_max, net_sum, t0;

static uint64_t now_us(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec * 1000000ull + tv.tv_usec; }

static int dump_setup(int vf, int w, int h, int fps, void *ctx, int flags) {
  const char *p = getenv("ML_DUMP");
  out = fopen(p ? p : "/tmp/ml.h264", "wb");
  printf("DUMP setup %dx%d@%d format 0x%x\n", w, h, fps, vf);
  t0 = now_us();
  return out ? 0 : -1;
}
static void dump_cleanup(void) {
  if (out) fclose(out);
  printf("DUMP total frames %d drops %d\n", total_frames, drops);
}
static int dump_submit(PDECODE_UNIT du) {
  for (PLENTRY e = du->bufferList; e; e = e->next) { fwrite(e->data, 1, e->length, out); bytes += e->length; }
  frames++; total_frames++;
  if (du->frameType == FRAME_TYPE_IDR) idrs++;
  if (last_num && du->frameNumber != last_num + 1) drops += du->frameNumber - last_num - 1;
  last_num = du->frameNumber;
  if (du->frameHostProcessingLatency) {
    host_lat_sum += du->frameHostProcessingLatency; host_lat_n++;
    if (du->frameHostProcessingLatency > host_lat_max) host_lat_max = du->frameHostProcessingLatency;
  }
  net_sum += du->enqueueTimeUs - du->receiveTimeUs;
  uint64_t t = now_us();
  if (t - t0 >= 1000000) {
    double s = (t - t0) / 1e6;
    printf("STATS fps %.1f idr %d drops %d mbps %.2f host_lat_avg %.1fms host_lat_max %.1fms net_recv_avg %.2fms\n",
           frames / s, idrs, drops, bytes * 8 / s / 1e6, host_lat_n ? host_lat_sum / 10.0 / host_lat_n : 0,
           host_lat_max / 10.0, frames ? net_sum / 1000.0 / frames : 0);
    fflush(stdout); fflush(out);
    frames = idrs = 0; bytes = host_lat_sum = host_lat_n = host_lat_max = net_sum = 0; t0 = t;
  }
  return DR_OK;
}
DECODER_RENDERER_CALLBACKS decoder_callbacks_dump = {
  .setup = dump_setup, .cleanup = dump_cleanup, .submitDecodeUnit = dump_submit, .capabilities = CAPABILITY_DIRECT_SUBMIT,
};

// ---- audio: decode Opus, report packets/s and peak level ----
#include <opus_multistream.h>
static OpusMSDecoder *adec;
static int a_ch, a_spf;
static short a_buf[8 * 5760];
static int a_pkts, a_peak;
static uint64_t a_t0;
static int adump_init(int cfg, const POPUS_MULTISTREAM_CONFIGURATION o, void *ctx, int flags) {
  int rc;
  a_ch = o->channelCount; a_spf = o->samplesPerFrame;
  adec = opus_multistream_decoder_create(o->sampleRate, o->channelCount, o->streams, o->coupledStreams, o->mapping, &rc);
  printf("AUDIO setup %d Hz %d ch spf %d rc %d\n", o->sampleRate, o->channelCount, o->samplesPerFrame, rc);
  a_t0 = now_us();
  return rc;
}
static void adump_cleanup(void) { if (adec) opus_multistream_decoder_destroy(adec); }
static void adump_play(char *data, int len) {
  int n = opus_multistream_decode(adec, (const unsigned char *)data, len, a_buf, a_spf, 0);
  a_pkts++;
  for (int i = 0; i < n * a_ch; i++) { int v = abs(a_buf[i]); if (v > a_peak) a_peak = v; }
  uint64_t t = now_us();
  if (t - a_t0 >= 1000000) {
    printf("ASTATS packets/s %.0f peak %d (%.1f dBFS)\n", a_pkts / ((t - a_t0) / 1e6), a_peak, a_peak ? 20 * __builtin_log10(a_peak / 32768.0) : -99.0);
    fflush(stdout); a_pkts = 0; a_peak = 0; a_t0 = t;
  }
}
AUDIO_RENDERER_CALLBACKS audio_callbacks_dump = {
  .init = adump_init, .cleanup = adump_cleanup, .decodeAndPlaySample = adump_play, .capabilities = CAPABILITY_DIRECT_SUBMIT,
};
