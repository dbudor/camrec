# CamRec: War2Combat plugin for recording cameras and microphones

`camrec.w2p` records each player's **viewport**, **mouse position** and **microphone** during a game. The War2
replay viewer ([wc2replay](https://github.com/dbudor/wc2replay)) can then show and play them.
- **Player view:** the camera follows the player's own screen and draws their cursor.
- **Free view:** shows each player's viewport rectangle and cursor.
- **Voices:** every player's speech plays along the replay at 1x, at the game time it was said.

It is read-only towards the game: it never changes the sim or the game's own network traffic. Players without the
plugin can play in the same game; only their camera is missing.

## Install

Copy `camrec.w2p` into the War2Combat `plugin\` folder (next to `AutoWarLat.w2p`). It works alongside Peon2k and
the other plugins.

## Settings: `camrec.ini`

Created next to the game's exe on the first game, read at the start of every game:

| key | default | meaning |
|---|---|---|
| `mic` | 1 | record the microphone in multiplayer games |
| `mic_device` | (empty) | part of the microphone's name, e.g. `HyperX`; empty = the Windows default recording device. `camrec\mic-devices.txt` lists the names (Windows cuts them to 31 characters) |
| `mic_broadcast` | 1 | also broadcast the voice packets on the LAN; 0 = only to the `.w2c` file (cameras still broadcast) |
| `mic_gate` | 1 | keep only speech (a voice gate); 0 = keep everything |
| `mic_notify` | 1 | a game message when recording starts ("CamRec: recording microphone (...)"), when there is no microphone, and when it records only silence (muted, or the Windows privacy switch) |

## What it records

During a game, on every pass of the main loop, the plugin stores a sample when the viewport tile or the mouse point
changed. It keeps at most one sample every 8 ms.

Each sample stamps the sim tick (`g_TickCount`, the counter the replay advances) and the milliseconds since that
tick began. The viewer places a sample at `tick + ms / tick length`.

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
| 5 | u8 kind: 1 start, 2 samples, 3 end |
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
| 17 | u8 codec: 1 = IMA ADPCM 4-bit mono |
| 18 | u16 sample rate (16000) |
| 20 | u16 samples per block (1600) |
| 22 | u16 flags: 1 voice gate, 2 broadcast, 4 silent (nothing above level 2 in the first 20 s) |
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

Old viewers skip kinds 4 and 5.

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

Both hooks keep the target they replace, so other plugins can hook the same calls.

Values it reads:
- `g_TickCount` 0x4ace78
- `g_ViewX/Y` 0x4abefa / 0x4abef8
- `g_MousePos` 0x4d5248
- `g_MapViewClipRect` 0x4ae838
- `g_MinimapRect` 0x49f548
- `g_LocalPlayer` 0x4acb18
- the message lines 0x4b3f88 and their font 0x4d4fe0 (checked before showing a message)

## Build

- With MinGW, like Peon2k: `make`.
- Without MinGW: `./build.sh`, which uses clang + lld (Homebrew `llvm` and `lld`) and the `.def` import lists.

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
  - `W2_CAMLOG=file`: the clock → tick log.
- `test_camrec.mjs` (viewer): plugin → capture and file → viewer → `.w2r`.
- `test_mic.mjs` (viewer) checks:
  - one speech chunk per burst of a generated voice;
  - the decoded audio (SNR);
  - the game time of every chunk against the clock log;
  - the viewer's scheduler;
  - the paths for no winmm, no device, `mic=0`, `mic_broadcast=0`, `mic_device` and `mic_gate=0`;
  - Python's CAMR image == the JS one.
- `cc -O2 -pthread test_micdsp.c -lm`: the encoder, the gate, and the queue between two real
  threads (2 million packets; run it as x86_64 too, the game's memory ordering).
- **Not covered by the emulator:** the game message (it has no fonts), real devices and drivers.
- `tools/w2c.py file --wav DIR` writes each player's voice as a `.wav`.

## License

MIT, see [LICENSE](LICENSE).
