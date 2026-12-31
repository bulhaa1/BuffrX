#!/usr/bin/env python3
"""Runs the Linux AppImage updater against a local release feed: isolated package copies, data roots and sockets.

    python3 tools/linux/update-test.py [runtime-linux/bin/buffrx-engine]

Prints PASS/FAIL for each case. The server part can be checked alone with --server-self-test.
The launch target is a fixture script at <package>/image/BuffrX-Test.AppImage; APPIMAGE/APPDIR point at it and
at the package, exactly as the AppImage runtime would. No process outside the temporary folder is touched.
"""
import argparse
import hashlib
import http.server
import json
import os
from pathlib import Path
import shlex
import shutil
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
APP_NAME = "BuffrX-Test.AppImage"
RELEASE_TAG = "v99.0.0"
ASSET_NAME = "BuffrX-99.0.0-linux-x86_64.AppImage"
WINDOWS_NAME = "BuffrX-Setup.exe"


class ReleaseHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        state = self.server.state
        route = self.path.split("?", 1)[0]
        with state["lock"]:
            state["requests"].append(route)
        if route == "/release":
            base = f"http://127.0.0.1:{self.server.server_port}"
            digest = state["digest"] or hashlib.sha256(state["asset"]).hexdigest()
            assets = [{"name": WINDOWS_NAME, "browser_download_url": base + "/windows", "digest": "sha256:abcd"}]
            if not state["windows_only"]:
                assets += [
                    {"name": ASSET_NAME, "browser_download_url": base + "/asset", "digest": "sha256:" + digest},
                    {"name": "BuffrX-99.0.0-linux-x86_64.tar.zst", "browser_download_url": base + "/tar"},
                ]
            body = json.dumps({"tag_name": RELEASE_TAG, "body": "## Test release\n- fixture", "assets": assets}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if route == "/asset":
            asset = state["asset"]
            self.send_response(200)
            self.send_header("Content-Length", str(len(asset)))
            self.end_headers()
            if state["cut"]:
                self.wfile.write(asset[:max(1, len(asset) // 3)])
                self.wfile.flush()
                self.close_connection = True
                try:
                    self.connection.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                return
            self.wfile.write(asset)
            return
        if route == "/windows":
            body = b"windows fixture"
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.send_error(404)

    def log_message(self, *_args):
        pass


def start_server(asset, digest=None, cut=False, windows_only=False):
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), ReleaseHandler)
    server.daemon_threads = True
    server.state = {"asset": asset, "digest": digest, "cut": cut, "windows_only": windows_only, "requests": [], "lock": threading.Lock()}
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    return server, f"http://127.0.0.1:{server.server_port}"


def server_requests(server):
    with server.state["lock"]:
        return list(server.state["requests"])


def stop_server(server):
    server.shutdown()
    server.server_close()


def self_test_server():
    asset = b"BuffrX update server self-test\n"
    server, base = start_server(asset)
    try:
        release = json.loads(urllib.request.urlopen(base + "/release", timeout=5).read())
        names = [item["name"] for item in release["assets"]]
        assert release["tag_name"] == RELEASE_TAG and ASSET_NAME in names, names
        assert urllib.request.urlopen(base + "/asset", timeout=5).read() == asset
    finally:
        stop_server(server)
    print("SERVER_SELF_TEST_OK")


class Client:
    def __init__(self, path):
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.socket.settimeout(20)
        self.socket.connect(str(path))
        self.next_id = 0

    def close(self):
        try:
            self.socket.close()
        except OSError:
            pass

    def ask(self, command, args=None, timeout=30):
        self.next_id += 1
        request_id = self.next_id
        request = json.dumps({"id": request_id, "cmd": command, "args": args or {}}).encode()
        self.socket.settimeout(timeout)
        self.socket.sendall(struct.pack("<I", len(request)) + request)
        while True:
            header = self._exact(4)
            size = struct.unpack("<I", header)[0]
            message = json.loads(self._exact(size))
            if message.get("id") == request_id:
                return message

    def _exact(self, count):
        data = b""
        while len(data) < count:
            part = self.socket.recv(count - len(data))
            if not part:
                raise OSError("engine closed the socket")
            data += part
        return data


def wait_for(seconds, ready, interval=0.1):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        value = ready()
        if value:
            return value
        time.sleep(interval)
    return None


def config_for(data_root, clips):
    gate = ROOT / "tools" / "gate" / "config.json"
    config = json.loads(gate.read_text("utf-8")) if gate.exists() else {"config_version": 15}
    config.update({
        "config_version": 15,
        "start_buffering": False,
        "launch_on_startup": False,
        "start_minimized": True,
        "notifications": False,
        "hide_notification_cards": True,
        "capture_mode": "window",
        "window_id": "",
        "window_name": "",
        "timeline_minutes": 0,
        "auto_game_capture": False,
        "desktop_enabled": False,
        "mic_enabled": False,
        "clips_dir": str(clips),
        "screenshots_dir": str(clips / "Screenshots"),
        "recordings_dir": str(clips / "Recordings"),
        "ui_scale_percent": 100,
    })
    return config


def shell_script(lines):
    return ("#!/bin/sh\n" + "\n".join(lines) + "\n").encode()


def setup_case(root, engine, runtime, kind):
    pkg = root / "pkg"
    (pkg / "bin").mkdir(parents=True)
    image_dir = pkg / "image"
    image_dir.mkdir()
    exe = pkg / "bin" / "buffrx-engine"
    shutil.copy2(engine, exe)
    os.chmod(exe, 0o755)
    (pkg / "package").write_text(kind + "\n", encoding="utf-8")
    image = image_dir / APP_NAME
    old_started = root / "old.started"
    image.write_bytes(shell_script([f"echo started >> {shlex.quote(str(old_started))}", "exit 0"]))
    os.chmod(image, 0o755)
    data, clips = root / "data", root / "clips"
    (clips / "Screenshots").mkdir(parents=True)
    (clips / "Recordings").mkdir(parents=True)
    data.mkdir()
    (data / "config.json").write_text(json.dumps(config_for(data, clips)), encoding="utf-8")
    return {
        "pkg": pkg,
        "exe": exe,
        "image_dir": image_dir,
        "image": image,
        "package": pkg / "package",
        "data": data,
        "clips": clips,
        "old_started": old_started,
        "socket": root / "engine.sock",
        "runtime": runtime,
    }


def start_engine(case, base, appimage=True, package_kind=None):
    env = {key: value for key, value in os.environ.items() if not key.startswith("BUFFRX_")}
    if package_kind is not None:
        case["package"].write_text(package_kind + "\n", encoding="utf-8")
    env.update({
        "BUFFRX_DATA_ROOT": str(case["data"]),
        "BUFFRX_PIPE": str(case["socket"]),
        "BUFFRX_RUNTIME_ROOT": str(case["runtime"]),
        "BUFFRX_UPDATE_FEED": base + "/release",
        "BUFFRX_NO_HOTKEYS": "1",
        "BUFFRX_NO_DIALOGS": "1",
        "LD_LIBRARY_PATH": str(case["runtime"] / "lib") + os.pathsep + env.get("LD_LIBRARY_PATH", ""),
    })
    if appimage:
        env["APPIMAGE"] = str(case["image"])
        env["APPDIR"] = str(case["pkg"])
    else:
        env.pop("APPIMAGE", None)
        env.pop("APPDIR", None)
    log = open(case["data"] / "engine.out", "wb")
    process = subprocess.Popen([str(case["exe"]), "--autostart"], env=env, cwd=case["pkg"] / "bin",
                               stdout=log, stderr=subprocess.STDOUT)
    case["log"] = log
    case["process"] = process
    return process


def connect_engine(case, timeout=30):
    def attempt():
        if case["process"].poll() is not None:
            raise RuntimeError(f"engine exited early with code {case['process'].returncode}")
        try:
            return Client(case["socket"])
        except OSError:
            return None
    client = wait_for(timeout, attempt, 0.2)
    if client is None:
        raise TimeoutError("engine socket did not open")
    return client


def wait_update(client, wanted, timeout=20):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        reply = client.ask("status.get")
        last = reply.get("data", {}).get("update", {})
        if last.get("state") == wanted:
            return last
        if wanted not in ("failed", "manual") and last.get("state") in ("failed", "manual"):
            return last
        time.sleep(0.1)
    raise AssertionError(f"update state did not become {wanted!r}: {last!r}")


def stop_engine(case):
    process = case.get("process")
    if process is not None and process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=15)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)
    log = case.get("log")
    if log is not None:
        log.close()
        case["log"] = None


