// CamRec: War2Combat plugin that records each player's viewport, mouse position and microphone during a game, for
// the replay viewer (war2re/sim/web/viewer). Warcraft II BNE 2.02 (the War2Combat exe), Classic and Enhanced.
//
// Every pass of the in-game main loop (Game_Run 0x4209e0, call to Ui_AnimateResourceCounters at 0x420efd) it reads
// the viewport tile (g_ViewX/Y) and the mouse point (g_MousePos), and stores a sample when one changed, stamped
// with the sim tick (g_TickCount) and the milliseconds since that tick began. Samples go out in packets
// (format: README.md) two ways:
//   - UDP broadcast to port 34755, so a capture of the game (pcap) holds every player's camera;
//   - camrec\YYYYMMDD-HHMMSS-pN.w2c in the game folder, the same packets with a u16 length before each.
// It also notes the input Game_Run takes from the game's input queue (key presses and releases with the typed
// character, mouse buttons and double clicks: the call to Ui_GetInputEvent at 0x41c763) and when the drag box
// goes up and down (g_DragStart / g_DragState), as input packets.
// Read-only towards the game: nothing it does reaches the sim or the game's own network traffic.
// The game ends where Game_Run returns (its only call, 0x42a4ce). The hooks keep the call target they replace,
// so other plugins hooking the same calls still run.
//
// Microphone (multiplayer games, camrec.ini `mic=1`): a thread of its own records 16 kHz mono through winmm
// (loaded at run time), keeps only speech (voice gate, micdsp.h), encodes it as IMA ADPCM in 100 ms blocks stamped
// with tick + ms, and queues the packets; the main-loop hook only copies queued packets out (sendto / WriteFile),
// a bounded number per pass. The game thread never calls winmm and never waits on the microphone (except at most
// MIC_JOIN_MS at the end of a game). Anything failing (no winmm, no device, no thread, queue full) leaves the
// microphone off or drops audio; the cameras go on.
//
// Game lobby (multiplayer chat room, ChatRoom_Run): the microphone thread runs in "monitor" mode (level only, nothing
// encoded or sent); the lobby shows the device it uses and a level meter, F6 picks the next device (Windows default,
// then each device) and saves it to camrec.ini. Drawn from the lobby's idle callback into a free rectangle of the
// lobby dialog's own surface (checked against every control and the surface size; nothing is drawn otherwise).
//
// Freestanding C (no CRT, no headers): builds with MinGW (Makefile) or clang + lld (build.sh).

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef short s16;
typedef int s32;
#define MICDSP_TYPES
#include "micdsp.h"
int _fltused;   // the MSVC-target compiler references it from float code (micdsp.h Kmecometar); no CRT here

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
IMPORT int WINAPI WritePrivateProfileStringA(const char *app, const char *key, const char *val, const char *file);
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
#define CALL_GETEVENT 0x41c763u      // Ui_PumpInputEvent (Game_Run's input, one event per pass): call Ui_GetInputEvent
#define A_KeyDownBits 0x4d6b20u      // u32[8]: a bit per virtual key held (Shift 0x10, Ctrl 0x11, Alt 0x12)
#define A_DragStart 0x4c0ab8u        // s16[2]: screen point the drag box started at (Ui_BeginDragSelect)
#define A_DragShift 0x4c0ac8u        // u16: Shift was held when it started (adds to the selection)
#define A_Dragging 0x4c0acau         // u8: the drag box is up (from the first move after the press; Ui_UpdateDragBox)
#define FN_ShowMessageTimed 0x42cd00u   // cdecl (const char *text, u32 ms; 0 = 7 s): the game's message lines
#define A_MapMsgLines 0x4b3f88u      // char *[12]: MapMsg_Init 0x42c9b0 (Game_InitScenario) .. MapMsg_Free (Game_EndScenario)
#define A_MapMsgFont 0x4d4fe0u       // the font Ui_AddMessageLine selects (g_FontSmall: also the dialogs' font)
// game lobby (ChatRoom_Run 0x413f80, its only call 0x44f814 in Title_RunIpxChatLoop)
#define CALL_CHATROOM 0x44f814u
#define IMM_LOBBY_PROC 0x41429fu      // push 0x415640 (Lobby_DlgProc) -> Ui_DialogRunModal
#define IMM_LOBBY_IDLE 0x4142acu      // mov [g_UiIdleCallback], 0x4144e0 (ChatRoom_Idle)
#define A_ChatRoomDlg 0x4ad974u       // g_ChatRoom_Dlg
#define A_DrawTarget 0x4d5008u        // g_DrawTarget: {s16 pitch, s16 h, u8 *pixels}
#define A_ViewportFlags 0x4d48a9u     // g_Viewports[i] (20 bytes each) +1: | 2 = copy to the screen
#define A_PlayerColorIdx 0x4a48ccu    // u8[8] palette index of each player colour
#define FN_FontGetCurrent 0x486bc0u   // () -> font
#define FN_FontSetCurrent 0x486bd0u   // (font)
#define FN_FontSetColor 0x486c50u     // (char style): 2 = the dialogs' text colour
#define FN_FontTextWidth 0x486ad0u    // (text) -> pixels
#define FN_FontDrawText 0x486e60u     // (x, y, text) on g_DrawTarget
#define FN_BlitRect 0x4887b0u         // (x, y, src image {w, h, pixels}, src rect {x, y, w, h}) clipped

// ---- packet format (README.md)
enum { K_START = 1, K_SAMPLES = 2, K_END = 3, K_MICINFO = 4, K_AUDIO = 5, K_INPUT = 6, K_AUDIO_OPUS = 7 };
#define HDR 16
#define SAMPLE 12
#define MAX_SAMPLES 100
#define FLUSH_MS 200        // samples packet at least this often while something moves
#define START_MS 5000       // header repeated (a capture may begin late, UDP may drop it)
#define MIN_GAP_MS 8        // at most ~120 samples per second
#define INPUT 12            // input event: keys, mouse buttons, drag box
#define MAX_INPUT 64
enum { IN_DRAG_START = 32, IN_DRAG_END = 33 };   // (below: the game's own event types, 0 key down .. 9 right double)

static int active;
static u32 session, seq;
static void *file = INVALID_HANDLE;
static u32 sock = INVALID_SOCK;
static int wsa_ok;
static u8 pkt[HDR + 4 + MAX_SAMPLES * SAMPLE];
static u32 nsamples;
static u8 ipkt[HDR + 4 + MAX_INPUT * INPUT];
static u32 ninput, iflush_ms;
static u8 last_drag;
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
static int cfg_mic = 1, cfg_mic_bcast = 1, cfg_mic_notify = 1, cfg_mic_gate = 1, cfg_mic_opus = 1;
static char cfg_mic_device[64];
static const char ini_template[] =
  "; CamRec settings (camrec.w2p). Read when a game starts.\r\n"
  "[camrec]\r\n"
  "; 1 = record your microphone during multiplayer games (for the replay viewer), 0 = do not\r\n"
  "mic=1\r\n"
  "; the microphone's name, or a part of it (see camrec\\mic-devices.txt); empty = the Windows default recording\r\n"
  "; device. F6 in the game lobby picks the next device and writes it here.\r\n"
  "mic_device=\r\n"
  "; 1 = also send your voice over the LAN (a capture of the game then holds everyone's), 0 = only to the file\r\n"
  "mic_broadcast=1\r\n"
  "; 1 = keep only the moments someone talks, 0 = keep everything (bigger files)\r\n"
  "mic_gate=1\r\n"
  "; opus = Opus (a third of the size; camrec-opus.exe next to camrec.w2p does it, in its own process), adpcm = IMA\r\n"
  "; ADPCM. Without camrec-opus.exe, or if it fails, CamRec records ADPCM.\r\n"
  "mic_codec=opus\r\n"
  "; 1 = a game message when the microphone starts (or fails)\r\n"
  "mic_notify=1\r\n";
