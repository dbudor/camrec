// Native test of micdsp.h (the plugin's ADPCM encoder, voice gate and thread queue):
//   cc -O2 -pthread -o /tmp/test_micdsp plugins/camrec/test_micdsp.c -lm && /tmp/test_micdsp
// - ADPCM: encode -> decode (the reference IMA decoder, as camrec.js does it) keeps speech-like signals (SNR);
// - gate: closed on silence and steady noise, opens on speech bursts (with the hang), stays open through a long
//   sentence, never opens on a muted (all-zero) microphone;
// - Kmecometar: the pitch of a voice-like tone, R near 0 in the speaker's normal voice, above 1 when higher and
//   louder, below 0 when lower and quieter; nothing on silence, steady hum or noise; finite and bounded on garbage;
// - queue: a producer and a consumer thread pass 2 million packets of random sizes, none lost, reordered or torn;
//   a full queue refuses (the plugin drops) instead of overwriting.
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "micdsp.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); failures++; } } while (0)

static s16 dec_sample(Adpcm *st, u32 code) {   // reference IMA ADPCM decoder
  s32 step = ima_step[st->index], vp = step >> 3;
  if (code & 4) vp += step; if (code & 2) vp += step >> 1; if (code & 1) vp += step >> 2;
  st->pred += (code & 8) ? -vp : vp;
  if (st->pred > 32767) st->pred = 32767; else if (st->pred < -32768) st->pred = -32768;
  st->index += ima_index[code]; if (st->index < 0) st->index = 0; else if (st->index > 88) st->index = 88;
  return (s16)st->pred;
}
static double snr(const s16 *a, const s16 *b, int n) {
  double s = 0, e = 0;
  for (int i = 0; i < n; i++) { s += (double)a[i] * a[i]; e += (double)(a[i] - b[i]) * (a[i] - b[i]); }
  return 10 * log10(s / (e + 1e-9));
}

static void test_adpcm(void) {
  enum { N = MIC_RATE * 2 };
  static s16 x[N], y[N]; static u8 enc[N / 2 + 1];
  unsigned r = 1;
  for (int i = 0; i < N; i++) {   // vowel-like: 140 Hz + harmonics, syllable envelope, a little noise
    double t = (double)i / MIC_RATE, env = 0.5 + 0.5 * sin(2 * M_PI * 4 * t);
    double v = sin(2 * M_PI * 140 * t) + 0.5 * sin(2 * M_PI * 280 * t) + 0.3 * sin(2 * M_PI * 700 * t + 1) + 0.2 * sin(2 * M_PI * 2100 * t);
    r = r * 1103515245u + 12345u;
    x[i] = (s16)(env * 6000 * v + ((int)(r >> 16) % 200 - 100));
  }
  // in blocks of MIC_BLOCK, each block starting from the encoder state stored with it (as the packets do)
  Adpcm e = {x[0], 16};
  for (int b = 0; b < N; b += MIC_BLOCK) {
    Adpcm st = e; int n = N - b < MIC_BLOCK ? N - b : MIC_BLOCK;
    adpcm_encode(&e, x + b, (u32)n, enc);
    for (int i = 0; i < n; i++) y[b + i] = dec_sample(&st, i & 1 ? enc[i >> 1] >> 4 : enc[i >> 1] & 15);
    CHECK(st.pred == e.pred && st.index == e.index, "decoder state differs from the encoder's after block %d", b / MIC_BLOCK);
  }
  double q = snr(x, y, N);
  CHECK(q > 20, "ADPCM SNR %.1f dB", q);
  // extremes: full-scale square wave and silence must stay in range (clamping), odd sample counts
  static s16 sq[1001]; for (int i = 0; i < 1001; i++) sq[i] = (i / 20) & 1 ? 32767 : -32768;
  Adpcm a = {0, 0}; adpcm_encode(&a, sq, 1001, enc);
  CHECK(a.index >= 0 && a.index <= 88 && a.pred >= -32768 && a.pred <= 32767, "square wave state %d %d", a.pred, a.index);
  printf("adpcm: speech-like SNR %.1f dB\n", q);
}

