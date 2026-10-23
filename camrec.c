// CamRec: War2Combat plugin that records each player's viewport, mouse position and microphone during a game, for
// the replay viewer (war2re/sim/web/viewer). Warcraft II BNE 2.02 (the War2Combat exe), Classic and Enhanced.
//
// Every pass of the in-game main loop (Game_Run 0x4209e0, call to Ui_AnimateResourceCounters at 0x420efd) it reads
// the viewport tile (g_ViewX/Y) and the mouse point (g_MousePos), and stores a sample when one changed, stamped
// with the sim tick (g_TickCount) and the milliseconds since that tick began. Samples go out in packets
// (format: README.md) two ways:
//   - UDP broadcast to port 34755, so a capture of the game (pcap) holds every player's camera;
//   - camrec\YYYYMMDD-HHMMSS-pN.w2c in the game folder, the same packets with a u16 length before each.
// Read-only towards the game: nothing it does reaches the sim or the game's own network traffic.
// The game ends where Game_Run returns (its only call, 0x42a4ce). Both hooks keep the call target they replace,
// so other plugins hooking the same calls still run.
//
// Microphone (multiplayer games, camrec.ini `mic=1`): a thread of its own records 16 kHz mono through winmm
// (loaded at run time), keeps only speech (voice gate, micdsp.h), encodes it as IMA ADPCM in 100 ms blocks stamped
// with tick + ms, and queues the packets; the main-loop hook only copies queued packets out (sendto / WriteFile),
// a bounded number per pass. The game thread never calls winmm and never waits on the microphone (except at most
// MIC_JOIN_MS at the end of a game). Anything failing (no winmm, no device, no thread, queue full) leaves the
// microphone off or drops audio; the cameras go on.
//
// Freestanding C (no CRT, no headers): builds with MinGW (Makefile) or clang + lld (build.sh).

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef short s16;
typedef int s32;
#define MICDSP_TYPES
#include "micdsp.h"

#define WINAPI __attribute__((stdcall))
#define IMPORT __declspec(dllimport)
#define EXPORT __declspec(dllexport)

typedef struct { u16 year, month, dow, day, hour, minute, second, ms; } SYSTEMTIME;
typedef struct { u16 family, port; u32 addr; u8 zero[8]; } SOCKADDR_IN;

IMPORT int WINAPI VirtualProtect(void *addr, u32 size, u32 prot, u32 *old);
IMPORT u32 WINAPI GetTickCount(void);
IMPORT void WINAPI GetLocalTime(SYSTEMTIME *t);
IMPORT u32 WINAPI GetModuleFileNameA(void *module, char *buf, u32 size);
IMPORT int WINAPI CreateDirectoryA(const char *path, void *sa);
IMPORT void *WINAPI CreateFileA(const char *name, u32 access, u32 share, void *sa, u32 disp, u32 flags, void *tmpl);
IMPORT int WINAPI WriteFile(void *h, const void *buf, u32 n, u32 *written, void *ov);
IMPORT int WINAPI CloseHandle(void *h);
IMPORT void *WINAPI LoadLibraryA(const char *name);
IMPORT void *WINAPI GetProcAddress(void *module, const char *name);
IMPORT void *WINAPI CreateThread(void *sa, u32 stack, u32 (WINAPI *fn)(void *), void *arg, u32 flags, u32 *id);
IMPORT void *WINAPI CreateEventA(void *sa, int manual, int initial, const char *name);
IMPORT u32 WINAPI WaitForSingleObject(void *h, u32 ms);
IMPORT void WINAPI Sleep(u32 ms);
IMPORT u32 WINAPI GetPrivateProfileIntA(const char *app, const char *key, int def, const char *file);
IMPORT u32 WINAPI GetPrivateProfileStringA(const char *app, const char *key, const char *def, char *out, u32 n, const char *file);
IMPORT int WINAPI WSAStartup(u16 version, void *data);
IMPORT u32 WINAPI socket(int af, int type, int proto);
IMPORT int WINAPI setsockopt(u32 s, int level, int name, const void *val, int len);
IMPORT int WINAPI ioctlsocket(u32 s, int cmd, u32 *arg);
IMPORT int WINAPI sendto(u32 s, const void *buf, int len, int flags, const void *to, int tolen);
IMPORT int WINAPI closesocket(u32 s);

#define INVALID_HANDLE ((void *)-1)
#define INVALID_SOCK 0xffffffffu
#define CAM_PORT 34755

