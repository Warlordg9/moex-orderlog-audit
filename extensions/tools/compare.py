"""Build, test and compare both replayers with isolated repeatable workloads."""
import argparse
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.dont_write_bytecode = True
from integrity import compare, digest, snapshot, unchanged

ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "tests/data"
MODES = {
    "baseline": [],
    "enhanced_audit": ["--audit-only"],
    "enhanced_features": [],
    "enhanced_full": ["--depth-every", "100", "--buckets", "5",
                      "--bucket-ticks", "4", "--sweep-qty", "120"],
}


def generate(path, count, symbols=4, depth=128):
    """Fixed four-symbol add/cancel flow with 128 initial levels on each side."""
    prices = [(symbol, side, 10000 - level if side == "B" else 10004 + level)
              for symbol in range(symbols) for side in ("B", "S") for level in range(depth)]
    live = {}
    with path.open("w", encoding="ascii", newline="\n") as out:
        out.write("NO,SECCODE,BUYSELL,TIME,ORDERNO,ACTION,PRICE,VOLUME,TRADENO,TRADEPRICE\n")
        for index in range(count):
            no = index + 1
            group, slot = divmod(index, len(prices))
            if group:
                slot = (slot * 357 + group * 13) % len(prices)
            code, side, ticks = prices[slot]
            if slot in live:
                action = 0
                order, volume = live.pop(slot)
            else:
                action = 1
                order, volume = no, 1 + (no * 13) % 80
                live[slot] = (order, volume)
            seconds, microseconds = divmod(index, 1_000_000)
            minutes, second = divmod(seconds, 60)
            hour, minute = divmod(minutes, 60)
            stamp = f"{10 + hour:02d}{minute:02d}{second:02d}{microseconds:06d}"
            out.write(f"{no},S{code},{side},{stamp},{order},{action},"
                      f"{ticks // 100}.{ticks % 100:02d},{volume},,\n")


def command_log(command, log):
    with log.open("wb") as stream:
        subprocess.run(command, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT,
                       env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"}, check=True)


def build(args):
    cmake = shutil.which("cmake")
    if not cmake:
        raise ValueError("CMake is required to build. Put cmake and ctest on PATH.")
    ctest = Path(cmake).with_name("ctest")
    results = []
    for name, source, exe in (("base", ROOT, "olv"), ("extension", ROOT / "extensions",
                                                       "olv_research")):
        build_dir = args.workdir / name
        configure = [cmake, "-S", source, "-B", build_dir, "-DCMAKE_BUILD_TYPE=Release"]
        if name == "base":
            for var, value in (("GOOGLETEST", args.gtest_source),
                               ("BENCHMARK", args.benchmark_source)):
                if value:
                    configure.append(f"-DFETCHCONTENT_SOURCE_DIR_{var}={value.resolve()}")
        command_log(configure, args.workdir / f"{name}-configure.log")
        command_log([cmake, "--build", build_dir, "--parallel", str(args.jobs)],
                    args.workdir / f"{name}-build.log")
        command_log([ctest, "--test-dir", build_dir, "--output-on-failure"],
                    args.workdir / f"{name}-ctest.log")
        results.append(build_dir / exe)
    return results


def timed(command, stderr_path):
    with stderr_path.open("wb") as err:
        with subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=err) as child:
            _, status, usage = os.wait4(child.pid, 0)
            child.returncode = os.waitstatus_to_exitcode(status)
    if child.returncode:
        raise RuntimeError(f"{command[0]} exited {child.returncode}. See {stderr_path}")
    rss_bytes = usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024)
    return usage.ru_utime, usage.ru_stime, rss_bytes


def aggregate(samples, events):
    wall = [s["wall_s"] for s in samples]
    center = statistics.median(wall)
    return {
        "median_wall_s": center,
        "min_wall_s": min(wall),
        "max_wall_s": max(wall),
        "mad_wall_s": statistics.median(abs(t - center) for t in wall),
        "events_per_s": events / center,
        "median_peak_rss_bytes": statistics.median(s["peak_rss_bytes"] for s in samples),
        "max_peak_rss_bytes": max(s["peak_rss_bytes"] for s in samples),
        "median_cpu_s": statistics.median(s["user_s"] + s["system_s"] for s in samples),
        "median_cpu_pct": statistics.median(s["cpu_pct"] for s in samples),
    }


