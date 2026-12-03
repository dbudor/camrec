#!/usr/bin/env python3
"""CamRec plugin data: read the packets from a .w2c file or a pcap (UDP 34755 broadcasts) and print them.
  w2c.py <file.w2c | capture.pcap[ng] | replay.w2r> [-v] [--wav DIR]
--wav DIR writes each player's microphone as DIR/pN.wav (16 kHz mono; the silences between speech kept, on the
plugin's sample clock). Opus audio (kind 7) needs libopus (ctypes; e.g. brew install opus), else it is silence."""
import os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))            # pcapread.py next to it
sys.path.insert(1, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'pcap'))   # (war2re tree)
import pcapread

KINDS = {1: 'START', 2: 'SAMPLES', 3: 'END', 4: 'MICINFO', 5: 'AUDIO', 6: 'INPUT', 7: 'AUDIO_OPUS'}
MIC_STATES = {0: 'off', 1: 'starting', 2: 'recording', 3: 'unavailable', 4: 'no device', 5: 'lost', 6: 'stopped'}

IMA_STEP = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
            107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
            876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428,
            4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
            22385, 24623, 27086, 29794, 32767]
IMA_INDEX = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]

def adpcm_decode(data, n, pred, index):
    """IMA ADPCM, low nibble first; the block's own start state."""
    out = []
    for i in range(n):
        code = (data[i >> 1] >> (4 * (i & 1))) & 15 if (i >> 1) < len(data) else 0
        step = IMA_STEP[index]; vp = step >> 3
        if code & 4: vp += step
        if code & 2: vp += step >> 1
        if code & 1: vp += step >> 2
        pred = max(-32768, min(32767, pred - vp if code & 8 else pred + vp))
        index = max(0, min(88, index + IMA_INDEX[code]))
        out.append(pred)
    return out

# input event types: the game's (key: a = virtual key, b = character; mouse: a, b = screen point) and the drag box
INPUT_TYPES = {0: 'key down', 2: 'key up', 4: 'left down', 5: 'left up', 6: 'left double', 7: 'right down', 8: 'right up',
               9: 'right double', 32: 'drag start', 33: 'drag end'}

