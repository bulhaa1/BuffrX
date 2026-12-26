#!/usr/bin/env python3
"""Runs the Linux engine against a real desktop: starts it, buffers, saves, records, takes a screenshot, hears one program, stops.

    engine_test.py <runtime prefix> <output folder> [--config key=json ...]

It uses its own data folder, socket and clips folder and no microphone. The picture is whatever the desktop shows, so it wants a
desktop that moves (CI: Xvfb with glxgears). Exits 0 when every line says ok.
"""
import json, os, pathlib, select, shutil, signal, socket, struct, subprocess, sys, time

ROOT = pathlib.Path(__file__).resolve().parents[2]
failures = []


def check(ok, what, detail=""):
    print(("ok    " if ok else "FAIL  ") + what + (f"  [{detail}]" if detail else ""), flush=True)
    if not ok:
        failures.append(what)
    return ok


class Client:
    def __init__(self, path):
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.socket.settimeout(30)
        self.socket.connect(path)
        self.last_id = 0

    def read(self, count):
        data = b""
        while len(data) < count:
            part = self.socket.recv(count - len(data))
            if not part:
                raise OSError("the engine closed the connection")
            data += part
        return data

    def ask(self, command, args=None):
        self.last_id += 1
        request = json.dumps({"id": self.last_id, "cmd": command, "args": args or {}}).encode()
        self.socket.sendall(struct.pack("<I", len(request)) + request)
        while True:
            reply = json.loads(self.read(struct.unpack("<I", self.read(4))[0]))
            if reply.get("id") == self.last_id and "event" not in reply:
                return reply


    def rest(self, seconds):
        """Waits, and reads the events meanwhile: the engine drops a client that stops reading."""
        limit = time.monotonic() + seconds
        while (left := limit - time.monotonic()) > 0:
            if select.select([self.socket], [], [], left)[0]:
                self.read(struct.unpack("<I", self.read(4))[0])


def wait(seconds, ready):
    limit = time.monotonic() + seconds
    while time.monotonic() < limit:
        found = ready()
        if found:
            return found
        time.sleep(0.25)
    return None


