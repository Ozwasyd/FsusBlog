import json
import math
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
        ["/usr/bin/time", "-f", "RESOURCE %M %U %S", str(executables[mode]), *args],
        env=env, check=True, capture_output=True, text=True, timeout=180,
    )
    timings, ticks, reads = {}, {}, {}
    phase = None
    resources = None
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
        elif m := re.fullmatch(r"CPU_TICKS (\w+) (\d+)", line):
            ticks[m[1]] = int(m[2])
        elif m := re.fullmatch(r"MARK (\w+) END ([\d.]+) ms", line):
            timings[m[1]] = float(m[2])
            phase = None
        elif line.startswith("RESOURCE "):
            rss, user, system = line.split()[1:]
            resources = {"rss_kib": int(rss), "user_seconds": float(user), "system_seconds": float(system)}
    if set(timings) != set(PHASES) or set(ticks) != set(PHASES) or resources is None or not p.stdout.startswith("CHECK "):
        raise RuntimeError(f"Bad probe output: {p.stdout!r} {p.stderr!r}")
    return {"timings": timings, "cpu_ticks": ticks, "reads": reads, **resources, "check": p.stdout.strip()}


def block(args, mapping, order, expected):
    result = []
    for label in order:
        value = run(mapping[label], args)
        assert value["check"] == expected
        result.append((label, value))
    return result


def summarize(blocks, metric, phase):
    pairs = []
    values = {"A": [], "B": []}
    block_ratios = []
    for samples in blocks:
        per = {"A": [], "B": []}
        for label, sample in samples:
            per[label].append(sample[metric][phase])
            values[label].append(sample[metric][phase])
        for left, right in (samples[:2], samples[2:]):
            pair = dict((item[0], item[1][metric][phase]) for item in (left, right))
            pairs.append(pair)
        block_ratios.append(statistics.median(per["B"]) / statistics.median(per["A"]))
    ratios = [p["B"] / p["A"] for p in pairs]
    return {
        "A_median": statistics.median(values["A"]),
        "B_median": statistics.median(values["B"]),
        "paired_median_ratio": statistics.median(ratios),
        "ABBA_block_median_ratio": statistics.median(block_ratios),
        "B_wins": sum(p["B"] < p["A"] for p in pairs),
        "pairs": len(pairs),
        "pair_ratio_min": min(ratios),
        "pair_ratio_max": max(ratios),
        "absolute_pair_deviation_p90": sorted(abs(x - 1.0) for x in ratios)[math.ceil(len(ratios) * 0.90) - 1],
    }


def report(variant, args, blocks, controls):
    trace = {mode: run(mode, args, trace=True) for mode in executables}
    assert trace["base"]["check"] == trace["candidate"]["check"]
    expected = trace["base"]["check"]
    for phase in ("warm", "edit"):
        assert trace["base"]["reads"][phase]["bytes"] > 0
        assert trace["candidate"]["reads"][phase] == {"calls": 0, "bytes": 0}
    # One unmeasured warm-up per binary; every timed sample is a separate process.
    for mode in executables:
        assert run(mode, args)["check"] == expected
    result = {"AB": [], "AA_baseline": [], "AA_candidate": []}
    mappings = {
        "AB": {"A": "base", "B": "candidate"},
        "AA_baseline": {"A": "base", "B": "base"},
        "AA_candidate": {"A": "candidate", "B": "candidate"},
    }
    for i in range(blocks):
        order = "ABBA" if i % 2 == 0 else "BAAB"
        # A/A and B/B controls are intermixed with ABBA blocks on the same
        # runner to expose temporal drift rather than extrapolating an old run.
        names = ["AB"]
        if controls and i % 2 == 0:
            names += ["AA_baseline", "AA_candidate"] if i % 4 == 0 else ["AA_candidate", "AA_baseline"]
        for name in names:
            result[name].append(block(args, mappings[name], order, expected))
    summary = {
        name: {metric: {phase: summarize(samples, metric, phase) for phase in PHASES}
               for metric in ("timings", "cpu_ticks")}
        for name, samples in result.items() if samples
    }
    print(variant, json.dumps({"comparison": summary, "trace": trace}), flush=True)
    return {"trace": trace, "blocks": result, "comparison": summary}


# Predeclared 5% cold-build paired-median limit and targeted >=20% warm/edit
# improvements are unchanged. A/A controls and CPU ticks diagnose variance;
# they cannot waive the wall-time gate.
results = {}
for variant, args, blocks, controls in [
    ("forced-spool", ["1200", "800", "1", "0"], 8, False),
    ("default-over-capacity", ["9000", "2400", "33554432", "1"], 16, True),
]:
    results[variant] = report(variant, args, blocks, controls)
    output.write_text(json.dumps(results, indent=2))
for variant, result in results.items():
    comp = result["comparison"]["AB"]["timings"]
    assert comp["cold"]["paired_median_ratio"] <= 1.05, f"{variant}: cold build regression >5%"
    for phase in ("warm", "edit"):
        assert comp[phase]["paired_median_ratio"] <= 0.80, f"{variant}: {phase} improvement <20%"
