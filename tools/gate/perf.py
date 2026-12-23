"""The cost and soak step of the release gate: the new engine beside the last released one, under the same load at the same moment.

Fixed limits on CPU or memory fail on a busy PC and pass on a fast one. Two engines side by side see the same PC.
"""
import concurrent.futures as futures
import csv
import ctypes
import json
import re
import statistics
import time
from ctypes import wintypes

import cases

kernel32, psapi = ctypes.WinDLL("kernel32"), ctypes.WinDLL("psapi")


class Memory(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("faults", wintypes.DWORD)] + [(n, ctypes.c_size_t) for n in (
        "peak_ws", "ws", "peak_paged", "paged", "peak_nonpaged", "nonpaged", "pagefile", "peak_pagefile", "private")]


def usage(process):
    handle = wintypes.HANDLE(int(process._handle))
    memory, handles = Memory(cb=ctypes.sizeof(Memory)), wintypes.DWORD()
    times = [ctypes.c_ulonglong() for _ in range(4)]
    psapi.GetProcessMemoryInfo(handle, ctypes.byref(memory), memory.cb)
    kernel32.GetProcessHandleCount(handle, ctypes.byref(handles))
    kernel32.GetProcessTimes(handle, *map(ctypes.byref, times))
    return dict(cpu=(times[2].value + times[3].value) / 1e7, ws=memory.ws / 2**20, private=memory.private / 2**20, handles=handles.value,
                gdi=cases.user32.GetGuiResources(handle, 0), user=cases.user32.GetGuiResources(handle, 1))


def use_fast_cores(process):
    """The same work costs about twice the CPU time on an efficiency core, and Windows picks one per run. Measure both engines on the fast ones."""
    size = wintypes.ULONG()
    kernel32.GetSystemCpuSetInformation(None, 0, ctypes.byref(size), None, 0)
    data = ctypes.create_string_buffer(size.value)
    kernel32.GetSystemCpuSetInformation(data, size, ctypes.byref(size), None, 0)
    cores, at = [], 0
    while at < size.value:  # SYSTEM_CPU_SET_INFORMATION: Size, Type, Id, Group, LogicalProcessorIndex at 14, EfficiencyClass at 18
        if int.from_bytes(data[at + 12:at + 14], "little") == 0:
            cores.append((data[at + 18][0], data[at + 14][0]))
        at += int.from_bytes(data[at:at + 4], "little")
    mask = sum(1 << number for level, number in cores if level == max(c[0] for c in cores))
    if not kernel32.SetProcessAffinityMask(wintypes.HANDLE(int(process._handle)), ctypes.c_size_t(mask)):
        raise RuntimeError("could not choose the cores for a measurement")
    return bin(mask).count("1")


def gpu_seconds(process):
    """Seconds the graphics card has worked for this process, as Task Manager counts them: drawing and copying, and video encoding."""
    rows = cases.run("powershell", "-NoProfile", "-Command", "Get-CimInstance Win32_PerfRawData_GPUPerformanceCounters_GPUEngine -Filter "
                     f"\"Name LIKE 'pid_{process.pid}[_]%'\" | ForEach-Object {{ \"$($_.Name)|$($_.RunningTime)\" }}", text=True).stdout.splitlines()
    spent = dict(draw=0.0, encode=0.0)
    for name, ticks in (r.split("|") for r in rows if "|" in r):
        spent["encode" if "Video" in name else "draw"] += int(ticks) / 1e7
    return spent