static int equals_ci(const char *a, const char *b);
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
  char codec[16]; codec[0] = 0;
  GetPrivateProfileStringA("camrec", "mic_codec", "opus", codec, sizeof codec, ini); codec[sizeof codec - 1] = 0;
  cfg_mic_opus = !equals_ci(codec, "adpcm");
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
#define MIC_FLAG_OPUS_FAILED 8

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
// lobby: monitor mode and device choice (main thread writes mic_sel / mic_reopen; the thread the rest)
#define DEV_MAX 16
#define DEV_DEFAULT 0xffffffffu                 // WAVE_MAPPER: the Windows default recording device
#define DEV_BY_NAME 0xfffffffeu                 // camrec.ini mic_device
static volatile u32 mic_monitor;                // 1: level only (lobby), nothing encoded or queued
static volatile u32 mic_level;                  // largest |sample| of the last buffer (monitor mode)
static Kmec mic_km; static Gate mic_km_gate;    // the lobby's Kmečometar (thread-private)
static volatile u32 mic_km_cal;                 // its results for the lobby line (micdsp.h km_read)
static volatile s32 mic_km_live, mic_km_min;
static char mic_devs[DEV_MAX][32];              // device names, written once per thread, then mic_ndevs published
static volatile u32 mic_ndevs, mic_dflt, mic_cur;   // mic_ndevs: ~0 until listed; mic_cur: device in use
static volatile u32 mic_sel = DEV_BY_NAME, mic_reopen;   // wanted device; bumped to make the thread reopen
static u32 mic_reopen_seen;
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
static u8 mic_block[MIC_BLOCK / 2]; static u32 mic_block_n, mic_block_idx, mic_block_next; static Adpcm mic_block_st;   // next: the sample after the last one encoded

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int equals_ci(const char *a, const char *b) {
  while (*a && *b && lower(*a) == lower(*b)) a++, b++;
  return !*a && !*b;
}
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
  if (mic_ndevs == 0xffffffffu) {   // the device list for the lobby, once per thread (the main thread reads it after this)
    u32 k = n < DEV_MAX ? n : DEV_MAX;
    for (u32 i = 0; i < k; i++) dev_name(i, mic_devs[i]);
    mic_dflt = dflt; MQ_BARRIER(); mic_ndevs = k;
  }
  u32 sel = mic_sel;
  if (sel == DEV_BY_NAME && cfg_mic_device[0]) {   // camrec.ini: the device with that name, else the first containing it
    for (u32 i = 0; i < n && i < 64 && dev == 0xffffffffu; i++) { char nm[32]; dev_name(i, nm); if (equals_ci(nm, cfg_mic_device)) dev = i; }
    for (u32 i = 0; i < n && i < 64 && dev == 0xffffffffu; i++) { char nm[32]; dev_name(i, nm); if (contains_ci(nm, cfg_mic_device)) dev = i; }
  } else if (sel != DEV_BY_NAME && sel != DEV_DEFAULT && sel < n) dev = sel;
  if (dev != 0xffffffffu) flags |= 4 /*WAVE_MAPPED: convert the format for that device*/;
  mic_cur = dev;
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
// An audio packet's first 14 bytes: tick + ms of the sample `idx`, flags, idx, n samples.
static void mic_stamp(u8 *d, u32 idx, u32 flags, u32 n) {
  u32 wall_rel = 0, tick, ms;
  if (mic_noff) {   // wall time of the block's first sample: best (smallest-latency) clock offset of recent buffers
    s32 best = mic_off[0];
    for (u32 i = 1; i < mic_noff && i < 32; i++) if (mic_off[i] < best) best = mic_off[i];
    s32 t16 = best + (s32)idx; wall_rel = t16 > 0 ? (u32)t16 / 16 : 0;
  }
  th_lookup(mic_base_ms + wall_rel, &tick, &ms);
  put32(d, tick); put16(d + 4, ms); put16(d + 6, flags); put32(d + 8, idx); put16(d + 12, n);
}
static void mic_block_flush(int end) {
  if (!mic_block_n && !end) return;
  if (!mic_block_n) mic_block_idx = mic_block_next;   // an empty end block: where the stretch ended
  MqSlot *s = mq_reserve(&mq);
  if (s) {
    u8 *d = s->data; u32 bytes = (mic_block_n + 1) / 2;
    mic_stamp(d, mic_block_idx, (mic_seg_first ? 1 : 0) | (end ? 2 : 0), mic_block_n); put16(d + 14, (u16)mic_block_st.pred);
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
  mic_block_n += MIC_FRAME; mic_block_next = idx + MIC_FRAME;
  if (mic_block_n >= MIC_BLOCK) mic_block_flush(0);
}
// IMA ADPCM: a frame into the current block (first: a new stretch of speech), the stretch's end
static void adpcm_frame(const s16 *fr, u32 idx, int first) {
  if (first) { mic_block_flush(0); mic_seg_first = 1; mic_enc.pred = fr[0]; mic_enc.index = 16; }
  mic_block_add(fr, idx);
}
static void adpcm_end(void) { mic_block_flush(1); }

// ---- Opus, in its own process (camrec-opus.exe next to camrec.w2p; opus/camrec_opus.c): this thread writes each
// 20 ms frame to its stdin and reads the packets back without ever waiting on it (PeekNamedPipe). Every frame stays
// here until its packet came back; if the helper is missing, fails, falls behind by OX_LAG_MS or answers nonsense,
// it is killed and those frames and the rest of this recording are IMA ADPCM, so nothing is lost. A job object
// kills it with the game.
typedef int (WINAPI *PFCreatePipe)(void **r, void **w, void *sa, u32 size);
typedef int (WINAPI *PFCreateProcessA)(const char *app, char *cmd, void *psa, void *tsa, int inherit, u32 flags, void *env, const char *dir, void *si, void *pi);
typedef int (WINAPI *PFPeekNamedPipe)(void *h, void *buf, u32 n, u32 *got, u32 *avail, u32 *left);
typedef int (WINAPI *PFReadFile)(void *h, void *buf, u32 n, u32 *got, void *ov);
typedef int (WINAPI *PFTerminateProcess)(void *h, u32 code);
typedef void *(WINAPI *PFCreateJobObjectA)(void *sa, const char *name);
typedef int (WINAPI *PFSetInformationJobObject)(void *job, int cls, void *info, u32 n);
typedef int (WINAPI *PFAssignProcessToJobObject)(void *job, void *proc);
typedef u32 (WINAPI *PFResumeThread)(void *t);
typedef int (WINAPI *PFSetHandleInformation)(void *h, u32 mask, u32 flags);
typedef int (WINAPI *PFInitAttrList)(void *list, u32 count, u32 flags, u32 *size);
typedef int (WINAPI *PFUpdateAttr)(void *list, u32 flags, u32 attr, void *val, u32 size, void *prev, void *ret);
typedef void (WINAPI *PFDeleteAttrList)(void *list);
static struct {
  int loaded;
  PFCreatePipe createPipe; PFCreateProcessA createProcess; PFPeekNamedPipe peek; PFReadFile read; PFTerminateProcess terminate;
  PFCreateJobObjectA createJob; PFSetInformationJobObject setJob; PFAssignProcessToJobObject assignJob; PFResumeThread resume;
  PFSetHandleInformation setHandleInfo;
  PFInitAttrList initAttr; PFUpdateAttr updateAttr; PFDeleteAttrList deleteAttr;   // Vista+: only the pipes inherited
} kx;
static int kx_load(void) {
  if (kx.loaded) return kx.loaded > 0;
  void *k = LoadLibraryA("kernel32.dll");
  kx.loaded = -1;
  if (!k) return 0;
  kx.createPipe = (PFCreatePipe)GetProcAddress(k, "CreatePipe");
  kx.createProcess = (PFCreateProcessA)GetProcAddress(k, "CreateProcessA");
  kx.peek = (PFPeekNamedPipe)GetProcAddress(k, "PeekNamedPipe");
  kx.read = (PFReadFile)GetProcAddress(k, "ReadFile");
  kx.terminate = (PFTerminateProcess)GetProcAddress(k, "TerminateProcess");
  kx.createJob = (PFCreateJobObjectA)GetProcAddress(k, "CreateJobObjectA");
  kx.setJob = (PFSetInformationJobObject)GetProcAddress(k, "SetInformationJobObject");
  kx.assignJob = (PFAssignProcessToJobObject)GetProcAddress(k, "AssignProcessToJobObject");
  kx.resume = (PFResumeThread)GetProcAddress(k, "ResumeThread");
  kx.setHandleInfo = (PFSetHandleInformation)GetProcAddress(k, "SetHandleInformation");
  kx.initAttr = (PFInitAttrList)GetProcAddress(k, "InitializeProcThreadAttributeList");
  kx.updateAttr = (PFUpdateAttr)GetProcAddress(k, "UpdateProcThreadAttribute");
  kx.deleteAttr = (PFDeleteAttrList)GetProcAddress(k, "DeleteProcThreadAttributeList");
  if (!kx.createPipe || !kx.createProcess || !kx.peek || !kx.read || !kx.terminate || !kx.resume || !kx.setHandleInfo) return 0;
  kx.loaded = 1;   // (the job functions are optional)
  return 1;
}
static void *dll_inst;                          // camrec.w2p's module (DllMain): camrec-opus.exe is next to it
static void *ox_job;                            // one for the whole game process, never closed: the helper dies with it
#define OX_PEND 64                              // frames in flight at most (1.28 s)
#define OX_LAG_MS 1000                          // the oldest frame unanswered this long: the helper has failed
#define OX_START_MS 10000                       // its "COP1" not seen this long after it started: failed (a first
                                                // start can wait seconds on an antivirus scan; ADPCM meanwhile)
enum { OX_OFF, OX_STARTING, OX_READY, OX_FAILED };
static u32 ox_state, ox_start_ms;
static int ox_active;                           // this stretch of speech goes to the helper (chosen where it starts)
static void *ox_proc, *ox_in, *ox_out;          // the process, our end of its stdin, our end of its stdout
static struct { u32 idx, ms; u8 end, first; s16 pcm[MIC_FRAME]; } ox_q[OX_PEND];   // in flight, in order
static u32 ox_qh, ox_qt;                        // head (next to add), tail (oldest)
static u8 ox_rx[512]; static u32 ox_rxn;        // bytes read, not yet a whole reply
static u8 ox_blk[MQ_DATA]; static u32 ox_bn, ox_bbytes, ox_bidx, ox_bfirst, ox_bnext;   // the Opus block being filled
#define OX_FRAMES 5                             // 100 ms a block, as ADPCM
static volatile u32 mic_codec_now = 1;          // micinfo: 1 ADPCM, 2 Opus
static volatile u32 mic_ox_failed;              // micinfo flag 8: the helper failed during this recording

static void ox_block_flush(int end) {
  if (!ox_bn && !end) return;
  if (!ox_bn) ox_bidx = ox_bnext;   // an empty end block: where the stretch ended
  MqSlot *s = mq_reserve(&mq);
  if (s) {
    u8 *d = s->data; u32 len = 16 + OX_FRAMES + ox_bbytes;
    mic_stamp(d, ox_bidx, (ox_bfirst ? 1 : 0) | (end ? 2 : 0), ox_bn * MIC_FRAME);
    d[14] = (u8)ox_bn; d[15] = 0;
    for (u32 i = 0; i < OX_FRAMES; i++) d[16 + i] = ox_blk[i];
    copy(d + 16 + OX_FRAMES, ox_blk + OX_FRAMES, ox_bbytes);
    s->kind = K_AUDIO_OPUS; s->len = (u16)len;
    mq_push(&mq);
    mic_blocks = mic_blocks + 1;
  } else mic_drops = mic_drops + 1;
  ox_bn = 0; ox_bbytes = 0; ox_bfirst = 0; zero(ox_blk, OX_FRAMES);
}
static void ox_block_add(const u8 *pkt, u32 n, u32 idx, int first) {
  if (ox_bn && (first || 16 + OX_FRAMES + ox_bbytes + n > MQ_DATA)) ox_block_flush(0);   // a new stretch / no room
  if (!ox_bn) { ox_bidx = idx; ox_bfirst = first; }
  ox_blk[ox_bn] = (u8)n; copy(ox_blk + OX_FRAMES + ox_bbytes, pkt, n);
  ox_bn++; ox_bbytes += n; ox_bnext = idx + MIC_FRAME;
  if (ox_bn == OX_FRAMES) ox_block_flush(0);
}
static void ox_close(void) {
  if (ox_in) { CloseHandle(ox_in); ox_in = 0; }    // its stdin ends: it exits by itself
  if (ox_out) { CloseHandle(ox_out); ox_out = 0; }
  if (ox_proc) { kx.terminate(ox_proc, 0); CloseHandle(ox_proc); ox_proc = 0; }
}
// The helper failed: it is killed; the frames still in flight, and the rest of this recording, as IMA ADPCM.
static void ox_fail(void) {
  ox_close();
  ox_state = OX_FAILED; mic_ox_failed = 1; mic_codec_now = 1; ox_active = 0;
  ox_block_flush(0);
  int cont = ox_qt != ox_qh && !ox_q[ox_qt & (OX_PEND - 1)].first;   // mid-stretch: ADPCM goes on from here
  for (; ox_qt != ox_qh; ox_qt++) {
    u32 i = ox_qt & (OX_PEND - 1);
    if (ox_q[i].end) adpcm_end();
    else { adpcm_frame(ox_q[i].pcm, ox_q[i].idx, ox_q[i].first || cont); cont = 0; if (!ox_q[i].first) mic_seg_first = 0; }
  }
}
static int ox_spawn(void *module, const char *name);
static int ox_start(void) {
  if (!kx_load()) return 0;
  return ox_spawn(dll_inst, "camrec-opus.exe") || ox_spawn(0, "plugin\\camrec-opus.exe");   // next to camrec.w2p / the game's plugin folder
}
static int ox_spawn(void *module, const char *name) {
  char path[300]; u32 n = GetModuleFileNameA(module, path, 260);
  if (!n || n >= 260) return 0;
  while (n && path[n - 1] != '\\' && path[n - 1] != '/') n--;
  path[n] = 0; append(path + n, name);
  void *in_r = 0, *in_w = 0, *out_r = 0, *out_w = 0;
  u32 sa[3] = {12, 0, 1};   // SECURITY_ATTRIBUTES, inheritable
  if (!kx.createPipe(&in_r, &in_w, sa, 65536)) return 0;
  if (!kx.createPipe(&out_r, &out_w, sa, 16384)) { CloseHandle(in_r); CloseHandle(in_w); return 0; }
  kx.setHandleInfo(in_w, 1 /*HANDLE_FLAG_INHERIT*/, 0); kx.setHandleInfo(out_r, 1, 0);   // our ends stay ours
  u8 si[72]; zero(si, sizeof si); put32(si, 68); put32(si + 44, 0x100 /*STARTF_USESTDHANDLES*/);   // STARTUPINFO(EX)A
  put32(si + 56, (u32)in_r); put32(si + 60, (u32)out_w); put32(si + 64, 0);
  u32 flags = 4 /*CREATE_SUSPENDED*/ | 0x08000000 /*CREATE_NO_WINDOW*/;
  // Vista+: the child inherits only its two pipe ends, none of the game's other handles (its sockets...)
  static union { u8 b[256]; u32 align; } attr; static void *inherit[2]; u32 asz = 0; int have_attr = 0;
  if (kx.initAttr && kx.updateAttr && kx.deleteAttr) {
    kx.initAttr(0, 1, 0, &asz);
    if (asz && asz <= sizeof attr && kx.initAttr(attr.b, 1, 0, &asz)) {
      inherit[0] = in_r; inherit[1] = out_w;
      if (kx.updateAttr(attr.b, 0, 0x20002 /*PROC_THREAD_ATTRIBUTE_HANDLE_LIST*/, inherit, sizeof inherit, 0, 0)) {
        have_attr = 1; put32(si, 72); put32(si + 68, (u32)attr.b); flags |= 0x80000 /*EXTENDED_STARTUPINFO_PRESENT*/;
      } else kx.deleteAttr(attr.b);
    }
  }
  u32 pi[4] = {0, 0, 0, 0};
  int ok = kx.createProcess(path, 0, 0, 0, 1, flags, 0, 0, si, pi);
  if (have_attr) kx.deleteAttr(attr.b);
  CloseHandle(in_r); CloseHandle(out_w);   // the child's ends: its own now
  if (!ok) { CloseHandle(in_w); CloseHandle(out_r); return 0; }
  if (kx.createJob && kx.setJob && kx.assignJob) {
    if (!ox_job) {
      void *j = kx.createJob(0, 0);
      u8 lim[112]; zero(lim, sizeof lim); put32(lim + 16, 0x2000 /*KILL_ON_JOB_CLOSE*/ | 0x400 /*DIE_ON_UNHANDLED_EXCEPTION*/);
      if (j && !kx.setJob(j, 9 /*JobObjectExtendedLimitInformation*/, lim, sizeof lim)) { CloseHandle(j); j = 0; }
      ox_job = j;
    }
    if (ox_job) kx.assignJob(ox_job, (void *)pi[0]);   // (fails inside another job on old Windows: then its stdin's end does it)
  }
  kx.resume((void *)pi[1]); CloseHandle((void *)pi[1]);
  ox_proc = (void *)pi[0]; ox_in = in_w; ox_out = out_r;
  return 1;
}
// Replies in: each completes the oldest frame in flight. 0 = the helper failed.
static int ox_poll(void) {
  for (;;) {
    while (ox_qt != ox_qh && ox_q[ox_qt & (OX_PEND - 1)].end && ox_state == OX_READY) { ox_block_flush(1); ox_qt++; }   // a stretch ended
    u32 avail = 0;
    if (!kx.peek(ox_out, 0, 0, 0, &avail, 0)) return 0;
    if (!avail) break;
    u32 want = sizeof ox_rx - ox_rxn, got = 0; if (want > avail) want = avail;
    if (!kx.read(ox_out, ox_rx + ox_rxn, want, &got, 0) || !got) return 0;
    ox_rxn += got;
    u32 at = 0;
    if (ox_state == OX_STARTING) {
      if (ox_rxn < 4) continue;
      if (ox_rx[0] != 'C' || ox_rx[1] != 'O' || ox_rx[2] != 'P' || ox_rx[3] != '1') return 0;
      ox_state = OX_READY; mic_codec_now = 2; at = 4;
    }
    while (at < ox_rxn) {
      while (ox_qt != ox_qh && ox_q[ox_qt & (OX_PEND - 1)].end) { ox_block_flush(1); ox_qt++; }
      u32 n = ox_rx[at];
      if (at + 1 + n > ox_rxn) break;   // the rest of it later
      if (!n || ox_qt == ox_qh) return 0;   // it failed a frame / an answer without a question
      u32 i = ox_qt & (OX_PEND - 1);
      ox_block_add(ox_rx + at + 1, n, ox_q[i].idx, ox_q[i].first);
      ox_qt++; at += 1 + n;
    }
    for (u32 j = at; j < ox_rxn; j++) ox_rx[j - at] = ox_rx[j];
    ox_rxn -= at;
  }
  u32 now = GetTickCount();
  if (ox_state == OX_STARTING && now - ox_start_ms > OX_START_MS) return 0;
  if (ox_qt != ox_qh && !ox_q[ox_qt & (OX_PEND - 1)].end && now - ox_q[ox_qt & (OX_PEND - 1)].ms > OX_LAG_MS) return 0;
  return 1;
}
static void ox_push(const s16 *fr, u32 idx, int first, int end) {
  if (ox_qh - ox_qt >= OX_PEND) { ox_fail(); if (end) adpcm_end(); else adpcm_frame(fr, idx, first); return; }
  u32 i = ox_qh & (OX_PEND - 1);
  ox_q[i].idx = idx; ox_q[i].ms = GetTickCount(); ox_q[i].end = (u8)end; ox_q[i].first = (u8)first;
  if (!end) for (u32 k = 0; k < MIC_FRAME; k++) ox_q[i].pcm[k] = fr[k];
  ox_qh++;
  if (end) return;
  u8 msg[1 + 2 * MIC_FRAME]; u32 w = 0;
  if (first) { msg[0] = 'R'; if (!WriteFile(ox_in, msg, 1, &w, 0) || w != 1) { ox_fail(); return; } }
  msg[0] = 'F'; copy(msg + 1, (const u8 *)fr, 2 * MIC_FRAME);
  if (!WriteFile(ox_in, msg, sizeof msg, &w, 0) || w != sizeof msg) ox_fail();
}
// The encoder in use: frames of speech in order (first: a new stretch), then its end. A stretch goes to the helper
// only if it was ready when the stretch began (until then ADPCM: nothing waits on a helper still starting).
static void sink_frame(const s16 *fr, u32 idx, int first) {
  if (first) ox_active = ox_state == OX_READY;
  if (ox_active) ox_push(fr, idx, first, 0);
  else adpcm_frame(fr, idx, first);
}
static void sink_end(void) {
  if (ox_active) ox_push(0, 0, 0, 1);
  else adpcm_end();
  ox_active = 0;
}
// Each step of the thread while recording: the helper's replies.
static void ox_step(void) {
  if ((ox_state == OX_STARTING || ox_state == OX_READY) && !ox_poll()) ox_fail();
}
// The recording ends: what the helper still owes (at most wait_ms; what it does not deliver: ADPCM), then it goes.
static void ox_finish(u32 wait_ms) {
  u32 t0 = GetTickCount();
  while ((ox_state == OX_STARTING || ox_state == OX_READY) && ox_qt != ox_qh) {
    if (!ox_poll()) { ox_fail(); break; }
    if (ox_qt == ox_qh) break;
    if (GetTickCount() - t0 >= wait_ms) { ox_fail(); break; }
    Sleep(5);
  }
  ox_block_flush(0);
  ox_close();
  if (ox_state != OX_FAILED) ox_state = OX_OFF;
}
static void mic_frame_done(const s16 *fr, u32 idx) {
  u32 lv = frame_level(fr, MIC_FRAME);
  if (lv > mic_peak) mic_peak = lv;
  if (idx < MIC_SILENT_SAMPLES && idx + MIC_FRAME >= MIC_SILENT_SAMPLES && mic_peak <= 2) mic_flags = mic_flags | MIC_FLAG_SILENT;
  int open = cfg_mic_gate ? gate_feed(&mic_gate, lv) : 1;
  if (open && !mic_seg) {   // speech starts: the pre-roll frames first
    mic_seg = 1;
    u32 k = mic_pre_n < MIC_PREROLL ? mic_pre_n : MIC_PREROLL, first = (mic_pre_at + MIC_PREROLL - k) % MIC_PREROLL;
    for (u32 j = 0; j < k; j++) sink_frame(mic_pre[(first + j) % MIC_PREROLL], idx - (k - j) * MIC_FRAME, j == 0);
    mic_pre_n = 0;
    sink_frame(fr, idx, k == 0);
  } else if (open) sink_frame(fr, idx, 0);
  else {
    if (mic_seg) { sink_end(); mic_seg = 0; }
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
static void mic_km_reset(void) { km_reset(&mic_km); zero((u8 *)&mic_km_gate, sizeof mic_km_gate); mic_km_cal = 0; mic_km_live = 0; mic_km_min = 0; }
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
    if (mic_monitor) {   // lobby meter: the buffer's largest |sample|
      u32 m = 0; const s16 *x = mic_buf[mic_next];
      for (u32 i = 0; i < n; i++) { s32 v = x[i] < 0 ? -(s32)x[i] : x[i]; if ((u32)v > m) m = (u32)v; }
      mic_level = m;
      for (u32 i = 0; i < n; i += MIC_FRAME) {   // Kmečometar: 20 ms at a time, behind the voice gate
        u32 k = n - i < MIC_FRAME ? n - i : MIC_FRAME;
        int open = k == MIC_FRAME ? gate_feed(&mic_km_gate, frame_level(x + i, k)) : mic_km_gate.open;
        km_feed(&mic_km, x + i, k, open);
      }
      u32 cal; s32 live, minute; km_read(&mic_km, &cal, &live, &minute);
      mic_km_live = live; mic_km_min = minute; MQ_BARRIER(); mic_km_cal = cal;
    } else mic_samples_in(mic_buf[mic_next], n);
    h->flags &= ~1u; h->recorded = 0;
    if (wi.add(mic_h, h, sizeof *h) != 0) return 0;
    mic_next = (mic_next + 1) % MIC_BUFS; mic_last_buf_ms = now;
  }
  return now - mic_last_buf_ms < MIC_STALL_MS;
}
// One step of the microphone thread; 1 when it is finished. (Exported for the test harness, which has no threads.)
EXPORT int camrec_mic_step(void) {
  if (mic_stop) {
    if (mic_phase == 1 && mic_seg) { sink_end(); mic_seg = 0; }
    mic_close(); ox_finish(150);
    if (mic_state == MS_RECORDING) mic_state = MS_STOPPED;
    return 1;
  }
  if (mic_phase == 0) {          // open
    if (mic_open()) {
      mic_phase = 1;
      if (!mic_monitor && cfg_mic_opus && ox_state == OX_OFF && ox_start()) { ox_state = OX_STARTING; ox_start_ms = GetTickCount(); }
    }
    else { mic_phase = 2; mic_retry_at = GetTickCount() + MIC_RETRY_MS; if (mic_state == MS_UNAVAILABLE) return 1; }
  } else if (mic_phase == 1) {   // record
    if (mic_reopen != mic_reopen_seen) {   // the lobby picked another device
      mic_reopen_seen = mic_reopen; mic_close(); mic_state = MS_STARTING; mic_level = 0; mic_phase = 0;
      mic_km_reset();   // another voice path: a new baseline
    } else if (!mic_harvest()) {
      if (mic_seg) { sink_end(); mic_seg = 0; }
      mic_close(); mic_state = MS_LOST; mic_phase = 2; mic_retry_at = GetTickCount() + MIC_RETRY_MS;
    }
  } else if ((s32)(GetTickCount() - mic_retry_at) >= 0 || mic_reopen != mic_reopen_seen) { mic_reopen_seen = mic_reopen; mic_phase = 0; }   // retry
  ox_step();
  return 0;
}
static u32 WINAPI mic_main(void *arg) {
  (void)arg;
  while (!camrec_mic_step()) { if (mic_phase == 1 && mic_ev) WaitForSingleObject(mic_ev, 100); else Sleep(100); }
  return 0;
}
// Starts the thread: monitor = 1 in the lobby (level only), 0 in a game (records).
static void mic_stop_thread(void);
static void mic_start(u32 monitor) {
  if (mic_thread && mic_monitor && !monitor) mic_stop_thread();   // a lobby's meter thread still running: end it first
  if (mic_thread && WaitForSingleObject(mic_thread, 0) == 0) { CloseHandle(mic_thread); mic_thread = 0; }
  mic_flags = (cfg_mic_gate ? MIC_FLAG_GATE : 0) | (cfg_mic_bcast ? MIC_FLAG_BCAST : 0);
  if (!cfg_mic || !G8(A_IsMultiplayer)) { if (!mic_thread) mic_state = MS_OFF; return; }
  if (mic_thread) { mic_state = MS_UNAVAILABLE; return; }   // an earlier thread never stopped: leave it alone
  mic_monitor = monitor; mic_level = 0; mic_km_reset(); mic_ndevs = 0xffffffffu; mic_cur = DEV_DEFAULT; mic_reopen_seen = mic_reopen;
  if (!monitor) mic_sel = DEV_BY_NAME;   // a game uses camrec.ini (the lobby saved its choice there)
  mq.head = mq.tail = 0;
  mic_stop = 0; mic_phase = 0; mic_listed = 0; mic_peak = 0; mic_blocks = 0; mic_drops = 0; mic_name[0] = 0;
  mic_base_ms = GetTickCount(); mic_samples = 0; mic_noff = 0; mic_frame_n = 0; mic_pre_n = 0; mic_pre_at = 0;
  mic_seg = 0; mic_block_n = 0; zero((u8 *)&mic_gate, sizeof mic_gate); mic_enc.pred = 0; mic_enc.index = 0;
  ox_state = OX_OFF; ox_active = 0; ox_qh = ox_qt = 0; ox_rxn = 0; ox_bn = 0; ox_bbytes = 0; zero(ox_blk, OX_FRAMES); mic_codec_now = 1; mic_ox_failed = 0;
  mic_state = MS_STARTING;
  u32 id;
  mic_thread = CreateThread(0, 64 * 1024, mic_main, 0, 0, &id);
  if (!mic_thread) mic_state = MS_UNAVAILABLE;
}
static void mic_begin(void) { mic_start(0); }
// Stops the thread (at most MIC_JOIN_MS); one stuck in a driver is left alone (no new one starts until it ends).
static void mic_stop_thread(void) {
  if (!mic_thread) return;
  mic_stop = 1;
  if (WaitForSingleObject(mic_thread, MIC_JOIN_MS) == 0) { CloseHandle(mic_thread); mic_thread = 0; }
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
  mic_stop_thread();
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
  p[16] = (u8)mic_state; p[17] = (u8)mic_codec_now /*1 IMA ADPCM, 2 Opus*/; put16(p + 18, MIC_RATE); put16(p + 20, MIC_BLOCK);
  put16(p + 22, mic_flags | (mic_ox_failed ? MIC_FLAG_OPUS_FAILED : 0)); put32(p + 24, mic_peak); put32(p + 28, mic_blocks); put32(p + 32, mic_drops);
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

// ---- input: what the game's input queue hands Game_Run (keys with the typed character, mouse buttons) and the
// drag box. Read only: the event goes on to the game unchanged.
static void input_flush(void) {
  if (!ninput) return;
  header(ipkt, K_INPUT);
  put16(ipkt + 16, ninput); put16(ipkt + 18, 0);
  emit(ipkt, HDR + 4 + ninput * INPUT);
  ninput = 0;
  iflush_ms = GetTickCount();
}
static void input_add(u32 type, u32 mods, u32 a, u32 b) {
  if (ninput == MAX_INPUT) input_flush();
  u32 tick = G32(A_TickCount), now = GetTickCount(), ms = tick == tick_last ? now - tick_ms : 0;
  u8 *e = ipkt + HDR + 4 + ninput * INPUT;
  put32(e, tick); put16(e + 4, ms > 0xffff ? 0xffff : ms); e[6] = (u8)type; e[7] = (u8)mods;
  put16(e + 8, a); put16(e + 10, b);
  ninput++;
}
static u32 mods_held(void) { return G32(A_KeyDownBits) >> 15 & 0x0e; }   // Shift 2, Ctrl 4, Alt 8 (as key events)
// ev: {u32 type, s16 x, s16 y, u32 0, u8 virtual key, u8 Shift 2 / Ctrl 4 / Alt 8, u8 character, u8 0}
static void cam_event(const u8 *ev) {
  u32 type = ev[0] | ev[1] << 8;
  if (type == 0 || type == 2) input_add(type, ev[13] & 0x0e, ev[12], ev[14]);   // key down / up (no repeats)
  else if (type >= 4 && type <= 9) input_add(type, mods_held(), ev[4] | ev[5] << 8, ev[6] | ev[7] << 8);
}
static void cam_drag(void) {
  u8 d = G8(A_Dragging) != 0;
  if (d == last_drag) return;
  last_drag = d;
  if (d) input_add(IN_DRAG_START, G16(A_DragShift) ? 2 : 0, G16(A_DragStart), G16(A_DragStart + 2));
  else input_add(IN_DRAG_END, 0, G16(A_MousePos), G16(A_MousePos + 2));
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

static void lobby_end(void);
static void cam_begin(void) {
  lobby_end();   // (the lobby ends before a game starts; in case it did not)
  GetLocalTime(&begin_time);
  begin_rng = G32(A_SyncRngState);
  session = GetTickCount() ^ begin_rng ^ (u32)G8(A_LocalPlayer) << 24;
  seq = 0; nsamples = 0; have_last = 0; notified = 0; ninput = 0; last_drag = 0;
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
  input_flush();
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
  cam_drag();
  if (ninput && now - iflush_ms >= FLUSH_MS) input_flush();
  mic_drain(8);
  if (now - start_ms >= START_MS) send_start();
  mic_notify(now);
}

// ---- game lobby: the microphone in use, a level meter, F6 = next device (saved to camrec.ini)
static int lobby_active;
static u32 lobby_draw_ms;
static int lobby_rect_state;                 // 0 not chosen yet, 1 chosen, -1 no free room: draw nothing
static s16 lobby_x, lobby_y;
#define LOBBY_W 216
#define LOBBY_H 44
#define KM_TEXT_W 92                         // the Kmecometar line: its text, then the bar of R now (+-2)
static char lobby_shown[160]; static u32 lobby_shown_bar = 0xffffffffu; static s32 lobby_shown_km = 0x7fffffff;

// camrec\lobby.log: what the lobby hooks saw (installed, lobby start, the first draws and why one was skipped),
// written whole after each entry; a few hundred bytes a lobby, bounded.
static char llog[3072]; static u32 llog_n, llog_why, llog_idles, llog_draws, llog_dumped;
static void llog_add(const char *t) { while (*t && llog_n < sizeof llog - 1) llog[llog_n++] = *t++; llog[llog_n] = 0; }
static void llog_hex(u32 v) { char b[11]; b[0] = '0'; b[1] = 'x'; for (int i = 0; i < 8; i++) b[2 + i] = "0123456789abcdef"[(v >> (28 - 4 * i)) & 15]; b[10] = 0; llog_add(b); }
static void llog_dec(s32 v) { char b[14], *e = b; if (v < 0) { *e++ = '-'; v = -v; } append_dec(e, (u32)v); llog_add(b); }
static void llog_flush(void) {
  if (!game_dir_len) find_game_dir();
  if (!game_dir_len) return;
  char path[300]; char *e = append(append(path, game_dir), "camrec"); CreateDirectoryA(path, 0); append(e, "\\lobby.log");
  void *f = CreateFileA(path, 0x40000000u, 1, 0, 2 /*CREATE_ALWAYS*/, 0x80u, 0);
  if (f == INVALID_HANDLE) return;
  u32 w; WriteFile(f, llog, llog_n, &w, 0); CloseHandle(f);
}
static void lobby_begin(void) {
  lobby_active = 0; lobby_rect_state = 0; lobby_shown[0] = 0; lobby_shown_bar = 0xffffffffu; lobby_shown_km = 0x7fffffff;
  if (!G8(A_IsMultiplayer)) { llog_add("lobby begin: not multiplayer, nothing shown\r\n"); llog_flush(); return; }
  find_game_dir();
  read_config();
  lobby_active = 1;
  if (cfg_mic) { mic_sel = DEV_BY_NAME; mic_start(1); }
  llog_add("lobby begin: mic="); llog_dec(cfg_mic); llog_add(" mic thread "); llog_add(mic_thread ? "started" : "none");
  llog_add(" state "); llog_dec((s32)mic_state); llog_add("\r\n"); llog_why = 0; llog_idles = llog_draws = llog_dumped = 0; llog_flush();
}
static void lobby_end(void) {
  if (!lobby_active) return;
  lobby_active = 0;
  llog_add("lobby end: idle calls "); llog_dec((s32)llog_idles); llog_add(", draws "); llog_dec((s32)llog_draws);
  llog_add(", mic state "); llog_dec((s32)mic_state); llog_add(", devices "); llog_dec((s32)mic_ndevs); llog_add("\r\n"); llog_flush();
  mic_stop_thread();   // the game starts its own (recording) thread
}

// F6: the next device after the one in use (Windows default, device 0, 1, ...), saved as camrec.ini mic_device.
static void lobby_next_device(void) {
  u32 n = mic_ndevs;
  if (!cfg_mic || !mic_thread || n == 0xffffffffu || n == 0) return;
  u32 cur = mic_sel == DEV_BY_NAME ? mic_cur : mic_sel;
  u32 next = cur == DEV_DEFAULT ? 0 : cur + 1 >= n ? DEV_DEFAULT : cur + 1;
  mic_sel = next; MQ_BARRIER(); mic_reopen = mic_reopen + 1;
  if (game_dir_len) {
    char ini[300], name[32]; append(append(ini, game_dir), "camrec.ini");
    name[0] = 0; if (next != DEV_DEFAULT) append_n(name, mic_devs[next], 31);
    WritePrivateProfileStringA("camrec", "mic_device", name, ini);
    zero((u8 *)cfg_mic_device, sizeof cfg_mic_device); append_n(cfg_mic_device, name, sizeof cfg_mic_device - 1);
  }
  lobby_draw_ms = 0;   // redraw now
}

typedef u32 (*LobbyProc)(void *dlg, u8 *ev);
static LobbyProc orig_lobby_proc;
// Lobby_DlgProc in front: F6 (event 0 key down / 1 repeat, byte 12 = virtual key, byte 13 = shift 2 / ctrl 4 / alt 8)
// is ours and goes nowhere else; everything else is the game's.
static u32 lobby_proc(void *dlg, u8 *ev) {
  if (lobby_active && ev && (ev[0] == 0 || ev[0] == 1) && ev[1] == 0 && ev[12] == 0x75 /*VK_F6*/ && !(ev[13] & 0x0e)) {
    if (ev[0] == 0) lobby_next_device();
    return 1;
  }
  return orig_lobby_proc(dlg, ev);
}

// A free rectangle of the lobby dialog for the meter: right half, below the option boxes, above the bottom
// buttons; it must not touch any control (hidden ones too) and must lie inside the dialog's surface.
static int lobby_pick_rect(u8 *dlg, s32 sw, s32 sh) {
  for (s32 y = 304; y + LOBBY_H <= 436; y += 2) {
    s32 x = 404, ok = 1, guard = 0;
    if (x + LOBBY_W > sw || y + LOBBY_H > sh) return 0;
    for (u8 *c = *(u8 **)(dlg + 0x46); c && guard < 400 && ok; c = *(u8 **)c, guard++) {
      s32 l = *(s16 *)(c + 4), t = *(s16 *)(c + 6), r = *(s16 *)(c + 8), b = *(s16 *)(c + 10);
      if (l <= x + LOBBY_W && r >= x - 2 && t <= y + LOBBY_H && b >= y - 2) ok = 0;
    }
    if (ok && guard < 400) { lobby_x = (s16)x; lobby_y = (s16)y; return 1; }
  }
  return 0;
}

static void lobby_text(char *t) {   // what the line says; printable ASCII only (the font may lack other glyphs)
  char *e = t; u32 st = mic_state, n = mic_ndevs;
  if (!cfg_mic) e = append(e, "CamRec: microphone off (camrec.ini mic=0)");
  else if (st == MS_RECORDING) {
    e = append(e, "Mic: ");
    char nm[32]; zero((u8 *)nm, sizeof nm); copy((u8 *)nm, (const volatile u8 *)mic_name, 31);
    if (mic_cur == DEV_DEFAULT) e = append(e, "(default) ");
    e = append_n(e, nm, 31);
  } else if (st == MS_STARTING) e = append(e, "Mic: starting...");
  else if (st == MS_NO_DEVICE || (n != 0xffffffffu && n == 0)) e = append(e, "Mic: none found");
  else if (st == MS_LOST) e = append(e, "Mic: lost, retrying...");
  else e = append(e, "Mic: unavailable");
  if (cfg_mic && n != 0xffffffffu && n > 0) e = append(e, "  [F6]");
  for (char *p = t; *p; p++) if (*p < 0x20 || *p > 0x7e) *p = '?';
}
static char *append_r(char *e, s32 v) {   // v / 100 with one decimal ("1.2", "-0.4")
  if (v < 0) { *e++ = '-'; v = -v; }
  v = (v + 5) / 10; if (v > 9999) v = 9999;
  e = append_dec(e, (u32)v / 10); *e++ = '.'; *e++ = (char)('0' + v % 10); *e = 0;
  return e;
}
// The Kmecometar line (micdsp.h km_*): empty without a working microphone; *bar = 1 when R now is shown.
static void lobby_km_text(char *t, int *bar, s32 *live) {
  *t = 0; *bar = 0; *live = 0;
  if (!cfg_mic || mic_state != MS_RECORDING) return;
  u32 cal = mic_km_cal; MQ_BARRIER();
  s32 lv = mic_km_live, mn = mic_km_min;
  char *e = t;
  if (cal < 100) {
    e = append(e, "Kmecometar: learning voice ");
    append(append_dec(e, cal), "%");
    return;
  }
  e = append(e, "Kmecometar "); append_r(e, mn);
  *bar = 1; *live = lv;
}

// The lobby's idle callback, after ChatRoom_Idle: redraw the meter on the lobby dialog's surface, at most every
// 50 ms and only when it changed. Only while the lobby itself runs (not a message box over it).
static void (*orig_lobby_idle)(void *);
static void lobby_skip(u32 why, u8 *dlg) {   // the log: each new reason a draw was skipped, once
  if (llog_why == why) return;
  llog_why = why;
  llog_add("skip "); llog_dec((s32)why); llog_add(": dlg "); llog_hex((u32)dlg); llog_add(" chatroom dlg "); llog_hex(*(u32 *)A_ChatRoomDlg);
  if (dlg) { llog_add(" flags "); llog_hex(*(u32 *)(dlg + 0x18)); llog_add(" surface "); llog_dec(*(s16 *)(dlg + 0x36)); llog_add("x"); llog_dec(*(s16 *)(dlg + 0x38)); llog_add(" pixels "); llog_hex(*(u32 *)(dlg + 0x3a)); }
  llog_add("\r\n");
  if (why == 4 && dlg && !llog_dumped) {   // no room: the controls
    llog_dumped = 1; u32 guard = 0;
    for (u8 *c = *(u8 **)(dlg + 0x46); c && guard < 60; c = *(u8 **)c, guard++) {
      llog_add("  control "); llog_dec(*(s16 *)(c + 4)); llog_add(","); llog_dec(*(s16 *)(c + 6)); llog_add("-"); llog_dec(*(s16 *)(c + 8)); llog_add(","); llog_dec(*(s16 *)(c + 10)); llog_add("\r\n");
    }
  }
  llog_flush();
}
static void lobby_draw(u8 *dlg) {
  llog_idles++;
  if (!lobby_active) { lobby_skip(6, dlg); return; }   // the lobby start not seen (or not multiplayer)
  if (!dlg || dlg != *(u8 **)A_ChatRoomDlg) { lobby_skip(1, dlg); return; }
  // (dlg is the dialog whose modal loop runs: the lobby's own, not a message box over it. Its flags +0x18 are
  // 0xc02c in a real lobby: no "shown" bit to test.)
  u32 now = GetTickCount();
  if (now - lobby_draw_ms < 50) return;
  lobby_draw_ms = now;
  u8 *tgt = dlg + 0x36;
  s32 pitch = *(s16 *)tgt, sh = *(s16 *)(tgt + 2); u8 *pix = *(u8 **)(tgt + 4);
  if (!pix || pitch < 320 || sh < 240) { lobby_skip(3, dlg); return; }
  if (!lobby_rect_state) {
    lobby_rect_state = lobby_pick_rect(dlg, pitch, sh) ? 1 : -1;
    if (lobby_rect_state > 0) { llog_add("meter at "); llog_dec(lobby_x); llog_add(","); llog_dec(lobby_y); llog_add("\r\n"); llog_flush(); }
  }
  if (lobby_rect_state < 0) { lobby_skip(4, dlg); return; }
  if (llog_why != 5) { llog_why = 5; llog_add("drawing\r\n"); llog_flush(); }
  llog_draws++;
  char t[80], t2[80]; int kbar; s32 klive; lobby_text(t); lobby_km_text(t2, &kbar, &klive);
  s32 khalf = (LOBBY_W - 2 - KM_TEXT_W) / 2 - 1, kx = klive * khalf / 200;   // R now: +-2 = the bar's ends
  if (kx > khalf) kx = khalf; else if (kx < -khalf) kx = -khalf;
  if (!kbar) kx = 0x7fffffff;
  u32 lv = cfg_mic && mic_state == MS_RECORDING ? mic_level : 0, bits = 0;
  while (lv) { bits++; lv >>= 1; }   // 0..15: about 6 dB per step
  u32 bar = bits > 3 ? (bits - 3) * (LOBBY_W - 4) / 12 : 0;
  if (bar > LOBBY_W - 4) bar = LOBBY_W - 4;
  char key[160]; append(append(append(key, t), "|"), t2);
  int same = lobby_shown_bar == bar && lobby_shown_km == kx; for (u32 i = 0; i < sizeof lobby_shown && same; i++) { if (lobby_shown[i] != key[i]) same = 0; if (!key[i]) break; }
  if (same) return;
  zero((u8 *)lobby_shown, sizeof lobby_shown); append_n(lobby_shown, key, sizeof lobby_shown - 1); lobby_shown_bar = bar; lobby_shown_km = kx;

  s32 x = lobby_x, y = lobby_y;
  void *old_tgt = *(void **)A_DrawTarget;
  *(void **)A_DrawTarget = tgt;
  // background back (the dialog's own image, as Ui_CtrlErase does), else the dialogs' fill colour
  if (*(u32 *)(dlg + 0x10)) {
    s16 r[6] = {(s16)x, (s16)y, (s16)(x + LOBBY_W - 1), (s16)(y + LOBBY_H - 1), LOBBY_W, LOBBY_H};   // as Ui_CtrlErase: l t r b (inclusive) w h
    ((void (*)(s32, s32, void *, void *))FN_BlitRect)(x, y, dlg + 0xc, r);
  } else for (s32 j = 0; j < LOBBY_H; j++) for (s32 i = 0; i < LOBBY_W; i++) pix[(y + j) * pitch + x + i] = 0xf8;
  // the text, cut to fit (the game's small font, the dialogs' colour)
  void *font = *(void **)A_MapMsgFont;
  if (font && ((u8 *)font)[7] && ((u8 *)font)[7] <= 14) {
    void *old_font = ((void *(*)(void))FN_FontGetCurrent)();
    ((void (*)(void *))FN_FontSetCurrent)(font);
    ((void (*)(s32))FN_FontSetColor)(2);
    u32 len = 0; while (t[len]) len++;
    while (len && ((s32 (*)(const char *))FN_FontTextWidth)(t) > LOBBY_W - 4) t[--len] = 0;
    if (len) ((void (*)(s32, s32, const char *))FN_FontDrawText)(x + 2, y + 1, t);
    len = 0; while (t2[len]) len++;
    while (len && ((s32 (*)(const char *))FN_FontTextWidth)(t2) > (kbar ? KM_TEXT_W - 2 : LOBBY_W - 4)) t2[--len] = 0;
    if (len) ((void (*)(s32, s32, const char *))FN_FontDrawText)(x + 2, y + 25, t2);
    ((void (*)(s32))FN_FontSetColor)(1);   // back to the colour before (SetColor saved it)
    ((void (*)(void *))FN_FontSetCurrent)(old_font);
  }
  // the meter: 6 px high under the text; green, yellow over -18 dB, red over -6 dB; the rest black
  const u8 *col = (const u8 *)A_PlayerColorIdx;
  u8 c_lo = col[2], c_mid = col[7], c_hi = col[0], c_bg = col[5];
  for (s32 j = 0; j < 6; j++) {
    u8 *row = pix + (y + 16 + j) * pitch + x + 2;
    for (u32 i = 0; i < LOBBY_W - 4; i++) {
      u32 k = i * 12 / (LOBBY_W - 4);
      row[i] = i < bar ? (k >= 11 ? c_hi : k >= 9 ? c_mid : c_lo) : c_bg;
    }
  }
  // Kmecometar: R now from the middle (white); calm to the left in blue, worked up to the right, red past +1
  if (kbar) for (s32 j = 0; j < 6; j++) {
    u8 *row = pix + (y + 30 + j) * pitch + x + KM_TEXT_W;
    for (s32 i = -khalf; i <= khalf; i++)
      row[khalf + i] = i == 0 ? col[6] : (kx > 0 && i > 0 && i <= kx) ? (i > khalf / 2 ? c_hi : c_mid) : (kx < 0 && i < 0 && i >= kx) ? col[1] : c_bg;
  }
  *(void **)A_DrawTarget = old_tgt;
  s32 vp = *(s16 *)(dlg + 0x20);
  if (vp >= 0 && vp < 64) *(volatile u8 *)(A_ViewportFlags + 20u * (u32)vp) |= 2;   // copy it to the screen
}
static void lobby_idle(void *dlg) {
  if (orig_lobby_idle) orig_lobby_idle(dlg);
  lobby_draw((u8 *)dlg);
}

// The lobby's start / end without ChatRoom_Run (the test harness has no lobby): 1 = begin, 0 = end.
EXPORT void camrec_lobby_step(u32 begin) { if (begin) lobby_begin(); else lobby_end(); }

static void (*orig_chatroom)(void);
static void chatroom_hook(void) { lobby_begin(); orig_chatroom(); lobby_end(); }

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
typedef u32 (*GetEvent)(u8 *ev, u32 flags);
static GetEvent orig_getevent;
static u32 getevent_hook(u8 *ev, u32 flags) {   // 1 = an event in *ev, which the game then handles as usual
  u32 r = orig_getevent(ev, flags);
  if (r && active && ev) cam_event(ev);
  return r;
}
static u32 run_hook(void) { u32 r = orig_run(); cam_end(); return r; }

static u32 patch_imm(u32 at, u32 v) {   // rewrite the imm32 at `at`; returns the old one
  u32 *p = (u32 *)at, old, prev;
  VirtualProtect(p, 4, 0x40 /*PAGE_EXECUTE_READWRITE*/, &old);
  prev = *p; *p = v;
  VirtualProtect(p, 4, old, &old);
  return prev;
}

EXPORT void w2p_init(void) {
  orig_loop = (void (*)(void))patch_call(CALL_LOOP, (void *)loop_hook);
  orig_run = (u32 (*)(void))patch_call(CALL_RUN, (void *)run_hook);
  if (*(u8 *)CALL_GETEVENT == 0xe8) orig_getevent = (GetEvent)patch_call(CALL_GETEVENT, (void *)getevent_hook);
  // lobby: only when the code is as expected (an opcode check: call / push imm32 / mov [imm32], imm32)
  int ok = *(u8 *)CALL_CHATROOM == 0xe8 && *(u8 *)(IMM_LOBBY_PROC - 1) == 0x68 && *(u16 *)(IMM_LOBBY_IDLE - 6) == 0x05c7;
  llog_add("CamRec lobby log\r\ninit: chat room call "); llog_hex(CALL_CHATROOM + 5 + *(u32 *)(CALL_CHATROOM + 1));
  llog_add(" proc "); llog_hex(*(u32 *)IMM_LOBBY_PROC); llog_add(" idle "); llog_hex(*(u32 *)IMM_LOBBY_IDLE);
  llog_add(ok ? " -> lobby hooks installed\r\n" : " -> code not as expected, lobby hooks NOT installed\r\n");
  if (ok) {
    orig_lobby_proc = (LobbyProc)patch_imm(IMM_LOBBY_PROC, (u32)lobby_proc);
    orig_lobby_idle = (void (*)(void *))patch_imm(IMM_LOBBY_IDLE, (u32)lobby_idle);
    orig_chatroom = (void (*)(void))patch_call(CALL_CHATROOM, (void *)chatroom_hook);
  }
  llog_flush();
}

int WINAPI DllMainCRTStartup(void *inst, u32 reason, void *reserved) { (void)reserved; if (reason == 1) dll_inst = inst; return 1; }
