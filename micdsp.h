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
#define MIC_GATE_MIN 120                    // mean |sample| below this is never speech (about -49 dBFS)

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

#endif