def output_hashes(path):
    return {file.name: digest(file) for file in sorted(path.iterdir()) if file.is_file()}


def dataset(args, executables, name, path, input_options):
    case = args.workdir / name
    case.mkdir()
    commands = {}
    for mode, flags in MODES.items():
        exe = executables[0] if mode == "baseline" else executables[1]
        commands[mode] = [exe, path, *input_options, "--source-id", name, *flags]
    sample = {mode: [] for mode in commands}
    references = {}
    research_hashes = {}
    report = None
    events = None
    previous = None
    for round_id in range(args.repeat + 1):
        # One unmeasured warm-up, then rotate execution order to mitigate drift.
        ordered = list(commands)
        shift = round_id % len(ordered)
        for mode in ordered[shift:] + ordered[:shift]:
            with tempfile.TemporaryDirectory(dir=case) as temp:
                output = Path(temp) / "report"
                cmd = [*commands[mode], "--out", output]
                start = time.perf_counter()
                user, system, rss = timed(cmd, case / f"{mode}.stderr")
                wall = time.perf_counter() - start
                audit = output if mode == "baseline" else output / "audit"
                hashes = output_hashes(audit)
                if previous is not None and hashes != previous:
                    raise ValueError(f"{name} / {mode}: baseline audit bytes differ")
                previous = hashes
                if mode == "baseline":
                    quality = json.loads((audit / "quality_report.json").read_text())
                    events = quality["parsed"]
                    references = {"audit_hashes": hashes, "quality": quality}
                if mode.startswith("enhanced"):
                    top = output_hashes(output)
                    if mode in research_hashes and top != research_hashes[mode]:
                        raise ValueError(f"{name} / {mode}: nondeterministic research output")
                    research_hashes[mode] = top
                if mode == "enhanced_full" and round_id == 0:
                    report = json.loads((output / "research_report.json").read_text())
                    if args.keep_examples:
                        shutil.copytree(output, case / "example")
                if round_id:
                    sample[mode].append({"wall_s": wall, "user_s": user, "system_s": system,
                                         "cpu_pct": 100 * (user + system) / wall,
                                         "peak_rss_bytes": rss})
    aggregated = {mode: aggregate(values, events) for mode, values in sample.items()}
    baseline = aggregated["baseline"]
    for values in aggregated.values():
        ratio = baseline["median_wall_s"] / values["median_wall_s"]
        values["speedup_vs_baseline"] = ratio
        values["time_reduction_pct"] = 100 * (1 - 1 / ratio)
        values["throughput_change_pct"] = 100 * (ratio - 1)
    return {"file": path.name, "input_options": list(map(str, input_options)),
            "input_sha256": digest(path), "input_bytes": path.stat().st_size, "events": events,
            **references, "research_hashes": research_hashes, "research": report,
            "raw": sample, "aggregate": aggregated}


def summary(results):
    lines = [
        "| Dataset | Mode | Median s | MAD s | Events/s | Peak RSS median MiB | CPU % | Speedup |",
        "|---|---|---:|---:|---:|---:|---:|---:|",
    ]
    for name, dataset_result in results.items():
        for mode, v in dataset_result["aggregate"].items():
            lines.append(f"| {name} | {mode} | {v['median_wall_s']:.5f} | {v['mad_wall_s']:.5f} | "
                         f"{v['events_per_s']:,.0f} | {v['median_peak_rss_bytes'] / 2**20:.2f} | "
                         f"{v['median_cpu_pct']:.1f} | {v['speedup_vs_baseline']:.3f} |")
    return "\n".join(lines) + "\n"


def git_status():
    return subprocess.check_output(["git", "--no-optional-locks", "status", "--porcelain=v1"],
                                   cwd=ROOT, text=True)


