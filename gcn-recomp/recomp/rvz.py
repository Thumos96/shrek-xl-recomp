#!/usr/bin/env python3
"""Dolphin's RVZ and WIA disc images (GameCube): decode to a plain .iso.

Usage: rvz.py <image.rvz|image.wia> <out.iso>

The format, as Dolphin documents it (docs/WiaAndRvz.md in its source), for a GameCube
disc, which has no partitions and so no hash exceptions:

  header 1 (0x48 bytes)   magic "WIA\\x01" or "RVZ\\x01", versions, header 2's size, the
                          decoded size, ...
  header 2 (0xDC bytes)   disc type, compression (0 none, 2 bzip2, 3 LZMA, 4 LZMA2,
                          5 Zstandard), chunk size, the disc's first 0x80 bytes, where the
                          raw-data and group tables are, and the compressor's properties
  raw-data entries        the disc ranges stored as data, each a run of groups; the first
                          0x80 bytes come from header 2
  group entries           per chunk: where its bytes are (offset / 4), their size (RVZ: the
                          top bit says compressed), and for RVZ the size of its packed
                          stream; a size of 0 is a chunk of zeros

The tables are compressed like the groups. An RVZ group with a packed size is a stream of
records: a big-endian size whose top bit marks junk, then either that many bytes of data
or a 68-byte seed for the disc's pseudo-random padding, which is regenerated here
exactly (the lagged Fibonacci generator the IPL's mastering tools used).

Everything big-endian. Stdlib only: Zstandard is compression.zstd from Python 3.14, or the
zstandard package where it is installed.
"""
import bz2
import lzma
import struct
import sys

WIA_MAGIC = b'WIA\x01'
RVZ_MAGIC = b'RVZ\x01'
H1_SIZE = 0x48
BLOCK = 0x8000          # Wii block size; RVZ junk is generated in step with it
LFG_K, LFG_J, SEED_WORDS = 521, 32, 17


def is_wia_or_rvz(path):
    with open(path, 'rb') as f:
        return f.read(4) in (WIA_MAGIC, RVZ_MAGIC)


def _zstd_decompress(data):
    try:
        from compression import zstd  # Python 3.14
        return zstd.decompress(data)
    except ImportError:
        pass
    try:
        import zstandard
        return zstandard.ZstdDecompressor().decompress(data, max_output_size=1 << 31)
    except ImportError:
        sys.exit('error: this RVZ is Zstandard-compressed, which needs Python 3.14 or the '
                 '"zstandard" package (pip install zstandard); or convert it to .iso in Dolphin')


class _Decompressor:
    def __init__(self, kind, props):
        self.kind, self.props = kind, props

    def __call__(self, data):
        k = self.kind
        if k == 0:
            return data
        if k == 2:
            return bz2.decompress(data)
        if k == 5:
            return _zstd_decompress(data)
        if k in (3, 4):
            fid = lzma.FILTER_LZMA1 if k == 3 else lzma.FILTER_LZMA2
            filt = lzma._decode_filter_properties(fid, self.props)
            return lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=[filt]).decompress(data)
        sys.exit(f'error: compression type {k} is not supported (purge is WIA-only and rare; '
                 'convert the image to .iso in Dolphin)')


class _Junk:
    """The disc's padding generator (Dolphin's LaggedFibonacciGenerator). Words are kept
    as Python ints in a 2084-byte bytearray (big-endian, as output), and the generator's
    XOR passes are done 32 words (128 bytes) at a time as big integers."""

    def __init__(self, seed):
        b = [struct.unpack_from('>I', seed, 4 * i)[0] for i in range(SEED_WORDS)] + [0] * (LFG_K - SEED_WORDS)
        for i in range(SEED_WORDS, LFG_K):
            b[i] = ((b[i - 17] << 23) ^ (b[i - 16] >> 9) ^ b[i - 1]) & 0xFFFFFFFF
        b = [(x & 0xFF00FFFF) | ((x >> 2) & 0x00FF0000) for x in b]
        self.buf = bytearray(struct.pack(f'>{LFG_K}I', *b))
        self.pos = 0
        for _ in range(4):
            self._forward()

    def _forward(self):
        buf = self.buf
        w = 4

        def xor(dst, src, n):
            a = int.from_bytes(buf[dst * w:(dst + n) * w], 'big')
            c = int.from_bytes(buf[src * w:(src + n) * w], 'big')
            buf[dst * w:(dst + n) * w] = (a ^ c).to_bytes(n * w, 'big')
        xor(0, LFG_K - LFG_J, LFG_J)
        i = LFG_J
        while i < LFG_K:
            n = min(LFG_J, LFG_K - i)
            xor(i, i - LFG_J, n)
            i += n

    def skip(self, count):
        self.pos += count
        while self.pos >= LFG_K * 4:
            self._forward()
            self.pos -= LFG_K * 4

    def take(self, count):
        out = bytearray()
        while count:
            n = min(count, LFG_K * 4 - self.pos)
            out += self.buf[self.pos:self.pos + n]
            self.pos += n
            count -= n
            if self.pos == LFG_K * 4:
                self._forward()
                self.pos = 0
        return bytes(out)


