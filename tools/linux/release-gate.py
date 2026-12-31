#!/usr/bin/env python3
"""The Linux release gate: one command that says PASS or FAIL for a BuffrX Linux build.

    python3 tools/linux/release-gate.py --runtime <dir> --out <work-dir> [--packages <dir>] [--build <dir>]
    python3 tools/linux/release-gate.py --runtime ~/lab/app --packages ~/lab/out/p --out ~/lab/out/gate --distros ubuntu:24.04,fedora:45,archlinux:latest

Steps:
  logic    runs buffrx-tests (when --build is given or build/buffrx-tests exists)
  package  verifies SHA256SUMS, GPL-2.0-or-later FFmpeg, required licence texts and no private paths
  update   runs tools/linux/update-test.py (AppImage self-update, bad hash, rollback, package-manager notice)
  share    runs tools/share_e2e.py: a clip over a link between two engines, with everything on the way broken once (needs the internet)
  cases    runs fault and feature cases in an isolated headless desktop (encoder dies/silent, record dies,
           save burst, killed while saving, wake, Timeline, per-app sound, logout recording, commands)
  distros  runs tools/linux/distro-test.sh in containers for each image in --distros (install, upgrade, remove)

Every test engine uses its own data root, Unix socket and clips folder, disables hotkeys and dialogs,
and never touches any other BuffrX process on the machine.
"""
import argparse
import datetime
import hashlib
import json
import os
import pathlib
import queue
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import traceback

sys.dont_write_bytecode = True
ROOT = pathlib.Path(__file__).resolve().parents[2]
STEPS = ("logic", "package", "update", "share", "cases", "distros")
NOT_COVERED = (
    "NVIDIA (NVENC and WebKitGTK)",
    "AMD (VA-API)",
    "HDR recording",
    "120 Hz and above",
    "two real monitors",
    "real Steam Deck and rpm-ostree Bazzite",
    "real suspend and wake",
    "anti-cheat games",
)


class Failed(Exception):
    """One step's findings, newline-separated."""


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


class Client:
    """Async reader client for BuffrX's length-prefixed Unix socket protocol."""

    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(30)
        self.sock.connect(str(path))
        self.last_id = 0
        self.replies = queue.Queue()
        self._closed = False
        threading.Thread(target=self._listen, daemon=True).start()

    def _read_exact(self, count):
        buf = b""
        while len(buf) < count:
            part = self.sock.recv(count - len(buf))
            if not part:
                raise OSError("engine closed the socket")
            buf += part
        return buf

    def _listen(self):
        try:
            while True:
                size = struct.unpack("<I", self._read_exact(4))[0]
                msg = json.loads(self._read_exact(size))
                if "event" not in msg:
                    self.replies.put(msg)
        except OSError as err:
            self.replies.put({"_err": str(err)})

    def ask(self, cmd, args=None, timeout=25):
        self.last_id += 1
        req_id = self.last_id
        payload = json.dumps({"id": req_id, "cmd": cmd, "args": args or {}}).encode()
        self.sock.sendall(struct.pack("<I", len(payload)) + payload)
        deadline = time.monotonic() + timeout
        while True:
            rem = max(0.1, deadline - time.monotonic())
            try:
                reply = self.replies.get(timeout=rem)
            except queue.Empty:
                raise TimeoutError(f"no reply to {cmd} in {timeout}s") from None
            if "_err" in reply:
                raise OSError(reply["_err"])
            if reply.get("id") == req_id:
                return reply

    def close(self):
        if not self._closed:
            self._closed = True
            try:
                self.sock.close()
            except OSError:
                pass


def wait_for(seconds, fn, interval=0.25):
    limit = time.monotonic() + seconds
    while time.monotonic() < limit:
        val = fn()
        if val:
            return val
        time.sleep(interval)
    return None


def find_ffmpeg_tools(runtime, ffmpeg_bin=None):
    """Finds ffmpeg and ffprobe, preferring --ffmpeg-bin, then the runtime prefix, then PATH."""
    found = {}
    search = []
    if ffmpeg_bin:
        search.append(pathlib.Path(ffmpeg_bin))
    search.append(runtime / "bin")
    for name in ("ffmpeg", "ffprobe"):
        for folder in search:
            candidate = folder / name
            if candidate.is_file():
                found[name] = str(candidate)
                break
        if name not in found:
            w = shutil.which(name)
            if w:
                found[name] = w
        if name not in found:
            raise Failed(f"{name} not found in {runtime / 'bin'} or PATH")
    lib_paths = [str(runtime / "lib")]
    if ffmpeg_bin:
        lib_paths.append(str(pathlib.Path(ffmpeg_bin).parent / "lib"))
    if os.environ.get("LD_LIBRARY_PATH"):
        lib_paths.append(os.environ["LD_LIBRARY_PATH"])
    return found["ffmpeg"], found["ffprobe"], {**os.environ, "LD_LIBRARY_PATH": os.pathsep.join(lib_paths)}