def main():
    prefix, out = pathlib.Path(sys.argv[1]).resolve(), pathlib.Path(sys.argv[2]).resolve()
    engine, ffprobe, ffmpeg = (str(prefix / "bin" / name) for name in ("buffrx-engine", "ffprobe", "ffmpeg"))
    shutil.rmtree(out, ignore_errors=True)
    data, clips = out / "data", out / "clips"
    for folder in (data, clips / "Screenshots"):
        folder.mkdir(parents=True)
    settings = json.loads((ROOT / "tools/gate/config.json").read_text("utf-8"))
    settings.update(clips_dir=str(clips), screenshots_dir=str(clips / "Screenshots"), capture_mode="display", window_id="", window_name="",
                    encoder="auto", capture_fps=30, start_buffering=True, timeline_minutes=0, notifications=False)
    settings.update((key, json.loads(value)) for key, value in (item.split("=", 1) for item in sys.argv[4:]))
    (data / "config.json").write_text(json.dumps(settings), "utf-8")
    pipe = str(out / "engine.sock")
    env = {k: v for k, v in os.environ.items() if not k.startswith("BUFFRX_")}
    own_desktop = "BUFFRX_TEST_DESKTOP" in os.environ  # headless-desktop.sh: nobody else's keys are here to be taken
    if own_desktop:
        settings = json.loads((data / "config.json").read_text("utf-8")) | dict(hotkey_screenshot="Ctrl+Shift+F10")
        (data / "config.json").write_text(json.dumps(settings), "utf-8")
    else:
        env.update(BUFFRX_NO_HOTKEYS="1")
    env.update(BUFFRX_DATA_ROOT=str(data), BUFFRX_PIPE=pipe, BUFFRX_RUNTIME_ROOT=str(prefix),
               BUFFRX_TEST_NO_DIALOGS="1", BUFFRX_UPDATE_FEED="http://127.0.0.1:9/none")

    def run(*args, seconds=90):
        try:
            done = subprocess.run([engine, *args], env=env, cwd=prefix / "bin", capture_output=True, text=True, errors="replace", timeout=seconds)
            return done.returncode, done.stdout + done.stderr
        except subprocess.TimeoutExpired as late:
            return None, str(late.stdout or "") + str(late.stderr or "")

    def streams(path):
        text = subprocess.run([ffprobe, "-v", "error", "-count_frames", "-show_entries", "stream=codec_type,codec_name,width,height,nb_read_frames:format=duration",
                               "-of", "json", str(path)], capture_output=True, text=True).stdout
        found = json.loads(text or "{}")
        kinds = {s["codec_type"]: s for s in found.get("streams", [])}
        return kinds, float(found.get("format", {}).get("duration", 0))

    def pictures(path):
        """How many different pictures: a file that holds the same one over and over is a capture that stood still."""
        text = subprocess.run([ffmpeg, "-v", "error", "-i", str(path), "-map", "0:v", "-f", "framemd5", "-"], capture_output=True, text=True).stdout
        return len({line.split()[-1] for line in text.splitlines() if line and not line.startswith("#")})

    def loudness(path):
        text = subprocess.run([ffmpeg, "-hide_banner", "-i", str(path), "-map", "0:a:0", "-af", "volumedetect", "-f", "null", "-"],
                              capture_output=True, text=True).stderr
        return next((float(line.split("max_volume:")[1].split()[0]) for line in text.splitlines() if "max_volume:" in line), -99.0)

    def new_file(folder, known, suffix):
        # A file at the top is one the engine is still writing: a finished one is in its folder.
        found = [p for p in folder.rglob("*" + suffix) if p not in known and p.parent != clips and p.stat().st_size > 0]
        return found[0] if found else None

    code, text = run("--version")
    check(code == 0, "the engine says its version", text.strip()[:60])
    code, text = run("--package-smoke-test")
    if not check(code == 0 and "BUFFRX_PACKAGE_SMOKE_OK" in text, "libobs starts and ends", f"exit {code}"):
        print(text[-6000:])
    code, text = run("--capture-smoke-test", seconds=120)
    if not check(code == 0 and "verified=yes" in text, "the capture smoke test saves a sound clip", f"exit {code}"):
        print(text[-9000:])

    log = open(out / "engine.out", "wb")
    process = subprocess.Popen([engine], env=env, cwd=prefix / "bin", stdout=log, stderr=log)
    players = []
    try:
        client = None

        def connect():
            nonlocal client
            try:
                client = Client(pipe)
            except OSError:
                return process.poll() is not None
            return True

        wait(30, connect)
        if not check(client is not None, "the engine answers on its socket", f"exit {process.poll()}"):
            return
        ask = client.ask
        check(ask("hello").get("ok"), "hello")
        now = ask("config.get")["data"]
        if not check(pathlib.Path(now["clips_dir"]) == clips and not now["mic_enabled"], "it runs with the test's settings"):
            return
        status = wait(30, lambda: (s := ask("status.get")["data"]).get("buffer_state") == "on" and s) or ask("status.get")["data"]
        check(status.get("buffer_state") == "on", "the buffer runs", f"{status.get('buffer_state')} {status.get('encoder')} {status.get('last_error')}")
        displays = ask("sources.displays")
        check(displays.get("ok") and displays.get("data"), "displays are listed", json.dumps(displays.get("data"))[:200])
        windows = ask("sources.windows")
        gears = next((w for w in windows.get("data") or [] if w["exe"].startswith("glxgears")), None)
        check(gears, "open windows are listed", json.dumps(windows.get("data"))[:300])
        for command in ("devices.list", "encoder.properties", "clips.list", "storage.usage", "hotkeys.get", "game.state"):
            reply = ask(command)
            check(reply.get("ok"), command, str(reply.get("error", ""))[:120])

        client.rest(8)
        known = set(clips.rglob("*"))
        reply = ask("buffer.save", {"seconds": 5})
        clip = wait(30, lambda: new_file(clips, known, ".mp4")) if reply.get("ok") else None
        client.rest(3)
        kinds, length = streams(clip) if clip else ({}, 0)
        moving = pictures(clip) if clip else 0
        check("video" in kinds and 4 <= length <= 8, "a clip is saved", f"{length:.1f} s {kinds.get('video')} {reply.get('error', '')}")
        check(moving > 60, "its picture moves", f"{moving} pictures")

        known = set(clips.rglob("*"))
        reply = ask("recording.start")
        client.rest(6)
        stopped = ask("recording.stop")
        film = wait(20, lambda: new_file(clips, known, ".mp4")) if reply.get("ok") else None
        client.rest(3)
        kinds, length = streams(film) if film else ({}, 0)
        check("video" in kinds and 4 <= length <= 9, "a recording is saved", f"{length:.1f} s {reply.get('error', '')} {stopped.get('error', '')}")

        known = set(clips.rglob("*"))
        reply = ask("screenshot.take")
        shot = wait(15, lambda: new_file(clips, known, ".png")) if reply.get("ok") else None
        check(shot and shot.read_bytes()[:4] == b"\x89PNG", "a screenshot is saved", str(reply.get("error", "")))

        known = set(clips.rglob("*"))
        code, text = run("--screenshot")
        check(code == 0 and wait(15, lambda: new_file(clips, known, ".png")), "buffrx --screenshot reaches the engine that runs", text.strip()[-200:])
        if own_desktop and shutil.which("xdotool"):
            known = set(clips.rglob("*"))
            subprocess.run(["xdotool", "key", "ctrl+shift+F10"])
            check(wait(15, lambda: new_file(clips, known, ".png")), "so does its hotkey", json.dumps(ask("hotkeys.get")["data"].get("problems")))

        # One window by itself, then a game that fills the screen and is found without being asked for.
        def picture_of(what, expected):
            seen = wait(20, lambda: (s := ask("status.get")["data"]).get("capture_ready") and expected in json.dumps(s) and s)
            client.rest(7)
            known = set(clips.rglob("*"))
            reply = ask("buffer.save", {"seconds": 4})
            clip = wait(30, lambda: new_file(clips, known, ".mp4")) if reply.get("ok") else None
            client.rest(3)
            moving = pictures(clip) if clip else 0
            check(seen and moving > 45, what, f"{moving} pictures, {clip and clip.relative_to(clips)} {reply.get('error', '')}")
            return clip

        if gears:
            reply = ask("capture.set", {"mode": "window", "window_id": gears["id"], "window_name": gears["name"]})
            check(reply.get("ok"), "a window is chosen", str(reply.get("error", "")))
            picture_of("one window is captured", "window")
            ask("capture.set", {"mode": "display"})
            game = out / "test-game"
            shutil.copy(shutil.which("glxgears"), game)
            players.append(subprocess.Popen([str(game), "-fullscreen"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
            ask("config.set", {"auto_game_capture": True})
            clip = picture_of("a game is found and captured", "test-game")
            check(clip and "gears" in str(clip.relative_to(clips)).lower(), "its clip is in its own folder", str(clip))
            players.pop().kill()
            ask("config.set", {"auto_game_capture": False})
            back = wait(20, lambda: ask("config.get")["data"]["capture_mode"] == "display")
            check(back, "the screen is captured again when it closes")

        # Two programs play; only one is chosen, and only it may be in the clip.
        paplay = shutil.which("paplay")
        if paplay and subprocess.run(["pactl", "info"], capture_output=True).returncode == 0:
            for name, pitch in (("tone-wanted", 440), ("tone-other", 3000)):
                program, sound = out / name, out / (name + ".wav")
                shutil.copy(paplay, program)
                subprocess.run([ffmpeg, "-v", "error", "-f", "lavfi", "-i", f"sine=frequency={pitch}:sample_rate=48000:duration=60", "-ac", "2", str(sound)])
                players.append(subprocess.Popen([str(program), str(sound)]))
            client.rest(2)
            sessions = ask("audio.sessions")
            check("tone-wanted" in json.dumps(sessions), "programs with sound are listed", json.dumps(sessions.get("data"))[:300])
            sound = dict(id="desktop-1", kind="desktop", device_id="default", exe="", window="", name="Sound", enabled=True, muted=False,
                         volume=1.0, threshold_db=-60, track=-1)
            reply = ask("audio.set", {"audio_sources": [sound], "audio_app_prefs": {"tone-other": {"excluded": True}}})
            check(reply.get("ok"), "one program is left out of the sound", str(reply.get("error", "")))
            client.rest(12)
            known = set(clips.rglob("*"))
            reply = ask("buffer.save", {"seconds": 5})
            clip = wait(30, lambda: new_file(clips, known, ".mp4")) if reply.get("ok") else None
            client.rest(3)
            level = loudness(clip) if clip else -99
            check(level > -30, "the clip has the other program's sound", f"{level} dB")
            if clip:
                rest = subprocess.run([ffmpeg, "-hide_banner", "-i", str(clip), "-map", "0:a:0", "-af", "highpass=f=2000:p=2,highpass=f=2000:p=2,volumedetect",
                                       "-f", "null", "-"], capture_output=True, text=True).stderr
                other = next((float(line.split("max_volume:")[1].split()[0]) for line in rest.splitlines() if "max_volume:" in line), 0.0)
                check(other < level - 25, "and nothing of the one left out", f"{other} dB above 2 kHz")
        else:
            print("skip  no sound server: sound per program is not tested")

        process.send_signal(signal.SIGTERM)
        try:
            code = process.wait(30)
        except subprocess.TimeoutExpired:
            code = None
        check(code == 0, "it ends by itself when asked", f"exit {code}")
        check(not (data / "engine.running").exists(), "and leaves no crash marker")
    finally:
        for player in players:
            player.kill()
        if process.poll() is None:
            process.kill()
        process.wait()
        log.close()
        if failures:
            for name in sorted(data.glob("**/*.log")) + [out / "engine.out"]:
                print(f"--- {name.name}")
                print("\n".join(name.read_text("utf-8", "replace").splitlines()[-250:]))


main()
print(f"{len(failures)} failed" if failures else "ENGINE_OK")
sys.exit(1 if failures else 0)
