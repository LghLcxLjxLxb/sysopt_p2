#!/usr/bin/env python3
import argparse
import re
import statistics
from pathlib import Path

# 基于benchmark_output.txt文件分析优化前后的性能差异（主要还是tps）

LINE_RE = re.compile(
    r"\[\s*(?P<sec>\d+)s\s*\].*?"
    r"tps:\s*(?P<tps>[0-9.]+).*?"
    r"lat \(ms,95%\):\s*(?P<p95>[0-9.]+)"
)


def pct(values, percent):
    if not values:
        return 0.0
    values = sorted(values)
    idx = int(round((percent / 100.0) * (len(values) - 1)))
    return values[idx]


def summarize(samples, begin, end):
    rows = [(s, t, p) for s, t, p in samples if s >= begin and (end is None or s <= end)]
    if not rows:
        return None
    tps = [t for _, t, _ in rows]
    p95 = [p for _, _, p in rows]
    return {
        "begin": rows[0][0],
        "end": rows[-1][0],
        "n": len(rows),
        "tps_avg": statistics.fmean(tps),
        "tps_median": statistics.median(tps),
        "tps_min": min(tps),
        "tps_max": max(tps),
        "tps_stdev": statistics.pstdev(tps) if len(tps) > 1 else 0.0,
        "p95_avg": statistics.fmean(p95),
        "p95_median": statistics.median(p95),
        "tps_p10": pct(tps, 10),
        "tps_p90": pct(tps, 90),
    }


def parse(path):
    samples = []
    for line in Path(path).read_text(errors="replace").splitlines():
        m = LINE_RE.search(line)
        if not m:
            continue
        samples.append((int(m.group("sec")), float(m.group("tps")), float(m.group("p95"))))
    return samples


def print_summary(name, stats):
    if not stats:
        print(f"{name:>14}: no samples")
        return
    print(
        f"{name:>14}: {stats['begin']:>4}-{stats['end']:<4} "
        f"n={stats['n']:<4} "
        f"tps_avg={stats['tps_avg']:.2f} "
        f"tps_med={stats['tps_median']:.2f} "
        f"tps_p10={stats['tps_p10']:.2f} "
        f"tps_p90={stats['tps_p90']:.2f} "
        f"p95_avg_ms={stats['p95_avg']:.3f}"
    )


def main():
    parser = argparse.ArgumentParser(description="Summarize sysbench report-interval output.")
    parser.add_argument("file", help="benchmark_output.txt")
    parser.add_argument("--stable-start", type=int, default=200)
    parser.add_argument("--stable-end", type=int, default=600)
    parser.add_argument("--block", type=int, default=50)
    args = parser.parse_args()

    samples = parse(args.file)
    if not samples:
        raise SystemExit(f"no sysbench interval samples found in {args.file}")

    print(f"file: {args.file}")
    print_summary("all", summarize(samples, 1, None))
    print_summary("early 1-10", summarize(samples, 1, 10))
    print_summary("stable", summarize(samples, args.stable_start, args.stable_end))

    print("\nblocks:")
    first = samples[0][0]
    last = samples[-1][0]
    begin = first
    while begin <= last:
        end = min(begin + args.block - 1, last)
        print_summary(f"{begin}-{end}", summarize(samples, begin, end))
        begin += args.block


if __name__ == "__main__":
    main()
