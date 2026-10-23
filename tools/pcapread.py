# Minimal pcapng/pcap reader: yields (ts_float, src_ip, sport, dst_ip, dport, udp_payload) for IPv4 UDP.
import struct
def _frames(path):
    d = open(path, 'rb').read()
    if d[:4] == b'\x0a\x0d\x0d\x0a':
        off = 0; le = '<'; linktypes = []; tsres = []
        while off + 12 <= len(d):
            btype, blen = struct.unpack_from(le + 'II', d, off)
            if btype == 0x0a0d0d0a:
                le = '<' if struct.unpack_from('<I', d, off + 8)[0] == 0x1a2b3c4d else '>'
                btype, blen = struct.unpack_from(le + 'II', d, off)
                linktypes = []; tsres = []
            elif btype == 1:
                lt = struct.unpack_from(le + 'H', d, off + 8)[0]; linktypes.append(lt); res = 1e-6
                o = off + 16
                while o + 4 <= off + blen - 4:
                    code, ln = struct.unpack_from(le + 'HH', d, o)
                    if code == 0: break
                    if code == 9: v = d[o + 4]; res = 2 ** -(v & 0x7f) if v & 0x80 else 10 ** -v
                    o += 4 + ((ln + 3) & ~3)
                tsres.append(res)
            elif btype == 6:
                iface, th, tl, caplen = struct.unpack_from(le + 'IIII', d, off + 8)
                yield ((th << 32 | tl) * tsres[iface], linktypes[iface], d[off + 28: off + 28 + caplen])
            elif btype == 3:
                caplen = blen - 16
                yield (0.0, linktypes[0], d[off + 12: off + 12 + caplen])
            off += blen
    else:
        le = '<' if d[:4] in (b'\xd4\xc3\xb2\xa1', b'\x4d\x3c\xb2\xa1') else '>'
        nano = d[:4] in (b'\x4d\x3c\xb2\xa1', b'\xa1\xb2\x3c\x4d')
        lt = struct.unpack_from(le + 'I', d, 20)[0]; off = 24
        while off + 16 <= len(d):
            s, us, cl, _ = struct.unpack_from(le + 'IIII', d, off)
            yield (s + us * (1e-9 if nano else 1e-6), lt, d[off + 16: off + 16 + cl]); off += 16 + cl
def udp(path):
    for ts, lt, f in _frames(path):
        if lt == 1: eth = struct.unpack_from('>H', f, 12)[0]; o = 14
        elif lt == 0: o = 4; eth = 0x800 if struct.unpack_from('<I', f, 0)[0] == 2 else 0
        elif lt == 113: eth = struct.unpack_from('>H', f, 14)[0]; o = 16
        elif lt == 101: eth = 0x800; o = 0
        else: continue
        if eth == 0x8100: eth = struct.unpack_from('>H', f, o + 2)[0]; o += 4
        if eth != 0x800 or f[o + 9] != 17: continue
        ihl = (f[o] & 15) * 4; src = '.'.join(map(str, f[o + 12:o + 16])); dst = '.'.join(map(str, f[o + 16:o + 20]))
        sp, dp, ul = struct.unpack_from('>HHH', f, o + ihl)
        yield ts, src, sp, dst, dp, f[o + ihl + 8: o + ihl + ul]
