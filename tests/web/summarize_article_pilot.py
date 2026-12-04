#!/usr/bin/env python3
"""Summarize paired browser traces while retaining the raw timing observations."""
from __future__ import annotations

import argparse
import collections
import json
import math
import pathlib
import statistics
import urllib.parse


def rounded(value: float) -> str:
    return str(round(value, 1)).removesuffix(".0")


def median(values) -> str:
    return rounded(statistics.median(values))


def latest(rows, match) -> str:
    windows = []
    for row in rows:
        entries = [entry for entry in row["resources"] if match(urllib.parse.urlparse(entry["url"]).path)]
        if entries:
            windows.append((min(entry["start"] for entry in entries), max(entry["end"] for entry in entries)))
    return f"{median(start for start, _ in windows)}–{median(end for _, end in windows)}" if windows else "—"


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=pathlib.Path)
    args = parser.parse_args()
    read = collections.defaultdict(list)
    edit = collections.defaultdict(list)
    pairs = collections.defaultdict(list)
    builds = set()
    browsers = set()
    for path in sorted(args.output.glob("*.json")):
        sample = json.loads(path.read_text())
        builds.add((sample["label"], sample["revision"]))
        browsers.add(sample["browser"])
        for row in sample["rows"]:
            key = (sample["pair"], "cover" if sample["cover"] else "plain", row["layout"], row["profile"])
            if row["scenario"] == "read":
                read[(*key, sample["label"])].append(row)
                pairs[(*key, sample["trial"])].append((sample["limb"], row["lcp"]["time"]))
            else:
                edit[(*key, sample["label"], row["intent"])].append(row["clickToEditableMs"])
    print("# Public article cold-navigation comparison\n")
    print("Chromium " + ", ".join(sorted(browsers)) + ". Every sample uses a fresh browser context.")
    for label, sha in sorted(builds):
        print(f"- {label} `{sha}`")
    print("\nResource windows show median first start through median last response end, in milliseconds. LCP URL paths and element tags come from Chromium's LCP entries.\n")
    print("| Pair | Fixture | Layout | Network | Build | n | LCP element / URL (counts) | LCP p50 | TTFB p50 | CSS | Fonts | Cover | JS bytes |")
    print("|---|---|---|---|---|---:|---|---:|---:|---:|---:|---:|---:|")
    for key, rows in sorted(read.items()):
        elements = collections.Counter(
            ((row["lcp"]["element"] or {}).get("tag", "?"),
             urllib.parse.urlparse(row["lcp"]["url"] or "").path) for row in rows)
        lcp_types = ", ".join(f"`{tag}{' ' + url if url else ''}` ×{count}" for (tag, url), count in elements.items())
        values = (*key, len(rows), lcp_types, median(row["lcp"]["time"] for row in rows),
                  median(row["navigation"]["ttfb"] for row in rows), latest(rows, lambda url: url.endswith(".css")),
                  latest(rows, lambda url: url.endswith((".woff", ".woff2", ".ttf"))),
                  latest(rows, lambda url: url.startswith("/public-media/")),
                  median(row["jsNetworkBytes"] for row in rows))
        print("| " + " | ".join(map(str, values)) + " |")
    aa = collections.defaultdict(list)
    for (pair, fixture, layout, profile, _), readings in pairs.items():
        if pair == "calibration" and len(readings) == 2:
            aa[(fixture, layout, profile)].append(abs(readings[0][1] - readings[1][1]))
    print("\n## A/A absolute LCP differences\n")
    for key, values in sorted(aa.items()):
        print(f"- {' / '.join(key)} — p50 {median(values)} ms, max {rounded(max(values))} ms, n={len(values)}")
    print("\n## Click to focused editable field\n")
    print("| Pair | Fixture | Layout | Network | Build | Intent | n | No focused input | p50 ms | p90 ms | Max ms |")
    print("|---|---|---|---|---|---|---:|---:|---:|---:|---:|")
    for key, attempts in sorted(edit.items()):
        values = sorted(value for value in attempts if value is not None)
        p90 = values[math.ceil(0.9 * len(values)) - 1] if values else None
        stats = (median(values), rounded(p90), rounded(max(values))) if values else ("—", "—", "—")
        print("| " + " | ".join(map(str, (*key, len(attempts), len(attempts) - len(values), *stats))) + " |")


if __name__ == "__main__":
    main()