def check_clip(ffmpeg, ffprobe, media_env, path):
    """Checks container metadata, decode errors, duration and frame count."""
    probe = subprocess.run(
        [ffprobe, "-v", "error", "-count_frames", "-show_entries",
         "stream=codec_type,codec_name,width,height,nb_read_frames:format=duration",
         "-of", "json", str(path)],
        env=media_env, capture_output=True, text=True, errors="replace", timeout=60,
    )
    info = json.loads(probe.stdout or "{}")
    streams = {s["codec_type"]: s for s in info.get("streams", [])}
    dur = float(info.get("format", {}).get("duration", 0) or 0)
    if "video" not in streams or dur <= 0:
        return dict(ok=False, seconds=0.0, frames=0, fault="no playable video stream")
    dec = subprocess.run(
        [ffmpeg, "-v", "error", "-i", str(path), "-f", "null", "-"],
        env=media_env, capture_output=True, text=True, errors="replace", timeout=90,
    )
    errs = [l.strip() for l in dec.stderr.splitlines() if l.strip() and "non monotonically" not in l]
    if errs:
        return dict(ok=False, seconds=dur, frames=0, fault=f"decode error: {errs[0][:120]}")
    frames = int(streams["video"].get("nb_read_frames") or 0)
    return dict(ok=True, seconds=round(dur, 2), frames=frames, fault="")


def distinct_pictures(ffmpeg, media_env, path):
    out = subprocess.run(
        [ffmpeg, "-v", "error", "-i", str(path), "-map", "0:v:0", "-f", "framemd5", "-"],
        env=media_env, capture_output=True, text=True, errors="replace", timeout=90,
    ).stdout
    return len({line.split()[-1] for line in out.splitlines() if line and not line.startswith("#")})


