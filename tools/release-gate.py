"""The release gate: one command that says PASS or FAIL for a BuffrX build. Nobody has to read a log to know.

    py -I tools/release-gate.py                     the whole gate, on the last commit
    py -I tools/release-gate.py --only cases        one step again while fixing (never makes a release)
    py -I tools/release-gate.py --package <folder>  the running checks on an already packaged folder
    py -I tools/release-gate.py --verify <folder>   are these still exactly the files that passed?

It builds a clean copy of the commit in work/gate/src, so edits in progress are neither tested nor shipped. On PASS the
installer, the zip and the receipt are put in work/gate/passed/<version>-<commit>. Only files from there may be released.
What a case must show is in tools/gate/baseline.json; a change of behaviour on purpose changes that file in the same commit.
"""
import argparse
import concurrent.futures as futures
import ctypes
import datetime
import hashlib
import io
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import traceback

sys.dont_write_bytecode = True
ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools/gate"))
import cases  # noqa: E402
import perf  # noqa: E402

GATE = ROOT / "work/gate"
SOURCE = GATE / "src"
RUN = GATE / "run"
LOCK = ROOT / "work/locks/machine.lock"
STEPS = ("build", "logic", "package", "install", "share", "cases", "soak")
NOT_COVERED = ("frame rate inside a real game", "real AMD and Intel cards", "exclusive fullscreen and anti-cheat games", "a real sleep and wake", "a real driver reset", "HDR displays",
               "several monitors", "hours of running", "Setup over the owner's own install")


class Failed(Exception):
    """A step's findings, one per line."""


def command(*parts, cwd, log, env=None, minutes=10):
    """Runs a tool with its output in a log file; a non-zero exit is a finding with the end of that log."""
    with open(RUN / f"{log}.log", "a", encoding="utf-8", errors="replace") as out:
        try:
            code = subprocess.run([str(p) for p in parts], cwd=cwd, env=dict(os.environ, **(env or {})), stdout=out, stderr=subprocess.STDOUT,
                                  stdin=subprocess.DEVNULL, timeout=minutes * 60, creationflags=cases.NO_WINDOW).returncode
        except subprocess.TimeoutExpired:
            code = f"none after {minutes} minutes"
    text = (RUN / f"{log}.log").read_text("utf-8", "replace")
    if code != 0:
        lines = [l.strip()[:240] for l in text.splitlines() if l.strip()]
        telling = [l for l in lines if re.search(r"\berror\b|^FAIL|not ok|panicked|assert", l, re.I) and "ErrorId" not in l and "0 fail" not in l and not l.startswith("ok ")]
        raise Failed(f"{log}: exit {code} ({RUN / log}.log)\n" + "\n".join("  " + l for l in (telling or lines[-4:])[:6]))
    return text


def powershell(script, *args, **more):
    return command("powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", script, *args, **more)


def together(jobs, workers=6):
    """Runs every job even when one fails, so one run gives the whole list of things to fix."""
    with futures.ThreadPoolExecutor(workers) as pool:
        running = {name: pool.submit(job) for name, job in jobs.items()}
    results, findings = {}, []
    for name, job in running.items():
        try:
            results[name] = job.result()
        except Failed as failed:
            findings.append(str(failed))
        except Exception as error:
            findings.append(f"{name}: {type(error).__name__}: {error}")
    if findings:
        raise Failed("\n".join(findings))
    return results


def sha(path):
    return hashlib.sha256(pathlib.Path(path).read_bytes()).hexdigest()


def git(*args, binary=False):
    out = subprocess.run(["git", "-C", str(ROOT), *args], capture_output=True, check=True).stdout
    return out if binary else out.decode("utf-8").strip()


# ---- the clean copy ----

KEEP = {"work", "runtime", "build", "dist"}


