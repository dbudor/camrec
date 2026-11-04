// CamRec microphone: the pure parts (no OS calls), shared by camrec.c and the native test (test_micdsp.c).
//   - IMA ADPCM 4-bit encoder (the viewer's camrec.js has the decoder);
//   - the voice gate: 20 ms frames, a noise floor, open above it, a hang time, so silence is not stored;
//   - an SPSC packet queue: one producer thread (the microphone), one consumer (the game's main loop).
// Every index is masked or bounds-checked: nothing here can write outside its arrays whatever its inputs.
#ifndef MICDSP_H
#define MICDSP_H

#ifndef MICDSP_TYPES
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef short s16;
typedef int s32;
#endif

#define MIC_RATE 16000
#define MIC_FRAME 320                       // 20 ms
#define MIC_BLOCK_FRAMES 5
#define MIC_BLOCK (MIC_FRAME * MIC_BLOCK_FRAMES)   // 100 ms = one audio packet = one waveIn buffer
#define MIC_PREROLL 10                      // frames kept before the gate opens (200 ms: word onsets)
#define MIC_HANG 30                         // frames the gate stays open after the voice drops (600 ms)
#define MIC_GATE_MIN 40                     // mean |sample| below this is never speech (about -58 dBFS: some
                                            // headsets deliver speech at -50 dBFS)

// ---- IMA ADPCM
static const s16 ima_step[89] = {
  7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107,
  118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
  1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894,
  6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
  32767};
