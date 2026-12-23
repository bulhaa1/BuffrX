"""End-to-end upgrade test with real Inno Setup installers on an isolated machine copy.

Every installer compiled here uses a separate AppId and a /DIR inside this test's temporary folder.
Processes are stopped only when their executable path is inside that folder.
"""

import argparse
import ctypes
from ctypes import wintypes
import hashlib
import http.server
import json
import os
from pathlib import Path
import queue
import shutil
import socket
import stat
import struct
import subprocess
import tempfile
import threading
import time
import uuid
import winreg

ROOT = Path(__file__).resolve().parent.parent
REAL_APPID = "{5F0E1C8A-3B7D-4C21-9E4A-7D2B6C1F8A93}"
TEST_APPID = "{9C2D7E10-4B58-4E6A-8F31-AA52C7D90E44}"
REAL_APPID_GUID = "5F0E1C8A-3B7D-4C21-9E4A-7D2B6C1F8A93"
TEST_APPID_GUID = "9C2D7E10-4B58-4E6A-8F31-AA52C7D90E44"
ISCC = ROOT / "work" / "toolchain" / "innosetup-6.7.4" / "ISCC.exe"
WEBVIEW2 = ROOT / "work" / "toolchain" / "files" / "MicrosoftEdgeWebView2Setup.exe"
HOTKEY_KEYS = [
    "hotkey_save", "hotkey_quick", "hotkey_screenshot", "hotkey_record",
    "hotkey_toggle_ui", "hotkey_view_clip", "hotkey_marker",
    "hotkey_save_pad", "hotkey_quick_pad", "hotkey_screenshot_pad",
    "hotkey_record_pad", "hotkey_toggle_ui_pad", "hotkey_view_clip_pad",
    "hotkey_marker_pad",
]
CASES = ["fresh", "keep", "upgrade", "badhash", "cutoff", "failinstall", "busy", "uninstall", "spaces", "readonly", "downgrade"]
HARD_END = None

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
kernel32.OpenProcess.restype = wintypes.HANDLE
kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
kernel32.TerminateProcess.argtypes = [wintypes.HANDLE, wintypes.UINT]
kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
kernel32.QueryFullProcessImageNameW.argtypes = [
    wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD)
]
kernel32.CreateFileW.restype = wintypes.HANDLE
kernel32.CreateFileW.argtypes = [
    wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
    wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
]

TH32CS_SNAPPROCESS = 0x00000002
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
PROCESS_TERMINATE = 0x0001
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
GENERIC_READ = 0x80000000
FILE_SHARE_READ = 0x00000001
OPEN_EXISTING = 3
FILE_ATTRIBUTE_NORMAL = 0x80


class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [
        ("dwSize", wintypes.DWORD),
        ("cntUsage", wintypes.DWORD),
        ("th32ProcessID", wintypes.DWORD),
        ("th32DefaultHeapID", ctypes.c_void_p),
        ("th32ModuleID", wintypes.DWORD),
        ("cntThreads", wintypes.DWORD),
        ("th32ParentProcessID", wintypes.DWORD),
        ("pcPriClassBase", ctypes.c_long),
        ("dwFlags", wintypes.DWORD),
        ("szExeFile", wintypes.WCHAR * 260),
    ]


def remaining_budget():
    if HARD_END is None:
        return 360.0
    return max(0.0, HARD_END - time.monotonic())


def bounded_timeout(timeout):
    left = remaining_budget()
    if left <= 1.0:
        raise TimeoutError("global time budget exhausted")
    return min(timeout, left)


def process_path(pid):
    handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not handle:
        return None
    try:
        buffer = ctypes.create_unicode_buffer(32768)
        size = wintypes.DWORD(len(buffer))
        if kernel32.QueryFullProcessImageNameW(handle, 0, buffer, ctypes.byref(size)):
            return buffer.value
        return None
    finally:
        kernel32.CloseHandle(handle)


def list_processes():
    snapshot = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    if snapshot == INVALID_HANDLE_VALUE or not snapshot:
        return []
    result = []
    try:
        entry = PROCESSENTRY32W()
        entry.dwSize = ctypes.sizeof(entry)
        if not kernel32.Process32FirstW(snapshot, ctypes.byref(entry)):
            return []
        while True:
            path = process_path(entry.th32ProcessID)
            if path:
                result.append((int(entry.th32ProcessID), path))
            if not kernel32.Process32NextW(snapshot, ctypes.byref(entry)):
                break
    finally:
        kernel32.CloseHandle(snapshot)
    return result


def is_inside(path, root):
    try:
        value = os.path.normcase(os.path.abspath(str(path)))
        base = os.path.normcase(os.path.abspath(str(root)))
        return os.path.commonpath([value, base]) == base
    except (ValueError, OSError):
        return False


def test_processes(root):
    return [(pid, path) for pid, path in list_processes() if is_inside(path, root)]


def stop_test_processes(root, timeout=6.0):
    deadline = time.monotonic() + timeout
    while True:
        pending = [(pid, path) for pid, path in test_processes(root) if pid != os.getpid()]
        if not pending:
            return []
        if time.monotonic() >= deadline:
            return [path for _, path in pending]
        for pid, path in pending:
            handle = kernel32.OpenProcess(PROCESS_TERMINATE, False, pid)
            if handle:
                try:
                    kernel32.TerminateProcess(handle, 1)
                    kernel32.WaitForSingleObject(handle, 2000)
                finally:
                    kernel32.CloseHandle(handle)
        time.sleep(0.15)


def owner_engine_pids(temp_root):
    found = set()
    # Other test runs use the shared system temp; the owner's real engine is never there.
    system_temp = os.path.normcase(os.path.abspath(tempfile.gettempdir()))
    for pid, path in list_processes():
        if (os.path.basename(path).lower() == "buffrx-engine.exe"
                and not is_inside(path, temp_root) and not is_inside(path, system_temp)):
            found.add(pid)
    return found


def app_engine_pids(app):
    found = set()
    for pid, path in list_processes():
        if os.path.basename(path).lower() == "buffrx-engine.exe" and is_inside(path, app):
            found.add(pid)
    return found


def ask(pipe, command, args=None, timeout=12):
    request = json.dumps({"id": 1, "cmd": command, "args": args or {}}).encode()
    box = queue.Queue()

    def worker():
        try:
            open_deadline = time.monotonic() + 5.0
            stream = None
            while True:
                try:
                    stream = open("\\\\.\\pipe\\" + pipe, "r+b", buffering=0)
                    break
                except OSError:
                    if time.monotonic() >= open_deadline:
                        raise
                    time.sleep(0.05)
            with stream:
                stream.write(struct.pack("<I", len(request)) + request)
                while True:
                    header = stream.read(4)
                    if len(header) != 4:
                        raise RuntimeError("engine closed the pipe")
                    size = struct.unpack("<I", header)[0]
                    body = bytearray()
                    while len(body) < size:
                        part = stream.read(size - len(body))
                        if not part:
                            raise RuntimeError("engine closed the pipe")
                        body.extend(part)
                    reply = json.loads(body)
                    if reply.get("id") == 1:
                        box.put(("ok", reply))
                        return
        except Exception as error:
            box.put(("error", error))

    thread = threading.Thread(target=worker, daemon=True)
    thread.start()
    try:
        kind, value = box.get(timeout=bounded_timeout(timeout))
    except queue.Empty:
        raise TimeoutError(f"pipe command {command} timed out after {timeout}s")
    if kind == "error":
        raise OSError(str(value))
    return value


