"""Interrupts unpacking in every way we claim to survive.
Usage: test.py PROGRAM...   for example: test.py ./unpack   or: test.py wine ./unpack.exe
"""
import filecmp, os, random, shutil, signal, struct, subprocess, sys, tempfile, time, zlib
from concurrent.futures import ThreadPoolExecutor
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_arc
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CMD = [os.path.abspath(a) if os.path.exists(a) else a for a in sys.argv[1:]] or [os.path.join(HERE, "unpack")]
WINE = "wine" in CMD[0]
WIN = WINE or os.name == "nt"
make_arc.ENCODER = CMD[:-1] + [os.path.join(HERE, "encode.exe" if WIN else "encode")]
ENV = dict(os.environ, WINEDEBUG="-all")
T = tempfile.mkdtemp(prefix="rsum")
random.seed(7)
P = lambda *a: os.path.join(T, *a)


def popen(out, *arcs, every=8, mode="quit", more=()):
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    return subprocess.Popen([*CMD, "--every", str(every), "--on-error", mode, *more, out, *arcs], stdin=subprocess.DEVNULL,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8", env=ENV, creationflags=flags)


def run(*a, **k):
    p = popen(*a, **k)
    p.out, p.err = p.communicate(timeout=120)
    return p


def same(b, a=None):
    a = a or P("src")
    walk = lambda d: sorted(os.path.relpath(os.path.join(r, f), d) for r, _, n in os.walk(d) for f in n if ".resume" not in r)
    return walk(a) == walk(b) and filecmp.cmpfiles(a, b, walk(a), shallow=False)[0] == walk(a)


def check(cond, note=""):
    if not cond:
        raise AssertionError(note)
    return note


def saved_at(p):
    return next((int(l.split("resuming at ")[1].split()[0]) for l in p.out.splitlines() if "resuming at" in l), None)


def wait_saved(out, n):
    """Wait until save number n is on disk."""
    for _ in range(3000):
        if newest(out)[0] >= n:
            return
        time.sleep(0.01)
    raise AssertionError("no save appeared")


def newest(out):
    best = (0, "")
    d = os.path.join(out, ".resume")
    for f in os.listdir(d) if os.path.isdir(d) else []:
        if f.endswith((".a", ".b")):
            with open(os.path.join(d, f), "rb") as h:
                b = h.read(32)
            if len(b) == 32:
                best = max(best, (struct.unpack_from("<Q", b, 24)[0], os.path.join(d, f)))
    return best


def wait_line(p, text):
    seen = ""
    while text not in seen:
        l = p.stderr.readline()
        if not l:
            raise AssertionError("ended early: " + seen)
        seen += l


def make(path, files):
    """Hand-made archive holding only empty files, for testing names."""
    table = b"".join(struct.pack("<HQ", len(n), 0) + n for n in files)
    head = struct.pack("<QII", 0, 0, len(files)) + b"\x5d\0\0\x80\0" + table
    with open(path, "wb") as f:
        f.write(b"RSUM1\0" + struct.pack("<II", len(head), zlib.crc32(head)) + head + bytes(8))


def t_plain():
    p = run(P("o1"), A, B); check(p.returncode == 0 and "checksum OK" in p.out, p.err)
    check(same(P("o1"), P("both")), "files differ")
    p = run(P("o1"), A); check("already done" in p.out)
    os.remove(P("o1", "a.txt")); p = run(P("o1"), A, more=["--overwrite"])
    return check(p.returncode == 0 and same(P("o1"), P("both")), "deleted file was restored")


def t_kill():
    kills = 0
    for i in range(6):
        p = popen(P("o2"), A, every=1)
        try:
            wait_saved(P("o2"), newest(P("o2"))[0] + random.randint(2, 5)); time.sleep(random.uniform(0, .03))
            p.kill(); kills += p.wait() != 0
        finally:
            p.kill(); p.communicate()
    p = run(P("o2"), A)
    return check(p.returncode == 0 and kills >= 4 and (saved_at(p) or 0) > 0 and same(P("o2")), f"{kills} kills, last resume at {saved_at(p)}, {p.err}")


def t_stop():
    if WINE:
        return "skipped: no Ctrl+C from here"
    p = popen(P("o3"), A, every=2); wait_saved(P("o3"), 4); p.send_signal(signal.CTRL_BREAK_EVENT if WIN else signal.SIGINT); p.communicate()
    r = run(P("o3"), A)
    return check(p.returncode == 3 and (saved_at(r) or 0) > 0 and same(P("o3")), f"resumed at {saved_at(r)}")


def t_damage():
    d = bytearray(open(A, "rb").read()); d[len(d) // 2] ^= 0x55
    open(P("bad.rsm"), "wb").write(d)
    p = popen(P("o4"), P("bad.rsm"), mode="wait"); wait_line(p, "damaged")
    shutil.copy(A, P("good.tmp")); os.replace(P("good.tmp"), P("bad.rsm")); p.communicate(timeout=60)
    return check(p.returncode == 0 and same(P("o4")), "paused, good copy swapped in, continued")


def t_torn():
    p = popen(P("o5"), A, every=1); wait_saved(P("o5"), 5); p.kill(); p.communicate()
    with open(newest(P("o5"))[1], "r+b") as f:
        f.seek(1000); f.write(b"garbage")
    p = run(P("o5"), A)
    return check(p.returncode == 0 and (saved_at(p) or 0) > 0 and same(P("o5")), f"used older save at {saved_at(p)}")


def t_full():
    if os.name == "nt":
        return full_windows()
    m = P("small"); os.makedirs(m)
    if subprocess.run(["mount", "-t", "tmpfs", "-o", f"size={TOTAL * 6 // 10 + (18 << 20)}", "tmpfs", m], capture_output=True).returncode:
        return "skipped: cannot make a small disk here"
    try:
        p = popen(os.path.join(m, "o"), A, mode="wait"); wait_line(p, "cannot write")
        subprocess.run(["mount", "-o", f"remount,size={TOTAL * 3}", m], check=True); p.communicate(timeout=60)
        return check(p.returncode == 0 and same(os.path.join(m, "o")), "paused, space freed, continued")
    finally:
        subprocess.run(["umount", "-l", m])


def diskpart(script):
    with open(P("dp.txt"), "w") as f:
        f.write(script)
    return subprocess.run(["diskpart", "/s", P("dp.txt")], capture_output=True, text=True, errors="replace")


def full_windows():
    """A small virtual disk, filled up with a file that is deleted later. Needs administrator rights."""
    vhd = P("small.vhdx")
    try:
        r = diskpart(f'create vdisk file="{vhd}" maximum=160 type=expandable\nselect vdisk file="{vhd}"\nattach vdisk\n'
                     "create partition primary\nformat fs=ntfs quick\nassign letter=R\n")
    except OSError as e:
        return f"skipped: cannot make a small disk here ({e})"
    if r.returncode or not os.path.exists("R:\\"):
        if os.environ.get("CI"):
            raise AssertionError("could not make a disk: " + r.stdout[-300:])
        return "skipped: cannot make a small disk here"
    try:
        filler = shutil.disk_usage("R:\\").free - TOTAL * 6 // 10 - (18 << 20)
        with open("R:\\filler", "wb") as f:
            for _ in range(filler >> 20):
                f.write(bytes(1 << 20))
        p = popen("R:\\o", A, mode="wait"); wait_line(p, "cannot write")
        os.remove("R:\\filler"); p.communicate(timeout=60)
        return check(p.returncode == 0 and same("R:\\o"), "paused, space freed, continued")
    finally:
        diskpart(f'select vdisk file="{vhd}"\ndetach vdisk\n')


def t_existing():
    os.makedirs(P("o6")); open(P("o6", "a.txt"), "wb").write(b"mine" * (TOTAL // 4))
    p = run(P("o6"), A); check(p.returncode == 1 and "not overwriting" in p.err and open(P("o6", "a.txt"), "rb").read(4) == b"mine", p.err)
    p = run(P("o6"), A, more=["--overwrite"])
    return check(p.returncode == 0 and same(P("o6")), "kept unless --overwrite; longer file cut to size")


def t_lock():
    p = popen(P("o7"), P("bad2.rsm"), mode="wait")
    d = b""; wait_line(p, "damaged")
    r = run(P("o7"), A); p.kill(); p.communicate()
    return check(r.returncode == 1 and "another copy" in r.err, "second copy refused")


def t_names():
    bad = [b"../escape", b"/abs", b"a/../../b", b".resume/x", b"a//b", b"a\\..\\b"]
    if WIN:
        bad += [b"C:/x", b"a.txt:stream", b"NUL", b"con.txt", b"com1.log", b"x.", b"x ", b"RESUME~1/x", b".RESUME/x"]
    for i, n in enumerate(bad):
        make(P(f"n{i}.rsm"), [b"fine", n]); p = run(P("o8"), P(f"n{i}.rsm"))
        check(p.returncode == 1 and "unsafe" in p.err and not os.path.exists(P("o8", "fine")), f"{n} accepted: {p.err}")
    make(P("dup.rsm"), [b"Same", b"same" if WIN else b"Same"]); p = run(P("o8"), P("dup.rsm"))
    check(p.returncode == 1 and "same name" in p.err, p.err)
    os.makedirs(P("o9")); os.makedirs(P("outside")); os.symlink(P("outside"), P("o9", "d")) if not os.name == "nt" else None
    if os.name != "nt" and not WINE:
        make(P("ln.rsm"), [b"d/x"]); p = run(P("o9"), P("ln.rsm")); check(p.returncode == 1 and "link" in p.err, p.err)
    return f"{len(bad)} bad names refused"


def t_unicode_long():
    names = ["héllo wörld.txt", "日本語/ファイル.txt", "/".join(["long folder name " + "x" * 40] * 6) + "/deep.txt"]
    for i, n in enumerate(names):
        f = P("uni", n); os.makedirs(os.path.dirname(f), exist_ok=True); open(f, "w").write(str(i))
    pack("uni", "ünï.rsm"); p = run(P("öut"), P("ünï.rsm"))
    return check(p.returncode == 0 and same(P("öut"), P("uni")), p.err or "non-English and very long paths")


TEXT = "dict:512kb:80%:l8192:m400:s100+lzp:256kb:92%:65:h16:d1mb:s16+ppmd:8:24mb"
FULL = "rep:4mb+exe+delta+lzma:1mb:normal:bt4:128"


def files_of(d):
    r = []
    for root, dirs, names in os.walk(d):
        rel = os.path.relpath(root, d).replace(os.sep, "/"); rel = "" if rel == "." else rel
        r += [(rel, n, open(os.path.join(root, n), "rb").read()) for n in sorted(names)]
    return r


def t_arc_methods():
    f = files_of(P("src")); small = [(d, n, b[:700_001]) for d, n, b in f]
    os.makedirs(P("srcs")); jobs = []
    for d, n, b in small:
        os.makedirs(P("srcs", d), exist_ok=True); open(P("srcs", d, n), "wb").write(b)
    small.append(("", "prose.txt", prose[:900_001])); open(P("srcs", "prose.txt"), "wb").write(small[-1][2])
    os.makedirs(P("srcs", "emptydir"))
    methods = ["storing", "lzma:64kb:fast:32", "lzma:1mb:max:lc0:lp2:pb1", "rep:1mb", "rep:64kb+lzma:1mb", "delta", "exe", "exe+rep:256kb+lzma:1mb", "rep:96kb+rep:1mb", "delta+exe+storing", FULL,
               "dict:300kb", "lzp:8mb:64:h18", "lzp:200kb:20:h10:d32kb:s40", "ppmd:16:8mb", "ppmd:4:300kb", "ppmd:6:300kb:r", "ppmd:40:2mb", "ppmd:2:3000b", TEXT]
    for i, m in enumerate(methods):
        make_arc.make(P(f"m{i}.arc"), [[(m, small[:3]), ("storing", [("", "emptydir", None)])], [(m, small[3:])]])
        p = run(P(f"am{i}"), P(f"m{i}.arc")); check(p.returncode == 0 and same(P(f"am{i}"), P("srcs")) and os.path.isdir(P(f"am{i}", "emptydir")), f"{m}: {p.err}")
    for n in range(0, 12):   # tiny inputs, where the exe filter has special cases
        b = b"\x90\xe8\0\0\0\0\xe8\1\0\0\0\xe9"[:n]; make_arc.make(P(f"t{n}.arc"), [[("lzma:64kb", [("", "t", b)])]])
        p = run(P(f"at{n}"), P(f"t{n}.arc")); check(p.returncode == 0 and open(P(f"at{n}", "t"), "rb").read() == b, f"{n} bytes: {p.err}")
    return f"{len(methods)} method chains"


def kill_arc(out, arc, src, rounds=8, most=4):
    kills = 0
    for i in range(rounds):
        p = popen(out, arc, every=1)
        try:
            wait_saved(out, newest(out)[0] + random.randint(2, most)); time.sleep(random.uniform(0, .03))
            p.kill(); kills += p.wait() != 0
        finally:
            p.kill(); p.communicate()
    p = run(out, arc)
    return check(p.returncode == 0 and kills >= 5 and (saved_at(p) or 0) > 0 and same(out, src), f"{kills} kills, last resume at {saved_at(p)}, {p.err}")


def t_arc_kill():
    return kill_arc(P("a2"), ARC, P("src"))


def t_text_kill():
    return kill_arc(P("a7"), ARCT, P("srct"), 6, 3)


def t_arc_damage():
    d = bytearray(open(ARC, "rb").read()); d[len(d) * 2 // 3] ^= 0x55
    open(P("abad.arc"), "wb").write(d)
    # Swap in a good copy while it waits.
    p = popen(P("a3"), P("abad.arc"), mode="wait", every=1); wait_line(p, "is damaged")
    shutil.copy(ARC, P("agood.tmp")); os.replace(P("agood.tmp"), P("abad.arc")); p.communicate(timeout=60)
    check(p.returncode == 0 and same(P("a3")), "while waiting")
    # Stop at the damage instead, then run again: first still damaged, then fixed.
    open(P("abad.arc"), "wb").write(d)
    a = run(P("a4"), P("abad.arc"), every=1); b = run(P("a4"), P("abad.arc"), every=1)
    check(a.returncode == 3 and b.returncode == 3, "should stop")
    shutil.copy(ARC, P("abad.arc")); p = run(P("a4"), P("abad.arc"), every=1)
    return check(p.returncode == 0 and same(P("a4")), "repaired both while waiting and after stopping " + p.err)


def t_arc_unsupported():
    f = files_of(P("src2")); make_arc.make(P("un.arc"), [[("storing", f), ("grzip:8mb", [("", "other", b"zz")])]])
    p = run(P("a5"), P("un.arc")); check(p.returncode == 1 and "grzip" in p.err and not os.path.exists(P("a5", "second.txt")), p.err)
    p = run(P("a5"), P("un.arc"), more=["--skip-unsupported"]); check(p.returncode == 0 and same(P("a5"), P("src2")), p.err)
    make_arc.make(P("esc.arc"), [[("storing", [("../up", "x", b"1")])]]); p = run(P("a6"), P("esc.arc"))
    return check(p.returncode == 1 and "unsafe" in p.err, "named, refused, or skipped on request")


def fuzz(t, *methods):
    rnd = random.Random(3); f = [("d", "a", prose[:60_000]), ("", "b", bytes(5000) + noise[:9000] + prose[:30_000])]
    caught, n = 0, 40 if WINE else 150
    goods = []
    for m in methods:
        make_arc.make(P(t + ".arc"), [[(m, f)]]); goods.append(open(P(t + ".arc"), "rb").read())
        p = run(P(t + "good"), P(t + ".arc"), more=["--overwrite"]); check(p.returncode == 0, "undamaged archive must work: " + p.err)
    for i in range(n):
        d = bytearray(goods[i % len(goods)])
        for _ in range(rnd.randint(1, 3)):
            d[rnd.randrange(len(d))] = rnd.choice((0, 1, 127, 255, rnd.randrange(256)))
        if i % 11 == 0:
            d = d[:rnd.randrange(len(d))]
        open(P(f"{t}{i}.arc"), "wb").write(d); p = run(P(f"{t}o{i}"), P(f"{t}{i}.arc"))
        check(p.returncode in (0, 1, 3), f"crashed with {p.returncode} on {i}: {p.err[-300:]}"); caught += p.returncode != 0
        if p.returncode == 0:
            check(open(P(f"{t}o{i}", "b"), "rb").read() == f[1][2] and open(P(f"{t}o{i}", "d", "a"), "rb").read() == f[0][2], f"wrong output accepted on {i}")
    return f"{n} corrupted archives, {caught} rejected, no crash or wrong output"


def t_arc_fuzz():
    return fuzz("fz", FULL.replace("lzma:1mb:normal:bt4:128", "storing"))


def t_text_fuzz():
    return fuzz("ft", "dict:40kb", "lzp:50kb:20:h10:d32kb:s16", "ppmd:8:1mb", "ppmd:20:100kb:r", "dict:1mb+lzp:1mb:30:h12+ppmd:6:1mb")


def pack(src, dst):
    subprocess.run([sys.executable, os.path.join(HERE, "pack.py"), P(src), P(dst)], check=True, stdout=subprocess.DEVNULL)


# Words, noise, repeats further apart than the 8 MB dictionary, odd sizes.
os.makedirs(P("src", "sub")); os.makedirs(P("src2"))
words = [random.randbytes(random.randint(3, 9)) for _ in range(3000)]
text = b" ".join(random.choices(words, k=1_500_000)); noise = random.randbytes(9 << 20)
vocab = ["".join(random.choices("etaoinshrdlucmfwypvbgkjqxz", range(26, 0, -1), k=random.randint(2, 11))) for _ in range(4000)]
prose = " ".join(random.choices(vocab, [9000 // (i + 9) for i in range(4000)], k=2_700_000)).replace(" the", ".\nThe").encode()
parts = []   # passages that come back later, near and far
for i in range(0, len(prose), 5000):
    j = random.randrange(max(0, i - (1 << random.randint(12, 23))), i + 1); parts += [prose[i:i + 5000], prose[j:j + random.randint(10, 1500)]]
prose = b"".join(parts)
for name, body in {"a.txt": text, "noise.bin": noise, "sub/empty": b"", "sub/one": b"x",
                   "sub/z.bin": bytes(2 << 20) + noise + text[:7 << 20], "tail.bin": text[4096:5_000_001]}.items():
    open(P("src", name), "wb").write(body)
open(P("src2", "second.txt"), "wb").write(text[:300_000])
with ThreadPoolExecutor() as ex:
    list(ex.map(lambda a: pack(*a), [("src", "t.rsm"), ("src2", "t2.rsm")]))
shutil.copytree(P("src"), P("both")); shutil.copy(P("src2", "second.txt"), P("both"))
A, B = P("t.rsm"), P("t2.rsm")
ARC = P("t.arc"); fs = files_of(P("src"))
os.makedirs(P("srct")); open(P("srct", "long.txt"), "wb").write(prose); open(P("srct", "zero.txt"), "wb").write(bytes(300_000) + prose[:2_000_000])
ARCT = P("text.arc"); make_arc.make(ARCT, [[(TEXT, files_of(P("srct")))]])
make_arc.make(ARC, [[(FULL, fs[:4])], [("exe+rep:1mb+lzma:1mb", fs[4:])]])
d = bytearray(open(A, "rb").read()); d[len(d) // 2] ^= 1; open(P("bad2.rsm"), "wb").write(d)
TOTAL = sum(os.path.getsize(os.path.join(r, f)) for r, _, n in os.walk(P("src")) for f in n)
print(f"{TOTAL >> 20} MB of test data, {' '.join(CMD)}")

failed = 0
with ThreadPoolExecutor(4) as ex:
    jobs = [(n[2:], ex.submit(f)) for n, f in list(globals().items()) if n.startswith("t_")]
    for name, job in jobs:
        try:
            print(f"PASS {name}: {job.result()}")
        except Exception as e:
            failed += 1; print(f"FAIL {name}: {type(e).__name__} {e}")
shutil.rmtree(T, ignore_errors=True)
sys.exit(failed > 0)
