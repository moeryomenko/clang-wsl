#!/usr/bin/env python3
"""Measure baseline clang-tidy and wsl-style on four immutable inputs (Linux)."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import statistics
import subprocess
import sys
import tarfile
import time
import urllib.request

LLVM_REV = "2078da43e25a4623cab2d0d60decddf709aaea28"
INPUTS = {
    "JSON.cpp": (
        f"https://raw.githubusercontent.com/llvm/llvm-project/{LLVM_REV}/llvm/lib/Support/JSON.cpp",
        "ee018956f32e6d361a3b38b516367c6ca62dcdfddcc954d74e9efca0152b4cde",
    ),
    "liburing.tar.gz": (
        "https://codeload.github.com/axboe/liburing/tar.gz/08468cc3830185c75f9e7edefd88aa01e5c2f8ab",
        "1679f29b086a7c1cf217aff92bc192dae9f3ed3de82a70848b93dc82494c75b8",
    ),
    "fmt.tar.gz": (
        "https://codeload.github.com/fmtlib/fmt/tar.gz/40626af88bd7df9a5fb80be7b25ac85b122d6c21",
        "992216a0605e03f0373984ecad11158f42d8569782f1b2c84035272da10f0ff1",
    ),
    "stdexec.tar.gz": (
        "https://codeload.github.com/NVIDIA/stdexec/tar.gz/cf46329fe04126aeea2a3f522762b4a2b8372970",
        "6c0591b15c88c28692c1054ae79084a60c1c41c94d3399330141db13295cfeef",
    ),
}


def verified_inputs(root, offline):
    root.mkdir(parents=True, exist_ok=True)
    sources = {}
    for filename, (url, digest) in INPUTS.items():
        path = root / filename
        if not path.exists():
            if offline:
                raise RuntimeError(f"missing benchmark input {path}")
            urllib.request.urlretrieve(url, path)
        if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
            raise RuntimeError(f"unexpected SHA-256 for {path}")
        if filename.endswith(".tar.gz"):
            with tarfile.open(path) as archive:
                archive.extractall(root / "sources", filter="data")
                prefix = archive.getmembers()[0].name
                sources[filename.removesuffix(".tar.gz")] = root / "sources" / prefix
    return sources


def sample(command, directory):
    start = time.perf_counter_ns()
    with subprocess.Popen(command, cwd=directory, stdout=subprocess.DEVNULL) as process:
        _, status, usage = os.wait4(process.pid, 0)
        process.returncode = os.waitstatus_to_exitcode(status)
        if process.returncode != 0:
            raise RuntimeError(f"command exited {process.returncode}: {command}")
    return ((time.perf_counter_ns() - start) / 1e6, usage.ru_maxrss)


def summarize(samples):
    elapsed, rss = zip(*samples)
    return {
        "median_ms": round(statistics.median(elapsed), 2),
        "p95_ms": round(sorted(elapsed)[math.ceil(len(elapsed) * 0.95) - 1], 2),
        "median_rss_kib": round(statistics.median(rss), 2),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--llvm", type=Path, required=True, help="Pinned LLVM installation prefix")
    parser.add_argument("--plugin", type=Path, required=True)
    parser.add_argument("--workspace", type=Path, required=True)
    parser.add_argument("--samples", type=int, default=15)
    parser.add_argument("--offline", action="store_true", help="Use verified cached input archives")
    opts = parser.parse_args()
    if platform.system() != "Linux" or opts.samples < 2:
        parser.error("Linux and at least two samples are required")
    root, llvm, plugin = opts.workspace.resolve(), opts.llvm.resolve(), opts.plugin.resolve()
    sources = verified_inputs(root, opts.offline)
    uring, fmt, stdexec = (sources[name] for name in ("liburing", "fmt", "stdexec"))
    subprocess.run(["sh", "./configure"], cwd=uring, stdout=sys.stderr, check=True)
    tidy = str(llvm / "bin/clang-tidy")
    clang = str(llvm / "bin/clang")
    version = subprocess.check_output([tidy, "--version"], text=True).strip()
    if "LLVM version 21.1.8" not in version:
        raise RuntimeError(f"benchmark requires LLVM 21.1.8, found {version}")
    cases = {
        "LLVM": (root / "JSON.cpp", ["-std=c++20", "-I" + str(llvm / "include")]),
        "liburing": (uring / "src/setup.c", ["-std=gnu17", "-I" + str(uring / "src/include"),
                                            "-include", str(uring / "config-host.h")]),
        "fmt": (fmt / "src/format.cc", ["-std=c++20", "-I" + str(fmt / "include")]),
        "stdexec": (stdexec / "examples/hello_world.cpp",
                    ["-std=c++23", "-I" + str(stdexec / "include")]),
    }
    report = {"host": platform.platform(), "clang_tidy": version, "samples": opts.samples,
              "plugin_sha256": hashlib.sha256(plugin.read_bytes()).hexdigest(),
              "inputs": INPUTS, "workloads": {}}
    for name, (source, flags) in cases.items():
        common = [tidy, "--quiet", "--config={}", str(source), "--", *flags]
        baseline = [clang, "-fsyntax-only", *flags, str(source)]
        analyzed = [common[0], f"--load={plugin}", "--checks=-*,wsl-style", *common[1:]]
        # Exclude first-run caching effects and alternate the order of samples.
        for command in [baseline, analyzed]:
            subprocess.run(command, cwd=root, stdout=subprocess.DEVNULL, check=True)
        measurements = [[], []]
        for index in range(opts.samples):
            for entry in (index % 2, 1 - index % 2):
                measurements[entry].append(sample((baseline, analyzed)[entry], root))
        base, wsl = map(summarize, measurements)
        report["workloads"][name] = {
            "baseline": base,
            "plugin": wsl,
            "overhead_pct": {key: round(100 * (wsl[key] / base[key] - 1), 2) for key in base},
            "commands": {"baseline": baseline, "plugin": analyzed},
        }
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