def wait_for_hello(pipe, expected_version=None, timeout=30):
    deadline = time.monotonic() + timeout
    last = None
    last_error = None
    while time.monotonic() < deadline and time.monotonic() < HARD_END:
        try:
            reply = ask(pipe, "hello", timeout=min(2.0, max(0.2, deadline - time.monotonic())))
            if reply.get("ok"):
                last = reply.get("data", {})
                version = last.get("engine")
                if expected_version is None or version == expected_version:
                    return reply
            else:
                last_error = reply
        except Exception as error:
            last_error = str(error)
        time.sleep(0.15)
    raise AssertionError(
        f"pipe {pipe} did not answer hello for version {expected_version!r} within {timeout}s; "
        f"last={last!r}; last_error={last_error!r}"
    )


def wait_update_state(pipe, wanted, timeout=30, fail_states=("failed", "manual")):
    deadline = time.monotonic() + timeout
    last_state = None
    last_update = None
    while time.monotonic() < deadline and time.monotonic() < HARD_END:
        try:
            reply = ask(pipe, "status.get", timeout=min(3.0, max(0.2, deadline - time.monotonic())))
            if reply.get("ok"):
                last_update = reply["data"]["update"]
                last_state = last_update.get("state")
                if last_state == wanted:
                    return last_update
                if wanted not in fail_states and last_state in fail_states:
                    raise AssertionError(f"update state became {last_state}: {last_update}")
        except AssertionError:
            raise
        except Exception as error:
            last_state = f"error:{error}"
        time.sleep(0.15)
    raise AssertionError(
        f"update state never became {wanted!r} within {timeout}s; last_state={last_state!r}; "
        f"last_update={last_update!r}"
    )


def wait_restart(app, pipe, old_pids, expected_version, timeout):
    deadline = time.monotonic() + timeout
    last_hello = None
    last_error = None
    current = set()
    while time.monotonic() < deadline and time.monotonic() < HARD_END:
        current = app_engine_pids(app)
        old_left = set(old_pids) & current
        try:
            reply = ask(pipe, "hello", timeout=min(2.0, max(0.2, deadline - time.monotonic())))
            if reply.get("ok"):
                version = reply["data"].get("engine")
                last_hello = version
                if (not old_left and current - set(old_pids) and
                        (expected_version is None or version == expected_version)):
                    return reply, current
        except Exception as error:
            last_error = str(error)
        time.sleep(0.2)
    raise AssertionError(
        f"engine did not restart as {expected_version!r} within {timeout}s; last_hello={last_hello!r}; "
        f"old_pids={sorted(old_pids)}; current_pids={sorted(current)}; last_error={last_error!r}"
    )


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def files_identical(left, right):
    left = Path(left)
    right = Path(right)
    if not left.is_file() or not right.is_file():
        return False
    if left.stat().st_size != right.stat().st_size:
        return False
    with open(left, "rb") as a, open(right, "rb") as b:
        while True:
            chunk_a = a.read(1024 * 1024)
            chunk_b = b.read(1024 * 1024)
            if chunk_a != chunk_b:
                return False
            if not chunk_a:
                return True


def product_files(package):
    result = []
    for path in package.rglob("*"):
        if path.is_file():
            rel = path.relative_to(package).as_posix()
            if rel in ("manifest.json", "SHA256SUMS.txt"):
                continue
            result.append(Path(rel))
    return sorted(result)


def verify_package_in_app(package, app):
    missing = []
    different = []
    files = product_files(package)
    for rel in files:
        target = app / rel
        if not target.is_file():
            missing.append(rel.as_posix())
        elif not files_identical(package / rel, target):
            different.append(rel.as_posix())
    return files, missing, different


def tail_text(path, limit=1800):
    try:
        text = Path(path).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""
    return text[-limit:].replace("\r", "")


def write_config(data_root, clips_dir):
    config = {
        "start_buffering": False,
        "launch_on_startup": False,
        "notifications": False,
        "desktop_enabled": False,
        "mic_enabled": False,
        "auto_game_capture": False,
        "clips_dir": str(clips_dir),
        "screenshots_dir": str(data_root / "screenshots"),
        "recordings_dir": str(data_root / "recordings"),
    }
    for key in HOTKEY_KEYS:
        config[key] = ""
    (data_root / "config.json").write_text(json.dumps(config, indent=2), encoding="utf-8")


def fresh_data_root(base, name):
    data_root = base / ("data-" + name)
    if data_root.exists():
        shutil.rmtree(data_root)
    clips = data_root / "clips"
    clips.mkdir(parents=True)
    write_config(data_root, clips)
    return data_root, clips


def engine_env(data_root, pipe, feed_url):
    env = os.environ.copy()
    env.pop("BUFFRX_RUNTIME_ROOT", None)
    env["BUFFRX_DATA_ROOT"] = str(data_root)
    env["BUFFRX_PIPE"] = pipe
    env["BUFFRX_UPDATE_FEED"] = feed_url
    env["BUFFRX_NO_HOTKEYS"] = "1"
    return env


def start_installed_app(app, data_root, pipe, feed_url, expected_version, timeout=30):
    env = engine_env(data_root, pipe, feed_url)
    process = subprocess.Popen(
        [str(app / "BuffrX.exe")], cwd=str(app), env=env,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        creationflags=subprocess.CREATE_NO_WINDOW,
    )
    try:
        code = process.wait(timeout=bounded_timeout(min(timeout, 15)))
    except subprocess.TimeoutExpired:
        process.kill()
        raise AssertionError("installed launcher did not return after starting the engine")
    if code != 0:
        raise AssertionError(f"installed launcher exited with {code}")
    return wait_for_hello(pipe, expected_version, timeout=timeout)


def run_checked(args, timeout, **kwargs):
    return subprocess.run(args, timeout=bounded_timeout(timeout), **kwargs)


def make_iss_copy(temp_base):
    original = (ROOT / "tools" / "buffrx.iss").read_text(encoding="utf-8")
    tools_dir = temp_base / "iss-mirror" / "tools"
    tools_dir.mkdir(parents=True, exist_ok=True)
    shutil.copytree(ROOT / "tools" / "installer-art", tools_dir / "installer-art")
    icon_target = temp_base / "iss-mirror" / "src-tauri" / "icons" / "icon.ico"
    icon_target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(ROOT / "src-tauri" / "icons" / "icon.ico", icon_target)

    lines = original.splitlines()
    output = []
    skip_section = False
    replaced_appid = replaced_appname = replaced_compression = False
    for line in lines:
        stripped = line.strip()
        if stripped.startswith("[") and stripped.endswith("]"):
            if stripped.lower() in ("[tasks]", "[icons]"):
                skip_section = True
                continue
            skip_section = False
        if skip_section:
            continue
        if stripped == '#define AppName "BuffrX"':
            output.append('#define AppName "BuffrX upgrade test"')
            replaced_appname = True
            continue
        if "AppId={{" + REAL_APPID_GUID + "}" in line:
            output.append(line.replace("AppId={{" + REAL_APPID_GUID + "}",
                                       "AppId={{" + TEST_APPID_GUID + "}"))
            replaced_appid = True
            continue
        if stripped == "Compression=lzma2/ultra64":
            output.append(line.replace("Compression=lzma2/ultra64", "Compression=lzma2/fast"))
            replaced_compression = True
            continue
        output.append(line)

    text = "\n".join(output) + "\n"
    assert replaced_appid, "real AppId line was not found in buffrx.iss"
    assert replaced_appname, "AppName define was not found in buffrx.iss"
    assert replaced_compression, "Compression line was not found in buffrx.iss"
    assert REAL_APPID_GUID not in text, "real AppId still occurs after replacement"
    assert "[icons]" not in text.lower(), "[Icons] section still present after removal"
    assert "[tasks]" not in text.lower(), "[Tasks] section still present after removal"
    assert TEST_APPID_GUID in text and "AppId={{" + TEST_APPID_GUID + "}" in text
    assert '#define AppName "BuffrX upgrade test"' in text
    assert "Compression=lzma2/fast" in text
    assert "OutputBaseFilename=BuffrX-Setup" in text
    assert "[Files]" in text and "[Run]" in text and "[Code]" in text
    assert "CloseApplications=yes" in text
    script = tools_dir / "buffrx-upgrade-test.iss"
    script.write_text(text, encoding="utf-8", newline="\n")
    return script


