#!/usr/bin/env python3
"""pack.py FOLDER OUT.rsm - make an archive that unpack can pause and resume.

Layout: "RSUM1\\0", header length, header CRC, header, then compressed chunks
(length, CRC32, data) ending with a zero length.
Two stages: long-range duplicate removal, then LZMA.
Duplicates are only found on 4 KiB boundaries. Input is read into memory.
"""
import lzma, os, struct, sys, zlib

BLOCK = 4096
CHUNK = 256 * 1024
DICT = 8 << 20


def dedupe(data):
    """Yield ops: 0,len,bytes for new data, 1,len,offset to repeat old output."""
    seen, lit, copy = {}, 0, None      # copy = (source, start, length)
    for pos in range(0, len(data), BLOCK):
        b = data[pos:pos + BLOCK]
        if copy and copy[0] + copy[2] < pos and data[copy[0] + copy[2]:copy[0] + copy[2] + len(b)] == b \
                and copy[0] + copy[2] + len(b) <= copy[1]:
            copy = (copy[0], copy[1], copy[2] + len(b))
            lit = pos + len(b)
            continue
        if copy:
            yield struct.pack("<BIQ", 1, copy[2], copy[0])
            copy = None
        src = seen.get(b)
        if src is None:
            seen[b] = pos
            continue
        if pos > lit:
            yield from literals(data, lit, pos)
        copy = (src, pos, len(b))
        lit = pos + len(b)
    if copy:
        yield struct.pack("<BIQ", 1, copy[2], copy[0])
    if len(data) > lit:
        yield from literals(data, lit, len(data))


def literals(data, a, b):
    for p in range(a, b, 1 << 24):
        part = data[p:min(b, p + (1 << 24))]
        yield struct.pack("<BIQ", 0, len(part), 0) + part


def main(folder, out):
    files = []
    for root, dirs, names in os.walk(folder):
        dirs.sort()
        files += [os.path.join(root, n) for n in sorted(names)]
    data, table = bytearray(), b""
    for f in files:
        with open(f, "rb") as h:
            body = h.read()
        name = os.path.relpath(f, folder).replace(os.sep, "/").encode()
        table += struct.pack("<HQ", len(name), len(body)) + name
        data += body
    data = bytes(data)
    c = lzma.LZMACompressor(lzma.FORMAT_ALONE, filters=[
        {"id": lzma.FILTER_LZMA1, "preset": 6, "dict_size": DICT}])
    stream = b"".join([c.compress(op) for op in dedupe(data)] + [c.flush()])
    props, body = stream[:5], stream[13:]
    header = struct.pack("<QII", len(data), zlib.crc32(data), len(files)) + props + table
    with open(out, "wb") as o:
        o.write(b"RSUM1\0" + struct.pack("<II", len(header), zlib.crc32(header)) + header)
        for i in range(0, len(body), CHUNK):
            part = body[i:i + CHUNK]
            o.write(struct.pack("<II", len(part), zlib.crc32(part)) + part)
        o.write(struct.pack("<II", 0, 0))
    print(f"{len(files)} files, {len(data):,} -> {os.path.getsize(out):,} bytes")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(*sys.argv[1:])
