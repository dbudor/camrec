# CamRec: War2Combat plugin for recording cameras and microphones

`camrec.w2p` records each player's **viewport**, **mouse position**, **mouse buttons and keys** and **microphone**
during a game. The War2
replay viewer ([wc2replay](https://github.com/dbudor/wc2replay)) can then show and play them.
- **Player view:** the camera follows the player's own screen and draws their cursor.
- **Free view:** shows each player's viewport rectangle and cursor.
- **Input (player view):** the drag box, clicks, the pressed command button, the keys pressed and actions per minute.
- **Voices:** every player's speech plays along the replay at 1x, at the game time it was said.

It is read-only towards the game: it never changes the sim or the game's own network traffic. Players without the
plugin can play in the same game; only their camera is missing.

## Install

Copy `camrec.w2p` and `camrec-opus.exe` into the War2Combat `plugin\` folder (next to `AutoWarLat.w2p`). It works
alongside Peon2k and the other plugins. `camrec-opus.exe` is the Opus voice encoder; without it CamRec still works and
records the voice in IMA ADPCM (about 2.6 times bigger).

## Settings: `camrec.ini`

Created next to the game's exe on the first game, read at the start of every game:

| key | default | meaning |
|---|---|---|
| `mic` | 1 | record the microphone in multiplayer games |
| `mic_device` | (empty) | the microphone's name, or part of it, e.g. `HyperX`; empty = the Windows default recording device. `camrec\mic-devices.txt` lists the names (Windows cuts them to 31 characters). F6 in the game lobby sets it |
| `mic_broadcast` | 1 | also broadcast the voice packets on the LAN; 0 = only to the `.w2c` file (cameras still broadcast) |
| `mic_gate` | 1 | keep only speech (a voice gate); 0 = keep everything |
| `mic_codec` | opus | `opus`: Opus at 24 kbit/s, encoded by `camrec-opus.exe` in its own process; `adpcm`: IMA ADPCM 4-bit (64 kbit/s), in the plugin. Without the helper, or if it fails, CamRec records ADPCM |
| `mic_notify` | 1 | a game message when recording starts ("CamRec: recording microphone (...)"), when there is no microphone, and when it records only silence (muted, or the Windows privacy switch) |

## In the game lobby

In the multiplayer chat room (before the game starts) CamRec shows, on the right below the option boxes:
- **the microphone it will record**, e.g. `Mic: (default) Microphone (Realtek(R) Audio)  [F6]`;
- **a level meter** under it: talk and it moves (green, yellow above about -18 dB, red above -6 dB);
- **the Kmečometar** (`Kmecometar 1.2` and a bar): how worked up you sound, against your own normal voice, the way
  the replay viewer's Voice tab and Kurčometar measure it (pitch in semitones and loudness in dB above your median,
  in units of your own spread). It first learns your voice from 5 s of speech (`learning voice 40%`); then the
  bar shows you now (middle = your normal; left in blue = calmer, right = more worked up, red past +1) and the
  number is the last minute's kmečanje (R·seconds a minute, the Kurčometar's measure: calm counts half). F6 (another
  microphone) starts the learning again. It measures how excited you sound, not why.

**F6** switches to the next microphone (the Windows default, then each device in turn) and saves it as `mic_device`
in `camrec.ini`, so the game records that one. Nothing is recorded or sent in the lobby; the meter only listens.
With `mic=0` the line says the microphone is off. If the lobby has no free room there (another layout), nothing is
drawn and F6 does nothing.

`camrec\lobby.log` says what the lobby part saw: whether its hooks went in at startup, the lobby's start, where the
meter went (or why a draw was skipped: 1 another dialog, 3 no surface, 4 no free room (with the
controls), 6 the lobby's start not seen) and, at the end, the idle calls, draws and the microphone's state.

## What it records

During a game, on every pass of the main loop, the plugin stores a sample when the viewport tile or the mouse point
changed. It keeps at most one sample every 8 ms.

Each sample stamps the sim tick (`g_TickCount`, the counter the replay advances) and the milliseconds since that
tick began. The viewer places a sample at `tick + ms / tick length`.

It also notes the input the game takes in its main loop, as the game's own input queue hands it over:
- every key press and release, with Shift / Ctrl / Alt and the character typed (chat typing included: it is
  everything the player pressed);
- left and right button presses, releases and double clicks, with the screen point;
- when the drag box goes up (where it started, and whether Shift adds to the selection) and down.

The samples are written two ways:
- **Network:** a UDP broadcast to `255.255.255.255:34755`, about 5 per second (multiplayer games only). A capture
  of the game therefore holds the camera of every player who ran the plugin.
- **File:** `camrec\YYYYMMDD-HHMMSS-pN.w2c` in the game folder (N = player number 0-7), with the same packets.
  Drop it onto the viewer next to its replay or capture.

## Packet format (little-endian)

| offset | field |
|---|---|
| 0 | `"W2CM"` |
| 4 | u8 version (1) |
| 5 | u8 kind: 1 start, 2 samples, 3 end, 4 micinfo, 5 audio, 6 input |
| 6 | u8 player (`g_LocalPlayer`) |
| 7 | u8 network peer (`g_NetLgLocalPeer`) |
| 8 | u32 session (one per game, per player) |
| 12 | u16 sequence number |
| 14 | u16 0 |

**start**: sent when the game starts and then every 5 s, so a capture that begins late still gets it.

| offset | field |
|---|---|
| 16 | local IPX address record, 16 bytes |
| 32 | u16 map size |
| 34 | u8 extended |
| 35 | u8 multiplayer |
| 36 | u16 viewport tiles w |
| 38 | u16 viewport tiles h |
| 40 | s16[4] map viewport on screen: x1, y1, x2, y2 |
| 48 | s16[4] minimap on screen |
| 56 | u32 SyncRng at start |
| 60 | u16[6] local time: y, m, d, h, min, s |
| 72 | char[32] map name |

**samples**: u16 n at +16, u16 0, then n × 12 bytes:

| offset | field |
|---|---|
| +0 | u32 tick |
| +4 | u16 ms since that tick began |
| +6 | u8 viewport x, in tiles |
| +7 | u8 viewport y, in tiles |
| +8 | s16 mouse x, in screen pixels (640x480) |
| +10 | s16 mouse y |

**end**: u32 tick at +16.

**micinfo** (kind 4): sent with every start packet and at the end. 68 bytes:

| offset | field |
|---|---|
| 16 | u8 state: 0 off, 1 starting, 2 recording, 3 unavailable (no winmm / thread), 4 no device, 5 lost (reopening), 6 stopped |
| 17 | u8 codec in use: 1 = IMA ADPCM 4-bit mono (kind 5), 2 = Opus (kind 7) |
| 18 | u16 sample rate (16000) |
| 20 | u16 samples per block (1600) |
| 22 | u16 flags: 1 voice gate, 2 broadcast, 4 silent (nothing above level 2 in the first 20 s), 8 the Opus helper failed during the game (the rest is ADPCM) |
| 24 | u32 peak level (largest mean \|sample\| of a 20 ms frame) |
| 28 | u32 blocks made |
| 32 | u32 blocks dropped (queue full) |
| 36 | char[32] device name |

**audio** (kind 5): one block of up to 100 ms of speech.

| offset | field |
|---|---|
| 16 | u32 tick of the block's first sample |
| 20 | u16 ms since that tick began (a lag stall can make it longer than a tick) |
| 22 | u16 flags: 1 speech starts, 2 speech ends (an end block may hold 0 samples) |
| 24 | u32 sample index on the microphone's own clock (0 = recording start; gaps = silence) |
| 28 | u16 n samples |
| 30 | s16 ADPCM predictor, u8 step index, u8 0, u16 0 (the block's own start state: each block decodes alone) |
| 36 | (n + 1) / 2 bytes of IMA ADPCM, first sample in the low nibble |

**audio, Opus** (kind 7): one block of up to 100 ms of speech, as up to five 20 ms Opus packets (16 kHz mono, 24
kbit/s VBR, VOIP). A stretch of speech is one Opus stream: the encoder is reset where it starts (flag 1), so a
decoder resets there too. Decoded audio comes out 104 samples (6.5 ms) late; the viewer takes that off.

| offset | field |
|---|---|
| 16 | u32 tick of the block's first sample |
| 20 | u16 ms since that tick began |
| 22 | u16 flags: 1 speech starts, 2 speech ends (an end block may hold 0 samples) |
| 24 | u32 sample index on the microphone's own clock |
| 28 | u16 n samples (320 × packets) |
| 30 | u8 packets (0..5), u8 0 |
| 32 | u8[5] each packet's length |
| 37 | the packets, back to back |

A game starts in kind 5 until the helper is ready, then switches to kind 7 at a stretch of speech; it may switch
back to kind 5 once, for good, if the helper fails.

**input** (kind 6): u16 n at +16, u16 0, then n × 12 bytes:

| offset | field |
|---|---|
| +0 | u32 tick |
| +4 | u16 ms since that tick began |
| +6 | u8 type: 0 key down, 2 key up, 4 left down, 5 left up, 6 left double, 7 right down, 8 right up, 9 right double (the game's event types); 32 drag box up, 33 drag box down |
| +7 | u8 modifiers: 2 Shift, 4 Ctrl, 8 Alt (drag box up: 2 = Shift, adds to the selection) |
| +8 | keys: u16 virtual key, u16 character typed (0 none). Mouse: s16 x, s16 y in screen pixels. Drag box up: s16 x, y where it started; down: the mouse |

Key repeats are not stored. Old viewers skip kinds 4, 5 and 6.

**`.w2c` file**: `"W2CF"`, u32 version 1, then `{u16 length, packet}` records. A `.w2r` converted by the viewer
keeps the cameras as a `CAMR` chunk holding a `.w2c` image after the `END ` chunk.

`python3 tools/w2c.py <file.w2c | capture.pcapng | replay.w2r> [-v] [--wav DIR]` dumps the packets; `--wav DIR`
writes each player's voice as a `.wav`.

## The microphone, and why it cannot take the game down

- **Own thread.** A thread of the plugin opens the device through winmm, waits on its buffers, runs the voice
  gate and the ADPCM encoder (`micdsp.h`) and puts finished packets into a fixed queue (256 × 100 ms). The game's
  main loop only copies up to 8 packets per pass out of the queue (`sendto`, `WriteFile`). It never calls winmm and
  never waits on the microphone, except at the end of a game: at most 300 ms for the thread to stop. A thread
  stuck in a driver is left alone, and no new one starts until it ends.
- **Fails closed.** winmm.dll is loaded at run time (`LoadLibrary`); the game itself does not import it. If it is
  missing, or there is no device, the thread cannot start, or the device fails or is unplugged (no buffer for 3 s),
  the microphone stays off or retries every 3 s. A full queue drops audio. The cameras go on in every case.
- **No heap, no CRT.** All buffers are static and every index is masked. The DLL imports only kernel32 and ws2_32.
- **Opus in another process.** The Opus encoder (libopus) is not in the game: `camrec-opus.exe` runs as its own
  process, started by the microphone thread (never the game's thread) at the start of a game, suspended, without
  a window, inheriting only its two pipe ends (Vista and later), and put in a job object that kills it when the
  game exits, crashes or is killed (and lets it die quietly on a fault of its own). The thread writes each 20 ms
  frame of speech to its stdin and reads the packets back only when they are there (`PeekNamedPipe`), so it
  never waits on it. Until the helper says it is ready (a first start can take seconds while an antivirus scans
  it) speech is ADPCM; Opus takes over at the next stretch of speech. Every frame sent is kept until its packet
  comes back: if the helper is missing, not ready in 10 s, dies, answers nonsense or falls 1 s behind, it is killed
  and those frames and the rest of the game are encoded as ADPCM, in order, so nothing is lost. At the end of a game it gets 150 ms to deliver what it owes.
  The process functions are looked up at run time; none missing is needed for the game, only for Opus.
- **Multiplayer games only.** Nothing is recorded in single player.
- **Timing.** The main loop notes when each tick began (the last 256). The thread stamps each block with tick + ms
  from the time of its first sample. That time is the buffer's completion time minus its length, using the
  smallest delay of the last 32 buffers, so driver latency and jitter fall out (tested with 0–40 ms random latency:
  within 15 ms).
- **Game message.** It calls the game's own `Ui_ShowMessageTimed` (0x42cd00) from the main loop, as the game does
  for its own messages. It does so only when the message lines (`MapMsg_Init` in `Game_InitScenario`, freed in
  `Game_EndScenario`, so always valid inside `Game_Run`) and the message font are allocated. `mic_notify=0` turns
  it off.

## Hooks (Warcraft II BNE 2.02)

- `0x420efd`: the call to `Ui_AnimateResourceCounters` in the `Game_Run` main loop, where samples are taken.
- `0x42a4ce`: the call to `Game_Run`; when it returns, the plugin flushes and closes the file.
- `0x41c763`: the call to `Ui_GetInputEvent` in `Ui_PumpInputEvent` (Game_Run takes one input event per pass
  through it). The plugin calls the original, and when it returned an event (and a game is being recorded) copies
  a few bytes of it; the event goes on to the game unchanged. Only hooked if the instruction there is a call.
- Lobby (only if the code there is as expected):
  - `0x44f814`: the call to `ChatRoom_Run`: the meter's microphone thread starts before it and stops after it
    (at most 300 ms, before the game starts);
  - `0x41429f`: the `Lobby_DlgProc` pointer passed to `Ui_DialogRunModal`: F6 key events (virtual key 0x75, no
    shift/ctrl/alt) are taken there and reach nothing else;
  - `0x4142ac`: the `ChatRoom_Idle` pointer stored in `g_UiIdleCallback`: after it, every 50 ms and only while the
    lobby dialog itself runs (not a message box over it), the meter is redrawn on the dialog's own surface
    (`dialog+0x36`): background back with the game's `Gfx_BlitRect` (as `Ui_CtrlErase`), the text with the game's
    small font, the bar written directly, then the dialog's viewport is marked to be copied to the screen.
    The Kmečometar runs in the microphone thread (only in the lobby; `micdsp.h` `km_*`, floats, no libm): the
    voice gate's frames, low-passed and decimated to 4 kHz, 40 ms frames, pitch by normalised autocorrelation;
    medians and spreads from histograms of every voiced frame so far. The thread publishes three integers that the
    lobby line reads.
    The 216×44 rectangle is chosen once per lobby: right half, y 304..436, touching no control (hidden ones
    included) and inside the surface; otherwise nothing is drawn.

Every hook keeps the target it replaces, so other plugins can hook the same calls.

Values it reads:
- `g_TickCount` 0x4ace78
- `g_ViewX/Y` 0x4abefa / 0x4abef8
- `g_MousePos` 0x4d5248
- `g_MapViewClipRect` 0x4ae838
- `g_MinimapRect` 0x49f548
- `g_LocalPlayer` 0x4acb18
- `g_KeyDownBits` 0x4d6b20 (Shift / Ctrl / Alt held at a mouse press)
- the drag box: `g_DragStart` 0x4c0ab8, Shift at its start 0x4c0ac8, up 0x4c0aca
- the message lines 0x4b3f88 and their font 0x4d4fe0 (checked before showing a message)

## Build

- With MinGW, like Peon2k: `make`.
- Without MinGW: `./build.sh`, which uses clang + lld (Homebrew `llvm` and `lld`) and the `.def` import lists.
- `camrec-opus.exe`: `opus/build.sh` (MinGW-w64 i686; it downloads libopus 1.5.2 once and checks its SHA-256).
  Static, plain C (no SSE), imports only kernel32 and msvcrt. It also builds `camrec-opus-native` for the tests.

The source is freestanding C with no CRT, importing only from kernel32 and ws2_32 (winmm is loaded at run time).
`micdsp.h` holds the parts with no OS calls (encoder, voice gate, queue).

## Testing

The tests below run in the author's Warcraft II emulator harness and viewer test suite (not part of this
repository); `test_micdsp.c` builds anywhere.

`W2_CAMREC=camrec.w2p w2test -classic record ...` runs the real DLL in the emulator. Its
broadcasts go into `W2_PCAP` and its files into `W2_CAMDIR`.
- **Microphone in the emulator:** with `W2_MICWAV=file.wav` (16 kHz mono 16-bit), the harness fakes winmm with two
  devices, delivering that file in real time by the emulated clock. `W2_MICJITTER=ms` delays each buffer by a
  random 0..ms. The emulator has no threads, so it calls the exported `camrec_mic_step` (one step of the
  microphone thread) after each main-loop pass. Other settings:
  - `W2_MICFAIL=1`: the device fails to open;
  - `W2_CAMINI=key=value,...`: overrides `camrec.ini`;
  - `W2_CAMLOG=file`: the clock → tick log;
  - `W2_OPUS=camrec-opus-native`: the plugin's pipe / process calls get real pipes and that native build of the
    helper; `W2_OPUSKILL=n` kills it after n frames.
- `test_camrec.mjs` (viewer): plugin → capture and file → viewer → `.w2r`.
- `test_mic.mjs` (viewer) checks:
  - one speech chunk per burst of a generated voice;
  - the decoded audio (SNR);
  - the game time of every chunk against the clock log;
  - the viewer's scheduler;
  - the paths for no winmm, no device, `mic=0`, `mic_broadcast=0`, `mic_device` and `mic_gate=0`;
  - Python's CAMR image == the JS one;
  - Opus: only kind 7, the helper started suspended, windowless, inheriting only its pipes; the same samples and
    timing as ADPCM; the decoded audio's loudness per 20 ms frame, level and pitch (voice.js) against the input;
    `w2c.py --wav` == the viewer's decode;
  - the helper killed mid-speech: no samples lost, the rest ADPCM, flag 8; no helper, and `mic_codec=adpcm`: ADPCM.
- `cc -O2 -pthread test_micdsp.c -lm`: the encoder, the gate, and the queue between two real
  threads (2 million packets; run it as x86_64 too, the game's memory ordering).
- `test_micdsp.c` also checks the Kmečometar: the pitch of a voice-like tone, R near 0 in the normal voice, high
  when higher and louder, below 0 when calmer; nothing on silence, hum or noise; bounded on garbage input.
- `w2test -classic cam-lobby <pud> [bg]` (with `W2_MICWAV`: 24 s, and the Kmečometar bar must end worked up): the lobby meter on a fake lobby dialog (obstacle controls, a marked
  pixel buffer): draws only inside a free rectangle, restores `g_DrawTarget`, takes F6 (saves the device, reopens
  it), stops its thread; `bg` also runs the game's real `Gfx_BlitRect` for the background.
- **Not covered by the emulator:** the game message and the lobby's text (it has no fonts), the real lobby, real
  devices and drivers, and the Windows build of `camrec-opus.exe` (the emulator runs the native build of the same
  source; Windows' pipes, job object and handle list are faked).
- `tools/w2c.py file --wav DIR` writes each player's voice as a `.wav` (Opus through libopus via ctypes, if installed).

## License

MIT, see [LICENSE](LICENSE).