def kill_recorded(pid_file):
    try:
        pid = int(Path(pid_file).read_text("utf-8").strip())
    except (OSError, ValueError):
        return
    if pid <= 1:
        return
    try:
        os.kill(pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    except OSError:
        return
    wait_for(3, lambda: not Path(f"/proc/{pid}").exists(), 0.05)


def hidden_leftovers(case):
    folder = case["image_dir"]
    return [path.name for path in folder.iterdir()
            if path.name.startswith(".") and (".buffrx-old" in path.name or ".buffrx-new" in path.name)]


def read_pending(case):
    path = case["data"] / "update" / "pending.json"
    return json.loads(path.read_text("utf-8")) if path.exists() else None


def run_good_update(root, engine, runtime):
    new_started = root / "new.started"
    asset = shell_script([
        f"echo $$ > {shlex.quote(str(new_started))}",
        "{ echo $$; echo '0 running'; } > " + shlex.quote(str(root / "data" / "engine.running")),
        "exec sleep 60",
    ])
    server, base = start_server(asset)
    case = setup_case(root, engine, runtime, "appimage")
    client = None
    try:
        process = start_engine(case, base)
        client = connect_engine(case)
        reply = client.ask("update.check", {"force": True})
        assert reply.get("ok"), reply
        ready = wait_update(client, "ready")
        assert ready["state"] == "ready" and ready["version"] == RELEASE_TAG, ready
        assert (case["data"] / "update" / "BuffrX-Setup.exe").is_file(), "the verified update was not kept"
        assert (case["data"] / "update" / "apply").exists(), "the apply marker was not written"
        accepted = client.ask("update.install")
        assert accepted.get("ok") and accepted["data"].get("accepted"), accepted
        client.close()
        client = None
        code = process.wait(timeout=20)
        assert code == 0, f"old engine exited {code}"
        started = wait_for(20, lambda: new_started.exists() and case["image"].read_bytes() == asset and
                           not (case["data"] / "update" / "pending.json").exists(), 0.1)
        assert started, "new image was not put in place and started"
        assert case["image"].name == APP_NAME and stat.S_IMODE(case["image"].stat().st_mode) == 0o755, "name or mode changed"
        assert not hidden_leftovers(case), hidden_leftovers(case)
        assert case["old_started"].exists() is False, "the old image was started instead of the new one"
        assert read_pending(case) is None and not (case["data"] / "update" / "apply").exists(), "pending state was left behind"
        assert "/windows" not in server_requests(server), "the Windows asset was requested"
    finally:
        if client is not None:
            client.close()
        stop_engine(case)
        kill_recorded(new_started)
        stop_server(server)


def run_wrong_hash(root, engine, runtime):
    asset = shell_script(["exit 0"])
    server, base = start_server(asset, digest="0" * 64)
    case = setup_case(root, engine, runtime, "appimage")
    client = None
    try:
        old = case["image"].read_bytes()
        start_engine(case, base)
        client = connect_engine(case)
        assert client.ask("update.check", {"force": True}).get("ok")
        state = wait_update(client, "failed", 330)  # three tries, two minutes apart
        assert state["state"] == "failed" and state.get("error"), state
        assert case["image"].read_bytes() == old, "the old image changed after a wrong hash"
        assert not (case["data"] / "update" / "pending.json").exists()
        assert not (case["data"] / "update" / "BuffrX-Setup.exe").exists()
        assert not (case["data"] / "update" / "BuffrX-Setup.exe.partial").exists()
        assert "/windows" not in server_requests(server)
    finally:
        if client is not None:
            client.close()
        stop_engine(case)
        stop_server(server)


def run_cut_download(root, engine, runtime):
    asset = shell_script(["sleep 2"])
    server, base = start_server(asset, cut=True)
    case = setup_case(root, engine, runtime, "appimage")
    client = None
    try:
        old = case["image"].read_bytes()
        start_engine(case, base)
        client = connect_engine(case)
        assert client.ask("update.check", {"force": True}).get("ok")
        state = wait_update(client, "failed", 330)  # three tries, two minutes apart
        assert state["state"] == "failed" and state.get("error"), state
        assert case["image"].read_bytes() == old, "the old image changed after a cut download"
        assert server_requests(server).count("/asset") >= 1, server_requests(server)
        assert not (case["data"] / "update" / "pending.json").exists()
        assert not (case["data"] / "update" / "BuffrX-Setup.exe").exists()
        assert not (case["data"] / "update" / "BuffrX-Setup.exe.partial").exists()
    finally:
        if client is not None:
            client.close()
        stop_engine(case)
        stop_server(server)


def run_readonly_folder(root, engine, runtime):
    asset = shell_script(["sleep 60"])
    server, base = start_server(asset)
    case = setup_case(root, engine, runtime, "appimage")
    client = None
    try:
        old = case["image"].read_bytes()
        os.chmod(case["image_dir"], 0o555)
        start_engine(case, base)
        client = connect_engine(case)
        assert client.ask("update.check", {"force": True}).get("ok")
        state = wait_update(client, "manual")
        assert state["state"] == "manual" and "cannot be written" in state.get("error", ""), state
        assert case["image"].read_bytes() == old and stat.S_IMODE(case["image"].stat().st_mode) == 0o755
        assert "/asset" not in server_requests(server), server_requests(server)
        assert "/windows" not in server_requests(server), server_requests(server)
        assert not (case["data"] / "update" / "pending.json").exists()
    finally:
        if os.path.exists(case["image_dir"]):
            os.chmod(case["image_dir"], 0o755)
        if client is not None:
            client.close()
        stop_engine(case)
        stop_server(server)


def run_new_image_dies_later(root, engine, runtime):
    # It says that it runs, and is gone a second after.
    marker = shlex.quote(str(root / "data" / "engine.running"))
    run_bad_new_image(root, engine, runtime, ["{ echo $$; echo '0 running'; } > " + marker, "sleep 1"])


def run_bad_new_image(root, engine, runtime, first=()):
    bad_started = root / "bad.started"
    asset = shell_script([f"echo started > {shlex.quote(str(bad_started))}", *first, "exit 1"])
    server, base = start_server(asset)
    case = setup_case(root, engine, runtime, "appimage")
    client = None
    try:
        old = case["image"].read_bytes()
        process = start_engine(case, base)
        client = connect_engine(case)
        assert client.ask("update.check", {"force": True}).get("ok")
        wait_update(client, "ready")
        accepted = client.ask("update.install")
        assert accepted.get("ok") and accepted["data"].get("accepted"), accepted
        client.close()
        client = None
        code = process.wait(timeout=20)
        assert code == 0, f"old engine exited {code}"
        assert wait_for(20, lambda: case["old_started"].exists(), 0.1), "the old image was not started again"
        assert bad_started.exists(), "the bad new image was never started"
        assert case["image"].read_bytes() == old, "the old image was not put back"
        assert wait_for(5, lambda: case["old_started"].exists(), 0.1)
        assert stat.S_IMODE(case["image"].stat().st_mode) == 0o755
        pending = read_pending(case)
        assert pending is not None and "did not start" in pending.get("error", ""), pending
        assert pending.get("install_attempts") == 1, pending
        assert not (case["data"] / "update" / "apply").exists(), "the apply marker was not dropped"
        assert not hidden_leftovers(case), hidden_leftovers(case)
        time.sleep(0.5)
        assert len(case["old_started"].read_text("utf-8").splitlines()) == 1, "the old image was restarted in a loop"
    finally:
        if client is not None:
            client.close()
        stop_engine(case)
        stop_server(server)


def run_symlink_update(root, engine, runtime):
    new_started = root / "new.started"
    asset = shell_script([
        f"echo $$ > {shlex.quote(str(new_started))}",
        "{ echo $$; echo '0 running'; } > " + shlex.quote(str(root / "data" / "engine.running")),
        "exec sleep 60",
    ])
    server, base = start_server(asset)
    case = setup_case(root, engine, runtime, "appimage")
    client = None
    try:
        real = case["image"]
        alias = case["image_dir"] / "buffrx"
        alias.symlink_to(real.name)
        case["image"] = alias  # APPIMAGE handed over through a symlink
        process = start_engine(case, base)
        client = connect_engine(case)
        assert client.ask("update.check", {"force": True}).get("ok")
        ready = wait_update(client, "ready")
        assert ready["state"] == "ready", ready
        accepted = client.ask("update.install")
        assert accepted.get("ok") and accepted["data"].get("accepted"), accepted
        client.close()
        client = None
        assert process.wait(timeout=20) == 0, "old engine exited badly"
        started = wait_for(20, lambda: new_started.exists() and real.read_bytes() == asset and
                           not (case["data"] / "update" / "pending.json").exists(), 0.1)
        assert started, "the AppImage behind the symlink was not updated and started"
        assert alias.is_symlink() and os.readlink(alias) == real.name, "the symlink was replaced"
        assert stat.S_IMODE(real.stat().st_mode) == 0o755, "mode changed"
        assert not hidden_leftovers(case), hidden_leftovers(case)
    finally:
        if client is not None:
            client.close()
        stop_engine(case)
        kill_recorded(new_started)
        stop_server(server)


def run_two_engines_update(root, engine, runtime):
    asset = shell_script(["sleep 2", "exit 1"])
    server, base = start_server(asset)
    case = setup_case(root, engine, runtime, "appimage")
    client = None
    dummy = None
    try:
        old = case["image"].read_bytes()
        process = start_engine(case, base)
        client = connect_engine(case)
        assert client.ask("update.check", {"force": True}).get("ok")
        wait_update(client, "ready")
        # Another engine is running: its marker must not make the failed new image look started.
        marker = case["data"] / "engine.running"
        dummy_code = ("import os, sys, time\n"
                      "path = sys.argv[1]\n"
                      "pid = os.getpid()\n"
                      "while True:\n"
                      "    open(path, 'w').write(str(pid) + '\\n0 running\\n')\n"
                      "    time.sleep(0.02)\n")
        env = {k: v for k, v in os.environ.items() if not k.startswith("BUFFRX_UPDATE_TOKEN")}
        dummy = subprocess.Popen([sys.executable, "-c", dummy_code, str(marker)], env=env)
        accepted = client.ask("update.install")
        assert accepted.get("ok") and accepted["data"].get("accepted"), accepted
        client.close()
        client = None
        assert process.wait(timeout=20) == 0, "old engine exited badly"
        assert wait_for(20, lambda: case["old_started"].exists(), 0.1), "old image was not restored and started"
        assert case["image"].read_bytes() == old, "failed new image stayed in place"
        pending = read_pending(case)
        assert pending is not None and "did not start" in pending.get("error", ""), pending
        assert not hidden_leftovers(case), hidden_leftovers(case)
    finally:
        if dummy is not None:
            dummy.terminate()
            try:
                dummy.wait(timeout=5)
            except subprocess.TimeoutExpired:
                dummy.kill()
                dummy.wait(timeout=5)
        if client is not None:
            client.close()
        stop_engine(case)
        stop_server(server)


def run_archive_notify(root, engine, runtime):
    asset = shell_script(["sleep 60"])
    server, base = start_server(asset)
    case = setup_case(root, engine, runtime, "archive")
    client = None
    try:
        old = case["image"].read_bytes()
        start_engine(case, base, appimage=False, package_kind="archive")
        client = connect_engine(case)
        reply = client.ask("update.check", {"force": True})
        assert reply.get("ok") and reply["data"].get("latest") == RELEASE_TAG, reply
        state = wait_update(client, "manual")
        assert state["state"] == "manual" and state["version"] == RELEASE_TAG, state
        requests = server_requests(server)
        assert "/release" in requests, requests
        assert "/asset" not in requests and "/windows" not in requests, requests
        assert case["image"].read_bytes() == old
        assert not (case["data"] / "update" / "pending.json").exists()
        assert not (case["data"] / "update" / "BuffrX-Setup.exe").exists()
        refused = client.ask("update.install")
        assert not refused.get("ok") and "updated by the system" in refused.get("error", ""), refused
    finally:
        if client is not None:
            client.close()
        stop_engine(case)
        stop_server(server)


def run_windows_only(root, engine, runtime):
    server, base = start_server(shell_script(["sleep 60"]), windows_only=True)
    case = setup_case(root, engine, runtime, "appimage")
    client = None
    try:
        start_engine(case, base)
        client = connect_engine(case)
        reply = client.ask("update.check", {"force": True})
        assert reply.get("ok") and reply["data"].get("found") and reply["data"].get("latest") != RELEASE_TAG, reply
        assert not reply["data"].get("error") and reply["data"]["install"].get("state") in ("", "idle", None), reply
        assert set(server_requests(server)) == {"/release"}, server_requests(server)
    finally:
        if client is not None:
            client.close()
        stop_engine(case)
        stop_server(server)


CASES = [
    ("good update", run_good_update),
    ("update through symlink", run_symlink_update),
    ("wrong hash", run_wrong_hash),
    ("cut download", run_cut_download),
    ("read-only folder", run_readonly_folder),
    ("new image does not start", run_bad_new_image),
    ("new image dies a second after it started", run_new_image_dies_later),
    ("second engine during update", run_two_engines_update),
    ("archive install only notifies", run_archive_notify),
    ("release for Windows alone", run_windows_only),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("engine", nargs="?", type=Path)
    parser.add_argument("--runtime", type=Path)
    parser.add_argument("--server-self-test", action="store_true")
    parser.add_argument("--keep", action="store_true", help="keep each temporary folder for inspection")
    args = parser.parse_args()
    if args.server_self_test:
        self_test_server()
        return 0
    engine = args.engine or ROOT / "runtime-linux" / "bin" / "buffrx-engine"
    engine = engine.resolve()
    if not engine.is_file():
        parser.error(f"engine not found at {engine}; pass runtime-linux/bin/buffrx-engine")
    runtime = (args.runtime or engine.parent.parent).resolve()
    if not (runtime / "lib").is_dir():
        parser.error(f"runtime folder not found at {runtime}; pass --runtime")

    failed = 0
    for name, run in CASES:
        temporary = Path(tempfile.mkdtemp(prefix="buffrx-update-test-", dir=tempfile.gettempdir()))
        print(f"CASE  {name}", flush=True)
        try:
            run(temporary, engine, runtime)
            print(f"PASS  {name}", flush=True)
        except Exception as error:
            failed += 1
            print(f"FAIL  {name}: {error}", flush=True)
            if os.environ.get("BUFFRX_UPDATE_TEST_VERBOSE"):
                traceback.print_exc()
            log = temporary / "data" / "engine.out"
            if log.exists():
                lines = log.read_text("utf-8", "replace").splitlines()[-30:]
                print("      engine.out tail: " + " | ".join(lines[-8:]), flush=True)
        finally:
            if not args.keep:
                shutil.rmtree(temporary, ignore_errors=True)
            else:
                print(f"      kept {temporary}", flush=True)
    print(f"{len(CASES) - failed} passed, {failed} failed", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
