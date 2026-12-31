"""Import from other clip apps, end to end on a private engine: made-up app folders, real videos, real links, copies and conversions.

    py -I tools/import-probe.py --ffmpeg <ffmpeg.exe> [--shots <folder>]

Runs build/buffrx-engine.exe (build it with -NoStage) on its own data, pipe and clips; nothing is captured and no app's settings on this
PC are read. Everything it makes is deleted at the end; --shots keeps pictures of the Import and Share sheets.
"""
import argparse
import importlib.util
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time

REPO = pathlib.Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location("cases", REPO / "tools/gate/cases.py")
cases = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cases)

options = argparse.ArgumentParser()
options.add_argument("--ffmpeg", required=True)
options.add_argument("--shots")
options = options.parse_args()

here = REPO / "work/import-probe"          # the same drive as the clips: files are linked
other = pathlib.Path(tempfile.gettempdir()) / "buffrx-import-probe"  # usually another drive: files are copied
for folder in (here, other):
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
bad = []


def check(ok, what):
    print("  ok  " if ok else "  FAIL", what)
    if not ok:
        bad.append(what)


OLD = 1735000000
made = {}  # when each video was made: no two share a second, as no two real ones do


def video(path, seconds=2, audio=2, container=None):
    path.parent.mkdir(parents=True, exist_ok=True)
    command = [options.ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i", f"testsrc2=size=1280x720:rate=60:duration={seconds}"]
    command += ["-f", "lavfi", "-i", f"sine=frequency=440:duration={seconds}"]
    command += ["-map", "0:v"] + ["-map", "1:a"] * audio + ["-c:v", "libx264", "-preset", "ultrafast", "-c:a", "aac"]
    subprocess.run(command + (["-f", container] if container else []) + [str(path)], check=True)
    made[path.stem] = OLD + 60 * len(made)
    os.utime(path, (made[path.stem],) * 2)
    return path


root = here / "apps"
sources = [video(root / "NVIDIA/Rocket League/Rocket League 2024.12.24 - 01.mp4", 4), video(root / "NVIDIA/Rocket League/Rocket League 2024.12.24 - 02.mp4"),
           video(root / "NVIDIA/Desktop/Desktop 2024.12.24.mp4"), video(root / "ObsRecordings/2024-12-24 01-00-00.mkv"),
           video(root / "ObsRecordings/2024-12-24 02-00-00.flv", audio=1), video(root / "ObsRecordings/2024-12-24 03-00-00.ts"),
           video(root / "Somewhere/Medal/Clips/Valorant/Ace.mp4"),
           video(root / "ObsRecordings/VALORANT   2024-12-24 04-00-00.mp4"), video(root / "Drive/Videos/SteelSeries Moments/Marvel-Rivals__2024-12-21__18-14-20.mp4"),
           video(root / "Videos/Unknown app/Hades/Run.mp4"), video(other / "Old clips/Minecraft/House.mp4")]
broken = root / "ObsRecordings/Broken.flv"
broken.write_bytes(b"FLV\x01 not a video" * 200)
profile = root / "Roaming/obs-studio/basic/profiles/Untitled"
profile.mkdir(parents=True)
(profile / "basic.ini").write_text("[SimpleOutput]\nFilePath=" + (root / "ObsRecordings").as_posix() + "\n", "utf-8")
cut_off = root / "ObsRecordings/VALORANT 2024-12-24 05-00-00.mp4"  # what a crash leaves: the pictures without their list
cut_off.write_bytes(b"\0\0\0\x18ftypisom\0\0\0\0isommp42" + (1 << 20).to_bytes(4, "big") + b"mdat" + bytes(1 << 20))
medal = root / "Roaming/Medal/store"
medal.mkdir(parents=True)
(medal / "settings.json").write_text(json.dumps({"recorder": {"clipFolder": str(root / "Somewhere/Medal")}}), "utf-8")
before = {f: (f.stat().st_size, f.stat().st_mtime, f.read_bytes()) for f in sources}

data, clips, runtime = here / "data", here / "clips", REPO / "runtime"
(clips / "Screenshots").mkdir(parents=True)
data.mkdir()
settings = json.loads((REPO / "tools/gate/config.json").read_text("utf-8"))
settings.update(clips_dir=clips.as_posix(), screenshots_dir=clips.as_posix() + "/Screenshots", mic_enabled=False, start_buffering=False, min_free_gb=0)
(data / "config.json").write_text(json.dumps(settings), "utf-8")
exe = here / "bin/buffrx-engine.exe"
exe.parent.mkdir()
shutil.copy2(REPO / "build/buffrx-engine.exe", exe)
for tool in (runtime / "bin/64bit").glob("obs-*.exe"):  # what libobs looks for beside the engine
    shutil.copy2(tool, exe.parent)
env = {k: v for k, v in os.environ.items() if not k.startswith("BUFFRX_")}
env.update(BUFFRX_DATA_ROOT=str(data), BUFFRX_PIPE=f"buffrx-import-{os.getpid()}", BUFFRX_RUNTIME_ROOT=str(runtime), BUFFRX_NO_HOTKEYS="1",
           BUFFRX_TEST_NO_DIALOGS="1", BUFFRX_UPDATE_FEED="http://127.0.0.1:9/none", BUFFRX_TEST_AUTO_ONLY="buffrx-gate-none.exe",
           BUFFRX_TEST_TIMELINE_GAME="0", WEBVIEW2_USER_DATA_FOLDER=str(here / "web"), BUFFRX_TEST_IMPORT_ROOT=str(root),
           BUFFRX_TEST_PICK_FILE=str(other / "Old clips"), PATH=str(runtime / "bin/64bit") + ";" + os.environ["PATH"])
engine = subprocess.Popen([str(exe)], env=env, cwd=runtime / "bin/64bit", creationflags=cases.NO_WINDOW, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def wait(*states):
    for _ in range(600):
        now = pipe.ask("import.get")["data"]
        if now["state"] in states:
            return now
        time.sleep(0.05)
    raise RuntimeError("import stayed " + now["state"])


def shot(view, name):
    for _ in range(40):  # the interface comes up a moment after the pipe
        if pipe.ask("ui.frame_stats").get("ok"):
            break
        time.sleep(0.25)
    if options.shots:
        file = pathlib.Path(options.shots).resolve() / (name + ".png")
        reply = pipe.ask("ui.capture", {"view": view, "file": file.as_posix()})
        check(reply.get("ok"), f"picture {name} {reply.get('error', '')}")


def offered(state):
    return {a["id"]: {g["name"]: (g["videos"], g["already"]) for g in a["groups"]} for a in state["apps"]}


try:
    for _ in range(100):
        try:
            pipe = cases.Pipe(env["BUFFRX_PIPE"])
            break
        except OSError:
            time.sleep(0.25)
    now = pipe.ask("config.get")["data"]
    assert pathlib.Path(now["clips_dir"]) == clips and not now["mic_enabled"] and not now["desktop_enabled"] and not now["auto_game_capture"]
    check(not (clips / "Rocket League").exists(), "nothing is imported on its own")
    shot("settings:storage", "import-empty")
    wait("ready")  # the page looks by itself
    pipe.ask("import.scan")
    state = wait("ready")
    print(json.dumps(offered(state)))
    check(offered(state)["nvidia"] == {"Rocket League": (2, 0), "Desktop": (1, 0)}, "NVIDIA videos by game")
    check(offered(state)["obs"] == {"OBS Studio": (4, 0), "VALORANT": (2, 0)}, "OBS recordings from its profile's folder, by the game in their names")
    check(offered(state)["steelseries"] == {"Marvel Rivals": (1, 0)}, "an app that was moved to another drive is found there")
    check(offered(state)["videos"] == {"Hades": (1, 0)}, "the folder of an app nobody knows is offered too")
    check(offered(state)["medal"] == {"VALORANT": (1, 0)}, "Medal clips from the folder in its settings, under the spelling the game has already")
    pipe.ask("import.choose", {"app": "folder"})
    state = wait("ready")
    check(any("Minecraft" in groups for groups in offered(state).values()), "a chosen folder is its own row")
    shot("settings:storage", "import-ready")
    pipe.ask("ui.show", {"window": "panel"})
    time.sleep(1)
    state = wait("ready")

    check(not pipe.ask("import.start", {"scan": state["scan"] - 1, "groups": ["nvidia/Rocket League"]})["ok"], "a pick from an older search is refused")
    pipe.ask("import.start", {"scan": state["scan"], "groups": ["nvidia/Rocket League"]})
    state = wait("done")
    check(state["added"] == 2 and state["games"] == [{"name": "Rocket League", "videos": 2}], "one game comes in alone")

    # What an older BuffrX filed elsewhere, or a person moved and renamed, is not offered again.
    (clips / "Renamed").mkdir()
    (clips / "Rocket League" / sources[1].name).rename(clips / "Renamed/My best.mp4")
    pipe.ask("import.scan")
    state = wait("ready")
    check(offered(state)["obs"]["OBS Studio"] == (4, 0) and offered(state)["nvidia"]["Rocket League"] == (0, 2), "a clip that was imported is known in another folder and under another name")
    keys = [g["key"] for a in state["apps"] for g in a["groups"] if g["videos"]]
    with open(sources[2], "r+b"):  # still open in another app
        check(pipe.ask("import.start", {"scan": state["scan"], "groups": keys})["ok"], "the import starts")
        state = wait("done")
    print({k: state[k] for k in ("added", "already", "busy", "failed", "left", "problems")})
    check(state["added"] == 8 and state["failed"] == 2 and state["busy"] == 1 and state["left"] == 3, "the rest came in; two broken ones and an open one did not")
    check({p["name"]: p["reason"] for p in state["problems"]}.get(cut_off.name) == "It is damaged or was never finished.", "each one that did not says why")
    shot("current", "import-problems")
    check(pipe.ask("import.start", {"retry": True})["ok"], "they can be tried again")
    state = wait("done")
    check(state["added"] == 1 and state["left"] == 2 and state["games"] == [{"name": "Desktop", "videos": 1}], "the one that was open comes in then")
    shot("current", "import-done")
    inside = [f for f in clips.rglob("*") if f.is_file()]
    print("\n".join("    " + f.relative_to(clips).as_posix() for f in sorted(inside)))
    check(not [f for f in inside if ".part" in f.name], "no temporary file is left")
    videos = [f for f in inside if f.suffix in (".mp4", ".mkv")]
    check(len(videos) == 11 and all(abs(f.stat().st_mtime - made.get(f.stem, made[sources[1].stem])) < 2 for f in videos), "each keeps the time it was made")
    check(all((f.stat().st_size, f.stat().st_mtime, f.read_bytes()) == b for f, b in before.items()), "every original is untouched")
    goal = clips / "Rocket League" / sources[0].name
    check(goal.exists() and os.path.samefile(goal, sources[0]), "the same drive gets a second name, not a copy")
    house = clips / "Minecraft/House.mp4"
    check(house.exists() and (other.drive == here.drive or not os.path.samefile(house, sources[-1])), "another drive gets a copy")
    for file in videos:
        probe = subprocess.run([options.ffmpeg, "-v", "error", "-i", str(file), "-map", "0", "-f", "null", "-"], capture_output=True, text=True)
        check(probe.returncode == 0 and not probe.stderr, f"{file.name} plays through {probe.stderr[:120]}")
    tracks = [f for f in videos if "03-00-00" in f.name]
    probe = subprocess.run([options.ffmpeg, "-hide_banner", "-i", str(tracks[0])], capture_output=True, text=True).stderr
    check(probe.count("Audio:") == 2, "both sound tracks of a converted recording are kept")
    listed = pipe.ask("clips.list")["data"]
    check(json.dumps(listed).count("House.mp4") >= 1, "the library lists them")
    pipe.ask("import.scan")
    state = wait("ready")
    check(sum(v for g in offered(state).values() for v, _ in g.values()) == 2, "a second search offers only the broken ones")
    shot("share", "share")
    shot("compact", "compact")
finally:
    cases.end_session(engine.pid)
    try:
        engine.wait(15)
    except subprocess.TimeoutExpired:
        bad.append("the engine did not close by itself")
        engine.kill()
    log = data / "logs/engine.log"
    log = log if log.exists() else next(iter(data.rglob("engine.log")), None)
    if log:
        lines = [l for l in log.read_text("utf-8", "replace").splitlines() if "import" in l.lower() or "[error]" in l.lower() or "slow command" in l]
        print("\n".join(lines[-20:]))
    time.sleep(1)
    for folder in (here, other):
        shutil.rmtree(folder, ignore_errors=True)
print("import probe:", "PASS" if not bad else "FAIL " + "; ".join(bad))
sys.exit(bool(bad))
