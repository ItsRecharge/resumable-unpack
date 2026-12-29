"""Makes its own data, then interrupts unpacking in every way we claim to survive."""
import filecmp, os, random, shutil, signal, struct, subprocess, sys, tempfile, time, zlib
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
UNPACK = os.path.join(HERE, "unpack")
T = tempfile.mkdtemp(prefix="rsum")
random.seed(7)
P = lambda *a: os.path.join(T, *a)


def run(out, *arcs, every=8, mode="quit"):
    return subprocess.run([UNPACK, "--every", str(every), "--on-error", mode, out, *arcs], capture_output=True, text=True)


def same(a, b):
    fa = sorted(os.path.relpath(os.path.join(r, f), a) for r, _, n in os.walk(a) for f in n)
    fb = sorted(os.path.relpath(os.path.join(r, f), b) for r, _, n in os.walk(b) for f in n if ".resume" not in r)
    return fa == fb and filecmp.cmpfiles(a, b, fa, shallow=False)[0] == fa


def ok(name, cond, extra=""):
    print(("PASS " if cond else "FAIL ") + name, extra)
    if not cond:
        sys.exit(1)


def saved_at(r):
    return next((int(l.split("resuming at ")[1].split()[0]) for l in r.stdout.splitlines() if "resuming at" in l), None)


# Mixed data: words, noise, repeats far apart (beyond the 8 MB dictionary), odd sizes.
os.makedirs(P("src", "sub"))
words = [bytes(random.choices(b"abcdefghijklmnop", k=random.randint(3, 9))) for _ in range(3000)]
text = b" ".join(random.choices(words, k=6_000_000))
noise = random.randbytes(12 << 20)
for name, body in {"a.txt": text, "noise.bin": noise, "sub/empty": b"", "sub/one": b"x",
                   "sub/z.bin": bytes(3 << 20) + noise + text[:20 << 20], "tail.bin": text[4096:12_000_001]}.items():
    with open(P("src", name), "wb") as f:
        f.write(body)
print(subprocess.run([sys.executable, os.path.join(HERE, "pack.py"), P("src"), P("t.rsm")], capture_output=True, text=True, check=True).stdout.strip())
A = P("t.rsm")
total = sum(os.path.getsize(os.path.join(r, f)) for r, _, n in os.walk(P("src")) for f in n)

t = time.time(); r = run(P("o1"), A, every=100000); base = time.time() - t
ok("plain unpack", r.returncode == 0 and same(P("src"), P("o1")), f"{base:.2f}s {r.stderr}")
ok("second run skips", "already done" in run(P("o1"), A).stdout)

kills, points = 0, []
for i in range(60):
    p = subprocess.Popen([UNPACK, "--every", "4", "--on-error", "quit", P("o2"), A], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        so, se = p.communicate(timeout=random.uniform(0.05, base * 0.5) if i < 59 else None)
    except subprocess.TimeoutExpired:
        p.send_signal(signal.SIGKILL); so, se = p.communicate(); kills += 1
    points += [l for l in so.splitlines() if "resuming" in l]
    if p.returncode == 0:
        break
ok("survives kill -9", p.returncode == 0 and kills > 0 and same(P("src"), P("o2")), f"{kills} kills, {len(points)} resumes {se}")

p = subprocess.Popen([UNPACK, "--every", "100000", P("o3"), A], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
time.sleep(base * 0.4); p.send_signal(signal.SIGINT); p.communicate()
r = run(P("o3"), A)
ok("Ctrl+C saves then resumes", p.returncode == 3 and (saved_at(r) or 0) > 0 and same(P("src"), P("o3")), f"resumed at {saved_at(r)} of {total}")

d = bytearray(open(A, "rb").read()); bad = len(d) // 2; d[bad] ^= 0x55
open(P("b.rsm"), "wb").write(d)
r = run(P("o4"), P("b.rsm"), every=100000)
ok("damage is caught", r.returncode == 3 and "damaged" in r.stderr)
p = subprocess.Popen([UNPACK, "--every", "100000", "--on-error", "wait", P("o5"), P("b.rsm")], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
time.sleep(base + 1); alive = p.poll() is None
shutil.copy(A, P("tmp")); os.replace(P("tmp"), P("b.rsm")); so, se = p.communicate(timeout=60)
ok("good copy swapped in while paused", alive and p.returncode == 0 and same(P("src"), P("o5")) and "damaged" in se)

# Spoil the newer save slot: the older one must be used.
p = subprocess.Popen([UNPACK, "--every", "4", P("o6"), A], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
time.sleep(base * 0.6); p.kill(); p.communicate()
slots = [P("o6", ".resume", f) for f in os.listdir(P("o6", ".resume"))]
new = max(slots, key=lambda s: struct.unpack_from("<Q", open(s, "rb").read(), 24)[0])
with open(new, "r+b") as f:
    f.seek(1000); f.write(b"garbage")
r = run(P("o6"), A)
ok("half-written save ignored", r.returncode == 0 and saved_at(r) is not None and same(P("src"), P("o6")), f"resumed at {saved_at(r)}")

os.makedirs(P("small"))
if subprocess.run(["mount", "-t", "tmpfs", "-o", f"size={total * 6 // 10}", "tmpfs", P("small")], capture_output=True).returncode == 0:
    try:
        p = subprocess.Popen([UNPACK, "--on-error", "wait", P("small", "o"), A], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        time.sleep(base + 1.5); alive = p.poll() is None
        subprocess.run(["mount", "-o", f"remount,size={total * 2}", P("small")], check=True)
        so, se = p.communicate(timeout=60)
        ok("disk full, space freed, continued", alive and p.returncode == 0 and "No space" in se and same(P("src"), P("small", "o")))
    finally:
        subprocess.run(["umount", "-l", P("small")])
else:
    print("SKIP disk full (cannot mount a small disk here)")

body = b"evil"; name = b"../escape"
head = struct.pack("<QII", 4, zlib.crc32(body), 1) + b"\x5d\0\0\x80\0" + struct.pack("<HQ", len(name), 4) + name
open(P("evil.rsm"), "wb").write(b"RSUM1\0" + struct.pack("<II", len(head), zlib.crc32(head)) + head + bytes(8))
r = run(P("o7"), P("evil.rsm"))
ok("unsafe path refused", r.returncode == 1 and "unsafe" in r.stderr and not os.path.exists(P("escape")))

for ev in (100000, 64, 8):
    ts = []
    for i in range(3):
        shutil.rmtree(P("s"), ignore_errors=True); t = time.time(); run(P("s"), A, every=ev); ts.append(time.time() - t)
    print(f"speed: save every {ev} MB: {min(ts):.2f}s for {total >> 20} MB")
shutil.rmtree(T)
