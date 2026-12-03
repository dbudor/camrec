// camrec-opus.exe: CamRec's Opus encoder, in its own process so that a codec fault can never take the game down.
// camrec.w2p's microphone thread starts it (camrec-opus.exe next to camrec.w2p) with pipes on stdin / stdout:
//   in:  'F' + 320 s16 samples (20 ms at 16 kHz mono)  -> out: u8 n + n bytes, one Opus packet (n = 0: it failed)
//        'R'                                           -> the encoder's state reset (a new stretch of speech); no reply
//   out at start: "COP1" (ready).  EOF on stdin: exit.
// Anything unexpected: exit (the plugin then encodes IMA ADPCM, as without this program).
// The same file builds natively (POSIX read / write) for the emulator harness and the tests.
#include <opus.h>
#ifdef _WIN32
#include <windows.h>
static HANDLE in_h, out_h;
static int rd(void *p, unsigned n) {
  unsigned char *b = p;
  while (n) { DWORD got = 0; if (!ReadFile(in_h, b, n, &got, 0) || !got) return 0; b += got; n -= got; }
  return 1;
}
static int wr(const void *p, unsigned n) {
  const unsigned char *b = p;
  while (n) { DWORD put = 0; if (!WriteFile(out_h, b, n, &put, 0) || !put) return 0; b += put; n -= put; }
  return 1;
}
#else
#include <unistd.h>
static int rd(void *p, unsigned n) {
  unsigned char *b = p;
  while (n) { long got = read(0, b, n); if (got <= 0) return 0; b += got; n -= (unsigned)got; }
  return 1;
}
static int wr(const void *p, unsigned n) {
  const unsigned char *b = p;
  while (n) { long put = write(1, b, n); if (put <= 0) return 0; b += put; n -= (unsigned)put; }
  return 1;
}
#endif

#define RATE 16000
#define FRAME 320
#define BITRATE 24000     // speech, wideband: ~60 bytes a frame
#define MAX_PACKET 255    // the reply's length is a byte

int main(void) {
#ifdef _WIN32
  in_h = GetStdHandle(STD_INPUT_HANDLE); out_h = GetStdHandle(STD_OUTPUT_HANDLE);
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);   // a fault ends this process quietly
#endif
  int err = 0;
  OpusEncoder *enc = opus_encoder_create(RATE, 1, OPUS_APPLICATION_VOIP, &err);
  if (!enc || err != OPUS_OK) return 1;
  opus_encoder_ctl(enc, OPUS_SET_BITRATE(BITRATE));
  opus_encoder_ctl(enc, OPUS_SET_VBR(1));
  opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));
  opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
  if (!wr("COP1", 4)) return 1;
  for (;;) {
    unsigned char cmd;
    if (!rd(&cmd, 1)) return 0;   // the plugin closed the pipe: done
    if (cmd == 'R') { opus_encoder_ctl(enc, OPUS_RESET_STATE); continue; }
    if (cmd != 'F') return 2;
    opus_int16 pcm[FRAME];
    unsigned char out[1 + MAX_PACKET];
    if (!rd(pcm, sizeof pcm)) return 0;
    opus_int32 n = opus_encode(enc, pcm, FRAME, out + 1, MAX_PACKET);
    out[0] = (unsigned char)(n > 0 && n <= MAX_PACKET ? n : 0);
    if (!wr(out, 1u + out[0])) return 0;
  }
}