def sync_source(commit):
    """Makes work/gate/src hold exactly the commit. Unchanged files keep their time stamps, so only real changes are rebuilt."""
    wanted = {}
    with tarfile.open(fileobj=io.BytesIO(git("archive", "--format=tar", commit, binary=True))) as tar:
        for item in tar:
            if item.isfile():
                wanted[item.name] = tar.extractfile(item).read()
    changed = 0
    for name, data in wanted.items():
        path = SOURCE / name
        if not path.exists() or path.read_bytes() != data:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
            changed += 1
    made_here = re.compile(r"^(ui/node_modules|ui/dist|src-tauri/(target|gen)|src-share/target|tools/installer-art)(/|$)")
    for folder, names, files in os.walk(SOURCE):
        here = pathlib.Path(folder).relative_to(SOURCE).as_posix()
        here = "" if here == "." else here + "/"
        names[:] = [n for n in names if not (not here and n in KEEP) and not made_here.match(here + n)]
        for name in files:
            if here + name not in wanted:
                (pathlib.Path(folder) / name).unlink()
                changed += 1
    return changed


def stage_tools():
    """The pinned OBS files and tool paths the build reads. None of the checkout's own binaries come along."""
    runtime = SOURCE / "runtime"
    stamp, pin = runtime / "gate-pin.json", (ROOT / "runtime/pin.json").read_text("utf-8")
    if not stamp.exists() or stamp.read_text("utf-8") != pin:
        shutil.rmtree(runtime, ignore_errors=True)
        ours = lambda folder, names: [n for n in names if n.lower().startswith("buffrx-") and pathlib.Path(folder).name == "64bit"]
        shutil.copytree(ROOT / "runtime", runtime, ignore=ours)
        stamp.write_text(pin, "utf-8")
    work = SOURCE / "work"
    (work / "toolchain").mkdir(parents=True, exist_ok=True)
    paths = json.loads((ROOT / "work/paths.json").read_text("utf-8-sig"))
    paths.update(runtime_root=str(runtime), obs_include=str(runtime / "include"), obs_lib=str(runtime / "lib"))
    (work / "paths.json").write_text(json.dumps(paths), "utf-8")
    shutil.copy2(ROOT / "work/rust-toolchain.json", work)
    # ImGui is compiled, so it has to sit inside the tree: outside it, an "&" in the checkout's path breaks the archiver's command line.
    chain = json.loads((ROOT / "work/toolchain.json").read_text("utf-8-sig"))
    imgui = work / "toolchain/imgui"
    if not (imgui / pathlib.Path(chain["imgui_root"]).name).exists():
        shutil.copytree(chain["imgui_root"], imgui / pathlib.Path(chain["imgui_root"]).name)
    chain["imgui_root"] = str(imgui / pathlib.Path(chain["imgui_root"]).name)
    (work / "toolchain.json").write_text(json.dumps(chain), "utf-8")
    licence = "obs/official/data/obs-studio/license"
    shutil.copytree(ROOT / "work" / licence, work / licence, dirs_exist_ok=True)
    for tool in [*(ROOT / "work/toolchain").glob("innosetup-*"), ROOT / "work/toolchain/files"]:
        if tool.is_dir():
            shutil.copytree(tool, work / "toolchain" / tool.name, dirs_exist_ok=True)


def tree_hash(folder, *names):
    digest = hashlib.sha256()
    for name in names:
        path = folder / name
        for file in sorted(path.rglob("*")) if path.is_dir() else [path]:
            if file.is_file():
                digest.update(file.relative_to(folder).as_posix().encode() + b"\0" + file.read_bytes())
    return digest.hexdigest()


def once(name, value, job):
    """Runs the job unless it already succeeded for exactly these inputs."""
    stamp = GATE / f"{name}.stamp"
    if stamp.exists() and stamp.read_text("utf-8") == value:
        return
    stamp.unlink(missing_ok=True)
    job()
    stamp.write_text(value, "utf-8")


# ---- the steps ----

