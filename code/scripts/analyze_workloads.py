#!/usr/bin/env python3
"""Compare archived BASE and XOBO workload benchmark runs."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from scripts.workloads.analysis import (
    analyze_benchmark,
    analyze_lbr_profile,
    compare_runs,
    parse_xobo_log,
)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--format", required=True, choices=("sysbench", "pgbench", "ycsb"))
    parser.add_argument("--base", required=True, nargs="+", type=Path)
    parser.add_argument("--xobo", required=True, nargs="+", type=Path)
    parser.add_argument("--xobo-log", nargs="*", type=Path, default=[])
    parser.add_argument("--lbr-profile", type=Path)
    args = parser.parse_args()

    base = [analyze_benchmark(path.read_text(encoding="utf-8", errors="replace"), args.format)
            for path in args.base]
    xobo = [analyze_benchmark(path.read_text(encoding="utf-8", errors="replace"), args.format)
            for path in args.xobo]
    if any(result["throughput"] is None for result in base + xobo):
        parser.error("one or more benchmark files do not contain a final throughput value")
    comparison = compare_runs([result["throughput"] for result in base],
                              [result["throughput"] for result in xobo])
    payload = {
        "base_runs": base,
        "xobo_runs": xobo,
        "comparison": comparison,
        "xobo_statistics": [
            parse_xobo_log(path.read_text(encoding="utf-8", errors="replace"))
            for path in args.xobo_log
        ],
        "lbr_profile": (
            analyze_lbr_profile(args.lbr_profile.read_text(encoding="utf-8", errors="replace"))
            if args.lbr_profile else None
        ),
    }
    print(json.dumps(payload, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