def parse_packet(p):
    if len(p) < 16 or p[:4] != b'W2CM' or p[4] != 1: return None
    kind, player, peer, session, seq = p[5], p[6], p[7], *struct.unpack_from('<IH', p, 8)
    d = dict(kind=kind, player=player, peer=peer, session=session, seq=seq)
    if kind == 1 and len(p) >= 104:
        d.update(addr=p[16:32].hex(), map_size=struct.unpack_from('<H', p, 32)[0], extended=p[34], multiplayer=p[35],
                 tiles=struct.unpack_from('<HH', p, 36), map_rect=struct.unpack_from('<4h', p, 40),
                 minimap_rect=struct.unpack_from('<4h', p, 48), rng=struct.unpack_from('<I', p, 56)[0],
                 time='%04d-%02d-%02d %02d:%02d:%02d' % struct.unpack_from('<6H', p, 60),
                 map=p[72:104].split(b'\0')[0].decode('latin-1'))
    elif kind == 2:
        n = struct.unpack_from('<H', p, 16)[0]
        d['samples'] = [struct.unpack_from('<IHBBhh', p, 20 + 12 * i) for i in range(n) if 20 + 12 * i + 12 <= len(p)]
    elif kind == 6:
        n = struct.unpack_from('<H', p, 16)[0]
        ev = []
        for i in range(n):
            o = 20 + 12 * i
            if o + 12 > len(p): break
            tick, ms, ty, mods = struct.unpack_from('<IHBB', p, o)
            a, b = struct.unpack_from('<HH' if ty in (0, 2) else '<hh', p, o + 8)
            ev.append((tick, ms, INPUT_TYPES.get(ty, ty), mods, a, b))
        d['input'] = ev
    elif kind == 3 and len(p) >= 20:
        d['tick'] = struct.unpack_from('<I', p, 16)[0]
    elif kind == 4 and len(p) >= 68:
        st, codec, rate, block, flags, peak, blocks, drops = struct.unpack_from('<BBHHHIII', p, 16)
        d.update(state=MIC_STATES.get(st, st), codec=codec, rate=rate, block=block, flags=flags, peak=peak, blocks=blocks,
                 drops=drops, device=p[36:68].split(b'\0')[0].decode('latin-1'))
    elif kind == 5 and len(p) >= 36:
        tick, ms, flags, idx, n, pred, index = struct.unpack_from('<IHHIHhB', p, 16)
        d.update(tick=tick, ms=ms, start=bool(flags & 1), end=bool(flags & 2), sample=idx, n=n, pred=pred, index=index,
                 data=p[36:36 + (n + 1) // 2])
    elif kind == 7 and len(p) >= 37:   # Opus: up to 5 packets of 20 ms, lengths at 32..36, data from 37
        tick, ms, flags, idx = struct.unpack_from('<IHHI', p, 16)
        frames, at = [], 37
        for i in range(min(5, p[30])):
            if at + p[32 + i] > len(p): break
            frames.append(bytes(p[at:at + p[32 + i]])); at += p[32 + i]
        d.update(tick=tick, ms=ms, start=bool(flags & 1), end=bool(flags & 2), sample=idx, n=320 * len(frames), opus=frames)
    return d

OPUS_DELAY = 104   # libopus at 16 kHz (the viewer's camrec.js takes it off too)
_opus = None
def opus_lib():
    """libopus through ctypes, or None."""
    global _opus
    if _opus is None:
        import ctypes, ctypes.util
        _opus = False
        for name in [ctypes.util.find_library('opus'), '/opt/homebrew/lib/libopus.dylib', '/usr/local/lib/libopus.dylib', 'libopus.so.0', 'libopus-0.dll']:
            if not name: continue
            try: _opus = ctypes.CDLL(name); break
            except OSError: pass
        if _opus:
            _opus.opus_decoder_create.restype = ctypes.c_void_p
            _opus.opus_decoder_create.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
            _opus.opus_decode.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
            _opus.opus_decoder_destroy.argtypes = [ctypes.c_void_p]
    return _opus or None

def track_pcm(blocks):
    """A player's blocks (sorted by sample) -> s16 samples on the microphone clock; Opus stretches decoded with one
    decoder each (from where a stretch starts or the audio is not contiguous), their delay taken off."""
    import ctypes
    pcm = [0] * (blocks[-1]['sample'] + blocks[-1]['n'])
    lib, dec, base, done, nxt = None, None, 0, 0, -1
    out = (ctypes.c_int16 * 5760)()
    for p in blocks:
        if 'opus' not in p:
            pcm[p['sample']:p['sample'] + p['n']] = adpcm_decode(p['data'], p['n'], p['pred'], p['index'])
            continue
        lib = lib or opus_lib()
        if not lib: continue
        if dec is None or p['start'] or p['sample'] != nxt:
            if dec: lib.opus_decoder_destroy(dec)
            err = ctypes.c_int(0); dec = lib.opus_decoder_create(16000, 1, ctypes.byref(err)); base, done = p['sample'], 0
        for f in p['opus']:
            n = lib.opus_decode(dec, f, len(f), out, 5760, 0)
            for i in range(max(0, n)):
                k = base + done + i - OPUS_DELAY
                if 0 <= k < len(pcm): pcm[k] = out[i]
            done += max(0, n)
        nxt = p['sample'] + p['n']
    if dec: lib.opus_decoder_destroy(dec)
    return pcm

def from_w2c(b):
    if b[:4] != b'W2CF': raise ValueError('not a .w2c file')
    i, out = 8, []
    while i + 2 <= len(b):
        n = struct.unpack_from('<H', b, i)[0]; i += 2
        if i + n > len(b): break
        out.append(b[i:i + n]); i += n
    return out

def udp_payloads(path, port=34755):
    """CamRec packets (UDP payloads to `port`) of a pcap / pcapng, in capture order."""
    return [bytes(pl) for ts, src, sp, dst, dp, pl in pcapread.udp(path) if dp == port]

def w2c_image(packets):
    """The packets as a .w2c file image, duplicates dropped (the 'CAMR' chunk pcap2w2r.py appends to a .w2r)."""
    seen, out = set(), bytearray(b'W2CF' + struct.pack('<I', 1))
    for p in packets:
        if p in seen or not parse_packet(p): continue
        seen.add(p); out += struct.pack('<H', len(p)) + p
    return bytes(out)

def load(path):
    b = open(path, 'rb').read()
    if b[:4] == b'W2CF': return from_w2c(b)
    if b[:4] == b'W2R1':                                     # a converted .w2r: its CAMR chunk
        o = 8
        while o + 8 <= len(b):
            ln = struct.unpack_from('<I', b, o + 4)[0]
            if b[o:o + 4] == b'CAMR': return from_w2c(b[o + 8:o + 8 + ln])
            o += 8 + ln
        return []
    return [p for p in udp_payloads(path) if parse_packet(p)]

if __name__ == '__main__':
    pk = [parse_packet(p) for p in load(sys.argv[1])]
    pk = [p for p in pk if p]
    verbose = '-v' in sys.argv
    ns = ni = 0
    last_info = {}
    for p in pk:
        if p['kind'] == 2:
            ns += len(p['samples'])
            if not verbose: continue
        if p['kind'] == 6:
            ni += len(p['input'])
            if verbose:
                for e in p['input']: print('INPUT', e)
            continue
        if p['kind'] == 4:
            last_info[p['player']] = p
            if not verbose: continue
        if p['kind'] in (5, 7):
            if verbose or p['start']: print(KINDS[p['kind']], {k: (len(v) if k == 'opus' else v) for k, v in p.items() if k not in ('kind', 'data')})
            continue
        print(KINDS.get(p['kind']), {k: v for k, v in p.items() if k not in ('kind', 'samples')}, p.get('samples', '')[:3] if verbose else '')
    for pl, info in sorted(last_info.items()):
        print('MICINFO', {k: v for k, v in info.items() if k != 'kind'})
    au = [p for p in pk if p['kind'] in (5, 7)]
    if au:
        segs = sum(p['start'] for p in au)
        no = sum(p['kind'] == 7 for p in au)
        print(f'microphone: {len(au)} blocks ({no} Opus, {len(au) - no} ADPCM), {segs} speech segments, {sum(p["n"] for p in au) / 16000:.1f} s of audio')
    if '--wav' in sys.argv and au:
        out = sys.argv[sys.argv.index('--wav') + 1]; os.makedirs(out, exist_ok=True)
        for pl in sorted({p['player'] for p in au}):
            # (an empty end block carries no samples; older plugins stamped it with the previous block's index)
            bl = sorted({(p['session'], p['sample']): p for p in au if p['player'] == pl and p['n']}.values(), key=lambda p: p['sample'])
            if any('opus' in p for p in bl) and not opus_lib(): print('(no libopus: Opus audio written as silence)')
            pcm = track_pcm(bl)
            d = struct.pack('<%dh' % len(pcm), *pcm)
            with open(os.path.join(out, f'p{pl}.wav'), 'wb') as f:
                f.write(b'RIFF' + struct.pack('<I', 36 + len(d)) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 1, 16000, 32000, 2, 16) + b'data' + struct.pack('<I', len(d)) + d)
            print(f'wrote {os.path.join(out, f"p{pl}.wav")} ({len(pcm) / 16000:.1f} s)')
    s = [x for p in pk if p['kind'] == 2 for x in p['samples']]
    print(f'{len(pk)} packets, {ns} samples, {ni} input events' + (f', ticks {s[0][0]}..{s[-1][0]}' if s else ''))
