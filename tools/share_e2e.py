#!/usr/bin/env python3
"""A clip goes from one BuffrX to another on this PC, and everything that can break on the way is broken on purpose.

    share_e2e.py <package folder> <output folder> [--ffmpeg <program>]

Works on Windows and Linux. Both engines have their own data, pipe and clips, record nothing and take no hotkey. The link goes over the
real sharing network, so the PC needs the internet; the short link service is never asked. Exits 0 when every line says ok.
"""
import argparse, hashlib, json, os, pathlib, re, shutil, signal, socket, struct, subprocess, sys, time, traceback

ROOT = pathlib.Path(__file__).resolve().parents[1]
WINDOWS = os.name == "nt"
HELPER = "buffrx-share.exe" if WINDOWS else "buffrx-share"
HIDDEN = 0x08000000 if WINDOWS else 0
SIZE = 24 * 1024 * 1024
KBPS = 24000  # a full download takes about 8 s, long enough to be cut off in the middle
failures = []

# What a desktop answers to "stay awake": every call is written down.
AWAKE = """
import sys
from gi.repository import Gio, GLib
text = '<node><interface name="org.freedesktop.ScreenSaver"><method name="Inhibit"><arg type="s" direction="in"/><arg type="s" direction="in"/>' \\
       '<arg type="u" direction="out"/></method><method name="UnInhibit"><arg type="u" direction="in"/></method></interface></node>'
def on_call(_bus, _sender, _path, _interface, method, arguments, call):
    print(method, *arguments.unpack(), flush=True)
    call.return_value(GLib.Variant("(u)", (77,)) if method == "Inhibit" else None)
bus = Gio.bus_get_sync(Gio.BusType.SESSION)
bus.register_object("/org/freedesktop/ScreenSaver", Gio.DBusNodeInfo.new_for_xml(text).interfaces[0], on_call, None, None)
Gio.bus_own_name_on_connection(bus, "org.freedesktop.ScreenSaver", Gio.BusNameOwnerFlags.NONE, None, None)
GLib.MainLoop().run()
"""


def check(ok, what, detail=""):
    print(("ok    " if ok else "FAIL  ") + what + (f"  [{detail}]" if detail else ""), flush=True)
    if not ok:
        failures.append(what)
    return ok


def wait(seconds, ready):
    limit = time.monotonic() + seconds
    while time.monotonic() < limit:
        found = ready()
        if found:
            return found
        time.sleep(0.2)
    return None


def children(pid, name):
    """The programs of that name this process started."""
    if WINDOWS:
        text = subprocess.run(["powershell", "-NoProfile", "-Command", f"(Get-CimInstance Win32_Process -Filter \"ParentProcessId={pid} and Name='{name}'\").ProcessId"],
                              capture_output=True, text=True, creationflags=HIDDEN).stdout
        return [int(line) for line in text.split()]
    found = []
    for entry in pathlib.Path("/proc").glob("[0-9]*/stat"):
        try:
            facts = entry.read_text().rsplit(")", 1)
            if facts[0].split("(", 1)[1] == name[:15] and int(facts[1].split()[1]) == pid:
                found.append(int(entry.parent.name))
        except (OSError, IndexError):
            pass
    return found


def running(pid):
    if not WINDOWS:
        return pathlib.Path(f"/proc/{pid}").exists()
    return HELPER in subprocess.run(["tasklist", "/fi", f"pid eq {pid}", "/fo", "csv"], capture_output=True, text=True, creationflags=HIDDEN).stdout


def kill(pid):
    os.kill(pid, signal.SIGTERM if WINDOWS else signal.SIGKILL)  # on Windows this ends it at once too