def soak(bench, released, seconds, usual):
    """Buffer and Timeline on in both engines, a save every 20 s, a recording every minute. `usual` is what the new engine needed against
    the released one when the baseline was recorded. Returns (summary, problems)."""
    settings = dict(start_buffering=True, timeline_everywhere=True, encoder="nvenc", config_version=13)
    bench.open_window()
    engines, problems, samples = {}, [], []
    try:
        for name, package in (("new", bench.package), ("old", released)):
            engines[name] = cases.Engine(bench, "soak_" + name, None, settings, package=package)
            use_fast_cores(engines[name].process)
        for name, engine in engines.items():
            if not engine.watch(30, cases.buffering):
                return {}, [f"{name} engine did not start buffering"]
        began, step, gpu = time.monotonic(), 0, {}
        reader = futures.ThreadPoolExecutor(2)
        read_gpu = lambda: {n: (time.monotonic(), reader.submit(gpu_seconds, e.process)) for n, e in engines.items()}
        while time.monotonic() - began < seconds:
            # The engine drops a client that stops reading its events, so never sit still for five seconds.
            while (left := began + step * 5 - time.monotonic()) > 0:
                for engine in engines.values():
                    engine.status()
                time.sleep(min(1, left))
            for name, engine in engines.items():
                if engine.process.poll() is not None:
                    return {}, [f"{name} engine exited with {engine.process.returncode} after {time.monotonic() - began:.0f} s"]
                if step % 4 == 3:
                    engine.do("buffer.save")
                if step % 12 == 5:
                    engine.do("recording.start")
                if step % 12 == 7:
                    engine.do("recording.stop")
                samples.append(dict(engine=name, at=round(time.monotonic() - began, 1), **usage(engine.process)))
            if step == seconds // 15:
                gpu["start"] = read_gpu()
            if step == seconds // 5 - 2:
                gpu["end"] = read_gpu()
            step += 1
        gpu = {when: {n: (at, read.result()) for n, (at, read) in reads.items()} for when, reads in gpu.items()}
        for engine in engines.values():
            engine.watch(4), engine.quit()
    finally:
        bench.close_window()
        for engine in engines.values():
            if engine.process.poll() is None:
                engine.process.kill()
    with open(bench.out / "soak.csv", "w", newline="") as out:
        writer = csv.DictWriter(out, samples[0].keys())
        writer.writeheader(), writer.writerows(samples)
    summary = {}
    for name, engine in engines.items():
        mine = [s for s in samples if s["engine"] == name]
        settled = [s for s in mine if s["at"] > seconds * 0.3]
        third = max(1, len(settled) // 3)
        log = engine.log()
        median = lambda key, part=settled: statistics.median(s[key] for s in part)
        (start, first), (end, last) = gpu["start"][name], gpu["end"][name]
        per_minute = lambda kind: round(60 * (last[kind] - first[kind]) / (end - start), 2)
        summary[name] = dict(
            gpu_seconds_per_minute=per_minute("draw"), encoder_seconds_per_minute=per_minute("encode"),
            cpu_seconds_per_minute=round(60 * (settled[-1]["cpu"] - settled[0]["cpu"]) / (settled[-1]["at"] - settled[0]["at"]), 2),
            working_set_mb=round(median("ws")), private_mb=round(median("private")),
            private_growth_mb=round(median("private", settled[-third:]) - median("private", settled[:third]), 1),
            handles=int(median("handles")), handle_growth=int(median("handles", settled[-third:]) - median("handles", settled[:third])),
            windows_objects=int(median("gdi") + median("user")),
            slow=len(re.findall("slow command", log)), stalled=len(re.findall("window thread stalled", log)))
    result = engines["new"].result()
    (bench.out / "soak.json").write_text(json.dumps(summary, indent=1), "utf-8")
    problems += result["problems"] + [f"{c} was refused" for c in result["refused"]] + [f"log error: {e}" for e in result["errors"]]
    if any(result["exits"]):
        problems.append(f"exit codes {result['exits']}")
    return summary, problems + judge(summary, usual)


COSTS = ("cpu_seconds_per_minute", "gpu_seconds_per_minute", "encoder_seconds_per_minute", "working_set_mb", "private_mb")


def shares(summary):
    return {key: round(summary["new"][key] / summary["old"][key], 2) for key in COSTS if key != "cpu_seconds_per_minute"}


def judge(summary, usual):
    new, old, wrong = summary["new"], summary["old"], []
    # (what, limit): the old engine's number plus the noise two runs of one build show.
    if not all(summary[name][key] > 0 for name in summary for key in COSTS):
        return [f"a cost was not measured: {summary}"]
    # shortcut: CPU time per minute moved between 0.56 and 1.42 of the last release's for one unchanged build, so this catches a doubling, not a
    # small rise. Tighten it when a steadier measure exists (processor cycles on an idle PC).
    for key, limit in (("cpu_seconds_per_minute", old["cpu_seconds_per_minute"] * 1.75 + 1),
                       ("gpu_seconds_per_minute", old["gpu_seconds_per_minute"] * 1.2 + 0.1),
                       ("encoder_seconds_per_minute", old["encoder_seconds_per_minute"] * 1.2 + 0.1), ("working_set_mb", old["working_set_mb"] * 1.1 + 15),
                       ("private_mb", old["private_mb"] * 1.1 + 15), ("private_growth_mb", max(12, old["private_growth_mb"] + 8)),
                       ("handles", old["handles"] * 1.1 + 40), ("handle_growth", max(15, old["handle_growth"] + 10)),
                       ("windows_objects", old["windows_objects"] + 30), ("slow", 0), ("stalled", 0)):
        if new[key] > limit:
            wrong.append(f"{key} {new[key]}, limit {limit:.1f} (last release {old[key]})")
    # Better than the last release is not enough: what this version already won must not be lost again.
    for key, share in shares(summary).items():
        if share > usual[key] * 1.25 + 0.05:
            wrong.append(f"{key} is {share} of the last release's, usually {usual[key]}")
    return wrong