// ---- game addresses (Warcraft II BNE.exe 2.02, image base 0x400000)
#define G8(a) (*(volatile u8 *)(a))
#define G16(a) (*(volatile u16 *)(a))
#define G32(a) (*(volatile u32 *)(a))
#define A_TickCount 0x4ace78u        // u32, sim ticks since Game_Run started (0 at start)
#define A_ViewX 0x4abefau            // u16, viewport top-left tile
#define A_ViewY 0x4abef8u
#define A_MousePos 0x4d5248u         // s16[2], cursor hot spot in screen pixels (640x480)
#define A_LocalPlayer 0x4acb18u      // u8
#define A_LocalPeer 0x4ce539u        // u8, network peer index (8 = none)
#define A_LocalAddr 0x4cdea0u        // 16 bytes, local IPX address record (node at +4)
#define A_MapName 0x4ad920u          // char[32] g_LobbyMapName (g_MapName 0x4abb0c is empty in game)
#define A_MapSize 0x4acbdcu          // u16 tiles
#define A_ExtendedMode 0x4ae21cu     // u32
#define A_IsMultiplayer 0x4b497eu    // u8
#define A_SyncRngState 0x4d409cu     // u32
#define A_ViewTilesW 0x496e7cu       // u16, map viewport size in tiles
#define A_ViewTilesH 0x496e7eu
#define A_MapViewRect 0x4ae838u      // s16[4] x1,y1,x2,y2: map viewport on screen
#define A_MinimapRect 0x49f548u      // s16[4]
#define CALL_LOOP 0x420efdu          // Game_Run main loop: call Ui_AnimateResourceCounters
#define CALL_RUN 0x42a4ceu           // the call to Game_Run
#define FN_ShowMessageTimed 0x42cd00u   // cdecl (const char *text, u32 ms; 0 = 7 s): the game's message lines
#define A_MapMsgLines 0x4b3f88u      // char *[12]: MapMsg_Init 0x42c9b0 (Game_InitScenario) .. MapMsg_Free (Game_EndScenario)
#define A_MapMsgFont 0x4d4fe0u       // the font Ui_AddMessageLine selects

// ---- packet format (README.md)
enum { K_START = 1, K_SAMPLES = 2, K_END = 3, K_MICINFO = 4, K_AUDIO = 5 };
#define HDR 16
#define SAMPLE 12
#define MAX_SAMPLES 100
#define FLUSH_MS 200        // samples packet at least this often while something moves
#define START_MS 5000       // header repeated (a capture may begin late, UDP may drop it)
#define MIN_GAP_MS 8        // at most ~120 samples per second

static int active;
static u32 session, seq;
static void *file = INVALID_HANDLE;
static u32 sock = INVALID_SOCK;
static int wsa_ok;
static u8 pkt[HDR + 4 + MAX_SAMPLES * SAMPLE];
static u32 nsamples;
static u32 tick_last, tick_ms, sample_ms, flush_ms, start_ms, begin_ms;
static int have_last;
static u8 last_vx, last_vy;
static s16 last_mx, last_my;
static SYSTEMTIME begin_time;
static u32 begin_rng;
static char game_dir[280];          // ...\ (with the separator)
static u32 game_dir_len;

