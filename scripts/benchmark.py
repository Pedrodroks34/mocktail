#!/usr/bin/env python3
"""Measure frame pacing and compare builds.

  benchmark.py run OUT_DIR [--seconds N] [--scenario NAME] -- COMMAND...
  benchmark.py report FRAMES.csv [--skip SECONDS]
  benchmark.py compare --a DIR... --b DIR...
  benchmark.py selftest
"""
import argparse
import csv
import glob
import hashlib
import json
import math
import os
import platform
import statistics
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
UNSTABLE = {"focus_lost", "focus_gained", "minimized", "restored", "resized"}
# The two sides must agree on these. Revision and options may differ: they are
# what is being compared.
SCENARIO_KEYS = ("scenario", "cpu", "gpu", "driver", "session", "seconds")


def frame_metrics(times_ns):
    gaps = sorted((b - a) / 1e6 for a, b in zip(times_ns, times_ns[1:]))
    if not gaps:
        return None
    at = lambda q: gaps[min(len(gaps) - 1, int(len(gaps) * q))]
    worst = gaps[-max(1, len(gaps) // 100):]
    return {
        "frames": len(gaps),
        "fps": 1000 * len(gaps) / sum(gaps),
        "low1": 1000 / statistics.mean(worst),
        "p50_ms": at(0.50),
        "p95_ms": at(0.95),
        "p99_ms": at(0.99),
        "max_ms": gaps[-1],
        "over_16_7": sum(g > 16.7 for g in gaps),
        "over_33_3": sum(g > 33.3 for g in gaps),
    }


def read_frames(path):
    frames, events, dropped = [], [], 0
    with open(path, newline="") as file:
        for row in csv.reader(file):
            if len(row) != 2 or row[0] == "monotonic_ns":
                continue
            if row[0] == "dropped":
                dropped = int(row[1])
            elif row[1] == "present":
                frames.append(int(row[0]))
            else:
                events.append((int(row[0]), row[1]))
    return sorted(frames), events, dropped


def report(path, skip=0.0, settle=1.0):
    """Raw metrics, and the same without warm-up and window changes."""
    frames, events, dropped = read_frames(path)
    result = {"raw": frame_metrics(frames), "dropped": dropped, "events": events}
    if not frames:
        return result
    start = frames[0] + int(skip * 1e9)
    cuts = [(t, t + int(settle * 1e9)) for t, name in events if name in UNSTABLE]
    # Split at each excluded span, so no interval bridges it.
    runs, current = [], []
    for t in frames:
        if t < start or any(a <= t <= b for a, b in cuts):
            if current:
                runs.append(current)
            current = []
        else:
            current.append(t)
    runs.append(current)
    gaps, clock = [0], 0
    for run in runs:
        for a, b in zip(run, run[1:]):
            clock += b - a
            gaps.append(clock)
    result["stable"] = frame_metrics(gaps)
    result["excluded_s"] = (frames[-1] - frames[0] - clock) / 1e9
    return result


def output(*command):
    try:
        return subprocess.run(command, cwd=ROOT, capture_output=True,
                              timeout=10).stdout.decode(errors="replace")
    except (OSError, subprocess.TimeoutExpired):
        return ""


def first(pattern):
    for path in sorted(glob.glob(pattern)):
        try:
            with open(path) as file:
                return file.read().strip()
        except OSError:
            continue
    return None


def manifest(seconds, scenario):
    cpu = next((line.split(":", 1)[1].strip()
                for line in (first("/proc/cpuinfo") or "").splitlines()
                if line.startswith("model name")), platform.machine())
    vulkan = output("vulkaninfo", "--summary")
    field = lambda name: next((line.split("=", 1)[1].strip()
                               for line in vulkan.splitlines()
                               if line.strip().startswith(name)), None)
    # Only the options that change speed, never the whole environment: it can
    # hold tokens.
    options = {k: v for k, v in os.environ.items()
               if k.startswith("MOCKTAIL_") and k.split("MOCKTAIL_", 1)[1] in (
                   "VSYNC", "FRAME_RATE_LIMIT", "PRESENT_MODE",
                   "GRAPHICS_BACKEND", "PHYSICS_WORKER_MODE", "GAMEMODE",
                   "MULTITHREADED_RENDERING")}
    return {
        "scenario": scenario,
        "seconds": seconds,
        "revision": output("git", "rev-parse", "HEAD").strip(),
        "diff_sha256": hashlib.sha256(
            output("git", "diff", "HEAD").encode()).hexdigest(),
        "cpu": cpu,
        "gpu": field("deviceName"),
        "driver": field("driverInfo"),
        "kernel": platform.release(),
        "session": "%s/%s" % (os.environ.get("XDG_SESSION_TYPE"),
                              os.environ.get("XDG_CURRENT_DESKTOP")),
        "options": options,
    }


def cpu_ticks():
    with open("/proc/stat") as file:
        rows = [line.split() for line in file if line[:3] == "cpu" and line[3] != " "]
    return [(sum(map(int, r[1:9])), int(r[4]) + int(r[5])) for r in rows]


def resident_mib(pid):
    try:
        with open("/proc/%d/statm" % pid) as file:
            return int(file.read().split()[1]) * os.sysconf("SC_PAGE_SIZE") >> 20
    except OSError:
        return None


def run(out, seconds, scenario, command):
    os.makedirs(out)
    environment = dict(os.environ)
    # run-unlimited sets this to 5000 ms, which would cut the sample short.
    environment.pop("MOCKTAIL_AUTO_EXIT_AFTER_PRESENT_MS", None)
    environment["MOCKTAIL_FRAME_TIMES"] = os.path.abspath(
        os.path.join(out, "frames.csv"))
    with open(os.path.join(out, "manifest.json"), "w") as file:
        json.dump(manifest(seconds, scenario), file, indent=1)
    samples, before = [], cpu_ticks()
    process = subprocess.Popen(command, env=environment)
    end = time.monotonic() + seconds
    try:
        while time.monotonic() < end and process.poll() is None:
            time.sleep(1)
            now = cpu_ticks()
            vram = first("/sys/class/drm/card*/device/mem_info_vram_used")
            samples.append({
                "monotonic_ns": time.monotonic_ns(),
                "cores_percent": [
                    round(100 * (1 - (i1 - i0) / max(1, t1 - t0)))
                    for (t0, i0), (t1, i1) in zip(before, now)],
                "gpu_percent": first("/sys/class/drm/card*/device/gpu_busy_percent"),
                "vram_mib": int(vram) >> 20 if vram else None,
                "rss_mib": resident_mib(process.pid),
            })
            before = now
    finally:
        early = process.poll()
        if early is None:
            process.terminate()
            try:
                process.wait(15)
            except subprocess.TimeoutExpired:
                process.kill()
        with open(os.path.join(out, "sensors.json"), "w") as file:
            json.dump(samples, file)
    if early is not None:
        sys.exit("the command ended early with status %d" % early)


def compare(side_a, side_b, manifests):
    """Per metric: medians, change in percent and a verdict.

    Noise is twice the standard error of the difference of the means.
    """
    for key in SCENARIO_KEYS:
        if len({json.dumps(m.get(key)) for m in manifests}) > 1:
            raise ValueError("the runs differ in " + key)
    if min(len(side_a), len(side_b)) < 2:
        raise ValueError("each side needs at least two runs to know the noise")
    result = {}
    for name, higher_is_better in (("fps", True), ("low1", True),
                                   ("p99_ms", False)):
        a, b = [m[name] for m in side_a], [m[name] for m in side_b]
        base = statistics.mean(a)
        change = 100 * (statistics.mean(b) - base) / base
        noise = 200 / base * math.sqrt(
            statistics.variance(a) / len(a) + statistics.variance(b) / len(b))
        verdict = "same"
        if abs(change) > noise:
            verdict = "better" if (change > 0) == higher_is_better else "worse"
        result[name] = {"a": statistics.median(a), "b": statistics.median(b),
                        "change_percent": change, "noise_percent": noise,
                        "verdict": verdict}
    return result


def selftest():
    import tempfile
    steady = frame_metrics([i * 5_000_000 for i in range(1001)])
    assert steady["fps"] == 200 and steady["low1"] == 200, steady
    # 990 gaps of 5 ms and 10 of 50 ms.
    times = [0]
    for i in range(1000):
        times.append(times[-1] + (50_000_000 if i % 100 == 0 else 5_000_000))
    spiky = frame_metrics(times)
    assert spiky["low1"] == 20 and spiky["over_33_3"] == 10, spiky
    assert abs(spiky["fps"] - 1000 / 5.45) < 1e-9, spiky

    with tempfile.NamedTemporaryFile("w", suffix=".csv") as file:
        file.write("monotonic_ns,event\n")
        for i in range(2001):
            # Focus is lost at 5 s; the next frame comes 500 ms later.
            t = i * 5_000_000 + (500_000_000 if i > 1000 else 0)
            file.write("%d,present\n" % t)
            if i == 1000:
                file.write("%d,focus_lost\n" % (t + 1))
        file.write("dropped,3\n")
        file.flush()
        cut = report(file.name)
    assert cut["raw"]["max_ms"] == 505 and cut["stable"]["max_ms"] == 5, cut
    assert cut["dropped"] == 3 and cut["excluded_s"] > 0.5, cut

    same = {"scenario": "x"}
    side = lambda *fps: [{"fps": f, "low1": f / 2, "p99_ms": 1000 / f} for f in fps]
    base = side(100, 101, 99)
    verdict = lambda other: compare(base, other, [same])["fps"]["verdict"]
    assert verdict(side(110, 111, 109)) == "better"
    assert verdict(side(100, 99, 101)) == "same"
    assert verdict(side(90, 91, 89)) == "worse"
    try:
        compare(base, base, [same, {"scenario": "y"}])
    except ValueError:
        pass
    else:
        raise AssertionError("mixed scenarios were accepted")
    print("ok")


def load(directory, skip):
    with open(os.path.join(directory, "manifest.json")) as file:
        described = json.load(file)
    metrics = report(os.path.join(directory, "frames.csv"), skip).get("stable")
    if metrics is None:
        sys.exit(directory + ": no frames")
    return metrics, described


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    commands = parser.add_subparsers(dest="action", required=True)
    p = commands.add_parser("run")
    p.add_argument("out")
    p.add_argument("--seconds", type=int, default=120)
    p.add_argument("--scenario", default="unnamed")
    p.add_argument("command", nargs="+")
    p = commands.add_parser("report")
    p.add_argument("frames")
    p.add_argument("--skip", type=float, default=30)
    p = commands.add_parser("compare")
    p.add_argument("--a", nargs="+", required=True)
    p.add_argument("--b", nargs="+", required=True)
    p.add_argument("--skip", type=float, default=30)
    commands.add_parser("selftest")
    args = parser.parse_args()
    if args.action == "run":
        run(args.out, args.seconds, args.scenario, args.command)
    elif args.action == "report":
        print(json.dumps(report(args.frames, args.skip), indent=1))
    elif args.action == "compare":
        a, b = ([load(d, args.skip) for d in side] for side in (args.a, args.b))
        try:
            result = compare([m for m, _ in a], [m for m, _ in b],
                             [d for _, d in a + b])
        except ValueError as error:
            sys.exit(str(error))
        print(json.dumps(result, indent=1))
        return any(v["verdict"] == "worse" for v in result.values())
    else:
        selftest()


if __name__ == "__main__":
    sys.exit(main())