class Gate:
    def __init__(self, args):
        self.args = args
        self.baseline = json.loads((ROOT / "tools/gate/baseline.json").read_text("utf-8"))
        self.released = ROOT / "dist" / f"BuffrX-{self.baseline['last_release']}"
        self.numbers = {}
        self.built = not args.package
        self.tree = SOURCE if self.built else ROOT
        self.tools = SOURCE / "build" if self.built else next((p for p in (SOURCE / "build", ROOT / "build-hdr", ROOT / "build") if (p / "buffrx-present-loop.exe").exists()), None)
        if self.built:
            self.commit = git("rev-parse", args.commit)
            self.version = re.search(r'BUFFRX_VERSION "([^"]+)"', git("show", f"{self.commit}:src/version.h"))[1]
            self.package = SOURCE / "dist" / f"BuffrX-{self.version}"
        else:
            self.commit, self.package = "", pathlib.Path(args.package).resolve()
            self.version = json.loads((self.package / "manifest.json").read_text("utf-8-sig"))["version"]

    def bench(self, name):
        if not self.tools:
            raise Failed("no buffrx-present-loop.exe: run the build step first")
        return cases.Bench(self.package, self.tools, ROOT / "work/ffmpeg/ffmpeg.exe", RUN / name)

    def build(self):
        self.numbers["changed files"] = sync_source(self.commit)
        stage_tools()
        ui, npm = SOURCE / "ui", shutil.which("npm")
        once("npm", sha(ui / "package-lock.json"), lambda: command(npm, "ci", "--prefer-offline", "--no-audit", "--no-fund", cwd=ui, log="npm"))
        page = tree_hash(SOURCE, "ui/src", "ui/public", "ui/index.html", "ui/timeline.html", "ui/package-lock.json", "ui/vite.config.ts", "src/version.h", "assets", "brand")
        if not (ui / "dist/index.html").exists():
            (GATE / "page.stamp").unlink(missing_ok=True)
        once("page", page, lambda: command(npm, "run", "build", cwd=ui, log="page"))
        # Panic messages carry source paths: name neither this checkout nor its Rust folder in what ships.
        powershell("tools/build.ps1", cwd=SOURCE, log="build", minutes=25,
                   env={"BUFFRX_RUST_ROOT": str(ROOT / "work"), "RUSTFLAGS": f"--remap-path-prefix={ROOT}=."})

    def logic(self):
        # Outside the checkout: some tests start .cmd stand-ins, which an "&" in the path breaks.
        with tempfile.TemporaryDirectory(prefix="buffrx-gate-", ignore_cleanup_errors=True) as temp:
            self.logic_in(pathlib.Path(temp))

    def logic_in(self, temp):
        def native(name, *args, count=None):
            data = temp / name
            (data / "temp").mkdir(parents=True)
            text = command(SOURCE / f"build/{name}.exe", *args, cwd=SOURCE, log=name, minutes=5, env=dict(
                BUFFRX_DATA_ROOT=str(data), BUFFRX_SOURCE_DIR=str(SOURCE), TEMP=str(data / "temp"), TMP=str(data / "temp"), PATH=f"{SOURCE / 'runtime/bin/64bit'};{os.environ['PATH']}"))
            return counted(name, text, count)

        def counted(name, text, pattern):
            if not pattern:
                return
            found = sum(int(n) for n in re.findall(pattern, text))
            self.numbers[name] = found
            if found < self.baseline["checks"].get(name, 0):
                raise Failed(f"{name}: {found} checks ran, {self.baseline['checks'][name]} before: a test was lost")

        def cargo(crate):
            rust = ROOT / "work"
            chain = json.loads((rust / "rust-toolchain.json").read_text("utf-8-sig"))["toolchain"]
            llvm = json.loads((rust / "paths.json").read_text("utf-8-sig"))["llvm_bin"]
            text = command(rust / "cargo/bin/cargo.exe", "test", "--release", "--locked", cwd=SOURCE / crate, log=crate, minutes=15, env=dict(
                CARGO_HOME=str(rust / "cargo"), RUSTUP_HOME=str(rust / "rustup"), RUSTUP_TOOLCHAIN=chain, RC=f"{llvm}\\llvm-rc.exe", BUFFRX_LLVM_RC=f"{llvm}\\llvm-rc.exe",
                PATH=f"{rust / 'cargo/bin'};{llvm};{llvm}\\..\\x86_64-w64-mingw32\\bin;{os.environ['PATH']}"))
            counted(crate, text, r"test result: ok\. (\d+) passed")

        npm = shutil.which("npm")
        small = ("canvas", "display", "hdr-thumbnail", "mic-mono", "multi-monitor", "process-audio", "ui-present", "audio-watch")
        jobs = {f"buffrx-{n}-tests": lambda n=n: native(f"buffrx-{n}-tests") for n in small}
        jobs["buffrx-tests"] = lambda: native("buffrx-tests", count=r"(\d+) checks, 0 failures")
        jobs["buffrx-fuzz"] = lambda: native("buffrx-fuzz", "20", count=None)
        jobs["src-tauri"] = lambda: cargo("src-tauri")
        jobs["src-share"] = lambda: cargo("src-share")
        jobs["typecheck"] = lambda: command(npm, "run", "typecheck", cwd=SOURCE / "ui", log="typecheck")
        jobs["page tests"] = lambda: counted("page tests", command(npm, "test", cwd=SOURCE / "ui", log="page-tests"), r"(?m)^\D*pass (\d+)")
        together(jobs, 8)

    def make_package(self):
        powershell("tools/package.ps1", "-Version", self.version, cwd=SOURCE, log="package")
        powershell("tools/installer.ps1", "-Version", self.version, cwd=SOURCE, log="installer")
        # Nothing that ships may name the person or the folder it was built in.
        private = [ROOT.name.lower().encode() if ROOT.name.lower() != "buffrx" else b"", ROOT.parent.name.lower().encode(), os.environ["USERNAME"].lower().encode()]
        for file in [self.package / "BuffrX.exe", *(self.package / "bin/64bit").glob("buffrx-*.exe"), *(self.package / "ui").rglob("*.*")]:
            if file.is_file():
                data = file.read_bytes().lower()
                if any(len(word) > 3 and (word in data or word.decode().encode("utf-16-le") in data) for word in private):
                    raise Failed(f"{file.name} carries a private path or user name")

    def check_package(self):
        """The packaged files are the ones in the manifest: no more, no fewer, not one byte changed."""
        listed = dict(reversed(l.split("  ", 1)) for l in (self.package / "SHA256SUMS.txt").read_text("utf-8-sig").splitlines() if l)
        found = {f.relative_to(self.package).as_posix(): f for f in self.package.rglob("*") if f.is_file() and f.name not in ("SHA256SUMS.txt", "manifest.json")}
        wrong = [f"{n} is missing" for n in listed if n not in found] + [f"{n} is not in the manifest" for n in found if n not in listed]
        wrong += [f"{n} changed" for n in listed if n in found and sha(found[n]) != listed[n]]
        if wrong:
            raise Failed("package: " + "; ".join(wrong[:5]))

    def install(self):
        engine, tools = self.package / "bin/64bit/buffrx-engine.exe", self.tree / "tools"
        script = lambda name, *args: lambda: command(sys.executable, "-I", tools / f"test-update-{name}.py", *args, cwd=self.tree, log=f"update-{name}", minutes=6)
        jobs = {"auto": script("auto", engine), "network": script("network", engine),
                "supervisor": script("supervisor", "--build", self.tools, "--engine"),
                "keeps clips": lambda: powershell(tools / "test-installer-keeps-clips.ps1", cwd=self.tree, log="installer-keeps-clips"),
                "launch": lambda: powershell(tools / "test-installer-launch.ps1", cwd=self.tree, log="installer-launch")}
        for left in (self.tree / "work").glob("installer-*-*") if self.built else ():
            shutil.rmtree(left, ignore_errors=True)
        # The upgrade test checks that it leaves every other engine alone, so no other test engine may come and go beside it.
        upgrade = script("upgrade", "--from", self.released, "--to", self.package, "--to-version", self.version)
        try:
            together(jobs)
        finally:
            upgrade()
        passed = len(re.findall(r"(?m)^PASS ", (RUN / "update-upgrade.log").read_text("utf-8", "replace")))
        self.numbers["upgrade cases"] = passed
        if passed < self.baseline["checks"]["upgrade cases"]:
            raise Failed(f"only {passed} upgrade cases ran")

    def share(self):
        text = command(sys.executable, "-I", self.tree / "tools/share_e2e.py", self.package, RUN / "share", "--ffmpeg", ROOT / "work/ffmpeg/ffmpeg.exe",
                       cwd=self.tree, log="share", minutes=10)
        self.numbers["share checks"] = len(re.findall(r"(?m)^ok ", text))

    def cases(self):
        known = self.baseline["cases"]
        names = [n for n in self.args.case.split(",") if n] or sorted(cases.CASES, key=lambda n: -known.get(n, {}).get("took", 999))
        if unknown := [n for n in names if n not in cases.CASES]:
            raise Failed(f"no such case: {', '.join(unknown)}")
        results = cases.run_cases(self.bench("cases"), names, self.args.workers)
        (RUN / "cases.json").write_text(json.dumps(results, indent=1), "utf-8")
        if self.args.record:
            for name, result in results.items():
                if not result["problems"]:
                    old = known.get(name, {})
                    known[name] = {k: v for k, v in result.items() if k != "problems"}
                    known[name]["worst"] = max(result.get("worst", 0), old.get("worst", 0))
            save = {k: v for k, v in self.baseline.items() if k != "cases"}
            rows = ",\n".join(f"  {json.dumps(n)}: {json.dumps(known[n])}" for n in sorted(known))
            (ROOT / "tools/gate/baseline.json").write_text(json.dumps(save, indent=1)[:-2] + ',\n "cases": {\n' + rows + "\n }\n}\n", "utf-8", newline="\n")
        wanted = known
        findings = [f"{name}: {why}" for name, result in results.items() for why in cases.compare(result, wanted.get(name))]
        if not self.args.case:
            findings += [f"{name}: in the baseline but not run" for name in wanted if name not in results]
        self.numbers["cases"] = len(results)
        if findings:
            raise Failed("\n".join(findings))

    def soak(self):
        summary, findings = perf.soak(self.bench("soak"), self.released, self.args.soak_seconds, self.baseline["cost_shares"])
        self.numbers["soak"] = summary
        if findings:
            raise Failed("\n".join(findings))


