#!/usr/bin/env python3
"""Records screens of unusual shapes and looks at the clips: the whole screen is in them, nothing is squeezed, and there are no bars.

    BUFFRX_TEST_SCREEN=3440x1440 headless-desktop.sh [--wayland] python3 screens_test.py <runtime prefix> <output folder>

One screen a run. On X11 a 16:9 "game" window on it is recorded as well (and a 21:9 one on a 32:9 screen), and then the desktop
moves to another screen while the buffer runs.
The picture is a moving pattern with a colour in each corner. Exits 0 when every line says ok.
"""
import json, os, pathlib, shutil, signal, subprocess, sys, time

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from engine_test import ROOT, Client, check, failures, wait

CORNERS = ((255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0))
prefix, out = pathlib.Path(sys.argv[1]).resolve(), pathlib.Path(sys.argv[2]).resolve()
wayland = os.environ["BUFFRX_TEST_DESKTOP"] == "wayland"
name = os.environ["BUFFRX_TEST_SCREEN"]
screen = tuple(int(x) for x in name.split("x"))


def even(value):
    return int(value) // 2 * 2


def wide(size):
    return abs(size[0] * 9 - size[1] * 16) * 200 <= min(size[0] * 9, size[1] * 16)


def expected(screen, height, inside=False):
    """The size a clip has: the screen's shape at the chosen height, never larger than the screen."""
    w, h = screen
    if height and h > w:  # an upright screen: the number is its short side
        lying = expected((h, w), height, inside)
        return lying[1] // 4 * 4, lying[0]
    chosen = height * 16 // 9
    if not height or inside and w <= chosen and h <= height:
        size = w, even(h)
    elif wide(screen):
        size = chosen, height
    elif inside and w * height > h * chosen:
        size = chosen, int((chosen * h / w + 1) // 2 * 2)
    else:
        rows = even(min(h, height))
        size = int((rows * w / h + 1) // 2 * 2), rows
    return size[0] // 4 * 4, size[1]  # libobs cuts a width to a multiple of 4


def pattern(size, place):
    """A window with a moving picture of its own size and one colour in each corner."""
    w, h = size
    box = h // 6
    boxes = ",".join(f"drawbox=x={x}:y={y}:w={box}:h={box}:color=0x{r:02x}{g:02x}{b:02x}:t=fill"
                     for (x, y), (r, g, b) in zip(((0, 0), (w - box, 0), (0, h - box), (w - box, h - box)), CORNERS))
    return subprocess.Popen(["ffplay", "-v", "error", "-noborder", "-alwaysontop", "-window_title", "BuffrX test game", *place, "-f", "lavfi",
                             "-i", f"testsrc2=size={w}x{h}:rate=30,{boxes}"],
                            env={**os.environ, "SDL_VIDEODRIVER": "x11", "SDL_RENDER_DRIVER": "software"}, stdout=subprocess.DEVNULL)


def look(path):
    """(width, height, wrong corners) of the clip's last second. A corner pixel that has lost its colour is a bar or a cut."""
    text = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v", "-show_entries", "stream=width,height,codec_name", "-of", "json", str(path)],
                          capture_output=True, text=True).stdout
    stream = json.loads(text)["streams"][0]
    w, h = stream["width"], stream["height"]
    raw = subprocess.run(["ffmpeg", "-v", "error", "-sseof", "-1", "-i", str(path), "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"],
                         capture_output=True).stdout
    wrong = []
    for name, (x, y), colour in zip(("top left", "top right", "bottom left", "bottom right"), ((2, 2), (w - 3, 2), (2, h - 3), (w - 3, h - 3)), CORNERS):
        at = (y * w + x) * 3
        seen = tuple(raw[at:at + 3])
        if len(seen) < 3 or max(abs(a - b) for a, b in zip(seen, colour)) > 70:
            wrong.append(f"{name} is {seen}")
    return w, h, stream["codec_name"], wrong


shutil.rmtree(out, ignore_errors=True)
data, clips = out / "data", out / "clips"
for folder in (data, clips / "Screenshots"):
    folder.mkdir(parents=True)
settings = json.loads((ROOT / "tools/gate/config.json").read_text("utf-8"))
settings.update(clips_dir=str(clips), screenshots_dir=str(clips / "Screenshots"), capture_mode="display", window_id="", window_name="", encoder="auto",
                capture_fps=30, start_buffering=False, buffer_seconds=15, timeline_minutes=0, notifications=False, output_width=0, output_height=0)
(data / "config.json").write_text(json.dumps(settings), "utf-8")
env = {k: v for k, v in os.environ.items() if not k.startswith("BUFFRX_")}
env.update(BUFFRX_DATA_ROOT=str(data), BUFFRX_PIPE=str(out / "engine.sock"), BUFFRX_RUNTIME_ROOT=str(prefix), BUFFRX_TEST_NO_DIALOGS="1",
           BUFFRX_NO_HOTKEYS="1", BUFFRX_UPDATE_FEED="http://127.0.0.1:9/none")
players = []
engine = None


def stop(process):
    if process and process.poll() is None:
        process.send_signal(signal.SIGTERM)
        try:
            process.wait(20)
        except subprocess.TimeoutExpired:
            process.kill()


def start():
    global engine, client
    stop(engine)
    engine = subprocess.Popen([str(prefix / "bin/buffrx-engine")], env=env, cwd=prefix / "bin", stdout=open(out / "engine.out", "ab"), stderr=subprocess.STDOUT)

    def connect():
        try:
            return Client(env["BUFFRX_PIPE"])
        except OSError:
            return None
    time.sleep(1)
    client = wait(30, connect)


def clip(what, want, corners=True):
    """Saves what is on now and says whether it is the whole picture at the size it should be."""
    ask = client.ask
    on = wait(30, lambda: (s := ask("status.get")["data"]).get("buffer_state") == "on" and s.get("buffered_ms", s.get("buffered_seconds", 9)) and s)
    if not on:
        return check(False, what, "the buffer does not run: " + str(ask("status.get")["data"].get("last_error")))
    time.sleep(5)
    known = set(clips.rglob("*.mp4"))
    reply = ask("buffer.save", {"seconds": 15})
    file = wait(30, lambda: next((p for p in clips.rglob("*.mp4") if p not in known and p.parent != clips and p.stat().st_size), None))
    if not file:
        return check(False, what, "no clip: " + json.dumps(reply)[:200])
    w, h, codec, wrong = look(file)
    if not corners:  # the desktop with a window on it: only the size is asked
        wrong = []
    return check((w, h) == want and not wrong, what, f"{w}x{h} {codec}, wanted {want[0]}x{want[1]}" + "".join("; " + x for x in wrong))


def show(size, place=()):
    for player in players:
        stop(player)
    players[:] = [pattern(size, place or ("-fs",))]
    time.sleep(2)


try:
    show(screen)
    start()
    ask = client.ask
    ask("buffer.start")
    for height in (0, 1440, 1080, 720):
        ask("config.set", {"output_width": height * 16 // 9, "output_height": height})
        clip(f"{name} at {f'{height}p' if height else 'Native'}", expected(screen, height))
    ask("config.set", {"output_width": 1920, "output_height": 1080, "performance_when": "always"})
    clip(f"{name} in Performance mode", expected(screen, 1080, True))
    ask("config.set", {"performance_when": "off"})
    for view in ("panel", "settings:capture", "quick"):
        ask("ui.capture", {"view": view, "file": str(out / f"{view.replace(':', '-')}.png")})
    # The windows as they stand on this screen, for a person to look at.
    ask("config.set", {"output_width": 0, "output_height": 0, "timeline_minutes": 30, "timeline_everywhere": True})
    newest = max(clips.rglob("*.mp4"), key=lambda p: p.stat().st_mtime)
    wait(60, lambda: len(ask("timeline.get")["data"].get("chunks") or []) >= 2)
    while players:
        stop(players.pop())
    for window, command, more in (("panel", "ui.show", {"view": "main"}), ("editor", "editor.open", {"files": [str(newest)]}), ("timeline", "timeline.open", {})):
        reply = ask(command, more)
        time.sleep(12)
        known = set(clips.rglob("*.png"))
        ask("screenshot.take")
        seen = wait(15, lambda: next((p for p in clips.rglob("*.png") if p not in known and p.stat().st_size), None))
        if check(reply.get("ok") and seen, f"{name}: the {window} is on the screen", str(reply.get("error", ""))):
            shutil.copy(seen, out / f"screen-{window}.png")
        ask("ui.show", {"view": "hide"})
        subprocess.run(["pkill", "-f", str(prefix / "bin/buffrx-ui")])
        time.sleep(2)
    ask("config.set", {"timeline_minutes": 0, "timeline_everywhere": False, "output_width": 1920, "output_height": 1080})
    if not wayland:
        unit = min(screen[0] // 32, screen[1] // 18) * 8 // 9
        game = (unit * 32, unit * 18)
        show(game, ("-left", "20", "-top", "20"))
        window = wait(10, lambda: next((w for w in ask("sources.windows").get("data") or [] if w["exe"].startswith("ffplay")), None))
        if check(window, f"{name}: the game's window is listed"):
            ask("config.set", {"capture_mode": "window", "window_id": window["id"]})
            time.sleep(12)  # the output takes the window's shape once it has settled
            clip(f"a 16:9 window ({game[0]}x{game[1]}) on {name} at 1080p", (1920, 1080))
            if not wide(screen):
                # Native: the same window gives the largest 16:9 picture the screen holds, and the desktop's own comes back only
                # when the buffer holds nothing of the window any more.
                ask("config.set", {"capture_mode": "display", "output_width": 0, "output_height": 0})
                clip(f"{name} at Native again", expected(screen, 0), False)
                ask("config.set", {"capture_mode": "window", "window_id": window["id"]})
                time.sleep(12)
                unit = min(screen[0] // 32, screen[1] // 18)
                fit = (unit * 32, unit * 18)
                clip(f"a 16:9 window on {name} at Native", fit)
                ask("config.set", {"capture_mode": "display"})
                clip(f"{name} right after it", fit, False)
                time.sleep(75)
                clip(f"{name} once the window is out of the buffer", expected(screen, 0), False)
            if screen[0] > screen[1] * 3:
                # 32:9: a 21:9 game on it has no side bars either.
                fit = (screen[1] // 36 * 86, screen[1] // 36 * 36)
                unit = screen[1] // 36 * 8 // 9
                show((unit * 86, unit * 36), ("-left", "20", "-top", "20"))
                window = wait(10, lambda: next((w for w in ask("sources.windows").get("data") or [] if w["exe"].startswith("ffplay")), None))
                ask("config.set", {"capture_mode": "window", "window_id": window["id"], "output_width": 0, "output_height": 0})
                time.sleep(12)
                clip(f"a 21:9 window ({unit * 86}x{unit * 36}) on {name} at Native", fit)
                ask("config.set", {"output_width": 1920, "output_height": 1080})
                time.sleep(12)
                clip(f"a 21:9 window on {name} at 1080p", expected(fit, 1080))
        ask("config.set", {"capture_mode": "display"})
        # The desktop moves to another screen while the buffer runs: the clip takes its shape once the buffer holds nothing else.
        # Only the desktop is pretended here: a 16:9 picture on it would rightly be taken for a game's.
        for new in () if wide(screen) else ("1920x1080", "2560x1080"):
            env["BUFFRX_TEST_DESK"] = f"{name},20000,{new}"
            start()
            client.ask("config.set", {"output_width": 1920, "output_height": 1080, "capture_mode": "display"})
            client.ask("buffer.start")
            shapes = []
            for pause in (3, 25, 70):
                time.sleep(pause)
                known = set(clips.rglob("*.mp4"))
                client.ask("buffer.save", {"seconds": 15})
                file = wait(20, lambda: next((p for p in clips.rglob("*.mp4") if p not in known and p.parent != clips and p.stat().st_size), None))
                shapes.append(look(file)[:2] if file else None)
            here, there = expected(screen, 1080), expected(tuple(int(x) for x in new.split("x")), 1080)
            check(shapes == [here, here, there], f"{name} became {new} while buffering", str(shapes))
finally:
    for player in players:
        stop(player)
    stop(engine)
print(f"{len(failures)} failures")
sys.exit(1 if failures else 0)
