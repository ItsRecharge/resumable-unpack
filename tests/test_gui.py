"""Drives the real window on Windows. Usage: test_gui.py ResumableUnpack.exe"""
import ctypes, filecmp, os, random, shutil, subprocess, sys, tempfile, time
from ctypes import wintypes as w
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_arc

EXE = os.path.abspath(sys.argv[1])
T = tempfile.mkdtemp(prefix="rsumgui")
U = ctypes.WinDLL("user32", use_last_error=True)
U.SendMessageTimeoutW.argtypes = [w.HWND, w.UINT, w.WPARAM, ctypes.c_void_p, w.UINT, w.UINT, ctypes.POINTER(ctypes.c_size_t)]
U.PostMessageW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM]
U.GetDlgItem.argtypes = [w.HWND, ctypes.c_int]; U.GetDlgItem.restype = w.HWND
U.IsWindowEnabled.argtypes = [w.HWND]
U.GetWindowThreadProcessId.argtypes = [w.HWND, ctypes.POINTER(w.DWORD)]
ENUM = ctypes.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
START, PAUSE, STOP, STATUS = 106, 107, 108, 110   # must match gui_win.cpp
WM_CLOSE, WM_COMMAND, WM_GETTEXT = 0x10, 0x111, 0x0D


def windows(p, cls):
    """This program's top-level windows of a class; dialogs are class #32770."""
    found = []

    def each(h, _):
        pid = w.DWORD(); U.GetWindowThreadProcessId(h, ctypes.byref(pid)); b = ctypes.create_unicode_buffer(64); U.GetClassNameW(w.HWND(h), b, 64)
        if pid.value == p.pid and b.value == cls and U.IsWindowVisible(w.HWND(h)):
            found.append(h)
        return True
    U.EnumWindows(ENUM(each), 0)
    return found


def text(h, i):
    b = ctypes.create_unicode_buffer(1000); r = ctypes.c_size_t()
    U.SendMessageTimeoutW(U.GetDlgItem(h, i), WM_GETTEXT, 1000, b, 2, 5000, ctypes.byref(r))
    return b.value


def until(what, f, limit=60):
    end = time.time() + limit
    while time.time() < end:
        r = f()
        if r:
            return r
        time.sleep(0.03)
    raise SystemExit("FAIL: timed out waiting for " + what)


def launch(arc):
    p = subprocess.Popen([EXE, arc]); h = until("the window", lambda: windows(p, "ResumableUnpack"))[0]
    until("Start to be ready", lambda: U.IsWindowEnabled(U.GetDlgItem(h, START)))
    return p, h


def press(h, i):
    U.PostMessageW(h, WM_COMMAND, i, 0)


def finish(p, h):
    U.PostMessageW(h, WM_CLOSE, 0, 0)
    if p.wait(30):
        raise SystemExit(f"FAIL: exit code {p.returncode}")


def check(name, arc):
    if not all(filecmp.cmp(os.path.join(T, "src", n), os.path.join(T, arc, n), shallow=False) for n in data):
        raise SystemExit("FAIL: files differ: " + name)
    print("PASS " + name, flush=True)


random.seed(5)
data = {"noise.bin": random.randbytes(150 << 20), "words.txt": b"hello there " * 500_000}
os.makedirs(os.path.join(T, "src"))
for n, b in data.items():
    open(os.path.join(T, "src", n), "wb").write(b)
good = os.path.join(T, "good.arc"); bad = os.path.join(T, "bad.arc")
make_arc.make(good, [[("lzma:1mb:normal:bt4:32", [("", n, b) for n, b in data.items()])]])
d = bytearray(open(good, "rb").read()); d[len(d) * 3 // 4] ^= 0x55; open(bad, "wb").write(d)
part, skip = os.path.join(T, "part.arc"), os.path.join(T, "skip.arc")
shutil.copy(good, part)
make_arc.make(skip, [[("storing", [("", n, b) for n, b in data.items()]), ("ppmd:8:1mb", [("", "other", b"zz")])]])

p, h = launch(part)
press(h, START); until("Pause", lambda: U.IsWindowEnabled(U.GetDlgItem(h, PAUSE))); time.sleep(1); press(h, PAUSE)
until("paused text", lambda: text(h, STATUS).startswith("Paused."))
press(h, PAUSE); time.sleep(0.5); press(h, STOP); until("stopped text", lambda: text(h, STATUS).startswith("Stopped."))
press(h, START); time.sleep(0.5); finish(p, h)          # close the window while it works
if any(f.endswith(".done") for f in os.listdir(os.path.join(T, "part", ".resume"))):
    raise SystemExit("FAIL: finished before the window was closed, so nothing was tested")
p, h = launch(part); press(h, START); until("the end", lambda: text(h, STATUS).startswith("Finished")); finish(p, h)
check("pause, stop, close and continue", "part")

p, h = launch(bad); press(h, START)
box = until("the damage question", lambda: windows(p, "#32770"))[0]
shutil.copy(good, bad); U.PostMessageW(box, WM_COMMAND, 4, 0)     # 4 = Retry
until("the end", lambda: text(h, STATUS).startswith("Finished")); finish(p, h)
check("damaged archive replaced, then Retry", "bad")

p, h = launch(skip); press(h, START)
box = until("the unsupported question", lambda: windows(p, "#32770"))[0]
U.PostMessageW(box, WM_COMMAND, 6, 0)                             # 6 = Yes
until("the end", lambda: "left out" in text(h, STATUS)); finish(p, h)
check("unsupported files left out", "skip")
shutil.rmtree(T, ignore_errors=True)
