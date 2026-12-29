"""Writes simple FreeArc archives for the tests."""
import lzma, os, re, struct, subprocess, tempfile, zlib

ENCODER = []   # command for tests/encode, needed for ppmd, lzp and dict


def num(v):
    for n in range(8):
        if v < 1 << 7 * (n + 1):
            return (v << (n + 1) | (1 << n) - 1).to_bytes(n + 1, "little")
    return b"\xff" + v.to_bytes(8, "little")


def lzma_filter(spec):
    f = {"id": lzma.FILTER_LZMA1, "preset": 1, "dict_size": size(spec.split(":")[1])}
    for k, v in re.findall(r":(lc|lp|pb)(\d)", spec):
        f[k] = int(v)
    return f


def size(s):
    n, u = re.fullmatch(r"(\d+)([kmg]?)b", s).groups()
    return int(n) << {"": 0, "k": 10, "m": 20, "g": 30}[u]


def raw(data, filters):
    c = lzma.LZMACompressor(lzma.FORMAT_ALONE, filters=filters)   # writes the end marker
    return (c.compress(data) + c.flush())[13:]


def enc_exe(data):
    f = {"id": lzma.FILTER_LZMA2, "preset": 0}
    return lzma.decompress(lzma.compress(data, lzma.FORMAT_RAW, filters=[{"id": lzma.FILTER_X86}, f]), lzma.FORMAT_RAW, filters=[f])


def enc_rep(data, window):
    out, seen = [struct.pack("<I", window)], {}
    step, part = 512, 1 << 20
    for base in range(0, len(data), part):
        end = min(len(data), base + part)
        lens, offs, lits, body, lit, p = [], [], [], [], base, base
        while p < end:
            b = data[p:p + step]
            src = seen.get(b)
            seen[b] = p
            if len(b) == step and p + step <= end and src is not None and p - src <= window:
                n = step
                while p + n + step <= end and data[src + n:src + n + step] == data[p + n:p + n + step]:
                    n += step
                lits.append(p - lit); body.append(data[lit:p]); lens.append(n); offs.append(p - src)
                p += n; lit = p
            else:
                p += step
        lits.append(end - lit); body.append(data[lit:end])
        rec = struct.pack(f"<I{len(lens)}I{len(lens)}I{len(lits)}I", len(lens), *lens, *offs, *lits) + b"".join(body)
        out.append(struct.pack("<I", len(rec)) + rec)
    return b"".join(out) + bytes(4)


def enc_delta(data, block=1 << 20):
    """Treats part of each block as rows of 4 changing bytes, or 2 fixed + 2 changing."""
    out = []
    for i in range(0, len(data), block):
        d = bytearray(data[i:i + block]); tables = []; p = 0
        for skip, fixed in ((100, (0, 0, 0, 0)), (7, (1, 0, 0, 1))):
            rows = min(5000, max(0, (len(d) - p - skip) // 4))
            if rows < 2:
                break
            p += skip; t = d[p:p + rows * 4]; new = bytearray(t)
            for r in range(rows - 1, 0, -1):
                borrow = 0
                for k in range(4):
                    if fixed[k]:
                        borrow = 0
                    else:
                        v = t[r * 4 + k] - t[r * 4 + k - 4] - borrow
                        new[r * 4 + k] = v & 255; borrow = v < 0
            if any(fixed):
                new = bytearray(x for want in (1, 0) for r in range(rows) for k, x in enumerate(new[r * 4:r * 4 + 4]) if fixed[k] == want)
            d[p:p + rows * 4] = new; p += rows * 4
            tables.append((skip, 16 | sum(f << k for k, f in enumerate(fixed)), rows))
        out.append(struct.pack("<II", len(d), len(tables) * 4) + b"".join(struct.pack("<I", t[c]) for c in range(3) for t in tables) + d)
    return b"".join(out)


def helper(data, *args):
    with tempfile.TemporaryDirectory() as t:
        a, b = os.path.join(t, "a"), os.path.join(t, "b")
        with open(a, "wb") as f:
            f.write(data)
        subprocess.run([*ENCODER, *map(str, args), a, b], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with open(b, "rb") as f:
            return f.read()


def encode(data, method):
    for m in method.split("+"):
        n = m.split(":")[0]
        if n == "rep":
            data = enc_rep(data, size(m.split(":")[1]))
        elif n == "delta":
            data = enc_delta(data)
        elif n == "exe":
            data = enc_exe(data)
        elif n == "dict":
            data = helper(data, "dict", size(m.split(":")[1]))
        elif n == "lzp":        # lzp:BLOCK:MINLEN:hBITS[:dBARRIER:sFARLEN]
            a = [x for x in m.split(":") if "%" not in x]
            data = helper(data, "lzp", size(a[1]), a[2], a[3][1:], size(a[4][1:]) if len(a) > 4 else 0x7FFFFFFF, a[5][1:] if len(a) > 5 else 32)
        elif n == "ppmd":       # ppmd:ORDER:MEMORY[:r]
            a = m.split(":")
            data = helper(data, "ppmd", a[1], size(a[2]), int(a[3:] == ["r"]))
        elif n == "lzma":
            data = raw(data, [lzma_filter(m)])
    return data


def make(path, blocks, control="lzma:1mb:normal:bt4:32"):
    """blocks: list of directories; each is a list of (method, [(folder, name, data or None for a folder)])."""
    out, index = bytearray(b"ArC\1" + bytes(8)), []

    def add(kind, body, method):
        packed = encode(body, method)
        index.append((kind, method, len(out), len(body), len(packed), zlib.crc32(body)))
        out.extend(packed)
        desc = b"ArC\1" + num(kind) + method.encode() + b"\0" + num(len(body)) + num(len(packed)) + struct.pack("<I", zlib.crc32(body))
        out.extend(desc + struct.pack("<I", zlib.crc32(desc)))

    for group in blocks:
        packed = [(m, encode(b"".join(f[2] or b"" for f in files), m), files) for m, files in group]
        start = []
        for _, p, _ in packed:
            start.append(len(out)); out.extend(p)
        files = [f for g in group for f in g[1]]; here = len(out)
        dirs = sorted({f[0] for f in files})
        cols = [num(len(group)), *(num(len(g[1])) for g in group), *(g[0].encode() + b"\0" for g in group),
                *(num(here - s) for s in start), *(num(len(p)) for _, p, _ in packed),
                num(len(dirs)), *(d.encode() + b"\0" for d in dirs),
                *(f[1].encode() + b"\0" for f in files), *(num(dirs.index(f[0])) for f in files),
                *(num(len(f[2] or b"")) for f in files), bytes(4 * len(files)),
                bytes(f[2] is None for f in files), *(struct.pack("<I", zlib.crc32(f[2] or b"")) for f in files)]
        add(3, b"".join(cols), control)
    here = len(out)
    foot = num(len(index)) + b"".join(num(k) + m.encode() + b"\0" + num(here - p) + num(o) + num(c) + struct.pack("<I", crc) for k, m, p, o, c, crc in index)
    add(4, foot + b"\0" + num(0) + b"\0" + num(0), control)
    with open(path, "wb") as f:
        f.write(out)