static int gate_run(Gate *g, double amp, int frames, int noise, int *opened) {
  static unsigned r = 7; s16 f[MIC_FRAME]; int open = 0;
  for (int k = 0; k < frames; k++) {
    for (int i = 0; i < MIC_FRAME; i++) {
      r = r * 1103515245u + 12345u;
      double t = (double)(k * MIC_FRAME + i) / MIC_RATE;
      f[i] = (s16)(amp * sin(2 * M_PI * 180 * t) + (noise ? (int)(r >> 16) % (2 * noise + 1) - noise : 0));
    }
    open = gate_feed(g, frame_level(f, MIC_FRAME));
    if (opened) *opened += open;
  }
  return open;
}
static void test_gate(void) {
  Gate g = {0};
  int o = 0;
  gate_run(&g, 0, 250, 60, &o);                         // 5 s of room noise
  CHECK(o == 0, "gate opened %d times on room noise", o);
  o = 0; int end = gate_run(&g, 4000, 50, 60, &o);       // 1 s of speech
  CHECK(o >= 49 && end, "speech: gate open %d of 50 frames", o);
  o = 0; gate_run(&g, 0, 10, 60, &o);                    // 200 ms pause: still open (hang)
  CHECK(o == 10, "short pause: open %d of 10 frames", o);
  o = 0; gate_run(&g, 0, 100, 60, &o);                   // 2 s pause: closes after the hang
  CHECK(o >= MIC_HANG - 12 && o <= MIC_HANG, "long pause: open %d frames (hang %d)", o, MIC_HANG);
  o = 0; gate_run(&g, 3000, 1500, 60, &o);               // 30 s monologue
  CHECK(o == 1500, "30 s of speech: open %d of 1500 frames", o);
  Gate z = {0}; o = 0; gate_run(&z, 0, 500, 0, &o);      // muted microphone: zeros
  CHECK(o == 0, "muted mic: gate opened %d times", o);
  Gate loud = {0}; o = 0; gate_run(&loud, 0, 500, 900, &o);   // a noisy (fan, webcam) mic: the floor follows it
  CHECK(o < 25, "steady loud noise: gate open %d of 500 frames", o);
  o = 0; gate_run(&loud, 9000, 50, 900, &o);
  CHECK(o >= 45, "speech over loud noise: open %d of 50 frames", o);
  printf("gate: ok\n");
}

static Mq q;
enum { PACKETS = 2000000 };
static void *producer(void *arg) {
  (void)arg; unsigned r = 99; u32 n = 0, full = 0;
  while (n < PACKETS) {
    MqSlot *s = mq_reserve(&q);
    if (!s) { full++; continue; }
    r = r * 1103515245u + 12345u;
    u32 len = 8 + (r >> 16) % (MQ_DATA - 8);
    memcpy(s->data, &n, 4); memcpy(s->data + 4, &len, 4);
    for (u32 i = 8; i < len; i++) s->data[i] = (u8)(n * 31 + i);
    s->len = (u16)len; s->kind = (u8)n;
    mq_push(&q); n++;
  }
  return (void *)(size_t)full;
}
static void test_queue(void) {
  pthread_t t; pthread_create(&t, 0, producer, 0);
  u32 want = 0, bad = 0;
  while (want < PACKETS) {
    MqSlot *s = mq_peek(&q);
    if (!s) continue;
    u32 n, len; memcpy(&n, s->data, 4); memcpy(&len, s->data + 4, 4);
    if (n != want || len != s->len || s->kind != (u8)n) bad++;
    else for (u32 i = 8; i < len; i++) if (s->data[i] != (u8)(n * 31 + i)) { bad++; break; }
    mq_pop(&q); want++;
  }
  void *full; pthread_join(t, &full);
  CHECK(bad == 0, "queue: %u of %u packets wrong", bad, PACKETS);
  // full queue: reserve refuses, nothing overwritten
  Mq *f = calloc(1, sizeof *f); u32 got = 0;
  for (u32 i = 0; i < MQ_SLOTS + 10; i++) { MqSlot *s = mq_reserve(f); if (s) { s->len = 1; s->data[0] = (u8)i; mq_push(f); got++; } }
  CHECK(got == MQ_SLOTS, "full queue accepted %u of %u", got, MQ_SLOTS + 10);
  MqSlot *s = mq_peek(f); CHECK(s && s->data[0] == 0, "full queue: oldest packet overwritten");
  s->len = 60000; CHECK(mq_peek(f)->len == MQ_DATA, "peek does not clamp a bad length");
  free(f);
  printf("queue: %u packets passed between threads (producer found it full %zu times)\n", PACKETS, (size_t)full);
}

