#!/usr/bin/env python3
"""Runs the Linux engine against a real desktop: starts it, buffers, saves, records, takes a screenshot, hears one program, stops.

    engine_test.py <runtime prefix> <output folder> [--config key=json ...]

It uses its own data folder, socket and clips folder and no microphone. The picture is whatever the desktop shows, so it wants a
desktop that moves (CI: Xvfb with glxgears). Exits 0 when every line says ok.
"""
import json, os, pathlib, queue, shutil, signal, socket, struct, subprocess, sys, threading, time, traceback

ROOT = pathlib.Path(__file__).resolve().parents[2]
failures = []


def check(ok, what, detail=""):
    print(("ok    " if ok else "FAIL  ") + what + (f"  [{detail}]" if detail else ""), flush=True)
    if not ok:
        failures.append(what)
    return ok


class Client:
    """Reads all the time on its own thread: the engine drops a client that leaves its events lying."""

    def __init__(self, path):
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.socket.connect(path)
        self.last_id = 0
        self.replies = queue.Queue()
        threading.Thread(target=self.listen, daemon=True).start()

    def read(self, count):
        data = b""
        while len(data) < count:
            part = self.socket.recv(count - len(data))
            if not part:
                raise OSError("the engine closed the connection")
            data += part
        return data

    def listen(self):
        try:
            while True:
                message = json.loads(self.read(struct.unpack("<I", self.read(4))[0]))
                if "event" not in message:
                    self.replies.put(message)
        except OSError as error:
            self.replies.put({"error": str(error)})

    def ask(self, command, args=None):
        self.last_id += 1
        request = json.dumps({"id": self.last_id, "cmd": command, "args": args or {}}).encode()
        self.socket.sendall(struct.pack("<I", len(request)) + request)
        while True:
            reply = self.replies.get(timeout=30)
            if reply.get("id") == self.last_id:
                return reply
            if "id" not in reply:
                raise OSError(reply["error"])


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
    own_desktop = os.environ.get("BUFFRX_TEST_DESKTOP")  # "x11" or "wayland" from headless-desktop.sh: nobody else's keys are here to be taken
    if own_desktop:
        settings = json.loads((data / "config.json").read_text("utf-8")) | dict(hotkey_screenshot="Ctrl+Shift+F10", screenshot_clipboard=True)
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
    process = subprocess.Popen([engine], env=env, cwd=prefix / "bin", stdout=log, stderr=log, start_new_session=True)
    players = []
    desktop = None
    if own_desktop:
        desktop = subprocess.Popen(["/usr/bin/python3", str(ROOT / "tools/linux/fake_desktop.py")], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        players.append(desktop)

    def on_desktop(command):
        desktop.stdin.write(json.dumps(command) + "\n")
        desktop.stdin.flush()
        return json.loads(desktop.stdout.readline() or "null")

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

        time.sleep(8)
        known = set(clips.rglob("*"))
        reply = ask("buffer.save", {"seconds": 5})
        clip = wait(30, lambda: new_file(clips, known, ".mp4")) if reply.get("ok") else None
        time.sleep(3)
        kinds, length = streams(clip) if clip else ({}, 0)
        moving = pictures(clip) if clip else 0
        check("video" in kinds and 4 <= length <= 8, "a clip is saved", f"{length:.1f} s {kinds.get('video')} {reply.get('error', '')}")
        check(moving > 60, "its picture moves", f"{moving} pictures")

        known = set(clips.rglob("*"))
        reply = ask("recording.start")
        time.sleep(6)
        stopped = ask("recording.stop")
        film = wait(20, lambda: new_file(clips, known, ".mp4")) if reply.get("ok") else None
        time.sleep(3)
        kinds, length = streams(film) if film else ({}, 0)
        check("video" in kinds and 4 <= length <= 9, "a recording is saved", f"{length:.1f} s {reply.get('error', '')} {stopped.get('error', '')}")

        known = set(clips.rglob("*"))
        reply = ask("screenshot.take")
        shot = wait(15, lambda: new_file(clips, known, ".png")) if reply.get("ok") else None
        check(shot and shot.read_bytes()[:4] == b"\x89PNG", "a screenshot is saved", str(reply.get("error", "")))

        def pasted(kind):
            tool = ["wl-paste", "--no-newline", "--type", kind] if own_desktop == "wayland" else ["xclip", "-selection", "clipboard", "-o", "-t", kind]
            try:
                return subprocess.run(tool, capture_output=True, timeout=10).stdout
            except subprocess.TimeoutExpired:
                return b""

        if own_desktop and shot:
            got = wait(5, lambda: pasted("image/png"))
            check(got == shot.read_bytes(), "and is on the clipboard as a picture", f"{len(got or b'')} of {shot.stat().st_size} bytes")
            reply = ask("clips.copy", {"files": [str(clip)]}) if clip else {}
            check(reply.get("ok") and clip.name.replace(" ", "%20").encode() in pasted("text/uri-list"), "a clip is copied as a file", str(reply.get("error", "")))

        known = set(clips.rglob("*"))
        code, text = run("--screenshot")
        check(code == 0 and wait(15, lambda: new_file(clips, known, ".png")), "buffrx --screenshot reaches the engine that runs", text.strip()[-200:])
        if own_desktop == "x11":
            known = set(clips.rglob("*"))
            subprocess.run(["xdotool", "key", "ctrl+shift+F10"])
            check(wait(15, lambda: new_file(clips, known, ".png")), "so does its hotkey", json.dumps(ask("hotkeys.get")["data"].get("problems")))

        # The interface: each page is opened, drawn and read back. The pictures are kept for a person to look at.
        pages = out / "pages"
        pages.mkdir()
        for view in ("main", "settings:video", "settings:audio", "settings:hotkeys", "settings:storage", "settings:system", "settings:about", "share", "tray"):
            picture = pages / (view.replace(":", "-") + ".png")
            reply = ask("ui.capture", {"view": view, "file": str(picture)})
            colors = 0
            if picture.exists():
                raw = subprocess.run([ffmpeg, "-v", "error", "-i", str(picture), "-vf", "scale=160:-1:flags=neighbor", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"], capture_output=True).stdout
                colors = len({raw[i:i + 3] for i in range(0, len(raw), 3)})
            check(reply.get("ok") and colors > 20, f"the interface draws {view}", f"{colors} colours {reply.get('error', '')}")

        # The panel's player: an arrow pressed while the first one still looks for its picture leaves the clip playing.
        # Its clip has one whole picture in ten seconds, so each step takes a moment.
        long = clips / "Game/long.mp4"
        long.parent.mkdir(exist_ok=True)
        subprocess.run([ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=1920x1080:r=60:d=20", "-c:v", "libx264", "-g", "600", "-pix_fmt", "yuv420p", str(long)])
        wait(10, lambda: long.name in json.dumps(ask("clips.list")))
        ask("ui.show", {"view": "main"})
        for step in ({"keys": ["Escape"]}, {"move": [440, 235]}, {"click": [440, 235]}, {"keys": ["Right", "Left"] * 8}):
            ask("ui.input", step)
            time.sleep(2)
        seen = []
        for number in range(3):
            picture = pages / f"playing-{number}.png"
            ask("ui.capture", {"view": "current", "file": str(picture)})
            middle = [ffmpeg, "-v", "error", "-i", str(picture), "-vf", "crop=iw*0.4:ih*0.3:iw*0.5:ih*0.25", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"]
            seen.append(subprocess.run(middle, capture_output=True).stdout)
            time.sleep(0.4)
        check(all(seen) and len(set(seen)) == 3, "a clip plays in the panel, and goes on after quick steps", f"{len(set(seen))} of 3 pictures differ")
        ask("ui.input", {"keys": ["Escape"]})
        ask("ui.show", {"view": "hide"})

        # The editor is a program of its own. It opens on a clip, and what the screen shows is looked at.
        shell = prefix / "bin" / "buffrx-ui"

        def editors():
            found = []
            for entry in pathlib.Path("/proc").glob("[0-9]*/exe"):
                try:
                    if entry.resolve() == shell.resolve():
                        found.append(int(entry.parent.name))
                except OSError:
                    pass
            return found

        with_editor = shell.exists() and own_desktop and clip
        if with_editor:
            reply = ask("editor.open", {"files": [str(clip)]})
            check(reply.get("ok") and wait(10, editors), "the editor starts", str(reply.get("error", "")))
            time.sleep(15)
            known = set(clips.rglob("*"))
            ask("screenshot.take")
            seen = wait(15, lambda: new_file(clips, known, ".png"))
            if seen:
                shutil.copy(seen, pages / "editor.png")
            wrote = (data / "logs" / "ui.log").read_text("utf-8", "replace") if (data / "logs" / "ui.log").exists() else ""
            check(editors() and seen, "and stays open", wrote.strip()[-400:])
            for pid in editors():
                os.kill(pid, signal.SIGTERM)
            wait(10, lambda: not editors())
        if with_editor and own_desktop == "x11":
            # The picture goes on after the first press of play. (The stop that WebKitGTK has there on a desktop with a graphics card does
            # not happen on this one, so this check alone does not catch it.)
            large = clips / "Game/large.mp4"
            subprocess.run([ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=1920x1080:r=60:d=30", "-f", "lavfi", "-i", "sine=d=30", "-c:v", "libx264",
                            "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-c:a", "aac", str(large)])
            ask("editor.open", {"files": [str(large)]})
            wait(10, editors)
            time.sleep(15)
            subprocess.run(["xdotool", "key", "space"])
            time.sleep(4)
            seen = []
            for number in range(2):
                known = set(clips.rglob("*"))
                ask("screenshot.take")
                shot = wait(15, lambda: new_file(clips, known, ".png"))
                if shot:
                    picture = pages / f"editor-playing-{number}.png"
                    shutil.copy(shot, picture)
                    middle = [ffmpeg, "-v", "error", "-i", str(picture), "-vf", "crop=iw*0.24:ih*0.28:iw*0.32:ih*0.11", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"]
                    seen.append(subprocess.run(middle, capture_output=True).stdout)
                time.sleep(1.5)
            check(len(seen) == 2 and seen[0] != seen[1], "a clip plays in the editor")
            for pid in editors():
                os.kill(pid, signal.SIGTERM)
            wait(10, lambda: not editors())
            large.unlink()

        if desktop:
            icon = wait(10, lambda: on_desktop("tray")) or {}
            rows = {row.get("label", "").split("  ")[0]: row for row in icon.get("rows", [])}
            check(icon.get("sizes") == [64, 48, 40, 32, 24, 20, 16] and icon.get("whole"), "the tray has its icon", json.dumps({k: v for k, v in icon.items() if k != "rows"}))
            check(icon.get("dot") == [255, 0x3d, 0xd6, 0x6b], "with the green dot of a running buffer", str(icon.get("dot")))
            check(rows.get("Buffer", {}).get("toggle-state") == 1 and "Quit" in rows and rows["BuffrX"]["enabled"] is False, "and its menu", ", ".join(rows))
            if rows:
                known = set(clips.rglob("*"))
                on_desktop({"press": rows["Screenshot"]["id"]})
                check(wait(15, lambda: new_file(clips, known, ".png")), "a menu row does its work")
                ask("recording.start")
                time.sleep(3)
                check((on_desktop("tray") or {}).get("dot") == [255, 0xff, 0x3b, 0x4a], "the dot is red while it records")
                on_desktop({"press": rows["Quit"]["id"]})
                asked = wait(10, lambda: on_desktop({"answer": "keep"}))
                time.sleep(2)
                check(asked and process.poll() is None and ask("status.get")["data"].get("recording"), "Quit asks first while it records", str(asked))
                ask("recording.stop")
                time.sleep(2)

        # One window by itself, then a game that fills the screen and is found without being asked for.
        def picture_of(what, expected):
            seen = wait(20, lambda: (s := ask("status.get")["data"]).get("capture_ready") and expected in json.dumps(s) and s)
            time.sleep(7)
            known = set(clips.rglob("*"))
            reply = ask("buffer.save", {"seconds": 4})
            clip = wait(30, lambda: new_file(clips, known, ".mp4")) if reply.get("ok") else None
            time.sleep(3)
            moving = pictures(clip) if clip else 0
            check(seen and moving > 30, what, f"{moving} pictures, {clip and clip.relative_to(clips)} {reply.get('error', '')}")
            return clip

        if gears:
            reply = ask("capture.set", {"mode": "window", "window_id": gears["id"], "window_name": gears["name"]})
            if own_desktop == "wayland":
                # sway's portal shares whole screens only: the engine says so and goes on with what it had.
                check(not reply.get("ok") and "whole screens" in str(reply.get("error", "")), "one window by itself is refused with a reason", json.dumps(reply)[:200])
            else:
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

        # The Timeline keeps the screen on the disk in pieces, and a clip is cut out of them.
        ask("config.set", {"timeline_minutes": 30, "timeline_everywhere": True})
        kept = wait(60, lambda: (t := ask("timeline.get")["data"]).get("chunks") and len(t["chunks"]) >= 2 and t) or {}
        pieces = kept.get("chunks", [])
        check(len(pieces) >= 2 and all(pathlib.Path(p["file"]).is_file() for p in pieces), "the Timeline keeps its footage", json.dumps(pieces[:2] or ask("timeline.get").get("data"))[:400])
        if len(pieces) >= 2:
            start = pieces[0]["start_ms"] + 1000
            reply = ask("timeline.save", {"session": kept["session"], "start_ms": start, "end_ms": pieces[1]["end_ms"] - 500})
            made = reply.get("data", {}).get("file", "")
            check(made and pictures(made) > 30, "a clip is cut out of it", f"{made} {reply.get('error', '')}")
        ask("config.set", {"timeline_minutes": 0})

        # Two programs play; only one is chosen, and only it may be in the clip.
        paplay = shutil.which("paplay")
        if paplay and subprocess.run(["pactl", "info"], capture_output=True).returncode == 0:
            for name, pitch in (("tone-wanted", 440), ("tone-other", 3000)):
                program, sound = out / name, out / (name + ".wav")
                shutil.copy(paplay, program)
                subprocess.run([ffmpeg, "-v", "error", "-f", "lavfi", "-i", f"sine=frequency={pitch}:sample_rate=48000:duration=60", "-ac", "2", str(sound)])
                players.append(subprocess.Popen([str(program), str(sound)]))
            time.sleep(2)
            sessions = ask("audio.sessions")
            check("tone-wanted" in json.dumps(sessions), "programs with sound are listed", json.dumps(sessions.get("data"))[:300])
            sound = dict(id="desktop-1", kind="desktop", device_id="default", exe="", window="", name="Sound", enabled=True, muted=False,
                         volume=1.0, threshold_db=-60, track=-1)
            reply = ask("audio.set", {"audio_sources": [sound], "audio_app_prefs": {"tone-other": {"excluded": True}}})
            check(reply.get("ok"), "one program is left out of the sound", str(reply.get("error", "")))
            time.sleep(12)
            known = set(clips.rglob("*"))
            reply = ask("buffer.save", {"seconds": 5})
            clip = wait(30, lambda: new_file(clips, known, ".mp4")) if reply.get("ok") else None
            time.sleep(3)
            level = loudness(clip) if clip else -99
            check(level > -30, "the clip has the other program's sound", f"{level} dB")
            if clip:
                rest = subprocess.run([ffmpeg, "-hide_banner", "-i", str(clip), "-map", "0:a:0", "-af", "highpass=f=2000:p=2,highpass=f=2000:p=2,volumedetect",
                                       "-f", "null", "-"], capture_output=True, text=True).stderr
                # The mean, not the peak: one click of a busy test machine peaks as high as the tone would.
                other = next((float(line.split("mean_volume:")[1].split()[0]) for line in rest.splitlines() if "mean_volume:" in line), 0.0)
                check(other < level - 25, "and nothing of the one left out", f"{other} dB above 2 kHz")
        else:
            print("skip  no sound server: sound per program is not tested")

        def ended(what):
            try:
                code = process.wait(30)
            except subprocess.TimeoutExpired:
                code = None
            check(code == 0, what, f"exit {code}")
            check(not (data / "engine.running").exists(), "and leaves no crash marker")

        if desktop and rows:
            if with_editor:
                ask("editor.open", {"files": []})
                time.sleep(8)
                check(editors(), "the editor opens empty")
            on_desktop({"press": rows["Quit"]["id"]})
            ended("Quit in the tray ends it")
            if with_editor:
                check(wait(10, lambda: not editors()), "and the editor goes with it")
            process = subprocess.Popen([engine], env=env, cwd=prefix / "bin", stdout=log, stderr=log, start_new_session=True)
            wait(30, connect)
            ask = client.ask
            time.sleep(3)
        # A log-out tells every process of the session at once, the one that writes the recording too.
        known = set(clips.rglob("*"))
        ask("recording.start")
        time.sleep(5)
        os.killpg(process.pid, signal.SIGTERM)
        ended("it ends by itself when the session does")
        film = wait(5, lambda: new_file(clips, known, ".mp4"))
        broken = subprocess.run([ffmpeg, "-v", "error", "-i", str(film), "-f", "null", "-"], capture_output=True, text=True).stderr.strip() if film else "no file"
        check(not broken and streams(film)[1] > 2, "and the recording it was making is whole", broken[:200])
    except Exception:
        check(False, "the test runs to its end", f"the engine: {process.poll()}")
        traceback.print_exc(file=sys.stdout)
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


if __name__ == "__main__":
    main()
    print(f"{len(failures)} failed" if failures else "ENGINE_OK")
    sys.exit(1 if failures else 0)