def environment():
    def probe(cmd):
        result = subprocess.run(cmd, text=True, capture_output=True)
        return result.stdout.strip() if result.returncode == 0 else None

    env = {"platform": platform.platform(), "machine": platform.machine(),
           "python": platform.python_version(), "cpu_count": os.cpu_count(),
           "cxx_on_path": probe(["c++", "--version"]),
           "cmake_on_path": probe(["cmake", "--version"]) if shutil.which("cmake") else None}
    if sys.platform == "darwin":
        env["hostinfo"] = probe(["hostinfo"])
        env["cpu_brand"] = probe(["sysctl", "-n", "machdep.cpu.brand_string"])
    else:
        env["meminfo"] = Path("/proc/meminfo").read_text().splitlines()[0]
        env["cpu_model"] = next((line for line in Path("/proc/cpuinfo").read_text().splitlines()
                                 if line.startswith("model name")), None)
    return env


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workdir", type=Path, required=True, help="new directory outside repo")
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--enhanced", type=Path)
    parser.add_argument("--gtest-source", type=Path)
    parser.add_argument("--benchmark-source", type=Path)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--sizes", type=int, nargs="+", default=[25_000, 250_000])
    parser.add_argument("--input", type=Path, help="optional canonical single-day Type A CSV")
    step = parser.add_mutually_exclusive_group()
    step.add_argument("--step", default="0.01")
    step.add_argument("--instruments", type=Path)
    parser.add_argument("--manifest", type=Path)
    parser.add_argument("--boundaries", type=Path)
    parser.add_argument("--keep-examples", action="store_true")
    args = parser.parse_args()
    if bool(args.baseline) != bool(args.enhanced):
        parser.error("provide both prebuilt executables or neither")
    if args.repeat < 3 or args.jobs < 1 or any(not 0 < n <= 40_000_000_000 for n in args.sizes):
        parser.error("need 3+ repetitions, positive jobs and sizes within generator time range")
    if len(set(args.sizes)) != len(args.sizes):
        parser.error("synthetic sizes must be distinct")
    if not args.input and (args.instruments or args.manifest or args.boundaries or args.step != "0.01"):
        parser.error("input-specific flags require --input")
    args.workdir = args.workdir.resolve()
    if args.workdir == ROOT or ROOT in args.workdir.parents:
        parser.error("--workdir must be outside this repository")
    args.workdir.mkdir(parents=True)
    before = snapshot(ROOT)
    status_before = git_status()
    try:
        executables = ([args.baseline.resolve(), args.enhanced.resolve()]
                       if args.baseline else build(args))
        results = {"fixture": dataset(args, executables, "fixture", FIXTURES / "sample_orderlog.csv",
                                     ["--instruments", FIXTURES / "sample_instruments.csv"])}
        for count in args.sizes:
            name = f"synthetic_{count}"
            path = args.workdir / f"{name}.csv"
            generate(path, count)
            results[name] = dataset(args, executables, name, path, ["--step", "0.01"])
        if args.input:
            opts = (["--instruments", args.instruments.resolve()] if args.instruments
                    else ["--step", args.step])
            for flag, value in (("--manifest", args.manifest), ("--boundaries", args.boundaries)):
                if value:
                    opts += [flag, value.resolve()]
            results["external"] = dataset(args, executables, "external",
                                          args.input.resolve(), opts)
        data = {"environment": environment(), "warmups": 1, "repetitions": args.repeat,
                "prebuilt": bool(args.baseline), "mode_flags": MODES, "datasets": results}
        (args.workdir / "comparison.json").write_text(json.dumps(data, indent=2) + "\n")
        rendered = summary(results)
        (args.workdir / "comparison.md").write_text(rendered)
        print(rendered)
    finally:
        integrity = compare(before, snapshot(ROOT))
        integrity.update({"git_status_before": status_before, "git_status_after": git_status()})
        (args.workdir / "integrity.json").write_text(json.dumps(integrity, indent=2) + "\n")
        if not unchanged(integrity) or integrity["git_status_after"] != status_before:
            raise RuntimeError("Repository changed during benchmark. See integrity.json")


if __name__ == "__main__":
    main()
