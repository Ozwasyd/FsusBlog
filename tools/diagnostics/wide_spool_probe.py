import json
import os
import re
import statistics
import subprocess
import sys
from pathlib import Path

baseline, candidate, probe, output = [Path(arg).resolve() for arg in sys.argv[1:]]
executables = {"base": baseline, "candidate": candidate}
PHASES = ("cold", "warm", "edit")


def run(mode, args, trace=False):
    env = os.environ.copy()
    if trace:
        env["LD_PRELOAD"] = str(probe)
    p = subprocess.run(
        ["/usr/bin/time", "-f", "RSS_KIB %M", str(executables[mode]), *args],
        env=env, check=True, capture_output=True, text=True, timeout=180,
    )
    timings, reads = {}, {}
    phase = None
    rss = None
    for line in p.stderr.splitlines():
        if line.startswith("MARK ") and line.endswith(" BEGIN"):
            phase = line.split()[1]
            reads[phase] = {"calls": 0, "bytes": 0}
        elif line.startswith("PREAD ") and phase is not None:
            count = int(line.split()[1])
            if count < 0:
                raise RuntimeError("Instrumented read failed")
            reads[phase]["calls"] += 1
            reads[phase]["bytes"] += count
        elif m := re.fullmatch(r"MARK (\w+) END ([\d.]+) ms", line):
            timings[m[1]] = float(m[2])
            phase = None
        elif line.startswith("RSS_KIB "):
            rss = int(line.split()[1])
    if set(timings) != set(PHASES) or rss is None or not p.stdout.startswith("CHECK "):
        raise RuntimeError(f"Bad probe output: {p.stdout!r} {p.stderr!r}")
    check = p.stdout.strip()
    return {"timings": timings, "reads": reads, "rss_kib": rss, "check": check}


def report(variant, args, repeats):
    trace = {mode: run(mode, args, trace=True) for mode in executables}
    assert trace["base"]["check"] == trace["candidate"]["check"]
    for phase in ("warm", "edit"):
        assert trace["base"]["reads"][phase]["bytes"] > 0
        assert trace["candidate"]["reads"][phase] == {"calls": 0, "bytes": 0}
    samples = {mode: [] for mode in executables}
    for i in range(repeats):
        for mode in ("base", "candidate") if i % 2 == 0 else ("candidate", "base"):
            val = run(mode, args)
            assert val["check"] == trace["base"]["check"]
            samples[mode].append(val)
    comparison = {}
    for phase in PHASES:
        b = [s["timings"][phase] for s in samples["base"]]
        c = [s["timings"][phase] for s in samples["candidate"]]
        paired_ratio = statistics.median(y / x for x, y in zip(b, c))
        comparison[phase] = {
            "base_median_ms": statistics.median(b),
            "candidate_median_ms": statistics.median(c),
            "paired_median_ratio": paired_ratio,
            "candidate_wins": sum(y < x for x, y in zip(b, c)),
            "pairs": repeats,
        }
    print(variant, json.dumps({"comparison": comparison, "trace": trace,
        "median_rss_kib": {mode: statistics.median(s["rss_kib"] for s in samples[mode]) for mode in executables}}),
        flush=True)
    return {"trace": trace, "samples": samples, "comparison": comparison}


# Both variants must remain actual disk-backed wide-only output. The second
# enables local output but exceeds its 64 MiB aggregate cap.
results = {}
for variant, args, repeats in [
    ("forced-spool", ["1200", "800", "1", "0"], 24),
    ("default-over-capacity", ["9000", "2400", "33554432", "1"], 12),
]:
    results[variant] = report(variant, args, repeats)
    output.write_text(json.dumps(results, indent=2))
# Predeclared paired median tolerance for cold builds and minimum improvement
# for the targeted warm cases. Raw/Gzip/Manifest and read volume are exact.
for variant, result in results.items():
    comp = result["comparison"]
    assert comp["cold"]["paired_median_ratio"] <= 1.05, f"{variant}: cold build regression >5%"
    for phase in ("warm", "edit"):
        assert comp[phase]["paired_median_ratio"] <= 0.80, f"{variant}: {phase} improvement <20%"