class Engine:
    def __init__(self, folder, out, name):
        self.folder, self.dir, self.process = folder, out / name, None
        self.clips = self.dir / "clips"
        (self.dir / "data").mkdir(parents=True)
        (self.clips / "Screenshots").mkdir(parents=True)
        settings = json.loads((ROOT / "tools/gate/config.json").read_text("utf-8"))
        settings.update(clips_dir=self.clips.as_posix(), screenshots_dir=(self.clips / "Screenshots").as_posix(), start_buffering=False,
                        timeline_minutes=0, notifications=False, share_upload_kbps=KBPS)
        (self.dir / "data/config.json").write_text(json.dumps(settings), "utf-8")
        self.pipe = f"buffrx-share-e2e-{os.getpid()}-{name}" if WINDOWS else str(self.dir / "engine.sock")
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("BUFFRX_")}
        self.env.update(BUFFRX_DATA_ROOT=str(self.dir / "data"), BUFFRX_PIPE=self.pipe, BUFFRX_NO_HOTKEYS="1", BUFFRX_TEST_NO_DIALOGS="1",
                        BUFFRX_RUNTIME_ROOT=str(folder.parent.parent if WINDOWS else folder.parent), WEBVIEW2_USER_DATA_FOLDER=str(self.dir / "web"),
                        BUFFRX_UPDATE_FEED="http://127.0.0.1:9/none", BUFFRX_SHORTEN_URL="http://127.0.0.1:9/")
        self.start()

    def start(self):
        with open(self.dir / "engine.out", "ab") as log:
            self.process = subprocess.Popen([str(self.folder / ("buffrx-engine.exe" if WINDOWS else "buffrx-engine"))], env=self.env, cwd=self.folder,
                                            stdout=log, stderr=log, creationflags=HIDDEN)
        if not wait(40, lambda: self.ask("hello").get("ok") or self.process.poll() is not None) or self.process.poll() is not None:
            raise RuntimeError(f"the engine did not start (exit {self.process.poll()})")

    def stop(self):
        if self.process and self.process.poll() is None:
            self.process.kill()
            self.process.wait()

    def ask(self, command, **args):
        """One connection for each question: nobody has to read the events in between."""
        request = json.dumps({"id": 1, "cmd": command, "args": args}).encode()
        try:
            if WINDOWS:
                line = open("\\\\.\\pipe\\" + self.pipe, "r+b", buffering=0)
                read, write = line.read, line.write
            else:
                line = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                line.settimeout(60)
                line.connect(self.pipe)
                read, write = line.recv, line.sendall
            with line:
                write(struct.pack("<I", len(request)) + request)

                def take(count):
                    data = b""
                    while len(data) < count:
                        part = read(count - len(data))
                        if not part:
                            raise OSError("closed")
                        data += part
                    return data

                while True:
                    reply = json.loads(take(struct.unpack("<I", take(4))[0]))
                    if "event" not in reply and reply.get("id") == 1:
                        return reply
        except OSError as error:
            return {"error": str(error)}

    def receive(self, id):
        return next((r for r in self.ask("link.list").get("data", {}).get("receives", []) if r["id"] == id), {})

    def got(self):
        return sorted(p for p in self.clips.rglob("*.mp4"))

    def helpers(self):
        return children(self.process.pid, HELPER)