# ---- the run ----

def take_lock():
    """The same lock as tools/machine-lock.ps1: one build or measurement on this PC at a time."""
    LOCK.parent.mkdir(parents=True, exist_ok=True)
    waited = 0
    while LOCK.exists():
        try:
            held = json.loads(LOCK.read_text("utf-8-sig"))
            if datetime.datetime.fromisoformat(held["expires"][:19] + "+00:00") < datetime.datetime.now(datetime.timezone.utc):
                LOCK.unlink()  # its holder died
                break
        except (OSError, ValueError):
            held = dict(owner="another job", expires="?")
        if waited == 0:
            print(f"Waiting: the PC is taken by {held['owner']} until {held['expires']}.", flush=True)
        if waited > 40 * 60:
            sys.exit("The PC did not come free in 40 minutes.")
        time.sleep(5)
        waited += 5
    now = datetime.datetime.now(datetime.timezone.utc)
    with open(LOCK, "x", encoding="utf-8") as out:
        json.dump(dict(owner="release-gate", since=now.isoformat(), expires=(now + datetime.timedelta(minutes=50)).isoformat(), pid=os.getpid()), out)


def ready():
    problems = []
    if not (ROOT / "work/ffmpeg/ffmpeg.exe").exists():
        problems.append("work/ffmpeg/ffmpeg.exe is missing: put any full FFmpeg build's ffmpeg.exe there")
    state = ctypes.c_int()
    ctypes.windll.shell32.SHQueryUserNotificationState(ctypes.byref(state))
    if state.value == 3:
        problems.append("a fullscreen game is running")
    free = shutil.disk_usage(ROOT).free / 2**30
    if free < 15:
        problems.append(f"only {free:.0f} GB free, 15 needed")
    if problems:
        sys.exit("The gate cannot start: " + "; ".join(problems))