class LinuxEngine:
    """One isolated Linux engine instance for a single gate case."""

    def __init__(self, runtime, out_dir, name, encoder_spec=None, config=None, env=None):
        self.runtime = runtime
        self.name = name
        self.dir = out_dir / name
        shutil.rmtree(self.dir, ignore_errors=True)
        self.data = self.dir / "data"
        self.clips = self.dir / "clips"
        (self.data).mkdir(parents=True)
        (self.clips / "Screenshots").mkdir(parents=True)
        (self.clips / "Recordings").mkdir(parents=True)

        settings = json.loads((ROOT / "tools/gate/config.json").read_text("utf-8"))
        settings.update(
            clips_dir=str(self.clips),
            screenshots_dir=str(self.clips / "Screenshots"),
            recordings_dir=str(self.clips / "Recordings"),
            capture_mode="display",
            window_id="",
            window_name="",
            encoder="auto",
            capture_fps=30,
            start_buffering=False,
            timeline_minutes=0,
            timeline_everywhere=False,
            desktop_enabled=False,
            mic_enabled=False,
            notifications=False,
            auto_game_capture=False,
        )
        settings.update(config or {})
        (self.data / "config.json").write_text(json.dumps(settings), "utf-8")

        self.sock_path = self.dir / "engine.sock"
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("BUFFRX_")}
        self.env.update(
            BUFFRX_DATA_ROOT=str(self.data),
            BUFFRX_PIPE=str(self.sock_path),
            BUFFRX_RUNTIME_ROOT=str(self.runtime),
            BUFFRX_NO_HOTKEYS="1",
            BUFFRX_TEST_NO_DIALOGS="1",
            BUFFRX_UPDATE_FEED="http://127.0.0.1:9/none",
        )
        if encoder_spec is not None:
            self.mode_file = self.dir / "encoder.txt"
            self.mode_file.write_text(encoder_spec, "utf-8")
            self.env["BUFFRX_TEST_ENCODER"] = "@" + str(self.mode_file)
        self.env.update(env or {})

        self.process = None
        self.client = None
        self.log_file = None
        self.encoders = []
        self.problems = []
        self.start()

    def start(self):
        exe = self.runtime / "bin" / "buffrx-engine"
        self.log_file = open(self.dir / "engine.out", "ab")
        self.process = subprocess.Popen(
            [str(exe)], env=self.env, cwd=self.runtime / "bin",
            stdout=self.log_file, stderr=self.log_file, start_new_session=True,
        )
        def connect():
            if self.process.poll() is not None:
                return "dead"
            try:
                self.client = Client(self.sock_path)
                return "ok"
            except OSError:
                return None
        res = wait_for(30, connect, 0.2)
        if res != "ok":
            raise RuntimeError(f"{self.name}: engine did not answer on socket (exit={self.process.poll()})")
        cfg = self.ask("config.get")["data"]
        if pathlib.Path(cfg["clips_dir"]) != self.clips:
            self.kill()
            raise RuntimeError(f"{self.name}: unsafe clips_dir {cfg['clips_dir']}")

    def ask(self, cmd, args=None, timeout=25):
        return self.client.ask(cmd, args, timeout=timeout)

    def status(self):
        data = self.ask("status.get")["data"]
        enc = data.get("encoder")
        if (data.get("buffering") or data.get("recording")) and enc and (not self.encoders or self.encoders[-1] != enc):
            self.encoders.append(enc)
        return data

    def wait_buffering(self, seconds=25):
        st = wait_for(seconds, lambda: (s := self.status()) and s.get("buffer_state") == "on" and s)
        if not st:
            last = self.status()
            self.problems.append(f"buffer did not start: state={last.get('buffer_state')} err={last.get('last_error')}")
        return st

    def watch(self, seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            self.status()
            time.sleep(0.3)

    def mp4_files(self, include_timeline=False):
        files = []
        for p in sorted(self.clips.rglob("*.mp4")):
            if p.parent == self.clips or ".part" in p.name or ".trim." in p.name:
                continue
            if not include_timeline and "Timeline" in p.parts:
                continue
            if p.stat().st_size > 0:
                files.append(p)
        return files

    def quit(self, timeout=30, group=False):
        if self.client:
            self.client.close()
            self.client = None
        if self.process and self.process.poll() is None:
            try:
                if group:
                    os.killpg(self.process.pid, signal.SIGTERM)
                else:
                    self.process.terminate()
            except ProcessLookupError:
                pass
            try:
                code = self.process.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                self.problems.append(f"did not exit cleanly within {timeout}s")
                self.kill()
                code = -1
            if code != 0:
                self.problems.append(f"non-zero exit code {code}")
        if (self.data / "engine.running").exists():
            self.problems.append("engine.running left behind after clean exit")
        if self.log_file:
            self.log_file.close()
            self.log_file = None

    def kill(self):
        if self.client:
            self.client.close()
            self.client = None
        if self.process and self.process.poll() is None:
            try:
                os.killpg(self.process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            self.process.wait()
        if self.log_file:
            self.log_file.close()
            self.log_file = None

    def engine_log(self):
        return "\n".join(p.read_text("utf-8", "replace") for p in sorted((self.data / "logs").glob("engine*.log")))


# ---- fault & feature cases ----

def run_all_cases(runtime, out_dir, selected=None, ffmpeg_bin=None):
    ffmpeg, ffprobe, media_env = find_ffmpeg_tools(runtime, ffmpeg_bin)
    cases_dir = out_dir / "cases"
    cases_dir.mkdir(parents=True, exist_ok=True)
    results = {}

    def verify_clips(eng, min_clips=1, require_motion=False):
        files = eng.mp4_files()
        if len(files) < min_clips:
            eng.problems.append(f"expected >= {min_clips} clip(s), found {len(files)}")
        checked = []
        for f in files:
            c = check_clip(ffmpeg, ffprobe, media_env, f)
            if not c["ok"]:
                eng.problems.append(f"{f.name}: {c['fault']}")
            elif require_motion:
                pics = distinct_pictures(ffmpeg, media_env, f)
                c["distinct"] = pics
                if pics < 10:
                    eng.problems.append(f"{f.name}: picture stood still ({pics} distinct frames)")
            checked.append({"file": f.name, **c})
        return checked

    def case_healthy():
        e = LinuxEngine(runtime, cases_dir, "healthy")
        try:
            e.ask("buffer.start")
            e.wait_buffering()
            e.watch(7)
            r = e.ask("buffer.save", {"seconds": 4})
            if not r.get("ok"):
                e.problems.append(f"buffer.save refused: {r}")
            wait_for(25, lambda: e.mp4_files())
            time.sleep(2)
            e.quit()
            clips = verify_clips(e, 1, require_motion=True)
            return dict(encoders=e.encoders, clips=clips, problems=e.problems)
        finally:
            e.kill()

    def case_encoder_dies():
        e = LinuxEngine(runtime, cases_dir, "encoder_dies", "h264_texture_amf=die:180", {"encoder": "amf"})
        try:
            e.ask("buffer.start")
            e.wait_buffering()
            # Wait through the injected death (frame 180 @ 30fps = ~6s) and fallback to h264_fallback_amf
            fell_back = wait_for(35, lambda: "h264_fallback_amf" in (e.status().get("encoder") or "") and e.status().get("buffering"))
            if not fell_back:
                e.problems.append(f"did not fail over to h264_fallback_amf (seen encoders: {e.encoders})")
            e.watch(6)
            r = e.ask("buffer.save", {"seconds": 4})
            if not r.get("ok"):
                e.problems.append(f"buffer.save refused after failover: {r}")
            time.sleep(4)
            e.quit()
            clips = verify_clips(e, 1)
            return dict(encoders=e.encoders, clips=clips, problems=e.problems)
        finally:
            e.kill()

    def case_encoder_silent():
        e = LinuxEngine(runtime, cases_dir, "encoder_silent", "h264_texture_amf=silent", {"encoder": "amf"})
        try:
            e.ask("buffer.start")
            e.wait_buffering()
            fell_back = wait_for(45, lambda: "h264_fallback_amf" in (e.status().get("encoder") or "") and e.status().get("buffering"))
            if not fell_back:
                e.problems.append(f"silent encoder did not fail over to h264_fallback_amf (seen: {e.encoders})")
            e.watch(6)
            r = e.ask("buffer.save", {"seconds": 4})
            if not r.get("ok"):
                e.problems.append(f"buffer.save refused after silent failover: {r}")
            time.sleep(4)
            e.quit()
            clips = verify_clips(e, 1)
            return dict(encoders=e.encoders, clips=clips, problems=e.problems)
        finally:
            e.kill()

    def case_record_dies():
        e = LinuxEngine(runtime, cases_dir, "record_dies", "h264_texture_amf=die:180", {"encoder": "amf"})
        try:
            r = e.ask("recording.start")
            if not r.get("ok"):
                e.problems.append(f"recording.start refused: {r}")
            fell_back = wait_for(35, lambda: "h264_fallback_amf" in (e.status().get("encoder") or "") and e.status().get("recording"))
            if not fell_back:
                e.problems.append(f"recording did not recover on h264_fallback_amf (seen: {e.encoders})")
            e.watch(5)
            e.ask("recording.stop")
            time.sleep(4)
            e.quit()
            clips = verify_clips(e, 1)
            return dict(encoders=e.encoders, clips=clips, problems=e.problems)
        finally:
            e.kill()

    def case_save_burst():
        e = LinuxEngine(runtime, cases_dir, "save_burst", config={"start_buffering": True})
        try:
            e.wait_buffering()
            e.watch(7)
            accepted = 0
            for _ in range(6):
                if e.ask("buffer.save", {"seconds": 3}).get("ok"):
                    accepted += 1
            e.quit(timeout=60)
            clips = verify_clips(e, max(1, accepted))
            if len(clips) != accepted:
                e.problems.append(f"accepted {accepted} saves, got {len(clips)} clips on disk")
            return dict(accepted=accepted, clips=clips, problems=e.problems)
        finally:
            e.kill()

    def case_killed_saving():
        e = LinuxEngine(runtime, cases_dir, "killed_saving", config={"start_buffering": True, "timeline_everywhere": True, "timeline_minutes": 30})
        try:
            e.wait_buffering()
            e.watch(6)
            e.ask("buffer.save", {"seconds": 3})
            wait_for(25, lambda: e.mp4_files())
            time.sleep(2)
            baseline = {f: sha256(f) for f in e.mp4_files()}
            if not baseline:
                e.problems.append("baseline clip was not saved")
            for delay in (0.0, 0.3, 0.9):
                e.ask("buffer.save", {"seconds": 3})
                if delay:
                    time.sleep(delay)
                e.kill()
                e.start()
                e.wait_buffering()
                e.watch(3)
            e.quit()
            for f, digest in baseline.items():
                if not f.exists() or sha256(f) != digest:
                    e.problems.append(f"baseline clip changed or lost: {f.name}")
            clips = verify_clips(e, len(baseline))
            return dict(baseline=len(baseline), clips=clips, problems=e.problems)
        finally:
            e.kill()

    def case_wake():
        e = LinuxEngine(runtime, cases_dir, "wake",
                        config={"timeline_everywhere": True, "timeline_minutes": 30},
                        env={"BUFFRX_TEST_RESUME_MS": "8000"})
        try:
            e.ask("buffer.start")
            e.wait_buffering()
            e.watch(4)
            e.ask("recording.start")
            e.watch(14)  # crosses the simulated wake at 8s
            e.ask("buffer.save", {"seconds": 4})
            time.sleep(3)
            e.ask("recording.stop")
            time.sleep(4)
            e.quit()
            clips = verify_clips(e, 2)
            return dict(encoders=e.encoders, clips=clips, problems=e.problems)
        finally:
            e.kill()

    def case_timeline():
        e = LinuxEngine(runtime, cases_dir, "timeline", config={"start_buffering": True, "timeline_minutes": 30, "timeline_everywhere": True})
        try:
            e.wait_buffering()
            kept = wait_for(60, lambda: (t := e.ask("timeline.get")["data"]) and len(t.get("chunks", [])) >= 2 and t, 0.5)
            if not kept:
                e.problems.append("Timeline did not produce 2 chunks within 60s")
                e.quit()
                return dict(chunks=0, problems=e.problems)
            chunks = kept["chunks"]
            start = chunks[0]["start_ms"] + 500
            end = chunks[1]["end_ms"] - 300
            r = e.ask("timeline.save", {"session": kept["session"], "start_ms": start, "end_ms": end}, timeout=45)
            made = r.get("data", {}).get("file", "")
            if not r.get("ok") or not made or not pathlib.Path(made).is_file():
                e.problems.append(f"timeline.save failed: {r}")
            else:
                c = check_clip(ffmpeg, ffprobe, media_env, pathlib.Path(made))
                if not c["ok"]:
                    e.problems.append(f"timeline clip invalid: {c['fault']}")
                else:
                    pics = distinct_pictures(ffmpeg, media_env, pathlib.Path(made))
                    if pics < 10:
                        e.problems.append(f"timeline clip picture stood still ({pics} frames)")
            e.quit()
            return dict(chunks=len(chunks), file=pathlib.Path(made).name if made else "", problems=e.problems)
        finally:
            e.kill()

    def case_sound():
        paplay = shutil.which("paplay")
        if not paplay or subprocess.run(["pactl", "info"], capture_output=True).returncode != 0:
            return dict(problems=["no PipeWire/PulseAudio server available for sound case"])
        e = LinuxEngine(runtime, cases_dir, "sound", config={"start_buffering": True, "desktop_enabled": True})
        players = []
        try:
            e.wait_buffering()
            for pname, freq in (("tone-wanted", 440), ("tone-other", 3000)):
                prog = e.dir / pname
                wav = e.dir / f"{pname}.wav"
                shutil.copy2(paplay, prog)
                subprocess.run([ffmpeg, "-v", "error", "-f", "lavfi", "-i",
                                f"sine=frequency={freq}:sample_rate=48000:duration=45", "-ac", "2", str(wav)],
                               env=media_env, check=True)
                players.append(subprocess.Popen([str(prog), str(wav)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
            time.sleep(2)
            sess = e.ask("audio.sessions")
            if "tone-wanted" not in json.dumps(sess):
                e.problems.append(f"tone-wanted missing from audio.sessions: {json.dumps(sess)[:200]}")
            src = dict(id="desktop-1", kind="desktop", device_id="default", exe="", window="", name="Sound",
                       enabled=True, muted=False, volume=1.0, threshold_db=-60, track=-1)
            r = e.ask("audio.set", {"audio_sources": [src], "audio_app_prefs": {"tone-other": {"excluded": True}}})
            if not r.get("ok"):
                e.problems.append(f"audio.set failed: {r}")
            time.sleep(10)
            e.ask("buffer.save", {"seconds": 5})
            wait_for(25, lambda: e.mp4_files())
            time.sleep(2)
            e.quit()
            clips = verify_clips(e, 1)
            if e.mp4_files():
                clip = e.mp4_files()[0]
                vol = subprocess.run([ffmpeg, "-hide_banner", "-i", str(clip), "-map", "0:a:0", "-af", "volumedetect",
                                      "-f", "null", "-"], env=media_env, capture_output=True, text=True).stderr
                m = re.search(r"max_volume:\s*(-?[\d.]+)", vol)
                level = float(m.group(1)) if m else -99.0
                if level <= -30.0:
                    e.problems.append(f"wanted 440 Hz tone missing or too quiet ({level} dB)")
                hi = subprocess.run([ffmpeg, "-hide_banner", "-i", str(clip), "-map", "0:a:0", "-af",
                                     "highpass=f=2000:p=2,highpass=f=2000:p=2,volumedetect", "-f", "null", "-"],
                                    env=media_env, capture_output=True, text=True).stderr
                mh = re.search(r"mean_volume:\s*(-?[\d.]+)", hi)
                other = float(mh.group(1)) if mh else 0.0
                if other >= level - 25.0:
                    e.problems.append(f"excluded 3 kHz tone leaked into mix ({other} dB vs {level} dB)")
            return dict(clips=clips, problems=e.problems)
        finally:
            for p in players:
                p.kill()
                p.wait()
            e.kill()

    def case_logout_recording():
        e = LinuxEngine(runtime, cases_dir, "logout_recording")
        try:
            r = e.ask("recording.start")
            if not r.get("ok"):
                e.problems.append(f"recording.start refused: {r}")
            wait_for(15, lambda: e.status().get("recording"))
            time.sleep(5)
            e.quit(timeout=30, group=True)
            clips = verify_clips(e, 1)
            if clips and clips[0]["seconds"] < 2.0:
                e.problems.append(f"recording too short after logout SIGTERM ({clips[0]['seconds']}s)")
            return dict(clips=clips, problems=e.problems)
        finally:
            e.kill()

    def case_commands():
        e = LinuxEngine(runtime, cases_dir, "commands")
        try:
            outside = "/etc/passwd"
            def expect(what, reply, ok=True):
                if bool(reply.get("ok")) != ok:
                    e.problems.append(f"{what}: got ok={reply.get('ok')} ({str(reply)[:160]})")
            expect("hello", e.ask("hello", {"client": "linux-gate"}))
            for cmd in ("sources.displays", "sources.windows", "sources.games", "devices.list", "audio.get",
                        "hotkeys.get", "clips.list", "screenshots.list", "storage.usage", "sessions.list",
                        "markers.list", "link.list", "game.state", "encoder.properties", "recordings.list"):
                expect(cmd, e.ask(cmd))
            for cmd, args in (
                ("clips.thumbnail", {"file": outside}),
                ("clips.delete", {"file": outside}),
                ("clips.rename", {"file": outside, "name": "x"}),
                ("share.webhook.set", {"url": "https://discord.com.evil.io/api/webhooks/1/x"}),
                ("ui.show", {"view": "bogus"}),
                ("no.such.command", {}),
            ):
                expect(cmd + " refuses", e.ask(cmd, args), ok=False)
            shot = e.dir / "panel.png"
            expect("ui.capture main", e.ask("ui.capture", {"view": "main", "file": str(shot)}))
            if not shot.is_file() or shot.stat().st_size < 3000:
                e.problems.append("ui.capture main produced no image")
            e.quit()
            return dict(problems=e.problems)
        finally:
            e.kill()

    ALL = {
        "healthy": case_healthy,
        "encoder_dies": case_encoder_dies,
        "encoder_silent": case_encoder_silent,
        "record_dies": case_record_dies,
        "save_burst": case_save_burst,
        "killed_saving": case_killed_saving,
        "wake": case_wake,
        "timeline": case_timeline,
        "sound": case_sound,
        "logout_recording": case_logout_recording,
        "commands": case_commands,
    }
    chosen = selected or list(ALL.keys())
    unknown = [c for c in chosen if c not in ALL]
    if unknown:
        raise Failed(f"unknown cases: {', '.join(unknown)}")

    for name in chosen:
        t0 = time.monotonic()
        try:
            res = ALL[name]()
        except Exception as err:
            res = {"problems": [f"{type(err).__name__}: {err}"]}
        res["took"] = round(time.monotonic() - t0, 1)
        results[name] = res
        tag = "FAIL" if res["problems"] else "pass"
        print(f"  {tag:4}  case:{name:18} {res['took']:5.1f}s" + (f"  ({res['problems'][0]})" if res["problems"] else ""), flush=True)
    return results


# ---- gate steps ----

def step_logic(build_dir, out_dir):
    exe = build_dir / "buffrx-tests"
    if not exe.is_file():
        raise Failed(f"buffrx-tests not found at {exe}")
    # Keep test temp files under out_dir (real filesystem, not /tmp tmpfs) so spill-file placement tests pass.
    with tempfile.TemporaryDirectory(prefix="logic-tmp-", dir=str(out_dir)) as tmp:
        env = dict(os.environ, BUFFRX_DATA_ROOT=tmp, TMPDIR=tmp, BUFFRX_SOURCE_DIR=str(ROOT))
        proc = subprocess.run([str(exe)], cwd=ROOT, env=env, capture_output=True, text=True, errors="replace", timeout=300)
    (out_dir / "logic.log").write_text(proc.stdout + proc.stderr, "utf-8")
    m = re.search(r"(\d+) checks, (\d+) failures", proc.stdout)
    if proc.returncode != 0 or not m or int(m.group(2)) != 0:
        raise Failed(f"buffrx-tests failed (exit {proc.returncode}, match={m.group(0) if m else 'none'})")
    checks = int(m.group(1))
    if checks < 6750:
        raise Failed(f"buffrx-tests ran only {checks} checks (expected >= 6750)")
    return {"buffrx-tests": checks}


def step_package(packages_dir):
    if not packages_dir or not packages_dir.is_dir():
        raise Failed(f"packages directory not found: {packages_dir}")
    sums_file = packages_dir / "SHA256SUMS"
    if not sums_file.is_file():
        raise Failed("SHA256SUMS missing in packages directory")
    entries = {}
    for line in sums_file.read_text("utf-8").splitlines():
        if not line.strip():
            continue
        digest, fname = line.split(None, 1)
        entries[fname.strip()] = digest.strip()
    expected_patterns = (
        r"^BuffrX-.+-linux-x86_64\.tar\.zst$",
        r"^BuffrX-.+-linux-x86_64\.AppImage$",
        r"^buffrx_.+_amd64\.deb$",
        r"^buffrx-.+-1\.x86_64\.rpm$",
        r"^buffrx-bin-.+-1-x86_64\.pkg\.tar\.zst$",
        r"^install\.sh$",
        r"^PKGBUILD$",
        r"^\.SRCINFO$",
    )
    findings = []
    for pat in expected_patterns:
        if not any(re.match(pat, name) for name in entries):
            findings.append(f"missing artifact matching {pat}")
    for name, expected in entries.items():
        p = packages_dir / name
        if not p.is_file():
            findings.append(f"listed file missing: {name}")
        elif sha256(p) != expected:
            findings.append(f"checksum mismatch: {name}")

    tar_files = list(packages_dir.glob("BuffrX-*-linux-x86_64.tar.zst"))
    if tar_files:
        with tempfile.TemporaryDirectory(prefix="buffrx-pkg-check-") as tmp:
            subprocess.run(["tar", "-C", tmp, "--strip-components=1", "-xf", str(tar_files[0])], check=True)
            stage = pathlib.Path(tmp)
            for name in ("libbuffrx_game_vk.so", "libbuffrx_game_gl.so"):
                for directory, elf_class in (("lib/game/32", b"\x01"), ("lib/game", b"\x02")):
                    library = stage / directory / name
                    if not library.is_file():
                        findings.append(f"missing packaged game layer: {directory}/{name}")
                        continue
                    with library.open("rb") as binary:
                        if binary.read(5) != b"\x7fELF" + elf_class:
                            findings.append(f"wrong ELF class: {directory}/{name}")
            avcodecs = list((stage / "lib").glob("libavcodec.so.*"))
            if not avcodecs:
                findings.append("libavcodec.so.* missing from archive")
            else:
                data = avcodecs[0].read_bytes()
                if b"libavcodec license: GPL version 2 or later" not in data:
                    findings.append("packaged libavcodec is not GPL version 2 or later")
                if b"GPL version 3" in data:
                    findings.append("packaged libavcodec reports GPL version 3")
            for lic in ("BuffrX-GPL-2.0.txt", "FFmpeg-GPL-2.0.txt", "OBS-GPL-2.0.txt", "x264-GPL-2.0.txt",
                        "obs-vkcapture-GPL-2.0.txt", "THIRD-PARTY-RUST.txt", "THIRD-PARTY-PAGE.txt"):
                lp = stage / "licenses" / lic
                if not lp.is_file() or lp.stat().st_size == 0:
                    findings.append(f"missing or empty licence file: {lic}")
    if findings:
        raise Failed("\n".join(findings))
    return {"files": len(entries)}


def step_update(runtime, out_dir):
    exe = runtime / "bin" / "buffrx-engine"
    cmd = [sys.executable, str(ROOT / "tools/linux/update-test.py"), str(exe)]
    if not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
        cmd = ["xvfb-run", "-a", "dbus-run-session", "--"] + cmd
    log_path = out_dir / "update.log"
    with open(log_path, "wb") as lf:
        proc = subprocess.run(cmd, cwd=ROOT, stdout=lf, stderr=subprocess.STDOUT, timeout=600)
    out = log_path.read_text("utf-8", "replace")
    passed = len(re.findall(r"(?m)^PASS ", out))
    if proc.returncode != 0 or passed < 9:
        tail = "\n".join(out.splitlines()[-20:])
        raise Failed(f"update-test.py failed (exit {proc.returncode}, passed={passed})\n{tail}")
    return {"update cases": passed}


def step_share(runtime, out_dir, ffmpeg_bin=None):
    ffmpeg = find_ffmpeg_tools(runtime, ffmpeg_bin)[0]  # a package has no ffmpeg program of its own
    log_path = out_dir / "share.log"
    with open(log_path, "wb") as lf:
        proc = subprocess.run(["bash", str(ROOT / "tools/linux/headless-desktop.sh"), sys.executable, str(ROOT / "tools/share_e2e.py"), str(runtime), str(out_dir / "share"), "--ffmpeg", ffmpeg],
                              cwd=ROOT, stdout=lf, stderr=subprocess.STDOUT, timeout=900)
    out = log_path.read_text("utf-8", "replace")
    if proc.returncode != 0:
        raise Failed("share_e2e.py failed\n" + ("\n".join(re.findall(r"(?m)^FAIL.*", out)) or out[-1500:]))
    return {"share checks": len(re.findall(r"(?m)^ok ", out))}


def step_distros(packages_dir, distros, out_dir):
    tool = shutil.which("podman") or shutil.which("docker")
    if not tool:
        raise Failed("neither podman nor docker found for distro tests")
    findings = []
    tested = []
    for image in distros:
        log_path = out_dir / ("distro-" + re.sub(r"[^A-Za-z0-9._-]+", "_", image) + ".log")
        proc = subprocess.run(
            [tool, "run", "--rm", "-v", f"{packages_dir}:/packages:ro",
             "-v", f"{ROOT / 'tools/linux'}:/tools:ro", image, "bash", "/tools/distro-test.sh"],
            capture_output=True, text=True, errors="replace", timeout=600,
        )
        log_path.write_text(proc.stdout + proc.stderr, "utf-8")
        if proc.returncode != 0 or "DISTRO_OK" not in proc.stdout:
            tail = " | ".join(proc.stdout.splitlines()[-4:] + proc.stderr.splitlines()[-2:])
            findings.append(f"{image}: exit {proc.returncode} ({tail[:200]})")
        else:
            tested.append(image)
        print(f"  {'FAIL' if proc.returncode != 0 else 'pass'}  distro:{image}", flush=True)
    if findings:
        raise Failed("\n".join(findings))
    return {"distros": tested}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--runtime", required=True, type=pathlib.Path, help="Packaged or built Linux runtime directory (has bin/buffrx-engine)")
    parser.add_argument("--out", required=True, type=pathlib.Path, help="Output directory for logs, artifacts and report.json")
    parser.add_argument("--packages", type=pathlib.Path, help="Directory with packaged tar.zst/AppImage/deb/rpm/arch and SHA256SUMS")
    parser.add_argument("--build", type=pathlib.Path, help="Build directory containing buffrx-tests")
    parser.add_argument("--only", default="", help="Comma-separated subset of steps: " + ", ".join(STEPS))
    parser.add_argument("--case", default="", help="Comma-separated subset of cases")
    parser.add_argument("--distros", default="", help="Comma-separated container images for distro-test.sh")
    parser.add_argument("--ffmpeg-bin", type=pathlib.Path, help="Optional directory containing ffmpeg and ffprobe")
    parser.add_argument("--_inside-cases", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()

    runtime = args.runtime.resolve()
    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    if args._inside_cases:
        selected = [c for c in args.case.split(",") if c]
        res = run_all_cases(runtime, out_dir, selected or None, args.ffmpeg_bin)
        (out_dir / "cases.json").write_text(json.dumps(res, indent=1), "utf-8")
        bad = [f"{name}: {'; '.join(r['problems'])}" for name, r in res.items() if r["problems"]]
        return 1 if bad else 0

    only = [s for s in args.only.split(",") if s]
    if any(s not in STEPS for s in only):
        parser.error("unknown step in --only")

    version_text = (ROOT / "src/version.h").read_text("utf-8")
    m = re.search(r'BUFFRX_VERSION "([^"]+)"', version_text)
    version = m.group(1) if m else "unknown"
    try:
        commit = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "HEAD"], capture_output=True, text=True, check=True).stdout.strip()
    except Exception:
        commit = "unknown"

    build_dir = args.build.resolve() if args.build else (ROOT / "build")
    packages_dir = args.packages.resolve() if args.packages else None
    distros = [d for d in args.distros.split(",") if d]

    steps = []
    for s in STEPS:
        if only and s not in only:
            continue
        if s == "logic" and not (build_dir / "buffrx-tests").is_file() and not only:
            continue
        if s == "package" and not packages_dir and not only:
            continue
        if s == "distros" and not distros:
            continue
        steps.append(s)

    print(f"BuffrX Linux gate {version} {commit[:8]}: {', '.join(steps)}", flush=True)
    began = time.monotonic()
    times, numbers, findings = {}, {}, {}

    for step in steps:
        t0 = time.monotonic()
        try:
            if step == "logic":
                numbers.update(step_logic(build_dir, out_dir))
            elif step == "package":
                numbers.update(step_package(packages_dir))
            elif step == "update":
                numbers.update(step_update(runtime, out_dir))
            elif step == "share":
                numbers.update(step_share(runtime, out_dir, args.ffmpeg_bin))
            elif step == "cases":
                cmd = ["bash", str(ROOT / "tools/linux/headless-desktop.sh"),
                       sys.executable, str(pathlib.Path(__file__).resolve()),
                       "--runtime", str(runtime), "--out", str(out_dir), "--_inside-cases"]
                if args.case:
                    cmd += ["--case", args.case]
                if args.ffmpeg_bin:
                    cmd += ["--ffmpeg-bin", str(args.ffmpeg_bin.resolve())]
                proc = subprocess.run(cmd, cwd=ROOT)
                cases_json = out_dir / "cases.json"
                if not cases_json.is_file():
                    raise Failed(f"cases runner exited {proc.returncode} without writing cases.json")
                case_results = json.loads(cases_json.read_text("utf-8"))
                numbers["cases"] = len(case_results)
                bad = [f"{n}: {'; '.join(r['problems'])}" for n, r in case_results.items() if r["problems"]]
                if bad or proc.returncode != 0:
                    raise Failed("\n".join(bad or [f"cases exited {proc.returncode}"]))
            elif step == "distros":
                numbers.update(step_distros(packages_dir, distros, out_dir))
        except Failed as f:
            findings[step] = str(f).splitlines()
        except Exception:
            findings[step] = [traceback.format_exc(limit=3)]
        times[step] = round(time.monotonic() - t0)
        print(f"{'FAIL' if step in findings else 'pass'}  {step:8} {times[step]:4}s", flush=True)
        for line in findings.get(step, []):
            print("      " + line, flush=True)

    whole = not only and not args.case and bool(packages_dir) and "cases" in steps and "update" in steps
    verdict = "FAIL" if findings or not times else ("PASS" if whole else "PARTIAL PASS")
    report = {
        "verdict": verdict,
        "platform": "linux",
        "version": version,
        "commit": commit,
        "when": datetime.datetime.now().isoformat(timespec="minutes"),
        "seconds": times,
        "numbers": numbers,
        "findings": findings,
        "not_covered": NOT_COVERED,
    }
    (out_dir / "report.json").write_text(json.dumps(report, indent=1), "utf-8")
    print(f"\n{verdict} in {(time.monotonic() - began) / 60:.1f} min. Not covered here: {', '.join(NOT_COVERED)}.", flush=True)
    return 0 if verdict != "FAIL" else 1


if __name__ == "__main__":
    sys.exit(main())