def make_clip(ffmpeg, path):
    """A real, short video with a block nobody plays that makes it as long as wanted and impossible to shrink."""
    path.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc2=s=640x360:r=30:d=2", "-pix_fmt", "yuv420p", str(path)], check=True, creationflags=HIDDEN)
    rest = SIZE - path.stat().st_size
    with open(path, "ab") as file:
        file.write(struct.pack(">I", rest) + b"free" + os.urandom(rest - 8))


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(folder, ffmpeg, out):
    a, b, awake = None, None, None
    try:
        if os.environ.get("BUFFRX_TEST_DESKTOP"):
            awake = subprocess.Popen(["/usr/bin/python3", "-c", AWAKE], stdout=open(out / "awake.txt", "w"))
        a = Engine(folder, out, "a")
        clip = a.clips / "Game/shared.mp4"
        make_clip(ffmpeg, clip)
        wanted = sha(clip)
        b = Engine(folder, out, "b")

        def share():
            said = a.ask("link.share", file=clip.as_posix() if not WINDOWS else str(clip), minutes=60)
            return said.get("data") or {"error": said.get("error")}

        def opened():
            said = b.ask("link.open", url="buffrx://l/" + link["url"].split("#", 1)[-1].removeprefix("buffrx://l/"))
            return (said.get("data") or {}).get("id", "") or str(said)

        def under_way(id, part=0.25):
            return wait(60, lambda: (r := b.receive(id)).get("state") == "receiving" and r.get("bytes", 0) > SIZE * part and r)

        def arrives(id, what, before, seconds=90):
            began = time.monotonic()
            last = wait(seconds, lambda: (r := b.receive(id)).get("state") in ("done", "failed", "cancelled") and r) or b.receive(id)
            new = [p for p in b.got() if p not in before]
            good = last.get("state") == "done" and len(new) == 1 and sha(new[0]) == wanted
            check(good, what, f"{last.get('state')} {last.get('error', '')} via {last.get('via', '?')}, {len(new)} new, {time.monotonic() - began:.0f} s more")
            return last

        link = share()
        if not check(link.get("url"), "a link is made", str(link)[:160]):
            return
        check("note" in link, "it says why the link is a long one", link.get("note", ""))
        check(share().get("existing") is True, "the same clip gives the same link")

        before = b.got()
        id = opened()
        check((under_way(id, 0) or {}).get("thumbnail"), "its picture is there while it is on its way")
        arrives(id, "the clip arrives, byte for byte", before)
        name = b.got()[-1].name if b.got() else "?"
        check(wait(10, lambda: name in json.dumps(b.ask("clips.list"))), "it is in the library", name)
        if awake:
            calls = lambda: (out / "awake.txt").read_text().split("\n")
            check(wait(10, lambda: calls().count("UnInhibit 77") == 2), "both asked the desktop to stay awake, and gave that back", " / ".join(calls()))

        def cut(what, broken, part=0.25, seconds=90):
            before = b.got()
            id = opened()
            if not check(under_way(id, part), f"{what}: it was under way", str(b.receive(id))[:120]):
                return
            broken(id)
            arrives(id, what, before, seconds)
            check(b.ask("link.cancel", id=id).get("ok"), "its row goes away when it is dismissed")

        def helper_of(engine):
            def end(_id):
                for pid in engine.helpers():
                    kill(pid)
            return end

        def b_again(id):
            b.stop()
            b.start()
            kept = b.receive(id)
            check(kept.get("bytes", 0) > SIZE * 0.2, "after a restart the download is still there with what it had", str(kept)[:160])

        def a_again(id):
            a.stop()
            check(wait(30, lambda: b.receive(id).get("state") == "retrying"), "a download waits when the friend's PC is off")
            time.sleep(8)
            a.start()

        cut("the sender's helper dies", helper_of(a))
        cut("the receiver's helper dies", helper_of(b))
        cut("the receiver's BuffrX is ended and started again", b_again)
        cut("the sender's BuffrX is ended and started again", a_again, seconds=150)
        log = (b.dir / "engine.out").read_text("utf-8", "replace") + "".join(p.read_text("utf-8", "replace") for p in (b.dir / "data").rglob("*.log"))
        check(len(re.findall(r"resuming at byte [1-9]", log)) >= 4, "each one went on from where it stopped", f"{len(re.findall(r'resuming at byte [1-9]', log))} times")

        before = b.got()
        id = opened()
        under_way(id)
        check(b.ask("link.cancel", id=id).get("ok"), "a download can be cancelled")
        time.sleep(3)
        check(b.got() == before and not list((b.dir / "data/incoming").glob("*.part")), "nothing is left of it")

        check(a.ask("link.stop", id=link["id"]).get("ok"), "the link is stopped")
        id = opened()
        end = wait(60, lambda: (r := b.receive(id)).get("state") == "failed" and r)
        check(end and end.get("error"), "a stopped link says so and gives nothing", (end or {}).get("error", id)[:160])
        check(b.got() == before, "and no clip came")
    except Exception:
        check(False, "the test ran to its end", traceback.format_exc(limit=3))
    finally:
        for engine in (a, b):
            if engine:
                helpers = engine.helpers() if engine.process.poll() is None else []
                engine.stop()
                gone = wait(8, lambda: not any(running(p) for p in helpers))
                check(gone, f"no helper is left behind ({engine.dir.name})")
        if awake:
            awake.kill()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("package", type=pathlib.Path)
    parser.add_argument("out", type=pathlib.Path)
    parser.add_argument("--ffmpeg")
    args = parser.parse_args()
    package, out = args.package.resolve(), args.out.resolve()
    folder = package / ("bin/64bit" if WINDOWS else "bin")
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    run(folder, args.ffmpeg or str(folder / "ffmpeg"), out)
    print(f"{len(failures)} failures", flush=True)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