def compile_installer(script, source_folder, version, out_dir):
    out_dir.mkdir(parents=True, exist_ok=True)
    output = out_dir / "BuffrX-Setup.exe"
    if output.exists():
        output.unlink()
    args = [
        str(ISCC),
        f"/DAppVersion={version}",
        f"/DSrc={source_folder}",
        f"/DWebView2={WEBVIEW2}",
        f"/O{out_dir}",
        str(script),
    ]
    result = run_checked(args, 150, cwd=str(script.parent), capture_output=True,
                         text=True, errors="replace")
    if result.returncode != 0 or not output.is_file():
        detail = (result.stdout + "\n" + result.stderr).strip()[-2500:]
        raise RuntimeError(f"ISCC failed for {source_folder} ({result.returncode}): {detail}")
    return output


def find_clang():
    paths_file = ROOT / "work" / "paths.json"
    if paths_file.is_file():
        try:
            paths = json.loads(paths_file.read_text(encoding="utf-8"))
            candidate = paths.get("clang")
            if candidate and Path(candidate).is_file():
                return candidate
        except (OSError, ValueError):
            pass
    for candidate in (ROOT / "work" / "toolchain").glob("llvm/*/bin/x86_64-w64-mingw32-clang.exe"):
        return str(candidate)
    raise RuntimeError("clang not found under work/toolchain")


def compile_fake_setup(temp_base):
    source = temp_base / "fake-setup.c"
    source.write_text("#include <stdlib.h>\nint main(void) { return 7; }\n", encoding="utf-8")
    output = temp_base / "fake-setup.exe"
    result = run_checked([find_clang(), "-static", str(source), "-o", str(output)], 60,
                         capture_output=True, text=True, errors="replace")
    if result.returncode != 0 or not output.is_file():
        raise RuntimeError(f"fake setup compile failed: {(result.stdout + result.stderr)[-1000:]}")
    check = run_checked([str(output)], 10)
    if check.returncode != 7:
        raise RuntimeError(f"fake setup exited {check.returncode}, not 7")
    return output


class FeedState:
    def __init__(self):
        self.lock = threading.Lock()
        self.tag = "0.0.0"
        self.digest = ""
        self.data = b""
        self.cutoff_remaining = 0
        self.asset_requests = 0

    def set_feed(self, tag, digest, data, cutoff_remaining=0):
        with self.lock:
            self.tag = tag
            self.digest = digest
            self.data = data
            self.cutoff_remaining = cutoff_remaining
            self.asset_requests = 0

    def requests(self):
        with self.lock:
            return self.asset_requests


