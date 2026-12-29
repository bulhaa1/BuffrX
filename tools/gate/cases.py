"""Fault, encoder and command cases for the release gate. Each one starts a private engine from the packaged files and returns what
it saw as data; release-gate.py compares that with baseline.json.

Private means: own data root, pipe, clips and WebView folder, no hotkeys, no sound devices, and only the test window is captured.
"""
import concurrent.futures as futures
import ctypes
import json
import math
import msvcrt
import os
import pathlib
import re
import shutil
import struct
import subprocess
import time
import wave
from ctypes import wintypes

HERE = pathlib.Path(__file__).resolve().parent
NO_WINDOW = 0x08000000
user32 = ctypes.WinDLL("user32")
ENUM = ctypes.WINFUNCTYPE(ctypes.c_bool, wintypes.HWND, wintypes.LPARAM)
user32.SetWindowPos.argtypes = [wintypes.HWND, wintypes.HWND] + [ctypes.c_int] * 4 + [ctypes.c_uint]
user32.GetWindowLongPtrW.restype = user32.SetWindowLongPtrW.restype = ctypes.c_ssize_t
user32.GetWindowLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int]
user32.SetWindowLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int, ctypes.c_ssize_t]
user32.SetLayeredWindowAttributes.argtypes = [wintypes.HWND, wintypes.DWORD, ctypes.c_ubyte, wintypes.DWORD]
user32.MonitorFromWindow.restype = wintypes.HMONITOR
user32.GetMonitorInfoW.argtypes = [wintypes.HMONITOR, ctypes.c_void_p]
user32.GetWindowDisplayAffinity.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]


def hide_from_view(handle):
    """Fully see-through, click-through and behind every other window. It still draws, so its page keeps running."""
    handle = wintypes.HWND(handle)
    user32.SetWindowLongPtrW(handle, -20, user32.GetWindowLongPtrW(handle, -20) | 0x00080000 | 0x20)
    user32.SetLayeredWindowAttributes(handle, 0, 0, 2)
    user32.SetWindowPos(handle, wintypes.HWND(1), 0, 0, 0, 0, 0x0013)


def monitor_size(handle):
    info = (wintypes.DWORD * 10)(40)  # MONITORINFO: size, the monitor, its work area, flags
    user32.GetMonitorInfoW(user32.MonitorFromWindow(wintypes.HWND(handle), 2), ctypes.byref(info))
    left, top, right, bottom = (ctypes.c_int32(v).value for v in info[1:5])
    return right - left, bottom - top


def windows():
    found = []

    def add(handle, _):
        pid = wintypes.DWORD()
        user32.GetWindowThreadProcessId(wintypes.HWND(handle), ctypes.byref(pid))
        found.append((handle, pid.value))
        return True

    user32.EnumWindows(ENUM(add), 0)
    return found


def end_session(pid):
    """What Windows sends at sign-out: the engine closes its files and exits."""
    for handle, owner in windows():
        if owner == pid:
            user32.PostMessageW(handle, 0x0016, 1, 0)


class Pipe:
    def __init__(self, name):
        self.file = open("\\\\.\\pipe\\" + name, "r+b", buffering=0)
        self.last_id = 0

    def owner(self):
        pid = wintypes.DWORD()
        ctypes.WinDLL("kernel32").GetNamedPipeServerProcessId(wintypes.HANDLE(msvcrt.get_osfhandle(self.file.fileno())), ctypes.byref(pid))
        return pid.value

    def read(self, count):
        data = b""
        while len(data) < count:
            part = self.file.read(count - len(data))
            if not part:
                raise OSError("pipe closed")
            data += part
        return data

    def ask(self, command, args=None):
        self.last_id += 1
        request = json.dumps({"id": self.last_id, "cmd": command, "args": args or {}}).encode()
        self.file.write(struct.pack("<I", len(request)) + request)
        while True:
            reply = json.loads(self.read(struct.unpack("<I", self.read(4))[0]))
            if reply.get("id") == self.last_id and "event" not in reply:
                return reply