def _unpack_rvz(stream, out_size, data_offset):
    """An RVZ group's packed stream to its `out_size` bytes; `data_offset` is where the
    group starts on the disc (junk is generated in step with 0x8000-byte blocks)."""
    out = bytearray()
    p = 0
    while len(out) < out_size:
        size, = struct.unpack_from('>I', stream, p)
        p += 4
        junk, size = size & 0x80000000, size & 0x7FFFFFFF
        if junk:
            g = _Junk(stream[p:p + 4 * SEED_WORDS])
            p += 4 * SEED_WORDS
            g.skip((data_offset + len(out)) % BLOCK)
            out += g.take(size)
        else:
            out += stream[p:p + size]
            p += size
    if len(out) != out_size:
        sys.exit(f'error: RVZ group at {data_offset:#x} unpacks to {len(out)} bytes, not {out_size}')
    return bytes(out)


def convert(src, dst, progress=True):
    with open(src, 'rb') as f:
        h1 = f.read(H1_SIZE)
        magic = h1[:4]
        if magic not in (WIA_MAGIC, RVZ_MAGIC):
            sys.exit(f'error: {src} is not a WIA or RVZ image')
        rvz = magic == RVZ_MAGIC
        h2_size, = struct.unpack_from('>I', h1, 0x0C)
        iso_size, = struct.unpack_from('>Q', h1, 0x24)
        h2 = f.read(h2_size)
        disc_type, comp, _level, chunk = struct.unpack_from('>IIiI', h2, 0)
        if disc_type != 1:
            sys.exit(f'error: {src} is a Wii disc (type {disc_type}); only GameCube images are supported')
        disc_header = h2[0x10:0x90]
        n_part, = struct.unpack_from('>I', h2, 0x90)
        n_raw, raw_off, raw_size = struct.unpack_from('>IQI', h2, 0xB4)
        n_grp, grp_off, grp_size = struct.unpack_from('>IQI', h2, 0xC4)
        props = h2[0xD5:0xD5 + h2[0xD4]]
        if n_part:
            sys.exit(f'error: {src} has partitions, which a GameCube disc does not')
        dec = _Decompressor(comp, props)

        def read_at(off, n):
            f.seek(off)
            return f.read(n)

        raws = dec(read_at(raw_off, raw_size))
        groups = dec(read_at(grp_off, grp_size))
        gsz = 12 if rvz else 8

        with open(dst, 'wb') as out:
            out.truncate(iso_size)
            out.seek(0)
            out.write(disc_header)
            done = 0
            for r in range(n_raw):
                d_off, d_size, g_index, g_count = struct.unpack_from('>QQII', raws, 24 * r)
                end = d_off + d_size
                base = d_off - d_off % BLOCK
                for k in range(g_count):
                    g_start = base + k * chunk
                    g_len = min(chunk, end - g_start)
                    if g_len <= 0:
                        break
                    e = struct.unpack_from('>III' if rvz else '>II', groups, gsz * (g_index + k))
                    off4, size = e[0], e[1]
                    packed = e[2] if rvz else 0
                    compressed = True
                    if rvz:
                        compressed = bool(size & 0x80000000)
                        size &= 0x7FFFFFFF
                    if size == 0:
                        data = bytes(g_len)
                    else:
                        raw = read_at(off4 * 4, size)
                        data = dec(raw) if (compressed and comp != 0) else raw
                        if packed:
                            data = _unpack_rvz(data, g_len, g_start)
                    lo = max(g_start, d_off)  # the first 0x80 bytes are header 2's
                    out.seek(lo)
                    out.write(data[lo - g_start:g_len])
                    done += 1
                    if progress and done % 500 == 0:
                        print(f'  {done}/{n_grp} groups', file=sys.stderr)
    return iso_size


def main():
    src, dst = sys.argv[1:3]
    n = convert(src, dst)
    print(f'{src} -> {dst} ({n} bytes)', file=sys.stderr)


if __name__ == '__main__':
    main()