class FeedServer(http.server.ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class FeedHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        state = self.server.feed_state
        if self.path.startswith("/release"):
            with state.lock:
                tag = state.tag
                digest = state.digest
            url = f"http://127.0.0.1:{self.server.server_port}/asset"
            body = json.dumps({
                "tag_name": tag,
                "body": "upgrade test",
                "assets": [{
                    "name": "BuffrX-Setup.exe",
                    "browser_download_url": url,
                    "digest": digest,
                }],
            }).encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path.startswith("/asset"):
            with state.lock:
                state.asset_requests += 1
                data = state.data
                cutoff = state.cutoff_remaining > 0
                if cutoff:
                    state.cutoff_remaining -= 1
            self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            if cutoff:
                self.wfile.write(data[:max(1, len(data) // 2)])
                self.wfile.flush()
                self.close_connection = True
                try:
                    self.connection.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                return
            self.wfile.write(data)
            return
        self.send_response(404)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *_args):
        pass


def reg_tree(hive, path):
    try:
        key = winreg.OpenKey(hive, path, 0, winreg.KEY_READ)
    except FileNotFoundError:
        return None
    try:
        values = {}
        index = 0
        while True:
            try:
                name, value, kind = winreg.EnumValue(key, index)
            except OSError:
                break
            values[name] = (kind, value)
            index += 1
        subkeys = {}
        index = 0
        while True:
            try:
                name = winreg.EnumKey(key, index)
            except OSError:
                break
            subkeys[name] = reg_tree(hive, path + "\\" + name)
            index += 1
        return {"values": values, "subkeys": subkeys}
    finally:
        winreg.CloseKey(key)


def reg_value(hive, path, name):
    try:
        key = winreg.OpenKey(hive, path, 0, winreg.KEY_READ)
    except FileNotFoundError:
        return None
    try:
        try:
            value, kind = winreg.QueryValueEx(key, name)
        except FileNotFoundError:
            return None
        return (kind, value)
    finally:
        winreg.CloseKey(key)


def uninstall_key_for_guid(guid):
    base = r"Software\Microsoft\Windows\CurrentVersion\Uninstall"
    try:
        key = winreg.OpenKey(winreg.HKEY_CURRENT_USER, base, 0, winreg.KEY_READ)
    except FileNotFoundError:
        return {}
    result = {}
    try:
        index = 0
        while True:
            try:
                name = winreg.EnumKey(key, index)
            except OSError:
                break
            index += 1
            if guid.lower() in name.lower():
                result[name] = reg_tree(winreg.HKEY_CURRENT_USER, base + "\\" + name)
    finally:
        winreg.CloseKey(key)
    return result


def snapshot_safety():
    return {
        "real_uninstall": uninstall_key_for_guid(REAL_APPID_GUID),
        "run_value": reg_value(winreg.HKEY_CURRENT_USER,
                               r"Software\Microsoft\Windows\CurrentVersion\Run", "BuffrX"),
        "classes": reg_tree(winreg.HKEY_CURRENT_USER, r"Software\Classes\buffrx"),
    }


def kill_handle(handle):
    if handle and handle != INVALID_HANDLE_VALUE:
        kernel32.CloseHandle(handle)


def lock_file_no_write_delete(path):
    handle = kernel32.CreateFileW(str(path), GENERIC_READ, FILE_SHARE_READ, None,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, None)
    if handle == INVALID_HANDLE_VALUE or not handle:
        raise OSError(f"could not open lock handle for {path}: winerror {ctypes.get_last_error()}")
    return handle


def main():
    global HARD_END
    started = time.monotonic()
    HARD_END = started + 320.0

    parser = argparse.ArgumentParser()
    parser.add_argument("--from", dest="from_dir", type=Path, default=ROOT / "dist" / "BuffrX-0.6.1")
    parser.add_argument("--to", dest="to_dir", type=Path, required=True)
    parser.add_argument("--from-version")
    parser.add_argument("--to-version")
    parser.add_argument("--only", default="")
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()

    from_dir = args.from_dir.resolve()
    to_dir = args.to_dir.resolve()
    from_version = args.from_version or from_dir.name.replace("BuffrX-", "", 1)
    to_version = args.to_version or to_dir.name.replace("BuffrX-", "", 1)
    only = [item.strip() for item in args.only.split(",") if item.strip()]
    selected = set(only) if only else set(CASES)
    for name in selected:
        if name not in CASES:
            raise SystemExit(f"unknown case {name!r}; cases are {', '.join(CASES)}")

    for folder, label in ((from_dir, "from"), (to_dir, "to")):
        if not (folder / "BuffrX.exe").is_file() or not (folder / "bin" / "64bit" / "buffrx-engine.exe").is_file():
            raise SystemExit(f"packaged {label} folder is incomplete: {folder}")
    for tool in (ISCC, WEBVIEW2):
        if not tool.is_file():
            raise SystemExit(f"missing build tool: {tool}")

    temp_root = Path(tempfile.mkdtemp(prefix="buffrx-upgrade-test-"))
    results = {}
    safety_failures = []
    uninstalled = False
    server = None
    initial_safety = snapshot_safety()
    initial_owner = owner_engine_pids(temp_root)
    if uninstall_key_for_guid(TEST_APPID_GUID):
        print("FAIL safety: test AppId registry key already exists before the run")
        shutil.rmtree(temp_root, ignore_errors=True)
        return 1

    try:
        app = temp_root / "app"
        app.mkdir()
        main_data, main_clips = fresh_data_root(temp_root, "main")
        feed_state = FeedState()
        server = FeedServer(("127.0.0.1", 0), FeedHandler)
        server.feed_state = feed_state
        feed_thread = threading.Thread(target=server.serve_forever, daemon=True)
        feed_thread.start()
        feed_url = f"http://127.0.0.1:{server.server_port}/release"

        script = make_iss_copy(temp_root)

        needs_from_installer = bool(selected & {"fresh", "keep", "upgrade", "busy"})
        needs_to_installer = bool(selected & ({"keep", "upgrade"} | set(CASES[3:])))
        setup_from = compile_installer(script, from_dir, from_version, temp_root / "out-from") if needs_from_installer else None
        setup_to = compile_installer(script, to_dir, to_version, temp_root / "out-to") if needs_to_installer else None
        installer_from_bytes = setup_from.read_bytes() if setup_from else None
        installer_to_bytes = setup_to.read_bytes() if setup_to else None

        kept_files = {}
        installed_from = False

        def record_kept():
            kept = {
                "clips": main_clips / "sample-clip.mp4",
                "program_clips": app / "Clips" / "mine.mp4",
                "unknown": app / "unknown-extra.dat",
            }
            (app / "Clips").mkdir(parents=True, exist_ok=True)
            kept["clips"].write_bytes(b"test clip in data root clips folder\n")
            kept["program_clips"].write_bytes(b"test clip in program folder\n")
            kept["unknown"].write_bytes(b"unknown extra file in program folder\n")
            for key, path in kept.items():
                kept_files[key] = sha256_file(path)

        def case_fresh():
            result = run_checked(
                [str(setup_from), "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", f"/DIR={app}"],
                150, capture_output=True, text=True, errors="replace",
            )
            if result.returncode != 0:
                raise AssertionError(f"installer exit {result.returncode}")
            if not (app / "BuffrX.exe").is_file():
                raise AssertionError("BuffrX.exe missing after install")
            if not (app / "bin" / "64bit" / "buffrx-engine.exe").is_file():
                raise AssertionError("buffrx-engine.exe missing after install")
            time.sleep(0.8)
            running = test_processes(temp_root)
            if running:
                raise AssertionError(f"installer started processes: {[(pid, path) for pid, path in running]}")
            return f"exit 0, launcher and engine present, no process started under temp root"

        def case_keep():
            if not kept_files:
                record_kept()
            return (f"3 files recorded: clips={kept_files['clips'][:12]} "
                    f"program_clips={kept_files['program_clips'][:12]} unknown={kept_files['unknown'][:12]}")

        def case_upgrade():
            feed_state.set_feed(to_version, "sha256:" + hashlib.sha256(installer_to_bytes).hexdigest(),
                                installer_to_bytes)
            pipe = "buffrx-upgrade-test-" + uuid.uuid4().hex
            start_installed_app(app, main_data, pipe, feed_url, from_version, timeout=30)
            check = ask(pipe, "update.check", {"force": True}, timeout=20)
            if not check.get("ok") or check.get("data", {}).get("latest") != to_version:
                raise AssertionError(f"update.check reply {check!r}")
            ready = wait_update_state(pipe, "ready", timeout=200)  # 0.6.1 waits two minutes after a try that a virus scanner broke
            if not (main_data / "update" / "BuffrX-Setup.exe").is_file():
                raise AssertionError("ready state without update installer")
            old_pids = app_engine_pids(app)
            install = ask(pipe, "update.install", timeout=20)
            if not install.get("ok") or not install.get("data", {}).get("accepted"):
                raise AssertionError(f"update.install reply {install!r}")
            hello, _ = wait_restart(app, pipe, old_pids, to_version, timeout=150)
            pkg_files, missing, different = verify_package_in_app(to_dir, app)
            if missing or different:
                raise AssertionError(
                    f"installed app does not match {to_dir.name}: missing={missing[:5]} different={different[:5]}"
                )
            engine_to = to_dir / "bin" / "64bit" / "buffrx-engine.exe"
            engine_app = app / "bin" / "64bit" / "buffrx-engine.exe"
            if not files_identical(engine_to, engine_app):
                raise AssertionError("engine executable is not byte-identical to the target package")
            missing_kept = []
            changed_kept = []
            for key, path in (("clips", main_clips / "sample-clip.mp4"),
                              ("program_clips", app / "Clips" / "mine.mp4"),
                              ("unknown", app / "unknown-extra.dat")):
                if not path.is_file():
                    missing_kept.append(key)
                elif sha256_file(path) != kept_files.get(key):
                    changed_kept.append(key)
            if missing_kept or changed_kept:
                raise AssertionError(f"kept files missing={missing_kept} changed={changed_kept}")
            config = json.loads((main_data / "config.json").read_text(encoding="utf-8"))
            actual_clips = os.path.normcase(os.path.normpath(str(config.get("clips_dir", ""))))
            wanted_clips = os.path.normcase(os.path.normpath(str(main_clips)))
            if actual_clips != wanted_clips:
                raise AssertionError(f"config clips_dir changed: {config.get('clips_dir')!r} != {str(main_clips)!r}")
            update_dir = main_data / "update"
            leftovers = [name for name in ("pending.json", "apply", "failed") if (update_dir / name).exists()]
            if leftovers:
                raise AssertionError(f"update state left behind after upgrade: {leftovers}")
            setup_left = (update_dir / "BuffrX-Setup.exe").exists()
            if setup_left:
                raise AssertionError("downloaded installer still present after upgrade cleanup")
            stop_test_processes(temp_root)
            return (f"{from_version} -> {hello['data']['engine']}; {len(pkg_files)} package files identical; "
                    f"kept files unchanged; clips_dir kept; update leftovers none")

        def ensure_installed_to():
            if installed_from or (app / "bin" / "64bit" / "buffrx-engine.exe").is_file():
                return
            result = run_checked(
                [str(setup_to), "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", f"/DIR={app}"],
                150, capture_output=True, text=True, errors="replace",
            )
            if result.returncode != 0 or not (app / "BuffrX.exe").is_file():
                raise AssertionError(f"fresh install of target package failed: exit {result.returncode}")

        def package_matches_in_app(package, target_app):
            if not (target_app / "BuffrX.exe").is_file():
                return False
            if not (target_app / "bin" / "64bit" / "buffrx-engine.exe").is_file():
                return False
            _, missing, different = verify_package_in_app(package, target_app)
            return not missing and not different

        def install_package_over(package, setup, label, target_app=None):
            target_app = app if target_app is None else target_app
            leftover = stop_test_processes(temp_root)
            if leftover:
                raise AssertionError(f"{label}: processes still running before install: {leftover}")
            result = run_checked(
                [str(setup), "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", f"/DIR={target_app}"],
                150, capture_output=True, text=True, errors="replace",
            )
            if result.returncode != 0:
                detail = ((result.stdout or "") + "\n" + (result.stderr or "")).strip()[-1000:]
                raise AssertionError(f"{label}: installer exit {result.returncode}: {detail}")
            if not package_matches_in_app(package, target_app):
                _, missing, different = verify_package_in_app(package, target_app)
                raise AssertionError(
                    f"{label}: installed app does not match {package.name}: "
                    f"missing={missing[:5]} different={different[:5]}"
                )

        def uninstall_test_app(install_dir, label, timeout=90):
            leftover = stop_test_processes(temp_root)
            if leftover:
                raise AssertionError(f"{label}: processes still running before uninstall: {leftover}")
            uninst = install_dir / "unins000.exe"
            if not uninst.is_file():
                return
            if uninstall_key_for_guid(TEST_APPID_GUID):
                result = run_checked(
                    [str(uninst), "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART"],
                    timeout, capture_output=True, text=True, errors="replace",
                )
                if result.returncode != 0 and uninstall_key_for_guid(TEST_APPID_GUID):
                    raise AssertionError(f"{label}: uninstaller exit {result.returncode}")
            deadline = time.monotonic() + 10
            while time.monotonic() < min(deadline, HARD_END) and uninstall_key_for_guid(TEST_APPID_GUID):
                time.sleep(0.2)
            left = uninstall_key_for_guid(TEST_APPID_GUID)
            if left:
                raise AssertionError(f"{label}: test AppId key still present: {list(left)}")

        def case_badhash():
            ensure_installed_to()
            data_root, _ = fresh_data_root(temp_root, "badhash")
            feed_state.set_feed("99.0.0", "sha256:" + "0" * 64, installer_to_bytes)
            pipe = "buffrx-upgrade-test-" + uuid.uuid4().hex
            start_installed_app(app, data_root, pipe, feed_url, to_version, timeout=30)
            reply = ask(pipe, "update.check", {"force": True}, timeout=20)
            if not reply.get("ok"):
                raise AssertionError(f"update.check failed: {reply!r}")
            deadline = time.monotonic() + 12
            states = []
            while time.monotonic() < deadline and feed_state.requests() < 1:
                try:
                    states.append(ask(pipe, "status.get", timeout=2)["data"]["update"]["state"])
                except Exception:
                    pass
                time.sleep(0.15)
            if feed_state.requests() < 1:
                raise AssertionError("bad-hash asset was never requested")
            settle = time.monotonic() + 3
            while time.monotonic() < settle:
                try:
                    state = ask(pipe, "status.get", timeout=2)["data"]["update"]["state"]
                except Exception as error:
                    raise AssertionError(f"engine stopped answering: {error}")
                states.append(state)
                if state == "ready":
                    raise AssertionError(f"bad hash reached ready state: {states}")
                time.sleep(0.15)
            update_dir = data_root / "update"
            setup_exists = (update_dir / "BuffrX-Setup.exe").exists()
            pending_exists = (update_dir / "pending.json").exists()
            apply_exists = (update_dir / "apply").exists()
            if setup_exists or pending_exists or apply_exists:
                raise AssertionError(
                    f"bad hash left update files: setup={setup_exists} pending={pending_exists} apply={apply_exists}"
                )
            pkg_files, missing, different = verify_package_in_app(to_dir, app)
            if missing or different:
                raise AssertionError(f"bad hash changed app files: missing={missing[:4]} different={different[:4]}")
            stop_test_processes(temp_root)
            unique = sorted(set(states))
            return (f"states never ready {unique}; requests={feed_state.requests()}; "
                    f"no setup/pending/apply; app still matches {to_dir.name}")

        def case_cutoff():
            ensure_installed_to()
            data_root, _ = fresh_data_root(temp_root, "cutoff")
            installer_digest = "sha256:" + hashlib.sha256(installer_to_bytes).hexdigest()
            feed_state.set_feed("99.0.0", installer_digest, installer_to_bytes, cutoff_remaining=1)
            pipe = "buffrx-upgrade-test-" + uuid.uuid4().hex
            start_installed_app(app, data_root, pipe, feed_url, to_version, timeout=30)
            ask(pipe, "update.check", {"force": True}, timeout=20)
            update_dir = data_root / "update"
            partial = update_dir / "BuffrX-Setup.exe.partial"
            deadline = time.monotonic() + 20
            state_before = None
            while time.monotonic() < deadline and time.monotonic() < HARD_END:
                try:
                    state_before = ask(pipe, "status.get", timeout=2)["data"]["update"]["state"]
                except Exception as error:
                    raise AssertionError(f"engine stopped after cut-off download: {error}")
                if state_before == "ready":
                    raise AssertionError("cut-off download became ready")
                if feed_state.requests() >= 1 and not partial.exists() and not (update_dir / "BuffrX-Setup.exe").exists():
                    break
                time.sleep(0.2)
            else:
                raise AssertionError(
                    f"cut-off attempt did not settle: requests={feed_state.requests()} partial={partial.exists()} "
                    f"state={state_before!r}"
                )
            for _ in range(6):
                state_before = ask(pipe, "status.get", timeout=2)["data"]["update"]["state"]
                if state_before == "ready":
                    raise AssertionError("cut-off download later became ready")
                time.sleep(0.15)
            if ((update_dir / "BuffrX-Setup.exe").exists() or (update_dir / "pending.json").exists()
                    or (update_dir / "apply").exists()):
                raise AssertionError("cut-off download left a complete installer, pending or apply marker")
            before_full_requests = feed_state.requests()
            with feed_state.lock:
                feed_state.cutoff_remaining = 0
            second = ask(pipe, "update.check", {"force": True}, timeout=20)
            if not second.get("ok"):
                raise AssertionError(f"second update.check failed: {second!r}")
            second_state = second.get("data", {}).get("install", {}).get("state")
            started_wait = time.monotonic()
            try:
                wait_update_state(pipe, "ready", timeout=150)
            except Exception as error:
                raise AssertionError(
                    f"after whole-file check did not recover: {error}; check install.state={second_state!r}"
                )
            elapsed = time.monotonic() - started_wait
            if not (update_dir / "BuffrX-Setup.exe").is_file():
                raise AssertionError("ready after cutoff without installer file")
            new_requests = feed_state.requests() - before_full_requests
            if new_requests < 1:
                raise AssertionError("whole file was never requested after switching feed")
            stop_test_processes(temp_root)
            return (f"half-closed connection left state {state_before!r}, no setup/pending/apply; second check "
                    f"returned install.state={second_state!r}; ready in {elapsed:.1f}s with {new_requests} full request(s)")

        def case_failinstall():
            ensure_installed_to()
            fake = compile_fake_setup(temp_root)
            fake_bytes = fake.read_bytes()
            data_root, _ = fresh_data_root(temp_root, "failinstall")
            feed_state.set_feed("99.0.0", "sha256:" + hashlib.sha256(fake_bytes).hexdigest(), fake_bytes)
            pipe = "buffrx-upgrade-test-" + uuid.uuid4().hex
            start_installed_app(app, data_root, pipe, feed_url, to_version, timeout=30)
            ask(pipe, "update.check", {"force": True}, timeout=20)
            wait_update_state(pipe, "ready", timeout=30)
            setup = data_root / "update" / "BuffrX-Setup.exe"
            if not setup.is_file() or setup.read_bytes() != fake_bytes:
                raise AssertionError("fake setup was not stored as downloaded")
            seen_states = []
            for attempt in range(1, 4):
                old_pids = app_engine_pids(app)
                installed = ask(pipe, "update.install", timeout=20)
                if not installed.get("ok") or not installed.get("data", {}).get("accepted"):
                    raise AssertionError(f"attempt {attempt}: update.install reply {installed!r}")
                wait_restart(app, pipe, old_pids, to_version, timeout=60)
                pending_path = data_root / "update" / "pending.json"
                if not pending_path.is_file():
                    raise AssertionError(f"attempt {attempt}: pending.json missing")
                pending = json.loads(pending_path.read_text(encoding="utf-8"))
                if pending.get("install_attempts") != attempt:
                    raise AssertionError(
                        f"attempt {attempt}: install_attempts={pending.get('install_attempts')!r}"
                    )
                update = ask(pipe, "status.get", timeout=5)["data"]["update"]
                seen_states.append(update.get("state"))
                if attempt < 3:
                    if update.get("state") != "failed":
                        raise AssertionError(f"attempt {attempt}: state is {update!r}, expected failed")
                else:
                    if update.get("state") not in ("failed", "manual"):
                        raise AssertionError(f"attempt 3: state is {update!r}, expected failed/manual")
                    if "three tries" not in (update.get("error") or ""):
                        raise AssertionError(f"attempt 3: error does not explain stop: {update!r}")
            refused = ask(pipe, "update.install", timeout=10)
            if refused.get("ok"):
                raise AssertionError(f"update.install after three attempts was accepted: {refused!r}")
            if "three tries" not in (refused.get("error") or ""):
                raise AssertionError(f"update.install refusal lacked three-tries reason: {refused!r}")
            before_requests = feed_state.requests()
            checked = ask(pipe, "update.check", {"force": True}, timeout=20)
            if not checked.get("ok"):
                raise AssertionError(f"update.check after exhaustion failed: {checked!r}")
            time.sleep(0.5)
            after_state = ask(pipe, "status.get", timeout=5)["data"]["update"]
            if feed_state.requests() != before_requests:
                raise AssertionError("exhausted update downloaded its asset again")
            if after_state.get("state") not in ("failed", "manual") or "three tries" not in (after_state.get("error") or ""):
                raise AssertionError(f"exhausted update state lost its stop reason: {after_state!r}")
            pkg_files, missing, different = verify_package_in_app(to_dir, app)
            if missing or different:
                raise AssertionError(f"failed install changed app files: missing={missing[:4]} different={different[:4]}")
            stop_test_processes(temp_root)
            apply_marker = data_root / "update" / "apply"
            apply_marker.write_bytes(b"")
            env = engine_env(data_root, pipe, feed_url)
            direct = run_checked([str(app / "bin" / "64bit" / "buffrx-engine.exe"), "--apply-update"], 20,
                                 env=env, capture_output=True, text=True, errors="replace")
            if direct.returncode == 0:
                raise AssertionError("--apply-update accepted an exhausted update")
            pending = json.loads((data_root / "update" / "pending.json").read_text(encoding="utf-8"))
            if pending.get("install_attempts") != 3:
                raise AssertionError(f"--apply-update changed attempts to {pending.get('install_attempts')!r}")
            if apply_marker.exists():
                raise AssertionError("--apply-update left its apply marker behind")
            stop_test_processes(temp_root)
            return (f"states={seen_states}; pending attempts=3; update.install refused; update.check did not "
                    f"re-download; --apply-update exit {direct.returncode} and marker dropped")

        def case_busy():
            ensure_installed_to()
            data_root, _ = fresh_data_root(temp_root, "busy")
            digest = "sha256:" + hashlib.sha256(installer_from_bytes).hexdigest()
            feed_state.set_feed("99.0.0", digest, installer_from_bytes)
            pipe = "buffrx-upgrade-test-" + uuid.uuid4().hex
            start_installed_app(app, data_root, pipe, feed_url, to_version, timeout=30)
            ask(pipe, "update.check", {"force": True}, timeout=20)
            wait_update_state(pipe, "ready", timeout=45)
            setup = data_root / "update" / "BuffrX-Setup.exe"
            if not setup.is_file():
                raise AssertionError("busy: installer file not present after ready")
            lock_target = app / "bin" / "64bit" / "obs.dll"
            if not lock_target.is_file():
                raise AssertionError("busy: obs.dll not found to lock")
            handle = lock_file_no_write_delete(lock_target)
            old_pids = app_engine_pids(app)
            try:
                installed = ask(pipe, "update.install", timeout=20)
                if not installed.get("ok") or not installed.get("data", {}).get("accepted"):
                    raise AssertionError(f"busy: update.install reply {installed!r}")
                try:
                    hello, _ = wait_restart(app, pipe, old_pids, None, timeout=120)
                except Exception as error:
                    log = tail_text(data_root / "update" / "install.log")
                    raise AssertionError(f"busy: app did not come back: {error}; install.log tail={log!r}")
            finally:
                kill_handle(handle)
            version = hello["data"]["engine"]
            if version not in (from_version, to_version):
                raise AssertionError(f"busy: unexpected running version {version!r}")
            mapping = {from_version: from_dir, to_version: to_dir}
            pkg_files, missing, different = verify_package_in_app(mapping[version], app)
            if missing or different:
                raise AssertionError(
                    f"busy: half-installed app reports {version}: missing={missing[:5]} different={different[:5]}"
                )
            update = ask(pipe, "status.get", timeout=5)["data"]["update"]
            stop_test_processes(temp_root)
            return (f"held obs.dll share=READ only during install; came back {version} "
                    f"(update.state={update.get('state')!r}); all {len(pkg_files)} {version} package files identical")

        def case_uninstall():
            nonlocal uninstalled
            if not kept_files:
                raise AssertionError("uninstall: kept file hashes were not recorded")
            test_processes_left = stop_test_processes(temp_root)
            if test_processes_left:
                raise AssertionError(f"processes still running before uninstall: {test_processes_left}")
            clips_path = main_clips / "sample-clip.mp4"
            program_clip = app / "Clips" / "mine.mp4"
            if not clips_path.is_file() or sha256_file(clips_path) != kept_files.get("clips"):
                raise AssertionError("uninstall: clips-folder clip missing or changed before uninstall")
            if not program_clip.is_file() or sha256_file(program_clip) != kept_files.get("program_clips"):
                raise AssertionError("uninstall: program-folder clip missing or changed before uninstall")
            uninst = app / "unins000.exe"
            if not uninst.is_file():
                raise AssertionError("uninstall: unins000.exe not found")
            result = run_checked([str(uninst), "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART"], 90,
                                 capture_output=True, text=True, errors="replace")
            if result.returncode != 0:
                raise AssertionError(f"uninstaller exit {result.returncode}")
            uninstalled = True
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline and uninstall_key_for_guid(TEST_APPID_GUID):
                time.sleep(0.2)
            left_key = uninstall_key_for_guid(TEST_APPID_GUID)
            if left_key:
                raise AssertionError(f"uninstall key still present: {list(left_key)}")
            if not clips_path.is_file() or sha256_file(clips_path) != kept_files.get("clips"):
                raise AssertionError("uninstall: data-root clip did not survive")
            if not program_clip.is_file() or sha256_file(program_clip) != kept_files.get("program_clips"):
                raise AssertionError("uninstall: program-folder clip did not survive")
            leftover = []
            for rel in product_files(from_dir) + product_files(to_dir):
                if (app / rel).exists():
                    leftover.append(rel.as_posix())
            if leftover:
                raise AssertionError(f"uninstall: program files left behind: {sorted(set(leftover))[:8]}")
            if (app / "BuffrX.exe").exists() or (app / "bin" / "64bit" / "buffrx-engine.exe").exists():
                raise AssertionError("uninstall: executable still present")
            return (f"uninstaller exit 0; test AppId key gone; both clips survived; all package files removed")

        def case_spaces():
            label = "spaces"
            spaces_app = temp_root / "Gäme Clips & Tools"
            if spaces_app.exists():
                shutil.rmtree(spaces_app)
            data_root, clips = fresh_data_root(temp_root, "spaces")
            clip_path = clips / "sample-clip.mp4"
            clip_path.write_bytes(b"clip in the spaces case\n")
            clip_hash = sha256_file(clip_path)
            config_path = data_root / "config.json"
            config_bytes = config_path.read_bytes()
            try:
                install_package_over(from_dir, setup_from, f"{label} old install", spaces_app)
                program_clip = spaces_app / "Clips" / "mine.mp4"
                program_clip.parent.mkdir(parents=True, exist_ok=True)
                program_clip.write_bytes(b"program clip in the spaces case\n")
                program_clip_hash = sha256_file(program_clip)
                install_package_over(to_dir, setup_to, f"{label} upgrade", spaces_app)
                if not (spaces_app / "BuffrX.exe").is_file():
                    raise AssertionError("spaces: BuffrX.exe missing after upgrade")
                if not (spaces_app / "bin" / "64bit" / "buffrx-engine.exe").is_file():
                    raise AssertionError("spaces: buffrx-engine.exe missing after upgrade")
                if not clip_path.is_file() or sha256_file(clip_path) != clip_hash:
                    raise AssertionError("spaces: clips-folder clip missing or changed")
                if not program_clip.is_file() or sha256_file(program_clip) != program_clip_hash:
                    raise AssertionError("spaces: program-folder clip missing or changed")
                if not config_path.is_file() or config_path.read_bytes() != config_bytes:
                    raise AssertionError("spaces: config.json missing or changed")
                config = json.loads(config_path.read_text(encoding="utf-8"))
                actual_clips = os.path.normcase(os.path.normpath(str(config.get("clips_dir", ""))))
                wanted_clips = os.path.normcase(os.path.normpath(str(clips)))
                if actual_clips != wanted_clips:
                    raise AssertionError(f"spaces: clips_dir changed: {config.get('clips_dir')!r}")
                pkg_files, missing, different = verify_package_in_app(to_dir, spaces_app)
                if missing or different:
                    raise AssertionError(f"spaces: package mismatch: missing={missing[:5]} different={different[:5]}")
                uninstall_test_app(spaces_app, label)
                return (f"installed and upgraded in Gäme Clips & Tools: both exits 0; launcher and engine present; "
                        f"{len(pkg_files)} package files identical; both clips and config kept")
            finally:
                try:
                    uninstall_test_app(spaces_app, label)
                except Exception as error:
                    text = str(error)
                    if not any(text in existing for existing in safety_failures):
                        safety_failures.append(f"spaces cleanup: {text}")

        def case_readonly():
            install_package_over(from_dir, setup_from, "readonly baseline")
            target = app / "BuffrX.exe"
            if not target.is_file():
                raise AssertionError("readonly: BuffrX.exe missing before marking read-only")
            os.chmod(target, stat.S_IREAD)
            try:
                if os.stat(target).st_mode & stat.S_IWRITE:
                    raise AssertionError("readonly: BuffrX.exe did not become read-only")
                result = run_checked(
                    [str(setup_to), "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", f"/DIR={app}"],
                    150, capture_output=True, text=True, errors="replace",
                )
            finally:
                try:
                    os.chmod(target, stat.S_IWRITE)
                except OSError:
                    pass
            exit_code = result.returncode
            detail = ((result.stdout or "") + "\n" + (result.stderr or "")).strip()[-400:]
            detail = detail.replace("\r", " ").replace("\n", " ")
            if exit_code == 0:
                if not package_matches_in_app(to_dir, app):
                    _, missing, different = verify_package_in_app(to_dir, app)
                    raise AssertionError(
                        f"readonly: installer exit 0 but package mismatch: missing={missing[:5]} different={different[:5]}"
                    )
                outcome = "replaced by upgrade"
            else:
                old_ok = package_matches_in_app(from_dir, app)
                new_ok = package_matches_in_app(to_dir, app)
                if not old_ok and not new_ok:
                    _, om, od = verify_package_in_app(from_dir, app)
                    _, nm, nd = verify_package_in_app(to_dir, app)
                    raise AssertionError(
                        f"readonly: installer exit {exit_code} left neither package intact: "
                        f"old missing={om[:4]} different={od[:4]}; new missing={nm[:4]} different={nd[:4]}; "
                        f"output={detail!r}"
                    )
                outcome = "failed cleanly, working install intact"
            data_root, _ = fresh_data_root(temp_root, "readonly")
            feed_state.set_feed("0.0.0", "", b"")
            pipe = "buffrx-upgrade-test-" + uuid.uuid4().hex
            hello = start_installed_app(app, data_root, pipe, feed_url, None, timeout=30)
            version = hello["data"]["engine"]
            if version not in (from_version, to_version):
                raise AssertionError(f"readonly: running app reports unexpected version {version!r}")
            source = from_dir if version == from_version else to_dir
            pkg_files, missing, different = verify_package_in_app(source, app)
            if missing or different:
                raise AssertionError(
                    f"readonly: running {version} package mismatch: missing={missing[:5]} different={different[:5]}"
                )
            if exit_code == 0 and version != to_version:
                raise AssertionError(f"readonly: installer exit 0 but engine still reports {version!r}")
            if exit_code != 0 and version == to_version:
                outcome = "failed exit but working new install"
            leftover = stop_test_processes(temp_root)
            if leftover:
                raise AssertionError(f"readonly: processes left after check: {leftover}")
            return (f"read-only BuffrX.exe: installer exit {exit_code}, {outcome}; "
                    f"running engine {version}; {len(pkg_files)} package files identical")

        def case_downgrade():
            if not package_matches_in_app(to_dir, app):
                install_package_over(to_dir, setup_to, "downgrade baseline")
            data_root, _ = fresh_data_root(temp_root, "downgrade")
            older = from_version
            if older == to_version:
                raise AssertionError("downgrade: from and to versions are the same")
            digest = "sha256:" + hashlib.sha256(installer_from_bytes).hexdigest()
            feed_state.set_feed(older, digest, installer_from_bytes)
            pipe = "buffrx-upgrade-test-" + uuid.uuid4().hex
            start_installed_app(app, data_root, pipe, feed_url, to_version, timeout=30)
            reply = ask(pipe, "update.check", {"force": True}, timeout=20)
            if not reply.get("ok"):
                raise AssertionError(f"downgrade: update.check failed: {reply!r}")
            data = reply.get("data", {})
            if data.get("latest") != older:
                raise AssertionError(f"downgrade: feed reply did not carry older tag: {reply!r}")
            install = data.get("install", {})
            if install.get("state") != "idle" or install.get("version") != "":
                raise AssertionError(f"downgrade: older release changed update state: {install!r}")
            deadline = time.monotonic() + 1.5
            while time.monotonic() < deadline and time.monotonic() < HARD_END:
                status = ask(pipe, "status.get", timeout=3)
                if not status.get("ok"):
                    raise AssertionError(f"downgrade: status.get failed: {status!r}")
                update = status["data"]["update"]
                if update.get("state") != "idle" or update.get("version") != "":
                    raise AssertionError(f"downgrade: older release offered or started: {update!r}")
                if feed_state.requests() != 0:
                    raise AssertionError(f"downgrade: older asset requested {feed_state.requests()} time(s)")
                time.sleep(0.15)
            update_dir = data_root / "update"
            left = [name for name in ("BuffrX-Setup.exe", "BuffrX-Setup.exe.partial", "pending.json",
                                      "apply", "failed") if (update_dir / name).exists()]
            if left:
                raise AssertionError(f"downgrade: older release left update files: {left}")
            pkg_files, missing, different = verify_package_in_app(to_dir, app)
            if missing or different:
                raise AssertionError(
                    f"downgrade: app changed from {to_version}: missing={missing[:5]} different={different[:5]}"
                )
            leftover = stop_test_processes(temp_root)
            if leftover:
                raise AssertionError(f"downgrade: processes left after check: {leftover}")
            return (f"feed offered older {older} to installed {to_version}: nothing offered or downloaded "
                    f"(asset requests=0, state stays idle, version empty, no update files); "
                    f"{len(pkg_files)} {to_version} package files unchanged")

        case_funcs = {
            "fresh": case_fresh,
            "keep": case_keep,
            "upgrade": case_upgrade,
            "badhash": case_badhash,
            "cutoff": case_cutoff,
            "failinstall": case_failinstall,
            "busy": case_busy,
            "uninstall": case_uninstall,
            "spaces": case_spaces,
            "readonly": case_readonly,
            "downgrade": case_downgrade,
        }

        def run_case(name, func):
            if name not in selected:
                return
            if remaining_budget() < 5:
                results[name] = False
                print(f"FAIL {name}: global time budget exhausted before case started")
                return
            try:
                evidence = func()
                results[name] = True
                print(f"PASS {name}: {evidence}")
            except Exception as error:
                results[name] = False
                text = str(error).replace("\r", " ").replace("\n", " ")
                if len(text) > 1200:
                    text = text[:1200] + "..."
                print(f"FAIL {name}: {text}")
                try:
                    stop_test_processes(temp_root)
                except Exception:
                    pass

        need_from_flow = any(name in selected for name in ("fresh", "keep", "upgrade"))
        if need_from_flow:
            if "fresh" in selected:
                run_case("fresh", case_fresh)
                if results.get("fresh"):
                    installed_from = True
            else:
                try:
                    case_fresh()
                    installed_from = True
                except Exception:
                    installed_from = False
            if installed_from:
                if "keep" in selected:
                    run_case("keep", case_keep)
                else:
                    record_kept()
                if "upgrade" in selected:
                    run_case("upgrade", case_upgrade)
        else:
            if any(name in selected for name in CASES[3:]):
                try:
                    ensure_installed_to()
                    if "uninstall" in selected:
                        record_kept()
                except Exception as error:
                    text = str(error).replace("\n", " ")
                    for name in CASES[3:]:
                        if name in selected:
                            results[name] = False
                            print(f"FAIL {name}: prerequisite install failed: {text}")
                    selected = selected - set(CASES[3:])

        for name in CASES[3:]:
            if name in selected and name not in results:
                run_case(name, case_funcs[name])

        for name in CASES:
            if name in selected and name not in results:
                results[name] = False
                print(f"FAIL {name}: not run because an earlier prerequisite failed")

    except Exception as error:
        text = str(error).replace("\r", " ").replace("\n", " ")
        print(f"FAIL setup: {text}")
        for name in CASES:
            if name in selected and name not in results:
                results[name] = False
    finally:
        try:
            leftover = stop_test_processes(temp_root)
            if leftover:
                safety_failures.append(f"test processes survived cleanup: {leftover}")
        except Exception as error:
            safety_failures.append(f"stopping test processes failed: {error}")

        uninst = app / "unins000.exe"
        key_present = bool(uninstall_key_for_guid(TEST_APPID_GUID))
        if uninst.is_file() and (key_present or not uninstalled):
            try:
                result = run_checked([str(uninst), "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART"], 70,
                                     capture_output=True, text=True, errors="replace")
                if result.returncode != 0 and uninstall_key_for_guid(TEST_APPID_GUID):
                    safety_failures.append(f"cleanup uninstaller exit {result.returncode}")
            except Exception as error:
                safety_failures.append(f"cleanup uninstaller failed: {error}")

        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            if not uninstall_key_for_guid(TEST_APPID_GUID):
                break
            time.sleep(0.2)
        left_test = uninstall_key_for_guid(TEST_APPID_GUID)
        if left_test:
            safety_failures.append(f"test AppId key still present: {list(left_test)}")

        final_safety = snapshot_safety()
        if final_safety["real_uninstall"] != initial_safety["real_uninstall"]:
            safety_failures.append("real BuffrX uninstall registry key values changed")
        if final_safety["run_value"] != initial_safety["run_value"]:
            safety_failures.append("HKCU Run value BuffrX changed")
        if final_safety["classes"] != initial_safety["classes"]:
            safety_failures.append("HKCU Software\\Classes\\buffrx changed")

        final_owner = owner_engine_pids(temp_root)
        missing_owner = sorted(initial_owner - final_owner)
        if missing_owner:
            safety_failures.append(f"owner buffrx-engine PID(s) vanished: {missing_owner}")

        if server is not None:
            try:
                server.shutdown()
                server.server_close()
            except Exception as error:
                safety_failures.append(f"feed server shutdown failed: {error}")

        if safety_failures:
            for failure in safety_failures:
                print(f"FAIL safety: {failure}")
        else:
            print(f"PASS safety: owner engine PIDs {sorted(initial_owner)} kept; real registry unchanged; test AppId gone")

        if args.keep:
            print(f"kept temp folder: {temp_root}")
        else:
            for attempt in range(3):
                try:
                    shutil.rmtree(temp_root)
                    break
                except OSError:
                    time.sleep(0.5)

    failed = [name for name in CASES if name in selected and not results.get(name, False)]
    if safety_failures:
        failed.append("safety")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