static const signed char ima_index[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
typedef struct { s32 pred; s32 index; } Adpcm;

static u32 adpcm_code(Adpcm *st, s32 s) {
  s32 step = ima_step[st->index], diff = s - st->pred, vp = step >> 3;
  u32 code = 0;
  if (diff < 0) { code = 8; diff = -diff; }
  if (diff >= step) { code |= 4; diff -= step; vp += step; }
  step >>= 1; if (diff >= step) { code |= 2; diff -= step; vp += step; }
  step >>= 1; if (diff >= step) { code |= 1; vp += step; }
  st->pred += (code & 8) ? -vp : vp;
  if (st->pred > 32767) st->pred = 32767; else if (st->pred < -32768) st->pred = -32768;
  st->index += ima_index[code];
  if (st->index < 0) st->index = 0; else if (st->index > 88) st->index = 88;
  return code;
}
// n samples -> (n + 1) / 2 bytes, first sample in the low nibble. `out` must hold (n + 1) / 2 bytes.
static void adpcm_encode(Adpcm *st, const s16 *in, u32 n, u8 *out) {
  for (u32 i = 0; i < n; i += 2) {
    u32 lo = adpcm_code(st, in[i]), hi = i + 1 < n ? adpcm_code(st, in[i + 1]) : 0;
    out[i >> 1] = (u8)(lo | hi << 4);
  }
}

// ---- voice gate (per 20 ms frame)
static u32 frame_level(const s16 *x, u32 n) {   // mean |sample|
  u32 sum = 0;
  for (u32 i = 0; i < n; i++) sum += (u32)(x[i] < 0 ? -(s32)x[i] : x[i]);
  return n ? sum / n : 0;
}
typedef struct { u32 floor; u32 hang; int open; int primed; } Gate;
// Returns 1 while the frame belongs to speech. The noise floor follows quiet frames down at once and rises
// slowly (time constant ~5 s; ~80 s while open, so a long sentence does not raise it into the speech).
static int gate_feed(Gate *g, u32 level) {
  if (!g->primed) { g->floor = level; g->primed = 1; }
  if (level < g->floor) g->floor = level;
  else g->floor += (level - g->floor) >> (g->open ? 12 : 8);
  u32 thr = g->floor * 3; if (thr < MIC_GATE_MIN) thr = MIC_GATE_MIN;
  if (level >= thr) { g->open = 1; g->hang = MIC_HANG; }
  else if (g->open && --g->hang == 0) g->open = 0;
  return g->open;
}

// ---- SPSC packet queue
#define MQ_SLOTS 256                        // 25 s of speech if the main loop stops draining (menus, alt-tab)
#define MQ_DATA 880                         // payload after the 16-byte packet header
typedef struct { u16 len; u8 kind; u8 pad; u8 data[MQ_DATA]; } MqSlot;
typedef struct { volatile u32 head, tail; MqSlot slot[MQ_SLOTS]; } Mq;   // head: next to write (producer), tail: next to read
#define MQ_BARRIER() __asm__ volatile("" ::: "memory")   // x86: stores stay in order, loads too; stop the compiler
// Producer: a free slot or 0 when full (the caller drops the packet). Then mq_push after filling it.
static MqSlot *mq_reserve(Mq *q) {
  u32 h = q->head, t = q->tail;
  if (h - t >= MQ_SLOTS) return 0;
  return &q->slot[h & (MQ_SLOTS - 1)];
}
static void mq_push(Mq *q) { MQ_BARRIER(); q->head = q->head + 1; }
// Consumer: the oldest packet or 0; mq_pop when done with it.
static MqSlot *mq_peek(Mq *q) {
  u32 h = q->head, t = q->tail;
  if (h == t) return 0;
  MQ_BARRIER();
  MqSlot *s = &q->slot[t & (MQ_SLOTS - 1)];
  if (s->len > MQ_DATA) s->len = MQ_DATA;   // never trust a length into a send
  return s;
}
static void mq_pop(Mq *q) { MQ_BARRIER(); q->tail = q->tail + 1; }

// ---- Kmečometar (the game lobby): how worked up the speaker sounds against their own normal, as the replay viewer's
// voice.js measures it (frameIntensity, the Kurčometar's kmečanje): 40 ms frames at 4 kHz, the pitch by normalised
// autocorrelation (70..450 Hz), the loudness in dB; per voiced frame R = (semitones over their median / their spread
// (MAD) + dB over their median / its spread) / 2, the medians and spreads over everything they said since the
// microphone opened. Only frames the voice gate passes count (a recording keeps only those). Shown: R now (the
// largest |R| of the last 120 ms) and the kmečanje of the last minute, Σ R (cut at ±2; below 0 at half) × 0.04 s a
// minute. Plain C floats (x87 on the plugin's i486 build), no libm; every index is clamped.
#define KM_RATE 4000
#define KM_DEC (MIC_RATE / KM_RATE)
#define KM_N 160                            // 40 ms
#define KM_LAG_MIN 8                        // 4000 / 450 Hz
#define KM_LAG_MAX 58                       // 4000 / 70 Hz
#define KM_TAPS 31
#define KM_BINS 256                         // histograms: semitones 0.25 st from 60 (33 Hz); dB 0.5 dB from -110
#define KM_ST0 60.0f
#define KM_DB0 (-110.0f)
#define KM_BASE 125                         // voiced frames (5 s of speech) before R is shown
#define KM_MIN_FRAMES 1500                  // a minute of frames
static const float km_taps[KM_TAPS] = {    // windowed sinc low-pass, 1.6 kHz at 16 kHz (voice.js TAPS)
  0.0000000f, 0.0012014f, 0.0027843f, 0.0042273f, 0.0039428f, -0.0000000f, -0.0082568f, -0.0185832f, -0.0253898f,
  -0.0212353f, 0.0000000f, 0.0395881f, 0.0918889f, 0.1450991f, 0.1849029f, 0.1996607f, 0.1849029f, 0.1450991f,
  0.0918889f, 0.0395881f, 0.0000000f, -0.0212353f, -0.0253898f, -0.0185832f, -0.0082568f, -0.0000000f, 0.0039428f,
  0.0042273f, 0.0027843f, 0.0012014f, 0.0000000f};
typedef struct {
  float hist[KM_TAPS]; u32 hn;             // last 16 kHz samples (ring), count
  float x[KM_N + KM_LAG_MAX]; u32 xn;      // 4 kHz samples of the frame being filled
  u32 hst[KM_BINS], hdb[KM_BINS], nvoiced; // every voiced frame so far
  float mst, sst, mdb, sdb, m0;            // medians / spreads (m0: of the raw pitch, for octave folds)
  u32 stats_at;                            // nvoiced when they were taken
  s16 contrib[KM_MIN_FRAMES]; u32 frames; s32 sum;   // per frame of the last minute: R × 1000 as it counts
  float live[3];                           // |R|-largest of the last frames (0 unvoiced)
  int gate;                                // the voice gate's state for the samples coming in
} Kmec;

static float km_abs(float v) { return v < 0 ? -v : v; }
static float km_sqrt(float v) {            // Newton from a bit-level guess (no libm)
  if (!(v > 0)) return 0;
  union { float f; u32 i; } u; u.f = v; u.i = (u.i >> 1) + 0x1fc00000u;
  float r = u.f;
  for (int k = 0; k < 4; k++) r = 0.5f * (r + v / r);
  return r;
}
static float km_log2(float v) {            // v > 0; atanh series on the mantissa, error < 1e-5
  union { float f; u32 i; } u; u.f = v;
  s32 e = (s32)((u.i >> 23) & 0xff) - 127;
  u.i = (u.i & 0x7fffffu) | 0x3f800000u;   // 1 <= m < 2
  float t = (u.f - 1) / (u.f + 1), t2 = t * t;
  return (float)e + 2.8853900818f * t * (1 + t2 * (1.0f / 3 + t2 * (1.0f / 5 + t2 * (1.0f / 7 + t2 / 9))));
}
static u32 km_bin(float v, float lo, float per) {   // histogram bin, clamped (NaN -> 0)
  float b = (v - lo) * per;
  if (!(b >= 0)) return 0;
  if (b > KM_BINS - 1) return KM_BINS - 1;
  return (u32)b;
}
static u32 km_median_bin(const u32 *h, u32 n) {    // the bin holding the median of n counts
  u32 c = 0, half = (n + 1) / 2;
  for (u32 b = 0; b < KM_BINS; b++) { c += h[b]; if (c >= half) return b; }
  return KM_BINS - 1;
}
static float km_mad(const u32 *h, u32 n, u32 mb, float per) {   // 1.4826 × the median distance from bin mb
  u32 c = 0, half = (n + 1) / 2;
  for (u32 d = 0; d < KM_BINS; d++) {
    if (mb >= d) c += h[mb - d];
    if (d && mb + d < KM_BINS) c += h[mb + d];
    if (c >= half) return 1.4826f * (float)d / per;
  }
  return 1.4826f * KM_BINS / per;
}
static void km_reset(Kmec *k) {
  u8 *p = (u8 *)k; for (u32 i = 0; i < sizeof *k; i++) p[i] = 0;
}
static void km_stats(Kmec *k) {
  u32 n = k->nvoiced; static u32 fold[KM_BINS];
  k->m0 = KM_ST0 + ((float)km_median_bin(k->hst, n) + 0.5f) / 4;
  for (u32 b = 0; b < KM_BINS; b++) fold[b] = 0;
  for (u32 b = 0; b < KM_BINS; b++) {      // octave errors folded towards the median (1.7× = 9.19 st, 0.6× = -8.84 st)
    float st = KM_ST0 + ((float)b + 0.5f) / 4;
    u32 to = st > k->m0 + 9.19f && b >= 48 ? b - 48 : st < k->m0 - 8.84f && b + 48 < KM_BINS ? b + 48 : b;
    fold[to] += k->hst[b];
  }
  u32 ms = km_median_bin(fold, n), md = km_median_bin(k->hdb, n);
  k->mst = KM_ST0 + ((float)ms + 0.5f) / 4; k->sst = km_mad(fold, n, ms, 4); if (k->sst < 0.5f) k->sst = 0.5f;
  k->mdb = KM_DB0 + ((float)md + 0.5f) / 2; k->sdb = km_mad(k->hdb, n, md, 2); if (k->sdb < 1) k->sdb = 1;
  k->stats_at = n;
}
// one 40 ms frame of k->x: its R (or 0 unvoiced / gate closed / no baseline yet) into the minute and the live value
static void km_frame(Kmec *k) {
  const float *x = k->x;
  float e0 = 0, f0 = 0;
  for (u32 n = 0; n < KM_N; n++) e0 += x[n] * x[n];
  if (e0 > 1e-9f && k->gate) {
    float r[KM_LAG_MAX + 2], el = 0, best = 0;
    for (u32 n = 0; n < KM_N; n++) el += x[KM_LAG_MIN + n] * x[KM_LAG_MIN + n];
    for (u32 L = KM_LAG_MIN; L <= KM_LAG_MAX; L++) {
      if (L > KM_LAG_MIN) { float a = x[L - 1], b = x[L + KM_N - 1]; el += b * b - a * a; }
      float c = 0; for (u32 n = 0; n < KM_N; n++) c += x[n] * x[n + L];
      r[L] = el > 0 ? c / km_sqrt(e0 * el) : 0;
      if (r[L] > best) best = r[L];
    }
    if (best >= 0.7f)   // the shortest lag that is a local peak near the best (no octave-down picks)
      for (u32 L = KM_LAG_MIN + 1; L < KM_LAG_MAX; L++) if (r[L] >= 0.8f * best && r[L] >= r[L - 1] && r[L] >= r[L + 1]) {
        float a = r[L - 1], b = r[L], c = r[L + 1], d = a - 2 * b + c, off = d < 0 ? 0.5f * (a - c) / d : 0;
        f0 = KM_RATE / ((float)L + off); break;
      }
  }
  float R = 0; s32 cv = 0;
  if (f0 > 0) {
    float st = 12 * km_log2(f0), db = 3.0103f * km_log2(e0 / KM_N + 1e-12f);   // 10 log10
    k->hst[km_bin(st, KM_ST0, 4)]++; k->hdb[km_bin(db, KM_DB0, 2)]++; k->nvoiced++;
    if (k->nvoiced >= KM_BASE) {
      if (k->nvoiced - k->stats_at >= 25 || k->stats_at < KM_BASE) km_stats(k);   // a second of speech: new medians
      if (st > k->m0 + 9.19f) st -= 12; else if (st < k->m0 - 8.84f) st += 12;
      R = ((st - k->mst) / k->sst + (db - k->mdb) / k->sdb) / 2;
      if (!(R == R)) R = 0;
      float c = R > 2 ? 2 : R < -2 ? -2 : R; if (c < 0) c /= 2;
      cv = (s32)(c * 1000);
    }
  }
  u32 i = k->frames % KM_MIN_FRAMES;
  k->sum += cv - k->contrib[i]; k->contrib[i] = (s16)cv; k->frames++;
  k->live[2] = k->live[1]; k->live[1] = k->live[0]; k->live[0] = R;
}
// 16 kHz samples in; gate = the voice gate's verdict for them
static void km_feed(Kmec *k, const s16 *in, u32 n, int gate) {
  k->gate = gate;
  for (u32 i = 0; i < n; i++) {
    k->hist[k->hn % KM_TAPS] = in[i] * (1.0f / 32768); k->hn++;
    if (k->hn % KM_DEC || k->hn < KM_TAPS) continue;
    float s = 0; for (u32 t = 0; t < KM_TAPS; t++) s += km_taps[t] * k->hist[(k->hn + t) % KM_TAPS];
    if (k->xn < KM_N + KM_LAG_MAX) k->x[k->xn++] = s;
    if (k->xn == KM_N + KM_LAG_MAX) {   // a frame: analyse, keep the tail its lags reach into
      km_frame(k);
      for (u32 j = 0; j < KM_LAG_MAX; j++) k->x[j] = k->x[KM_N + j];
      k->xn = KM_LAG_MAX;
    }
  }
}
// Results: *cal 0..100 (% of the speech the baseline needs; 100 = ready), *live R now × 100, *minute the last
// minute's kmečanje (R·s a minute) × 100 (over the time so far when under a minute; 0 before 10 s)
static void km_read(const Kmec *k, u32 *cal, s32 *live, s32 *minute) {
  u32 c = k->nvoiced * 100 / KM_BASE; *cal = c > 100 ? 100 : c;
  float b = k->live[0]; for (u32 j = 1; j < 3; j++) if (km_abs(k->live[j]) > km_abs(b)) b = k->live[j];
  if (b > 9.99f) b = 9.99f; else if (b < -9.99f) b = -9.99f;
  *live = (s32)(b * 100);
  u32 fr = k->frames < KM_MIN_FRAMES ? k->frames : KM_MIN_FRAMES;
  // sum: R × 1000 per 40 ms frame -> R·s = sum × 0.04 / 1000; a minute = fr × 0.04 / 60
  *minute = fr >= 250 ? (s32)((float)k->sum * 6.0f / (float)fr) : 0;
}

#endif