def verify(folder):
    """Says whether these are still the exact files that passed."""
    folder = pathlib.Path(folder)
    receipt = json.loads((folder / "receipt.json").read_text("utf-8"))
    wrong = [name for name, value in receipt["files"].items() if not (folder / name).exists() or sha(folder / name) != value]
    if receipt.get("verdict") != "PASS" or not receipt["files"] or wrong:
        print("NOT RELEASABLE", ", ".join(wrong) or "no pass in the receipt")
        return 1
    print(f"RELEASABLE BuffrX {receipt['version']} commit {receipt['commit'][:8]}, passed {receipt['when']}")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--commit", default="HEAD")
    parser.add_argument("--package", help="test this packaged folder; build, logic and package are skipped")
    parser.add_argument("--only", default="", help="steps, comma separated: " + ", ".join(STEPS))
    parser.add_argument("--case", default="", help="only these cases (with --only cases)")
    parser.add_argument("--record", action="store_true", help="write what the cases showed into baseline.json (behaviour changed on purpose)")
    parser.add_argument("--workers", type=int, default=7)
    parser.add_argument("--soak-seconds", type=int, default=180)
    parser.add_argument("--verify", metavar="FOLDER")
    args = parser.parse_args()
    if args.verify:
        return verify(args.verify)
    only = [s for s in args.only.split(",") if s]
    if [s for s in only if s not in STEPS]:
        parser.error("unknown step in --only")
    ready()
    gate = Gate(args)
    if not (gate.released / "BuffrX.exe").exists():
        sys.exit(f"{gate.released} is missing: unpack the released zip there")
    take_lock()
    ctypes.windll.kernel32.SetThreadExecutionState(0x80000003)  # a sleeping display gives a capture no frames
    began, times, findings = time.monotonic(), {}, {}
    try:
        shutil.rmtree(RUN, ignore_errors=True)
        RUN.mkdir(parents=True, exist_ok=True)
        steps = [s for s in STEPS if (not only or s in only) and (gate.built or s not in ("build", "logic", "package"))]
        actions = dict(build=gate.build, logic=gate.logic, package=gate.make_package, install=gate.install, share=gate.share, cases=gate.cases, soak=gate.soak)
        print(f"BuffrX {gate.version} {gate.commit[:8] or gate.package}: {', '.join(steps)}", flush=True)
        for step in steps:
            if findings.keys() & {"build", "package"}:
                break  # nothing below has files to test
            start = time.monotonic()
            try:
                actions[step]()
            except Failed as failed:
                findings[step] = str(failed).splitlines()
            except Exception:
                findings[step] = [traceback.format_exc(limit=3)]
            times[step] = round(time.monotonic() - start)
            print(f"{'FAIL' if step in findings else 'pass'}  {step:8} {times[step]:4} s", flush=True)
            for line in findings.get(step, []):
                print("      " + line, flush=True)
        if "build" not in findings and "package" not in findings and (gate.package / "SHA256SUMS.txt").exists():
            try:
                gate.check_package()
            except Failed as failed:
                findings["files"] = [str(failed)]
                print("FAIL  files\n      " + str(failed))
        whole = gate.built and not only and not args.case and not args.record and args.soak_seconds >= 180
        verdict = "FAIL" if findings or not times else "PASS" if whole else "PARTIAL PASS"
        report = dict(verdict=verdict, version=gate.version, commit=gate.commit, when=datetime.datetime.now().isoformat(timespec="minutes"), seconds=times,
                      numbers=gate.numbers, findings=findings, not_covered=NOT_COVERED, files={})
        if verdict == "PASS":
            passed = GATE / "passed" / f"{gate.version}-{gate.commit[:8]}"
            shutil.rmtree(passed, ignore_errors=True)
            passed.mkdir(parents=True)
            for file in (SOURCE / "dist/BuffrX-Setup.exe", SOURCE / f"dist/BuffrX-{gate.version}.zip"):
                shutil.copy2(file, passed)
                report["files"][file.name] = sha(passed / file.name)
            (passed / "SHA256SUMS.txt").write_text("".join(f"{v}  {k}\n" for k, v in report["files"].items()), "utf-8", newline="\n")
            (passed / "receipt.json").write_text(json.dumps(report, indent=1), "utf-8")
            print(f"Release files: {passed}")
        (RUN / "report.json").write_text(json.dumps(report, indent=1), "utf-8")
        print(f"\n{verdict} in {(time.monotonic() - began) / 60:.1f} min. Not covered here: {', '.join(NOT_COVERED)}.")
        return 0 if verdict != "FAIL" else 1
    finally:
        LOCK.unlink(missing_ok=True)


if __name__ == "__main__":
    sys.exit(main())