// a voice-like tone: harmonics of f0 (falling 1/k), a little vibrato and noise, in 20 ms frames through the gate
static Kmec km; static Gate kg; static double kph; static u32 kseed = 7;
static void km_say(double f0, double amp, double secs) {
  s16 b[MIC_FRAME];
  for (u32 f = 0; f < (u32)(secs * 50); f++) {
    for (u32 i = 0; i < MIC_FRAME; i++) {
      double v = 0, ff = f0 * (1 + 0.02 * sin(kph * 0.03 / f0));
      kph += 2 * M_PI * ff / MIC_RATE;
      for (int k = 1; k <= 12 && k * ff < 3500; k++) v += sin(k * kph) / k;
      kseed = kseed * 1103515245u + 12345u;
      v = amp * v + (double)((kseed >> 16) & 0xff) - 128;
      b[i] = (s16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    km_feed(&km, b, MIC_FRAME, gate_feed(&kg, frame_level(b, MIC_FRAME)));
  }
}
static void km_quiet(double secs) {   // pauses between sentences (the gate closes)
  s16 b[MIC_FRAME];
  for (u32 f = 0; f < (u32)(secs * 50); f++) {
    for (u32 i = 0; i < MIC_FRAME; i++) { kseed = kseed * 1103515245u + 12345u; b[i] = (s16)(((kseed >> 16) & 0x3f) - 32); }
    km_feed(&km, b, MIC_FRAME, gate_feed(&kg, frame_level(b, MIC_FRAME)));
  }
}
static void test_kmec(void) {
  u32 cal; s32 live, minute;
  km_reset(&km); memset(&kg, 0, sizeof kg);
  km_quiet(2);
  CHECK(km.nvoiced == 0, "kmec: %u voiced frames in background noise", km.nvoiced);
  for (int i = 0; i < 6; i++) { km_say(130 + 4 * (i % 3), 900, 2); km_quiet(0.6); }   // normal talk
  km_say(134, 900, 1);
  km_read(&km, &cal, &live, &minute);
  double med = pow(2, km.mst / 12);
  printf("kmec: normal voice: %u voiced frames, median pitch %.1f Hz (spread %.2f st), %.1f dB (spread %.2f), cal %u, R %+.2f, minute %+.2f\n",
    km.nvoiced, med, km.sst, km.mdb, km.sdb, cal, live / 100.0, minute / 100.0);
  CHECK(cal == 100, "kmec: not calibrated after 12 s of speech (%u%%)", cal);
  CHECK(med > 125 && med < 140, "kmec: median pitch %.1f Hz, said 130..138", med);
  CHECK(live > -100 && live < 100, "kmec: normal voice R %+.2f", live / 100.0);
  km_say(185, 3500, 1.5);   // worked up: higher, louder
  km_read(&km, &cal, &live, &minute);
  printf("kmec: worked up: R %+.2f, minute %+.2f\n", live / 100.0, minute / 100.0);
  CHECK(live > 150, "kmec: higher and louder gives R %+.2f", live / 100.0);
  s32 up = minute;
  km_say(110, 300, 1.5);    // calm: lower, quieter
  km_read(&km, &cal, &live, &minute);
  printf("kmec: calm: R %+.2f, minute %+.2f\n", live / 100.0, minute / 100.0);
  CHECK(live < -50, "kmec: lower and quieter gives R %+.2f", live / 100.0);
  CHECK(up > 0 && minute < up, "kmec: minute %+.2f then %+.2f", up / 100.0, minute / 100.0);
  // silence, a steady 100 Hz hum, white noise: nothing voiced
  const char *what[3] = {"silence", "hum", "noise"};
  for (int w = 0; w < 3; w++) {
    km_reset(&km); memset(&kg, 0, sizeof kg);
    s16 b[MIC_FRAME]; static double ph;
    for (u32 f = 0; f < 1000; f++) {
      for (u32 i = 0; i < MIC_FRAME; i++) {
        kseed = kseed * 1103515245u + 12345u;
        ph += 2 * M_PI * 100 / MIC_RATE;
        b[i] = w == 0 ? 0 : w == 1 ? (s16)(3000 * sin(ph) + 1000 * sin(3 * ph)) : (s16)((s32)((kseed >> 16) & 0x1fff) - 4096);
      }
      km_feed(&km, b, MIC_FRAME, gate_feed(&kg, frame_level(b, MIC_FRAME)));
    }
    km_read(&km, &cal, &live, &minute);
    CHECK(km.nvoiced < 5 && live == 0 && minute == 0, "kmec: %s gives %u voiced frames, R %d, minute %d", what[w], km.nvoiced, live, minute);
  }
  // garbage (full-scale square waves, random, odd lengths, gate forced open): finite, bounded
  km_reset(&km);
  for (u32 f = 0; f < 20000; f++) {
    s16 b[MIC_FRAME + 7]; u32 n = 1 + (f * 37) % (MIC_FRAME + 7);
    for (u32 i = 0; i < n; i++) { kseed = kseed * 1103515245u + 12345u; b[i] = f % 3 == 0 ? (s16)(i & 8 ? 32767 : -32768) : (s16)(kseed >> 16); }
    km_feed(&km, b, n, 1);
    km_read(&km, &cal, &live, &minute);
    if (!(live >= -999 && live <= 999 && minute >= -100 && minute <= 200 && cal <= 100)) { CHECK(0, "kmec: garbage gives R %d minute %d cal %u", live, minute, cal); break; }
  }
  for (u32 i = 0; i < KM_TAPS; i++) CHECK(km.hist[i] == km.hist[i], "kmec: NaN in the filter");
}

int main(void) {
  test_adpcm(); test_gate(); test_kmec(); test_queue();
  printf(failures ? "%d failure(s)\n" : "all ok\n", failures);
  return failures != 0;
}
