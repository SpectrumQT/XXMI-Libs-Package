"""Run after build.bat with the reference and candidate d3d11.dll paths."""
import argparse
import difflib
import os
from itertools import islice
from pathlib import Path
import re
import shutil
from statistics import median
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
COMMON = HERE.parents[1] / "common"
DEPENDENCIES = COMMON.parents[2] / "Dependencies"
FRAMES = 12


def prepare(directory, dll, level, hunting, options="", *, spike_threshold=0, fingerprints=False,
            capture_parent=None):
    directory.mkdir()
    shutil.copy2(dll, directory / "d3d11.dll")
    for library in ("d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
        shutil.copy2(DEPENDENCIES / library, directory)
    shutil.copy2(os.environ.get("XXMI_DX11_HARNESS", HERE / "bin" / "harness.exe"), directory / "harness.exe")
    capture = [] if capture_parent is None else [
        "Hunting.analyse_frame=NO_VK_F24", f"Hunting.analyse_directory={capture_parent.as_posix()}"]
    subprocess.run([sys.executable, COMMON / "make_ini.py", directory / "d3dx.ini",
                    "Loader.target=harness.exe", "Loader.require_admin=false",
                    "System.config_initialization_delay=-1", "System.check_foreground_window=0",
                    f"Logging.log_level={level}", f"Logging.spike_log_threshold={spike_threshold}",
                    f"Hunting.hunting={hunting}", f"Hunting.capture_shader_fingerprints={int(fingerprints)}",
                    f"Hunting.analyse_options={options}", "Hunting.verbose_overlay=0", *capture], check=True)


def run(directory, arguments, output):
    result = subprocess.run([directory / "harness.exe", *arguments], cwd=directory,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=180)
    (directory / output).write_bytes(result.stdout)
    if result.returncode:
        raise RuntimeError(f"{directory}: {result.stdout.decode(errors='replace')}")
    return result.stdout.decode(errors="replace")


def normalize_pointers(lines):
    aliases = {}

    def replace(match):
        address = int(match[0], 16)
        if not address:
            return "NULL"
        return aliases.setdefault(address, f"ptr{len(aliases)}")

    address = r"(?:0x|(?<=@)|(?<=pInputLayout=)|(?<=unknown resource ))[0-9a-fA-F]{16}\b"
    return [re.sub(address, replace, line) for line in lines]


def compare(label, reference, candidate):
    if reference != candidate:
        diff = difflib.unified_diff(reference, candidate, "reference", "candidate", n=1)
        raise AssertionError(f"{label}\n" + "\n".join(islice(diff, 20)))


def replay(directory, case):
    capture = case in ("single", "hold")
    run(directory, ["warp", "analysis-keys" if capture else "log-markers", f"frames={FRAMES}",
                    "warmup=2", "scenery=3", "materials=3", "passes=2", "ui=2", "text=0-11"], "run.txt")
    results = {name: (directory / name).read_text().splitlines() for name in ("frames.txt", "trace.txt")}
    assert len(results["frames.txt"]) == FRAMES and all(int(row.split()[5]) > 0 for row in results["frames.txt"])
    assert results["trace.txt"] and not list(directory.rglob("FrameAnalysis-*"))
    results["trace.txt"] = normalize_pointers(results["trace.txt"])
    threads = {}
    results["trace.txt"] = [re.sub(r"(?<= thread )\d+$", lambda m: threads.setdefault(m[0], f"tid{len(threads)}"), line)
                            for line in results["trace.txt"]]
    debug = directory / "d3d11_log.txt"
    if case == "debug":
        logs = {"debug": []}
        in_frame = False
        for line in debug.read_text(errors="replace").splitlines():
            if re.search(r"SampleMask:900\d{3}\)", line):
                in_frame = True
            if in_frame or line.startswith("FrameAnalysisContext("):
                logs["debug"].append(line)
            if re.search(r"SampleMask:910\d{3}\)", line):
                in_frame = False
    else:
        assert not debug.exists()
        logs = {}
    if capture:
        for i in (1, 2):
            name = f"capture-{i}"
            logs[name] = (directory / name / "log.txt").read_text().splitlines()
            assert any(" hash=" in line for line in logs[name])
    else:
        assert not list(directory.glob("capture-*"))
    for name, lines in logs.items():
        first = 4 if name == "capture-1" else 8
        frames = range(FRAMES) if case == "debug" else range(first, first + (2 if case == "hold" else 1))
        expected = [base + frame for frame in frames for base in (900000, 910000)]
        markers = [int(m[1]) for line in lines if (m := re.search(r"SampleMask:(9[01]\d{4})\)", line))]
        assert markers == expected, (name, markers, expected)
        results[name] = normalize_pointers(lines)
    return results


def bench(root, dlls, pairs):
    directories = [root / "bench-ref", root / "bench-new"]
    for directory, dll in zip(directories, dlls):
        prepare(directory, dll, "disabled", 2)
    samples = [[], []]
    for pair in range(pairs):
        for index in (pair % 2, 1 - pair % 2):
            output = run(directories[index], ["frames=1400", "warmup=200", "scenery=400",
                         "materials=48", "passes=3", "ui=60"], f"run-{pair+1}.txt")
            sample = re.search(r"frame ([\d.]+) ms median, [\d.]+ mean, [\d.]+ best tenth, ([\d.]+) p99", output)
            samples[index].append(tuple(map(float, sample.groups())))
        print(f"pair {pair+1} median/p99 ms: {samples[0][-1]} -> {samples[1][-1]}", flush=True)
    for i, name in enumerate(("median", "p99")):
        ref, new = ([s[i] for s in group] for group in samples)
        gain = median((a - b) / a * 100 for a, b in zip(ref, new))
        print(f"{name}: {median(ref):.4f} -> {median(new):.4f} ms, paired reduction {gain:.2f}%")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--bench-pairs", type=int, default=0)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="fa-") as temp:
        root = Path(temp)
        try:
            check(root, args)
        except Exception:
            try:
                diagnostics = Path(tempfile.mkdtemp(prefix="fa-failure-"))
                print(f"Frame analysis diagnostics: {diagnostics}", file=sys.stderr, flush=True)
                for log in root.rglob("*.txt"):
                    target = diagnostics / log.relative_to(root)
                    target.parent.mkdir(parents=True, exist_ok=True)
                    log.replace(target)
            except OSError as error:
                print(f"Could not preserve all diagnostics: {error}", file=sys.stderr)
            raise


def check(root, args):
    dlls = (args.reference.resolve(), args.candidate.resolve())
    for name, parent, option in (("nested", Path("Dumps/Frames"), ""), ("shared", root / "External", "share_dupes")):
        directory = root / name
        prepare(directory, dlls[1], "disabled", 1, f"dump_cb buf {option}", capture_parent=parent)
        run(directory, ["warp", "frames=7", "warmup=2", "scenery=3", "materials=3"], "run.txt")
        capture, = (directory / parent).glob("FrameAnalysis-*")
        deduped = capture.parent / "FrameAnalysisDeduped" if option else capture / "deduped"
        buffer = next(capture.glob("*.buf"))
        assert any(buffer.samefile(path) for path in deduped.iterdir()), buffer

    # A wait during DLL teardown can outlive the spike profiler's caller table.
    shutdown = root / "spike-shutdown"
    prepare(shutdown, dlls[1], "disabled", 2, spike_threshold=1)
    run(shutdown, ["warp", "frames=12", "warmup=2", "scenery=3", "materials=3"], "run.txt")
    for case in ("single", "hold", "debug", "disabled"):
        runs = []
        for variant, dll in zip(("ref", "new"), dlls):
            directory = root / f"{case}-{variant}"
            prepare(directory, dll, "debug" if case == "debug" else "disabled",
                    1 if case in ("single", "hold") else 2, "hold" if case == "hold" else "")
            runs.append(replay(directory, case))
        for name, reference in runs[0].items():
            compare(f"{case} {name}", reference, runs[1][name])
        print(case, {name: len(lines) for name, lines in runs[0].items()}, flush=True)
    if args.bench_pairs:
        bench(root, dlls, args.bench_pairs)


if __name__ == "__main__":
    main()
