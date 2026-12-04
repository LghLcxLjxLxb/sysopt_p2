#!/usr/bin/env python3
"""Validate or run one archived XOBO multi-workload experiment."""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from scripts.workloads.config import ConfigError, load_workload_config
from scripts.workloads.runner import run_experiment, validate_dependencies


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--config", required=True, type=Path)
    parser.add_argument("--mode", required=True, choices=("base", "xobo"))
    parser.add_argument("--run", required=True, type=int)
    parser.add_argument("--results-dir", type=Path)
    parser.add_argument("--tracer", default=Path("build/bin/Tracer"), type=Path)
    parser.add_argument("--topk", default=1000, type=int)
    parser.add_argument("--check-only", action="store_true")
    args = parser.parse_args()
    if args.run <= 0 or args.topk < 0:
        parser.error("--run must be positive and --topk must be non-negative")
    try:
        config = load_workload_config(args.config)
    except ConfigError as error:
        parser.error(str(error))
    errors = validate_dependencies(config, args.mode, args.tracer.resolve())
    if errors:
        for error in errors:
            print(f"ERROR: {error}")
        return 2
    if args.check_only:
        print(f"OK: {config['workload']['name']} {args.mode} dependencies are ready")
        return 0
    results_dir = args.results_dir or Path(config["directories"]["results_dir"])
    paths = run_experiment(config,
                           args.mode,
                           args.run,
                           results_dir,
                           args.tracer,
                           args.topk)
    print(paths.benchmark)
    print(paths.server_log)
    print(paths.metadata)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