static void put16(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void put32(u8 *p, u32 v) { put16(p, v); put16(p + 2, v >> 16); }
static void copy(u8 *d, const volatile u8 *s, u32 n) { while (n--) *d++ = *s++; }
static void zero(u8 *d, u32 n) { while (n--) *d++ = 0; }
static char *append(char *d, const char *s) { while (*s) *d++ = *s++; *d = 0; return d; }
static char *append_n(char *d, const char *s, u32 n) { while (n-- && *s) *d++ = *s++; *d = 0; return d; }
static char *append_num(char *d, u32 v, int digits) {
  for (int i = digits - 1; i >= 0; i--, v /= 10) d[i] = (char)('0' + v % 10);
  d[digits] = 0; return d + digits;
}
static char *append_dec(char *d, u32 v) { char t[12]; int n = 0; do t[n++] = (char)('0' + v % 10); while (v /= 10); while (n) *d++ = t[--n]; *d = 0; return d; }

static void header(u8 *p, u32 kind) {
  p[0] = 'W'; p[1] = '2'; p[2] = 'C'; p[3] = 'M';
  p[4] = 1; p[5] = (u8)kind; p[6] = G8(A_LocalPlayer); p[7] = G8(A_LocalPeer);
  put32(p + 8, session); put16(p + 12, seq++); put16(p + 14, 0);
}

static void emit_to(const u8 *p, u32 len, int bcast) {
  if (bcast && sock != INVALID_SOCK) {
    SOCKADDR_IN to; zero((u8 *)&to, sizeof to);
    to.family = 2; to.port = (u16)(CAM_PORT >> 8 | (CAM_PORT & 0xff) << 8); to.addr = 0xffffffffu;
    sendto(sock, p, (int)len, 0, &to, sizeof to);
  }
  if (file != INVALID_HANDLE) {
    u8 n[2]; u32 w; put16(n, len);
    WriteFile(file, n, 2, &w, 0);
    WriteFile(file, p, len, &w, 0);
  }
}
static void emit(const u8 *p, u32 len) { emit_to(p, len, 1); }

// ---------------------------------------------------------------- configuration (camrec.ini next to the exe)
static int cfg_mic = 1, cfg_mic_bcast = 1, cfg_mic_notify = 1, cfg_mic_gate = 1;
static char cfg_mic_device[64];
static const char ini_template[] =
  "; CamRec settings (camrec.w2p). Read when a game starts.\r\n"
  "[camrec]\r\n"
  "; 1 = record your microphone during multiplayer games (for the replay viewer), 0 = do not\r\n"
  "mic=1\r\n"
  "; part of the microphone's name (see camrec\\mic-devices.txt); empty = the Windows default recording device\r\n"
  "mic_device=\r\n"
  "; 1 = also send your voice over the LAN (a capture of the game then holds everyone's), 0 = only to the file\r\n"
  "mic_broadcast=1\r\n"
  "; 1 = keep only the moments someone talks, 0 = keep everything (bigger files)\r\n"
  "mic_gate=1\r\n"
  "; 1 = a game message when the microphone starts (or fails)\r\n"
  "mic_notify=1\r\n";
static void read_config(void) {
  char ini[300];
  if (!game_dir_len) return;
  append(append(ini, game_dir), "camrec.ini");
  void *f = CreateFileA(ini, 0x40000000u /*GENERIC_WRITE*/, 0, 0, 1 /*CREATE_NEW: only if missing*/, 0x80u, 0);
  if (f != INVALID_HANDLE) { u32 w; WriteFile(f, ini_template, sizeof ini_template - 1, &w, 0); CloseHandle(f); }
  cfg_mic = GetPrivateProfileIntA("camrec", "mic", 1, ini) != 0;
  cfg_mic_bcast = GetPrivateProfileIntA("camrec", "mic_broadcast", 1, ini) != 0;
  cfg_mic_gate = GetPrivateProfileIntA("camrec", "mic_gate", 1, ini) != 0;
  cfg_mic_notify = GetPrivateProfileIntA("camrec", "mic_notify", 1, ini) != 0;
  cfg_mic_device[0] = 0;
  GetPrivateProfileStringA("camrec", "mic_device", "", cfg_mic_device, sizeof cfg_mic_device, ini);
  cfg_mic_device[sizeof cfg_mic_device - 1] = 0;
}

// ---------------------------------------------------------------- tick timeline (main thread writes, mic reads)
// The wall time (GetTickCount) at which each tick began, the last 256 ticks: the microphone thread turns the
// time of a block's first sample into tick + ms with it.
#define TH_N 256
static volatile u32 th_tick[TH_N], th_ms[TH_N], th_head;
static void th_note(u32 tick, u32 ms) {
  u32 i = th_head & (TH_N - 1);
  th_ms[i] = ms; th_tick[i] = tick;
  MQ_BARRIER(); th_head = th_head + 1;
}
static void th_lookup(u32 wall, u32 *tick, u32 *ms) {
  u32 h = th_head, k;
  *tick = 0; *ms = 0;
  if (!h) return;
  MQ_BARRIER();
  for (k = 1; k <= h && k < TH_N; k++) {
    u32 i = (h - k) & (TH_N - 1), m = th_ms[i];
    *tick = th_tick[i];
    if ((s32)(wall - m) >= 0) { u32 d = wall - m; *ms = d > 0xffff ? 0xffff : d; return; }
  }
  // older than the timeline: the oldest tick, ms 0
}

// ---------------------------------------------------------------- microphone (its own thread)
enum { MS_OFF = 0, MS_STARTING = 1, MS_RECORDING = 2, MS_UNAVAILABLE = 3, MS_NO_DEVICE = 4, MS_LOST = 5, MS_STOPPED = 6 };
#define MIC_BUFS 16                  // 1.6 s of buffers queued at the driver
#define MIC_JOIN_MS 300              // longest the game waits for the thread at the end of a game
#define MIC_RETRY_MS 3000            // reopen after a failure / lost device
#define MIC_STALL_MS 3000            // no buffer for this long: the device is gone
#define MIC_SILENT_SAMPLES (20 * MIC_RATE)
#define MIC_FLAG_GATE 1
#define MIC_FLAG_BCAST 2
#define MIC_FLAG_SILENT 4

typedef struct { char *data; u32 len, recorded, user, flags, loops; void *next; u32 reserved; } WAVEHDR;
typedef struct { u16 mid, pid; u32 version; char name[32]; u32 formats; u16 channels, reserved; } WAVEINCAPSA;
typedef u32 (WINAPI *PFwaveInGetNumDevs)(void);
typedef u32 (WINAPI *PFwaveInGetDevCapsA)(u32 id, WAVEINCAPSA *caps, u32 size);
typedef u32 (WINAPI *PFwaveInOpen)(void **h, u32 id, const void *fmt, u32 cb, u32 inst, u32 flags);
typedef u32 (WINAPI *PFwaveInHdr)(void *h, WAVEHDR *hdr, u32 size);
typedef u32 (WINAPI *PFwaveInH)(void *h);
typedef u32 (WINAPI *PFwaveInMessage)(void *h, u32 msg, u32 p1, u32 p2);
static struct {
  int loaded;
  PFwaveInGetNumDevs getNumDevs; PFwaveInGetDevCapsA getDevCaps; PFwaveInOpen open; PFwaveInHdr prepare, unprepare, add;
  PFwaveInH start, reset, close; PFwaveInMessage message;
} wi;

static Mq mq;                                   // mic thread -> main loop
static void *mic_thread;                        // handle while a thread exists (also one that did not stop in time)
static volatile u32 mic_stop, mic_state, mic_flags, mic_peak, mic_blocks, mic_drops;
static char mic_name[32];                       // written by the thread before it sets MS_RECORDING
// thread-private
static void *mic_h, *mic_ev;
static WAVEHDR mic_hdr[MIC_BUFS];
static s16 mic_buf[MIC_BUFS][MIC_BLOCK];
static u32 mic_listed, mic_next, mic_phase, mic_retry_at, mic_last_buf_ms, mic_base_ms, mic_samples;
static s32 mic_off[32]; static u32 mic_noff;   // clock: (wall ms * 16 - sample index) of recent buffers
static Gate mic_gate;
static Adpcm mic_enc;
static s16 mic_frame[MIC_FRAME]; static u32 mic_frame_n;
static s16 mic_pre[MIC_PREROLL][MIC_FRAME]; static u32 mic_pre_n, mic_pre_at;
static int mic_seg, mic_seg_first;
static u8 mic_block[MIC_BLOCK / 2]; static u32 mic_block_n, mic_block_idx; static Adpcm mic_block_st;

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int contains_ci(const char *hay, const char *needle) {
  if (!*needle) return 0;
  for (; *hay; hay++) { const char *a = hay, *b = needle; while (*a && *b && lower(*a) == lower(*b)) a++, b++; if (!*b) return 1; }
  return 0;
}
static int winmm_load(void) {
  if (wi.loaded) return wi.loaded > 0;
  wi.loaded = -1;
  void *m = LoadLibraryA("winmm.dll");
  if (!m) return 0;
  wi.getNumDevs = (PFwaveInGetNumDevs)GetProcAddress(m, "waveInGetNumDevs");
  wi.getDevCaps = (PFwaveInGetDevCapsA)GetProcAddress(m, "waveInGetDevCapsA");
  wi.open = (PFwaveInOpen)GetProcAddress(m, "waveInOpen");
  wi.prepare = (PFwaveInHdr)GetProcAddress(m, "waveInPrepareHeader");
  wi.unprepare = (PFwaveInHdr)GetProcAddress(m, "waveInUnprepareHeader");
  wi.add = (PFwaveInHdr)GetProcAddress(m, "waveInAddBuffer");
  wi.start = (PFwaveInH)GetProcAddress(m, "waveInStart");
  wi.reset = (PFwaveInH)GetProcAddress(m, "waveInReset");
  wi.close = (PFwaveInH)GetProcAddress(m, "waveInClose");
  wi.message = (PFwaveInMessage)GetProcAddress(m, "waveInMessage");   // optional (the default device's name)
  if (!wi.getNumDevs || !wi.getDevCaps || !wi.open || !wi.prepare || !wi.unprepare || !wi.add || !wi.start || !wi.reset || !wi.close) return 0;
  wi.loaded = 1;
  return 1;
}
static void dev_name(u32 id, char *out) {   // 32 bytes
  WAVEINCAPSA caps; zero((u8 *)&caps, sizeof caps);
  out[0] = 0;
  if (wi.getDevCaps(id, &caps, sizeof caps) == 0) { caps.name[31] = 0; append_n(out, caps.name, 31); }
}
// camrec\mic-devices.txt: every recording device, the default one and the one used.
static void write_device_list(u32 chosen, u32 dflt) {
  char path[320], line[96]; u32 w, n = wi.getNumDevs();
  if (!game_dir_len) return;
  append(append(path, game_dir), "camrec\\mic-devices.txt");
  void *f = CreateFileA(path, 0x40000000u, 1, 0, 2 /*CREATE_ALWAYS*/, 0x80u, 0);
  if (f == INVALID_HANDLE) return;
  char *e = append(line, "CamRec recording devices (camrec.ini: mic_device = part of a name)\r\n");
  WriteFile(f, line, (u32)(e - line), &w, 0);
  for (u32 i = 0; i < n && i < 64; i++) {
    char nm[32]; dev_name(i, nm);
    e = append(line, i == chosen ? "* " : "  ");
    e = append_dec(e, i); e = append(e, ": "); e = append(e, nm);
    if (i == dflt) e = append(e, "  (Windows default)");
    e = append(e, "\r\n");
    WriteFile(f, line, (u32)(e - line), &w, 0);
  }
  if (!n) { e = append(line, "(none)\r\n"); WriteFile(f, line, (u32)(e - line), &w, 0); }
  CloseHandle(f);
}
static void mic_close(void) {
  if (mic_h) {
    wi.reset(mic_h);                                 // returns every queued buffer
    for (u32 i = 0; i < MIC_BUFS; i++) if (mic_hdr[i].flags & 2 /*WHDR_PREPARED*/) wi.unprepare(mic_h, &mic_hdr[i], sizeof mic_hdr[i]);
    wi.close(mic_h);
    mic_h = 0;
  }
  if (mic_ev) { CloseHandle(mic_ev); mic_ev = 0; }
}
static int mic_open(void) {
  if (!winmm_load()) { mic_state = MS_UNAVAILABLE; return 0; }
  u32 n = wi.getNumDevs(), dev = 0xffffffffu /*WAVE_MAPPER*/, flags = 0x50000u /*CALLBACK_EVENT*/, dflt = 0xffffffffu, st = 0;
  if (wi.message && wi.message((void *)0xffffffffu, 0x2015 /*DRVM_MAPPER_PREFERRED_GET*/, (u32)&dflt, (u32)&st) != 0) dflt = 0xffffffffu;
  for (u32 i = 0; i < n && i < 64 && cfg_mic_device[0]; i++) {
    char nm[32]; dev_name(i, nm);
    if (contains_ci(nm, cfg_mic_device)) { dev = i; flags |= 4 /*WAVE_MAPPED: convert the format for that device*/; break; }
  }
  if (!mic_listed) { mic_listed = 1; write_device_list(dev != 0xffffffffu ? dev : dflt, dflt); }
  if (!n) { mic_state = MS_NO_DEVICE; return 0; }
  u8 fmt[18];   // WAVEFORMATEX: PCM, mono, 16 kHz, 16-bit
  put16(fmt, 1); put16(fmt + 2, 1); put32(fmt + 4, MIC_RATE); put32(fmt + 8, MIC_RATE * 2); put16(fmt + 12, 2); put16(fmt + 14, 16); put16(fmt + 16, 0);
  mic_ev = CreateEventA(0, 0, 0, 0);
  if (!mic_ev) { mic_state = MS_UNAVAILABLE; return 0; }
  void *h = 0;
  if (wi.open(&h, dev, fmt, (u32)mic_ev, 0, flags) != 0 || !h) { mic_h = 0; mic_close(); mic_state = MS_NO_DEVICE; return 0; }
  mic_h = h;
  for (u32 i = 0; i < MIC_BUFS; i++) {
    zero((u8 *)&mic_hdr[i], sizeof mic_hdr[i]);
    mic_hdr[i].data = (char *)mic_buf[i]; mic_hdr[i].len = sizeof mic_buf[i];
    if (wi.prepare(h, &mic_hdr[i], sizeof mic_hdr[i]) != 0 || wi.add(h, &mic_hdr[i], sizeof mic_hdr[i]) != 0) { mic_close(); mic_state = MS_NO_DEVICE; return 0; }
  }
  if (wi.start(h) != 0) { mic_close(); mic_state = MS_NO_DEVICE; return 0; }
  char nm[32]; dev_name(dev != 0xffffffffu ? dev : dflt, nm);
  if (!nm[0]) append(nm, "default");
  zero((u8 *)mic_name, sizeof mic_name); append_n(mic_name, nm, 31);
  mic_next = 0; mic_last_buf_ms = GetTickCount();
  MQ_BARRIER(); mic_state = MS_RECORDING;
  return 1;
}

// One block packet (up to 100 ms) into the queue; dropped when the queue is full.
static void mic_block_flush(int end) {
  if (!mic_block_n && !end) return;
  MqSlot *s = mq_reserve(&mq);
  if (s) {
    u32 wall_rel = 0, tick, ms;
    if (mic_noff) {   // wall time of the block's first sample: best (smallest-latency) clock offset of recent buffers
      s32 best = mic_off[0];
      for (u32 i = 1; i < mic_noff && i < 32; i++) if (mic_off[i] < best) best = mic_off[i];
      s32 t16 = best + (s32)mic_block_idx; wall_rel = t16 > 0 ? (u32)t16 / 16 : 0;
    }
    th_lookup(mic_base_ms + wall_rel, &tick, &ms);
    u8 *d = s->data; u32 bytes = (mic_block_n + 1) / 2;
    put32(d, tick); put16(d + 4, ms); put16(d + 6, (mic_seg_first ? 1 : 0) | (end ? 2 : 0));
    put32(d + 8, mic_block_idx); put16(d + 12, mic_block_n); put16(d + 14, (u16)mic_block_st.pred);
    d[16] = (u8)mic_block_st.index; d[17] = 0; put16(d + 18, 0);
    if (bytes > MQ_DATA - 20) bytes = MQ_DATA - 20;
    copy(d + 20, mic_block, bytes);
    s->kind = K_AUDIO; s->len = (u16)(20 + bytes);
    mq_push(&mq);
    mic_blocks = mic_blocks + 1;
  } else mic_drops = mic_drops + 1;
  mic_seg_first = 0; mic_block_n = 0;
}
static void mic_block_add(const s16 *fr, u32 idx) {
  if (!mic_block_n) { mic_block_idx = idx; mic_block_st = mic_enc; }
  adpcm_encode(&mic_enc, fr, MIC_FRAME, mic_block + mic_block_n / 2);
  mic_block_n += MIC_FRAME;
  if (mic_block_n >= MIC_BLOCK) mic_block_flush(0);
}
static void mic_frame_done(const s16 *fr, u32 idx) {
  u32 lv = frame_level(fr, MIC_FRAME);
  if (lv > mic_peak) mic_peak = lv;
  if (idx < MIC_SILENT_SAMPLES && idx + MIC_FRAME >= MIC_SILENT_SAMPLES && mic_peak <= 2) mic_flags = mic_flags | MIC_FLAG_SILENT;
  int open = cfg_mic_gate ? gate_feed(&mic_gate, lv) : 1;
  if (open && !mic_seg) {   // speech starts: the pre-roll frames first
    mic_seg = 1; mic_seg_first = 1; mic_block_n = 0;
    u32 k = mic_pre_n < MIC_PREROLL ? mic_pre_n : MIC_PREROLL, first = (mic_pre_at + MIC_PREROLL - k) % MIC_PREROLL;
    mic_enc.pred = k ? mic_pre[first][0] : fr[0]; mic_enc.index = 16;
    for (u32 j = 0; j < k; j++) mic_block_add(mic_pre[(first + j) % MIC_PREROLL], idx - (k - j) * MIC_FRAME);
    mic_pre_n = 0;
    mic_block_add(fr, idx);
  } else if (open) mic_block_add(fr, idx);
  else {
    if (mic_seg) { mic_block_flush(1); mic_seg = 0; }
    s16 *p = mic_pre[mic_pre_at]; for (u32 i = 0; i < MIC_FRAME; i++) p[i] = fr[i];
    mic_pre_at = (mic_pre_at + 1) % MIC_PREROLL; if (mic_pre_n < MIC_PREROLL) mic_pre_n++;
  }
}
static void mic_samples_in(const s16 *x, u32 n) {
  for (u32 i = 0; i < n; i++) {
    mic_frame[mic_frame_n++] = x[i];
    if (mic_frame_n == MIC_FRAME) { mic_frame_done(mic_frame, mic_samples + i + 1 - MIC_FRAME); mic_frame_n = 0; }
  }
  mic_samples += n;
}
// Finished buffers, in order: samples in, clock point, back to the driver. 0 = the device failed.
static int mic_harvest(void) {
  u32 now = GetTickCount();
  for (u32 k = 0; k < MIC_BUFS; k++) {
    WAVEHDR *h = &mic_hdr[mic_next];
    if (!(h->flags & 1 /*WHDR_DONE*/)) break;
    u32 n = h->recorded / 2; if (n > MIC_BLOCK) n = MIC_BLOCK;
    // clock point first (the blocks these samples finish are stamped with it): this buffer's last sample ~ now
    mic_off[mic_noff++ & 31] = (s32)((now - mic_base_ms) * 16u - (mic_samples + n));
    if (mic_noff > 64) mic_noff = 32 + (mic_noff & 31);
    mic_samples_in(mic_buf[mic_next], n);
    h->flags &= ~1u; h->recorded = 0;
    if (wi.add(mic_h, h, sizeof *h) != 0) return 0;
    mic_next = (mic_next + 1) % MIC_BUFS; mic_last_buf_ms = now;
  }
  return now - mic_last_buf_ms < MIC_STALL_MS;
}
// One step of the microphone thread; 1 when it is finished. (Exported for the test harness, which has no threads.)
EXPORT int camrec_mic_step(void) {
  if (mic_stop) { if (mic_phase == 1) { mic_block_flush(mic_seg); mic_seg = 0; } mic_close(); if (mic_state == MS_RECORDING) mic_state = MS_STOPPED; return 1; }
  if (mic_phase == 0) {          // open
    if (mic_open()) mic_phase = 1;
    else { mic_phase = 2; mic_retry_at = GetTickCount() + MIC_RETRY_MS; if (mic_state == MS_UNAVAILABLE) return 1; }
  } else if (mic_phase == 1) {   // record
    if (!mic_harvest()) {
      if (mic_seg) { mic_block_flush(1); mic_seg = 0; }
      mic_close(); mic_state = MS_LOST; mic_phase = 2; mic_retry_at = GetTickCount() + MIC_RETRY_MS;
    }
  } else if ((s32)(GetTickCount() - mic_retry_at) >= 0) mic_phase = 0;   // retry
  return 0;
}
static u32 WINAPI mic_main(void *arg) {
  (void)arg;
  while (!camrec_mic_step()) { if (mic_phase == 1 && mic_ev) WaitForSingleObject(mic_ev, 100); else Sleep(100); }
  return 0;
}
static void mic_begin(void) {
  if (mic_thread && WaitForSingleObject(mic_thread, 0) == 0) { CloseHandle(mic_thread); mic_thread = 0; }
  mic_flags = (cfg_mic_gate ? MIC_FLAG_GATE : 0) | (cfg_mic_bcast ? MIC_FLAG_BCAST : 0);
  if (!cfg_mic || !G8(A_IsMultiplayer)) { if (!mic_thread) mic_state = MS_OFF; return; }
  if (mic_thread) { mic_state = MS_UNAVAILABLE; return; }   // last game's thread never stopped: leave it alone
  mq.head = mq.tail = 0;
  mic_stop = 0; mic_phase = 0; mic_listed = 0; mic_peak = 0; mic_blocks = 0; mic_drops = 0; mic_name[0] = 0;
  mic_base_ms = GetTickCount(); mic_samples = 0; mic_noff = 0; mic_frame_n = 0; mic_pre_n = 0; mic_pre_at = 0;
  mic_seg = 0; mic_block_n = 0; zero((u8 *)&mic_gate, sizeof mic_gate); mic_enc.pred = 0; mic_enc.index = 0;
  mic_state = MS_STARTING;
  u32 id;
  mic_thread = CreateThread(0, 64 * 1024, mic_main, 0, 0, &id);
  if (!mic_thread) mic_state = MS_UNAVAILABLE;
}
static void send_micinfo(void);
static void mic_drain(u32 max) {   // main thread: queued packets out
  static u8 p[HDR + MQ_DATA];
  MqSlot *s;
  while (max-- && (s = mq_peek(&mq))) {
    header(p, s->kind); copy(p + HDR, s->data, s->len);
    emit_to(p, HDR + s->len, cfg_mic_bcast);
    mq_pop(&mq);
  }
}
static void mic_end(void) {
  if (mic_thread) {
    mic_stop = 1;
    if (WaitForSingleObject(mic_thread, MIC_JOIN_MS) == 0) { CloseHandle(mic_thread); mic_thread = 0; }
    // else: the thread is stuck in the driver; mic_begin will not start another until it ends
  }
  mic_drain(MQ_SLOTS);
  send_micinfo();
}

// ---- game messages (main thread, in the game loop, like the game's own "not enough gold" lines)
static u32 notified;
static void notify(const char *text) {
  if (!cfg_mic_notify) return;
  // only with the message lines allocated and a font (always so inside Game_Run; checked anyway)
  for (u32 i = 0; i < 12; i++) if (!G32(A_MapMsgLines + 4 * i)) return;
  if (!G32(A_MapMsgFont)) return;
  static char msg[96]; zero((u8 *)msg, sizeof msg); append_n(msg, text, sizeof msg - 1);
  ((void (*)(const char *, u32))FN_ShowMessageTimed)(msg, 0);
}
static void mic_notify(u32 now) {
  if (!cfg_mic || !G8(A_IsMultiplayer) || now - begin_ms < 1500) return;
  u32 st = mic_state; char t[96];
  if (!(notified & 1) && st == MS_RECORDING) {
    notified |= 1; append(append(append(t, "CamRec: recording microphone ("), mic_name), ")"); notify(t);
  } else if (!(notified & 2) && (st == MS_UNAVAILABLE || st == MS_NO_DEVICE)) {
    notified |= 2; notify(st == MS_NO_DEVICE ? "CamRec: no microphone found, not recording it" : "CamRec: microphone unavailable, not recording it");
  }
  if (!(notified & 4) && (mic_flags & MIC_FLAG_SILENT)) { notified |= 4; append(append(append(t, "CamRec: microphone ("), mic_name), ") is silent - muted?"); notify(t); }
}

static void send_micinfo(void) {
  u8 p[HDR + 52]; zero(p, sizeof p);
  header(p, K_MICINFO);
  p[16] = (u8)mic_state; p[17] = 1 /*IMA ADPCM 4-bit mono*/; put16(p + 18, MIC_RATE); put16(p + 20, MIC_BLOCK);
  put16(p + 22, mic_flags); put32(p + 24, mic_peak); put32(p + 28, mic_blocks); put32(p + 32, mic_drops);
  if (mic_state == MS_RECORDING || mic_state == MS_STOPPED || mic_state == MS_LOST) copy(p + 36, (const volatile u8 *)mic_name, 31);
  emit(p, sizeof p);
}

static void send_start(void) {
  u8 p[104]; zero(p, sizeof p);
  header(p, K_START);
  copy(p + 16, (const volatile u8 *)A_LocalAddr, 16);
  put16(p + 32, G16(A_MapSize));
  p[34] = G32(A_ExtendedMode) != 0;
  p[35] = G8(A_IsMultiplayer);
  put16(p + 36, G16(A_ViewTilesW));
  put16(p + 38, G16(A_ViewTilesH));
  copy(p + 40, (const volatile u8 *)A_MapViewRect, 8);
  copy(p + 48, (const volatile u8 *)A_MinimapRect, 8);
  put32(p + 56, begin_rng);
  put16(p + 60, begin_time.year); put16(p + 62, begin_time.month); put16(p + 64, begin_time.day);
  put16(p + 66, begin_time.hour); put16(p + 68, begin_time.minute); put16(p + 70, begin_time.second);
  copy(p + 72, (const volatile u8 *)A_MapName, 31);
  emit(p, sizeof p);
  send_micinfo();
  start_ms = GetTickCount();
}

static void flush(void) {
  if (!nsamples) return;
  header(pkt, K_SAMPLES);
  put16(pkt + 16, nsamples); put16(pkt + 18, 0);
  emit(pkt, HDR + 4 + nsamples * SAMPLE);
  nsamples = 0;
  flush_ms = GetTickCount();
}

static void find_game_dir(void) {
  u32 n = GetModuleFileNameA(0, game_dir, 260);
  if (!n || n >= 260) { game_dir[0] = 0; game_dir_len = 0; return; }
  while (n && game_dir[n - 1] != '\\' && game_dir[n - 1] != '/') n--;
  game_dir[n] = 0; game_dir_len = n;
}

static void open_file(void) {
  char path[300];
  if (!game_dir_len) return;
  char *e = append(append(path, game_dir), "camrec");
  CreateDirectoryA(path, 0);
  e = append(e, "\\");
  e = append_num(e, begin_time.year, 4); e = append_num(e, begin_time.month, 2); e = append_num(e, begin_time.day, 2);
  e = append(e, "-");
  e = append_num(e, begin_time.hour, 2); e = append_num(e, begin_time.minute, 2); e = append_num(e, begin_time.second, 2);
  e = append(e, "-p"); e = append_num(e, G8(A_LocalPlayer), 1);
  append(e, ".w2c");
  file = CreateFileA(path, 0x40000000u /*GENERIC_WRITE*/, 1 /*FILE_SHARE_READ*/, 0, 2 /*CREATE_ALWAYS*/,
                     0x80u /*NORMAL*/, 0);
  if (file != INVALID_HANDLE) {
    u8 h[8] = {'W', '2', 'C', 'F', 1, 0, 0, 0}; u32 w;
    WriteFile(file, h, 8, &w, 0);
  }
}

static void open_socket(void) {
  if (!G8(A_IsMultiplayer)) return;
  if (!wsa_ok) { static u8 wsa[512]; if (WSAStartup(0x0202, wsa)) return; wsa_ok = 1; }
  sock = socket(2 /*AF_INET*/, 2 /*SOCK_DGRAM*/, 17 /*UDP*/);
  if (sock == INVALID_SOCK) return;
  u32 on = 1;
  setsockopt(sock, 0xffff /*SOL_SOCKET*/, 0x20 /*SO_BROADCAST*/, &on, 4);
  ioctlsocket(sock, (int)0x8004667eu /*FIONBIO*/, &on);
}

static void cam_begin(void) {
  GetLocalTime(&begin_time);
  begin_rng = G32(A_SyncRngState);
  session = GetTickCount() ^ begin_rng ^ (u32)G8(A_LocalPlayer) << 24;
  seq = 0; nsamples = 0; have_last = 0; notified = 0;
  tick_last = G32(A_TickCount); tick_ms = begin_ms = GetTickCount();
  th_head = 0; th_note(tick_last, tick_ms);
  find_game_dir();
  read_config();
  open_file();
  open_socket();
  active = 1;
  mic_begin();
  send_start();
}

static void cam_end(void) {
  if (!active) return;
  flush();
  mic_end();
  u8 p[HDR + 4]; header(p, K_END); put32(p + 16, G32(A_TickCount));
  emit(p, sizeof p);
  if (file != INVALID_HANDLE) CloseHandle(file);
  if (sock != INVALID_SOCK) closesocket(sock);
  file = INVALID_HANDLE; sock = INVALID_SOCK; active = 0;
}

static void cam_sample(void) {
  u32 tick = G32(A_TickCount), now;
  if (active && tick < tick_last) cam_end();   // a new game without Game_Run returning through us
  if (!active) cam_begin();
  now = GetTickCount();
  if (tick != tick_last) { tick_last = tick; tick_ms = now; th_note(tick, now); }
  u8 vx = (u8)G16(A_ViewX), vy = (u8)G16(A_ViewY);
  s16 mx = (s16)G16(A_MousePos), my = (s16)G16(A_MousePos + 2);
  int changed = !have_last || vx != last_vx || vy != last_vy || mx != last_mx || my != last_my;
  if (changed && (!have_last || now - sample_ms >= MIN_GAP_MS)) {
    u8 *s = pkt + HDR + 4 + nsamples * SAMPLE;
    u32 ms = now - tick_ms;
    put32(s, tick); put16(s + 4, ms > 0xffff ? 0xffff : ms); s[6] = vx; s[7] = vy; put16(s + 8, (u16)mx); put16(s + 10, (u16)my);
    nsamples++; sample_ms = now; have_last = 1;
    last_vx = vx; last_vy = vy; last_mx = mx; last_my = my;
  }
  if (nsamples == MAX_SAMPLES || (nsamples && now - flush_ms >= FLUSH_MS)) flush();
  mic_drain(8);
  if (now - start_ms >= START_MS) send_start();
  mic_notify(now);
}

// ---- hooks
static void *patch_call(u32 at, void *fn) {   // rewrite the rel32 of the call at `at`; returns the old target
  u8 *p = (u8 *)at; u32 old;
  VirtualProtect(p, 5, 0x40 /*PAGE_EXECUTE_READWRITE*/, &old);
  u32 prev = at + 5 + *(u32 *)(p + 1);
  p[0] = 0xe8; *(u32 *)(p + 1) = (u32)fn - at - 5;
  VirtualProtect(p, 5, old, &old);
  return (void *)prev;
}

static void (*orig_loop)(void);
static u32 (*orig_run)(void);
static void loop_hook(void) { orig_loop(); cam_sample(); }
static u32 run_hook(void) { u32 r = orig_run(); cam_end(); return r; }

EXPORT void w2p_init(void) {
  orig_loop = (void (*)(void))patch_call(CALL_LOOP, (void *)loop_hook);
  orig_run = (u32 (*)(void))patch_call(CALL_RUN, (void *)run_hook);
}

int WINAPI DllMainCRTStartup(void *inst, u32 reason, void *reserved) { (void)inst; (void)reason; (void)reserved; return 1; }