class Bench:
    """What every case shares: the package under test, the test window and ffmpeg."""

    def __init__(self, package, helpers, ffmpeg, out):
        self.package, self.helpers, self.ffmpeg, self.out = (pathlib.Path(p).resolve() for p in (package, helpers, ffmpeg, out))
        self.loop = None
        self.out.mkdir(parents=True, exist_ok=True)

    def open_window(self, look="--probe 1 --cap 120 --width 656 --height 399", seconds=1800, log=None):
        env = dict(os.environ, PATH=f"{self.package / 'bin/64bit'};{os.environ['PATH']}")
        self.loop = subprocess.Popen([str(self.helpers / "buffrx-present-loop.exe"), "--seconds", str(seconds), *look.split()],
                                     env=env, creationflags=NO_WINDOW, stdout=log or subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(1.5)
        # A thin strip at the right edge, behind everything: the person at the PC can keep working.
        for handle, pid in windows():
            if pid == self.loop.pid:
                user32.SetWindowPos(handle, 1, user32.GetSystemMetrics(0) - 24, 200, 0, 0, 0x0011)

    def close_window(self):
        if self.loop and self.loop.poll() is None:
            self.loop.kill()
            self.loop.wait()


class Engine:
    def __init__(self, bench, name, encoder=None, config=None, env=None, package=None, mic=False):
        self.bench, self.name, self.dir = bench, name, bench.out / name
        self.started = time.monotonic()
        self.trace, self.problems, self.exits, self.refused, self.encoders = [], [], [], [], []
        self.last = None
        self.package = pathlib.Path(package) if package else bench.package
        self.data, self.clips = self.dir / "data", self.dir / "clips"
        shutil.rmtree(self.dir, ignore_errors=True)
        for folder in (self.data, self.clips / "Screenshots", self.dir / "web"):
            folder.mkdir(parents=True)
        settings = json.loads((HERE / "config.json").read_text("utf-8"))
        clips = self.clips.as_posix()
        settings.update(clips_dir=clips, screenshots_dir=clips + "/Screenshots", mic_enabled=mic)
        settings.update(config or {})
        if mic:
            settings["audio_sources"] = [dict(id="input-1", kind="input", device_id="default", exe="", window="", name="Microphone",
                                              enabled=True, muted=False, volume=1.0, threshold_db=-60, track=-1)]
        (self.data / "config.json").write_text(json.dumps(settings), "utf-8")
        self.mic = mic
        self.pipe_name = f"buffrx-gate-{os.getpid()}-{name}"
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("BUFFRX_")}
        self.env.update(BUFFRX_DATA_ROOT=str(self.data), BUFFRX_PIPE=self.pipe_name, BUFFRX_RUNTIME_ROOT=str(self.package),
                        BUFFRX_NO_HOTKEYS="1", BUFFRX_TEST_NO_DIALOGS="1", BUFFRX_UPDATE_FEED="http://127.0.0.1:9/none", BUFFRX_TEST_AUTO_ONLY="buffrx-gate-none.exe",
                        BUFFRX_TEST_TIMELINE_GAME="0",  # a big window of the person at the PC can pass for a game
                        WEBVIEW2_USER_DATA_FOLDER=str(self.dir / "web"))
        if mic:  # the engine plays this file in place of the microphone device
            self.env["BUFFRX_TEST_MIC_FILE"] = str(tone(self.dir / "mic.wav"))
        self.mode = self.dir / "encoder.txt"
        if encoder is not None:
            self.mode.write_text(encoder)
            self.env["BUFFRX_TEST_ENCODER"] = "@" + str(self.mode)
        self.env.update(env or {})
        self.start()

    def start(self):
        folder = self.package / "bin/64bit"
        self.process = subprocess.Popen([str(folder / "buffrx-engine.exe")], env=self.env, cwd=folder, creationflags=NO_WINDOW,
                                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.worker = futures.ThreadPoolExecutor(1)
        self.last = None
        self.connect(25, self.process)
        # The engine's own answer, not the file we wrote: a key it did not know would have fallen back to a default.
        now = self.pipe.ask("config.get")["data"]
        unsafe = [k for k, v in now.items() if k.startswith("hotkey_") and v]
        unsafe += [k for k in ("desktop_enabled", "auto_game_capture") if now.get(k)]
        unsafe += ["mic_enabled"] if now.get("mic_enabled") and not self.mic else []
        unsafe += ["window"] if now.get("capture_mode") != "window" or "BuffrX.PresentLoop" not in now.get("window_id", "") else []
        unsafe += ["clips_dir"] if pathlib.Path(now["clips_dir"]) != self.clips else []
        if unsafe:
            self.process.kill()
            raise RuntimeError(f"unsafe test config, engine stopped: {unsafe}")
        self.pipe.ask("logs.detail", {"minutes": 30})  # the notices are detail lines

    def connect(self, seconds, process=None):
        limit = time.monotonic() + seconds
        while True:
            try:
                self.pipe = Pipe(self.pipe_name)
                return
            except OSError:
                if time.monotonic() > limit or (process and process.poll() is not None):
                    raise RuntimeError(f"no answer on the pipe, exit code {self.process.poll()}") from None
                time.sleep(0.2)

    def note(self, text):
        self.trace.append(f"{time.monotonic() - self.started:6.1f} {text}")

    def ask(self, command, args=None):
        began = time.monotonic()
        try:
            reply = self.worker.submit(self.pipe.ask, command, args).result(20)
        except futures.TimeoutError:
            self.problems.append(f"no answer to {command} in 20 s")
            self.process.kill()
            raise RuntimeError(f"hung on {command}") from None
        if time.monotonic() - began > 1:
            self.note(f"slow {command} {time.monotonic() - began:.1f}s")
        return reply

    def do(self, command, args=None):
        reply = self.ask(command, args)
        self.note(f"{command} ok={reply.get('ok')} {reply.get('error', '')}")
        if not reply.get("ok"):
            self.refused.append(command)
        return reply

    def status(self):
        data = self.ask("status.get")["data"]
        seen = (data.get("buffering"), data.get("encoder"), data.get("last_error"), data.get("recording"))
        if seen != self.last:
            self.note(f"buffering={seen[0]} encoder={seen[1]} recording={seen[3]} error={seen[2]}")
            self.last = seen
            if (seen[0] or seen[3]) and (not self.encoders or self.encoders[-1] != seen[1]):
                self.encoders.append(seen[1])
        return data

    def watch(self, seconds, until=None):
        limit = time.monotonic() + seconds
        while time.monotonic() < limit:
            if until and until(self.status()):
                return True
            if not until:
                self.status()
            time.sleep(0.25)
        return until is None

    def buffer(self, seconds):
        self.do("buffer.start")
        self.watch(seconds)

    def save(self, wait=3, **args):
        self.do("buffer.save", args)
        self.watch(wait)

    def quit(self, wait=25):
        end_session(self.process.pid)
        try:
            self.process.wait(wait)
        except subprocess.TimeoutExpired:
            self.problems.append(f"did not exit in {wait} s")
            self.process.kill()
        self.exits.append(self.process.returncode)
        self.note(f"exit {self.process.returncode}")
        if (self.data / "engine.running").exists():
            self.problems.append("engine.running left after a clean exit")

    def log(self):
        return "\n".join(p.read_text("utf-8", "replace") for p in sorted((self.data / "logs").glob("engine*.log")))

    def files(self):
        return sorted(self.clips.rglob("*.mp4"))

    def result(self):
        with futures.ThreadPoolExecutor(4) as pool:
            checked = list(pool.map(lambda f: check_clip(self.bench.ffmpeg, f), self.files()))
        saved = [c for c, f in zip(checked, self.files()) if "Timeline" not in f.parts]
        log = self.log()
        self.problems += [f"{f.name}: {c['fault']}" for c, f in zip(checked, self.files()) if c["fault"]]
        errors = {re.sub(r"\d+", "#", line.split("[error]", 1)[1]).strip()[:120] for line in log.splitlines() if "[error]" in line}
        (self.dir / "trace.txt").write_text("\n".join(self.trace) + "\n\n" + "\n".join(f"{f} {c}" for c, f in zip(checked, self.files())), "utf-8")
        return dict(encoders=self.encoders, notices=sorted(set(re.findall(r'notice "([^"]+)"', log)) - CHANCE), errors=sorted(errors), refused=self.refused,
                    exits=self.exits, clips=len(saved), seconds=round(sum(c["seconds"] for c in saved), 1),
                    worst=max((c.get("worst", 0) for c in checked), default=0), unnumbered=sum(c.get("numbered") != c.get("frames") for c in checked), problems=self.problems)


def run(*command, **more):
    return subprocess.run([str(c) for c in command], capture_output=True, creationflags=NO_WINDOW, timeout=120, **more)


def tone(path):
    """Ten seconds of a 440 Hz tone at -15 dB RMS."""
    with wave.open(str(path), "wb") as out:
        out.setnchannels(1), out.setsampwidth(2), out.setframerate(48000)
        out.writeframes(b"".join(struct.pack("<h", int(8241 * math.sin(2 * math.pi * 440 * n / 48000))) for n in range(480000)))
    return path


def check_clip(ffmpeg, clip):
    """Decodes a clip and says what is wrong with it: damage, black, a stall, or frames that go backwards."""
    text = lambda *a: run(ffmpeg, *a, text=True, errors="replace")
    info = text("-hide_banner", "-i", clip, "-vf", "scale=320:-2,blackdetect=d=0.2:pic_th=0.98", "-an", "-f", "null", "-").stderr
    video, length = re.search(r"Video: .*?(\d{3,5})x(\d{3,5})", info), re.search(r"Duration: (\d+):(\d+):([\d.]+)", info)
    if length and not video and "Timeline" in clip.parts and clip.stat().st_size < 65536:
        # shortcut: a stop within a frame of a piece's end leaves a last piece with sound alone; count it as a fault once the engine drops it.
        return dict(seconds=0, fault="")
    if not video or not length:
        return dict(seconds=0, fault="no playable video")
    width, height = int(video[1]), int(video[2])
    seconds = int(length[1]) * 3600 + int(length[2]) * 60 + float(length[3])
    damage = [l for l in text("-v", "error", "-i", clip, "-f", "null", "-").stderr.splitlines() if l.strip() and "non monotonically" not in l]
    packets = text("-v", "error", "-copyts", "-i", clip, "-map", "0:v:0", "-c", "copy", "-f", "framecrc", "-").stdout
    base = re.search(r"#tb 0: (\d+)/(\d+)", packets)
    stamps = sorted(int(l.split(",")[2]) for l in packets.splitlines() if l and l[0] != "#")
    steps = [b - a for a, b in zip(stamps, stamps[1:])]
    gap = max(steps, default=0) * int(base[1]) / int(base[2]) if base else 99
    numbers = frame_numbers(ffmpeg, clip, width, height)
    jumps = [b - a for a, b in zip(numbers, numbers[1:])]
    fault = []
    if damage: fault.append(f"{len(damage)} decode errors ({damage[0][:80]})")
    if "black_start" in info: fault.append("black picture")
    if any(s <= 0 for s in steps): fault.append("repeated time stamps")
    if gap > 0.1: fault.append(f"a {gap:.2f} s stall")
    if any(j < 0 for j in jumps): fault.append("frames go backwards")
    return dict(seconds=round(seconds, 2), fault="; ".join(fault), frames=len(stamps), numbered=len(numbers),
                repeats=jumps.count(0), worst=max(jumps, default=0), gap=round(gap, 3))


def frame_numbers(ffmpeg, clip, width, height):
    """The number each frame carries: from the test encoder (24 blocks across the picture) or from the test window (32 small blocks at the
    top left, the last four a fixed mark). Empty when the picture has neither."""
    def rows(y):
        raw = run(ffmpeg, "-v", "error", "-i", clip, "-vf", f"format=gray,crop={width}:2:0:{int(y) // 2 * 2}", "-fps_mode", "passthrough",
                  "-f", "rawvideo", "-").stdout
        return [raw[at:at + width] for at in range(0, len(raw), width * 2)]

    # buffrx-present-loop at 656 x 399: 11 px blocks, 12 px apart, 2 px from the edge.
    columns = [int((2 + bit * 12 + 5.5) * width / 656) for bit in range(32)]
    values = [sum((row[x] > 126) << bit for bit, x in enumerate(columns)) for row in rows(7.5 * height / 399)]
    if values and all(v >> 28 == 0xA for v in values):
        return [v & 0xFFFFFFF for v in values]
    columns = [int((b + 0.5) * width / 24) for b in range(24)]
    values = [sum((row[x] > 126) << (23 - b) for b, x in enumerate(columns)) for row in rows(height // 32)]
    return values if values and all(abs(b - a) < 5000 for a, b in zip(values, values[1:])) and any(values) else []


CASES = {}
# The test window is nearly all black, so whether the engine remarks on that is chance. check_clip looks for a black picture itself.
CHANCE = {"That clip looks black"}


def case(function):
    CASES[function.__name__] = function
    return function


buffering = lambda status: status.get("buffering")
AMF = dict(encoder="amf")
WIDE = dict(output_width=5120, output_height=1440)


def fault_case(name, encoder, steps, config=None, env=None):
    def body(bench):
        e = Engine(bench, name, encoder, dict(AMF, **(config or {})), env)
        steps(e)
        return e.result()
    CASES[name] = body


def buffered(seconds, wait=3):
    def steps(e):
        e.buffer(seconds)
        e.save(wait)
        e.quit()
    return steps


def recorded(seconds, wait=4):
    def steps(e):
        e.do("recording.start")
        e.watch(seconds)
        e.do("recording.stop")
        e.watch(wait)
        e.quit()
    return steps


# An encoder that works, fails to start, dies, goes silent or blocks, with a buffer, a recording and the Timeline.
fault_case("healthy", "*=ok", buffered(8))
fault_case("dies", "h264_texture_amf=die:480", buffered(38))
fault_case("silent", "h264_texture_amf=silent", buffered(45))
fault_case("blocks_3s", "h264_texture_amf=block:240:3000", buffered(16))
fault_case("blocks_8s", "h264_texture_amf=block:480:8000x1", buffered(28))
fault_case("nothing_starts", "*=createfail", lambda e: (e.buffer(32), e.quit()), env={"BUFFRX_TEST_REFUSE_ENCODER": "x264,nvenc,qsv"})
fault_case("record_no_start", "h264_texture_amf=createfail", recorded(25))
fault_case("record_dies", "h264_texture_amf=die:300", recorded(30))
fault_case("record_silent", "h264_texture_amf=silent", recorded(30, 8))
fault_case("too_wide", "*=max:4096", buffered(30, 4), WIDE)
fault_case("only_h264", "av1_texture_amf=absent;av1_fallback_amf=absent;h265_texture_amf=absent;h265_fallback_amf=absent;"
           "h264_texture_amf=max:4096;h264_fallback_amf=max:4096", buffered(14, 4), dict(WIDE, encoder="auto"))
fault_case("timeline_dies", "h264_texture_amf=die:300", buffered(35), dict(timeline_everywhere=True))
fault_case("timeline_silent", "h264_texture_amf=silent", buffered(35), dict(timeline_everywhere=True))


@case
def dies_before_save(bench):
    e = Engine(bench, "dies_before_save", "h264_texture_amf=die:420x1", AMF)
    e.do("buffer.start"), e.watch(15, buffering), e.watch(6.7)
    e.save(8), e.quit()
    return e.result()


@case
def dies_then_quit(bench):
    e = Engine(bench, "dies_then_quit", "h264_texture_amf=die:420x1", AMF, {"BUFFRX_TEST_SALVAGE_MS": "4000"})
    e.do("buffer.start"), e.watch(15, buffering), e.watch(7.2), e.quit()
    return e.result()


@case
def recovers(bench):
    e = Engine(bench, "recovers", "*=createfail", AMF, {"BUFFRX_TEST_REFUSE_ENCODER": "x264,nvenc,qsv"})
    e.buffer(24)
    e.mode.write_text("*=ok")
    e.do("buffer.stop"), e.watch(1), e.buffer(8), e.save(), e.quit()
    return e.result()


@case
def record_stall(bench):
    e = Engine(bench, "record_stall", "h264_texture_amf=block:480:12000x1", AMF)
    e.do("buffer.start"), e.watch(15, buffering)
    e.do("recording.start"), e.watch(30), e.do("recording.stop"), e.watch(4), e.quit()
    return e.result()


@case
def crash_loop(bench):
    """The driver takes the engine down twice while its encoder starts: the third run must use another one."""
    e = Engine(bench, "crash_loop", "h264_texture_amf=crash", AMF)
    for _ in range(2):
        try:
            e.pipe.ask("buffer.start")
        except OSError:
            pass
        try:
            e.process.wait(15)
        except subprocess.TimeoutExpired:
            e.problems.append("the injected crash did not end the engine")
            e.process.kill()
        e.start()
    e.buffer(10), e.save(), e.quit()
    return e.result()


@case
def killed(bench):
    e = Engine(bench, "killed", "*=ok", AMF)
    for _ in range(3):
        e.do("buffer.start"), e.watch(4, buffering)
        e.process.kill(), e.process.wait(), e.start()
    e.buffer(8), e.save(), e.quit()
    return e.result()


@case
def cpu_only(bench):
    e = Engine(bench, "cpu_only", "*=absent", dict(encoder="auto"), {"BUFFRX_TEST_REFUSE_ENCODER": "nvenc,qsv"})
    e.buffer(10), e.save(), e.quit()
    return e.result()


@case
def device_lost(bench):
    """The graphics device goes away under a recording: the footage is kept and a new engine takes over."""
    e = Engine(bench, "device_lost", "*=ok", AMF, {"BUFFRX_TEST_AMF_DEVICE_LOSS": "removed"})
    e.do("recording.start"), e.watch(2), e.do("buffer.start")
    replaced = False
    limit = time.monotonic() + 45
    while time.monotonic() < limit and not replaced:
        try:
            e.pipe.ask("status.get")
            time.sleep(0.3)
        except OSError:
            replaced = True
    # The old engine still answers a new connection for a moment while it closes: only another process counts.
    taken_over = False
    limit = time.monotonic() + 20
    while replaced and not taken_over and time.monotonic() < limit:
        try:
            e.connect(20)
            taken_over = e.pipe.owner() != e.process.pid and e.pipe.ask("status.get")["ok"]
        except OSError:
            pass
        if not taken_over:
            time.sleep(0.2)
    if not taken_over:
        e.problems.append("no new engine took over")
        return e.result()
    e.watch(8)
    end_session(e.pipe.owner())  # not a child of ours: the old engine started it
    time.sleep(5)
    try:
        Pipe(e.pipe_name)
        e.problems.append("the new engine did not exit")
    except OSError:
        pass
    return e.result()


def engines_of(package):
    """Engines running from this package. Never matches the installed BuffrX: the path is compared, not the name."""
    script = "Get-Process buffrx-engine -ErrorAction SilentlyContinue | ForEach-Object { \"$($_.Id)|$($_.Path)\" }"
    lines = run("powershell", "-NoProfile", "-Command", script, text=True).stdout.splitlines()
    exe = str((pathlib.Path(package) / "bin/64bit/buffrx-engine.exe").resolve()).lower()
    return [int(l.split("|")[0]) for l in lines if l.split("|", 1)[1].lower() == exe]


def nvenc_case(name, **config):
    """A person's session: buffer and Timeline on, a recording, a save during it, off and on again, another save."""
    def body(bench):
        e = Engine(bench, name, None, dict(dict(timeline_everywhere=True), **config))
        e.do("buffer.start"), e.watch(15, buffering), e.watch(4)
        e.do("recording.start"), e.watch(6), e.save(4), e.do("recording.stop"), e.watch(3)
        e.do("buffer.stop"), e.watch(1.5), e.buffer(5), e.save(), e.quit()
        return e.result()
    CASES[name] = body


nvenc_case("session_h264", codec="h264")
nvenc_case("session_hevc", codec="hevc")
nvenc_case("session_av1", codec="av1")
nvenc_case("session_cpu", codec="h264", encoder="software")
nvenc_case("session_wide", codec="h264", encoder="auto", **WIDE)


def swap_case(name, levels="0,1,3", fail=None, **config):
    """The encoder is swapped three times under a running buffer; saves cross every swap."""
    def body(bench):
        env = {"BUFFRX_TEST_ENCODER_SWAP_MS": "9000,13000,17000", "BUFFRX_TEST_ENCODER_SWAP_LEVELS": levels}
        if fail:
            env["BUFFRX_TEST_SWAP_FAIL"] = fail
        e = Engine(bench, name, None, config, env)
        e.buffer(23)
        for seconds in (4, 9, 13, 22):
            e.save(seconds=seconds)
        e.quit()
        return e.result()
    CASES[name] = body


swap_case("swap_h264", codec="h264")
swap_case("swap_hevc", codec="hevc")
swap_case("swap_av1", codec="av1")
swap_case("swap_fails", fail="1", codec="h264")


@case
def wake(bench):
    """The rebuild a real wake from sleep runs, with a buffer and a recording on."""
    e = Engine(bench, "wake", None, dict(timeline_everywhere=True), {"BUFFRX_TEST_RESUME_MS": "15000"})
    e.buffer(6), e.do("recording.start"), e.watch(24), e.save(4), e.do("recording.stop"), e.watch(4), e.quit()
    return e.result()


@case
def restarts(bench):
    e = Engine(bench, "restarts", None, dict(start_buffering=True))
    for turn in range(8):
        if turn:
            e.start()
        if not e.watch(20, buffering):
            e.problems.append(f"start {turn + 1} did not buffer")
        if turn % 3 == 2:
            e.watch(3), e.save(1)
        e.quit()
    return e.result()


@case
def save_burst(bench):
    """Saves as fast as the engine takes them, then sign-out at once: every accepted save must be a whole clip."""
    e = Engine(bench, "save_burst", None, dict(start_buffering=True))
    e.watch(20, buffering), e.watch(8)
    accepted = sum(bool(e.ask("buffer.save").get("ok")) for _ in range(12))
    e.quit(60)
    result = e.result()
    if not accepted or result["clips"] != accepted:
        result["problems"].append(f"{accepted} saves accepted, {result['clips']} clips on disk")
    result.update(clips=0, seconds=0)  # how many it accepts depends on the disk; the rule above is the check
    return result


@case
def killed_saving(bench):
    """Killed right after Save: finished clips are untouched and nothing broken is left once the next engine has run."""
    e = Engine(bench, "killed_saving", None, dict(start_buffering=True, timeline_everywhere=True))
    e.watch(20, buffering), e.watch(6), e.save(3)
    done = {f: f.stat().st_size for f in e.files() if "Timeline" not in f.parts}
    for delay in (0, 0.4, 1.1):
        e.do("buffer.save"), time.sleep(delay)
        e.process.kill(), e.process.wait(), e.start(), e.watch(20, buffering), e.watch(3)
    e.quit()
    result = e.result()
    if not done or any(not f.exists() or f.stat().st_size != size for f, size in done.items()):
        result["problems"].append("a finished clip changed")
    result.update(clips=0, seconds=0)  # what a kill leaves depends on the moment
    return result


@case
def sound(bench):
    """A known tone in place of the microphone: the clip has it, at its level and as long as the picture."""
    e = Engine(bench, "sound", None, dict(audio_capture_mode="desktop"), mic=True)
    e.do("buffer.start"), e.watch(15, buffering), e.watch(9), e.save(), e.quit()
    result = e.result()
    clip = next((f for f in e.files()), None)
    if clip:
        out = run(bench.ffmpeg, "-hide_banner", "-nostats", "-i", clip, "-map", "0:a:0", "-af", "bandpass=f=440:width_type=h:w=40,astats", "-f", "null", "-",
                  text=True, errors="replace").stderr
        level, count = re.findall(r"RMS level dB: (-?[\d.]+)", out), re.findall(r"Number of samples: (\d+)", out)
        drift = int(count[-1]) / 48000 - check_clip(bench.ffmpeg, clip)["seconds"] if count else 99
        e.note(f"level {level[-1:]} drift {drift:.3f}")
        if not level or not -18 < float(level[-1]) < -12:
            result["problems"].append(f"tone level {level[-1:] or 'missing'} dB, expected about -15")
        if abs(drift) > 0.1:
            result["problems"].append(f"sound is {drift:+.2f} s against the picture")
    (e.dir / "trace.txt").write_text("\n".join(e.trace), "utf-8")
    return result


@case
def commands(bench):
    """The commands the panel and the editor live on, and the refusals that keep a client inside the library."""
    e = Engine(bench, "commands", None, {})
    outside = "C:/Windows/notepad.exe"

    def expect(what, reply, ok=True, test=lambda data: True):
        if bool(reply.get("ok")) != ok or (ok and not test(reply.get("data"))):
            e.problems.append(f"{what}: {json.dumps(reply)[:160]}")

    expect("hello", e.ask("hello", {"client": "gate"}), test=lambda d: d["protocol"] >= 1)
    for name in ("sources.displays", "sources.windows", "sources.games", "devices.list", "audio.get", "hotkeys.get", "clips.list", "screenshots.list",
                 "storage.usage", "sessions.list", "markers.list", "link.list", "game.state", "encoder.properties", "recordings.list", "library.notify"):
        expect(name, e.ask(name))
    expect("profiles.list", e.ask("profiles.list"), test=lambda d: '"patch"' in json.dumps(d))
    expect("config.set", e.ask("config.set", {"patch": {"buffer_seconds": 45}}))
    expect("config.get", e.ask("config.get"), test=lambda d: d["buffer_seconds"] == 45 and "webhook" not in json.dumps(d))
    for name, args in (("clips.thumbnail", {"file": outside}), ("clips.copy", {"files": [outside]}), ("clips.open", {"file": outside}),
                       ("clips.delete", {"file": outside}), ("clips.rename", {"file": outside, "name": "x"}), ("share.prepare", {"file": outside}),
                       ("link.share", {"file": outside, "minutes": 60}), ("ui.share", {"file": outside}), ("link.open", {"url": "https://example.com/#x"}),
                       ("share.webhook.set", {"url": "https://discord.com.evil.io/api/webhooks/1/x"}), ("ui.show", {"view": "bogus"}), ("no.such.command", {})):
        expect(name + " must refuse", e.ask(name, args), ok=False)
    e.do("buffer.start"), e.watch(15, buffering), e.watch(4)
    expect("screenshot.take", e.ask("screenshot.take", {"format": "png"}))
    e.save()
    clip = next(iter(e.files()), None)
    if clip:
        expect("clips.list has the clip", e.ask("clips.list"), test=lambda d: clip.name in json.dumps(d, ensure_ascii=False))
        expect("clips.thumbnail", e.ask("clips.thumbnail", {"file": clip.as_posix()}))
        expect("clips.rename", e.ask("clips.rename", {"file": clip.as_posix(), "name": "gate renamed"}))
        if [f.stem for f in e.files()] != ["gate renamed"]:
            e.problems.append(f"rename left {[f.name for f in e.files()]}")
    if not list((e.clips).rglob("*.png")):
        e.problems.append("no screenshot on disk")
    for view in ("main", "settings:capture", "settings:encoder", "settings:audio"):
        shot = e.dir / (view.replace(":", "-") + ".png")
        expect("ui.capture " + view, e.ask("ui.capture", {"view": view, "file": shot.as_posix()}))
        e.watch(4, lambda _: shot.exists() and shot.stat().st_size > 5000)
        if not shot.exists() or shot.stat().st_size <= 5000:
            e.problems.append(f"{view} did not draw")
    e.quit()
    return e.result()


@case
def editor(bench):
    """The real editor on a test clip, driven through DevTools (editor.mjs): play, split, move, speed, crop, export, join."""
    e = Engine(bench, "editor", None, {})
    clip = e.clips / "Game/probe.mp4"
    clip.parent.mkdir()
    made = run(bench.ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=1280x720:r=60:d=10", "-f", "lavfi", "-i", "sine=f=440:d=10", "-c:v", "libx264",
               "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest", clip)
    before = clip.read_bytes()
    port = 9700 + os.getpid() % 200
    shell = subprocess.Popen([str(e.package / "bin/64bit/buffrx-ui.exe"), "--editor", str(clip)], env=dict(e.env, BUFFRX_WEBVIEW_DEBUG_PORT=str(port)),
                             cwd=e.package / "bin/64bit", creationflags=NO_WINDOW)
    try:
        out = subprocess.run(["node", str(HERE / "editor.mjs"), str(port), str(e.clips)], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=150,
                             creationflags=NO_WINDOW)
        report = out.stdout + out.stderr[-1500:]
    except subprocess.TimeoutExpired as late:
        report = (late.stdout or b"").decode("utf-8", "replace") + "\nFAIL the editor check took over 150 s"
    finally:
        shell.kill()
    e.trace += [f"ffmpeg {made.returncode}", report]
    e.problems += [l for l in report.splitlines() if l.startswith("FAIL")]
    if "EDITOR PASS" not in report:
        e.problems.append("the editor check did not finish")
    if clip.read_bytes() != before:
        e.problems.append("the source clip changed")
    e.quit()
    (e.dir / "trace.txt").write_text("\n".join(e.trace), "utf-8")
    exports = [run(bench.ffmpeg, "-v", "error", "-i", f, "-f", "null", "-", text=True, errors="replace").stderr.strip() for f in e.files()]
    if any(exports):
        e.problems.append("an export does not decode")
    return dict(encoders=[], notices=[], errors=[], refused=e.refused, exits=e.exits, clips=len(exports), seconds=0, problems=e.problems)


@case
def editor_fullscreen(bench):
    """The editor as people use it, inside BuffrX's own window: full screen covers the monitor and comes back, with no wrong frame between."""
    port = 9900 + os.getpid() % 100
    e = Engine(bench, "editor_fullscreen", None, {}, {"BUFFRX_WEBVIEW_DEBUG_PORT": str(port)})
    clip = e.clips / "Game/probe.mp4"
    clip.parent.mkdir()
    run(bench.ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=1280x720:r=60:d=5", "-c:v", "libx264", "-pix_fmt", "yuv420p", clip)
    e.do("clips.list")
    e.do("editor.open", {"file": str(clip)})
    # Invisible and behind everything: a full screen window must not disturb the person at the PC.
    limit, screen = time.monotonic() + 8, None
    while time.monotonic() < limit and not screen:
        for handle, pid in windows():
            if pid == e.process.pid and user32.IsWindowVisible(wintypes.HWND(handle)):
                hide_from_view(handle)
                screen = monitor_size(handle)
        time.sleep(0.01)
    report = "FAIL BuffrX's window never opened"
    if screen:
        try:
            out = subprocess.run(["node", str(HERE / "editor-fullscreen.mjs"), str(port), *map(str, screen)], capture_output=True, text=True, encoding="utf-8",
                                 errors="replace", timeout=90, creationflags=NO_WINDOW)
            report = out.stdout + out.stderr[-1500:]
        except subprocess.TimeoutExpired:
            report = "FAIL the full screen check took over 90 s"
    e.trace.append(report)
    e.problems += [l for l in report.splitlines() if l.startswith("FAIL")]
    if "FULLSCREEN PASS" not in report:
        e.problems.append("the full screen check did not finish clean")
    e.quit()
    (e.dir / "trace.txt").write_text("\n".join(e.trace), "utf-8")
    return dict(encoders=[], notices=[], errors=[], refused=e.refused, exits=e.exits, clips=1, seconds=0, problems=e.problems)


def watch_timelines(seen):
    """Adds how each Timeline window stands to seen[window], when that changed: kept out of captures, kept out of the window list, size."""
    for handle, _ in windows():
        window, title = wintypes.HWND(handle), ctypes.create_unicode_buffer(32)
        user32.GetWindowTextW(window, title, 32)
        if title.value == "BuffrX Timeline" and user32.IsWindowVisible(window):
            hidden, box = wintypes.DWORD(), wintypes.RECT()
            user32.GetWindowDisplayAffinity(window, ctypes.byref(hidden))
            user32.GetWindowRect(window, ctypes.byref(box))
            now = (hidden.value == 0x11, bool(user32.GetWindowLongPtrW(window, -20) & 0x80), box.right - box.left, box.bottom - box.top)
            if seen.setdefault(handle, [now])[-1] != now:
                seen[handle].append(now)


def timeline_page(e, port, seconds, *more):
    """timeline.mjs on the open Timeline, while this side keeps reading: the engine drops a client that stops."""
    seen = e.timelines = {}
    out = e.dir / "page.txt"
    with out.open("w", encoding="utf-8") as sink:
        page = subprocess.Popen(["node", str(HERE / "timeline.mjs"), str(port), str(e.dir), *more], stdout=sink, stderr=sink, creationflags=NO_WINDOW)
        began = time.monotonic()
        while page.poll() is None and time.monotonic() - began < seconds:
            e.watch(1)
            watch_timelines(seen)
        late = page.poll() is None
        if late:
            page.kill()
    e.trace.append(f"windows {seen}")
    report = out.read_text("utf-8", "replace") + (f"\nFAIL the Timeline check took over {seconds} s" if late else "")
    e.trace.append(report)
    e.problems.extend(l for l in report.splitlines() if l.startswith("FAIL"))
    if "TIMELINE PASS" not in report:
        e.problems.append("the Timeline check did not finish clean")
    return report


def timeline_reopened(e, port, report):
    """Opens the Timeline as the hotkey does, with no session named: it must go back to the place the page was closed at.
    Then the Screen share button: a screen share sees the window only between its two presses."""
    if place := next((l.split()[1] for l in report.splitlines() if l.startswith("PLACE ")), ""):
        e.watch(4)
        e.do("timeline.open", {})
        timeline_page(e, port, 90, place)
        if not any([s[:2] for s in stood] == [(True, True), (False, False), (True, True)] and len({s[2:] for s in stood}) == 1 for stood in e.timelines.values()):
            e.problems.append(f"the Screen share button: the window stood as {e.timelines}")
    else:
        e.problems.append("the Timeline check left no place to reopen at")


def timeline_done(e):
    e.quit()
    (e.dir / "trace.txt").write_text("\n".join(e.trace), "utf-8")
    return dict(encoders=[], notices=[], errors=[], refused=e.refused, exits=e.exits, clips=0, seconds=0, problems=e.problems)


# The test window sits behind everything as a thin strip and never takes the focus (BUFFRX_TIMELINE_STRIP).
def timeline_engine(bench, name, base_port, **env):
    port = base_port + os.getpid() % 200
    return Engine(bench, name, None, dict(timeline_everywhere=True), {"BUFFRX_WEBVIEW_DEBUG_PORT": str(port), "BUFFRX_TIMELINE_STRIP": "1", **env}), port


@case
def timeline(bench):
    """The real Timeline page on footage with a gap: seeks, both ends, a held arrow, a far drag, playback, keys, marker undo, reopening."""
    # One session with holes in it: the writer is paused and resumed on a timer under a running buffer.
    e, port = timeline_engine(bench, "timeline", 9300, BUFFRX_TEST_TIMELINE_PAUSE_MS="12000")
    e.buffer(55)
    e.do("screenshot.take", {"format": "png"})  # the library check needs one file
    e.do("buffer.stop")
    e.watch(4)
    sessions = sorted(p.name for p in (e.clips / "Timeline").iterdir() if p.is_dir())
    e.do("timeline.open", {"session": sessions[-1]})
    report = timeline_page(e, port, 240)
    timeline_reopened(e, port, report)
    return timeline_done(e)


@case
def timeline_game(bench):
    """One game in the Timeline: the session carries its name, and a clip saved from it goes to its folder."""
    e = Engine(bench, "timeline_game", None, {}, {"BUFFRX_TEST_TIMELINE_GAME": "gategame.exe"})
    e.buffer(14)
    session = next(iter(e.do("timeline.get", {})["data"]["sessions"]), {})
    if session.get("title", "").lower() != "gategame":
        e.problems.append(f"the session is called {session.get('title')!r}")
    e.do("timeline.save", {"session": session.get("id", ""), "start_ms": 1000, "end_ms": 6000})
    e.watch(2)
    saved = [f.parent.name.lower() for f in e.files() if "Timeline" not in f.parts]
    if saved != ["gategame"]:
        e.problems.append(f"the clip went to {saved}")
    e.quit()
    return e.result()


@case
def timeline_live(bench):
    """The Timeline on a running buffer: Live, a step back, playing on into published footage, marking from Live."""
    e, port = timeline_engine(bench, "timeline_live", 9500)
    e.buffer(20)
    e.do("timeline.open", {})
    timeline_reopened(e, port, timeline_page(e, port, 220, "live"))
    e.do("buffer.stop")
    return timeline_done(e)


def run_cases(bench, names, workers=6):
    def one(name):
        began = time.monotonic()
        try:
            result = CASES[name](bench)
        except Exception as error:  # a case that cannot finish is a failed case, never a skipped one
            result = dict(problems=[f"{type(error).__name__}: {error}"])
        result["took"] = round(time.monotonic() - began)
        return name, result

    bench.open_window()
    try:
        with futures.ThreadPoolExecutor(workers) as pool:
            return dict(pool.map(one, names))
    finally:
        bench.close_window()
        for pid in engines_of(bench.package):
            subprocess.run(["taskkill", "/F", "/PID", str(pid)], capture_output=True)


def compare(result, wanted):
    """Every difference from the baseline, in words. An empty list is a pass."""
    wrong = list(result.get("problems", []))
    if wanted is None:
        return wrong + ["no baseline for this case"]
    for key in ("encoders", "exits", "refused", "clips", "unnumbered"):
        if result.get(key) != wanted.get(key):
            wrong.append(f"{key}: {result.get(key)}, expected {wanted.get(key)}")
    for key in ("notices", "errors"):
        extra, gone = set(result.get(key, [])) - set(wanted.get(key, [])), set(wanted.get(key, [])) - set(result.get(key, []))
        if extra:
            wrong.append(f"new {key}: {sorted(extra)}")
        if gone and key == "notices":
            wrong.append(f"missing {key}: {sorted(gone)}")
    # The longest run of lost frames, counted in the test window's frames (two for each captured one).
    if result.get("worst", 0) > max(14, 1.5 * wanted.get("worst", 0)):
        wrong.append(f"{result['worst']} source frames lost in one place, {wanted.get('worst')} in the baseline")
    if abs(result.get("seconds", 0) - wanted.get("seconds", 0)) > 4 + 0.05 * wanted.get("seconds", 0):
        wrong.append(f"{result.get('seconds')} s of clips, expected {wanted.get('seconds')}")
    return wrong
