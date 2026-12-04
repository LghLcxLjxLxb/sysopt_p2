#!/usr/bin/env python3
"""Merge independent PostgreSQL XOBO LBR text profiles."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from scripts.workloads.postgres_lbr_profile import (
    merge_target_profiles,
    merge_weight_profiles,
    render_target_profile,
    render_weight_profile,
)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("profiles", nargs="+", type=Path)
    args = parser.parse_args()

    weight_paths = [path / "perf_script_sites.txt" for path in args.profiles]
    target_paths = [path / "lbr_indirect_call_site_targets.txt" for path in args.profiles]
    missing = [path for path in weight_paths + target_paths if not path.is_file()]
    if missing:
        parser.error("missing profile input: " + ", ".join(str(path) for path in missing))

    weights = merge_weight_profiles([
        path.read_text(encoding="utf-8") for path in weight_paths
    ])
    targets = merge_target_profiles([
        path.read_text(encoding="utf-8") for path in target_paths
    ])

    args.output_dir.mkdir(parents=True, exist_ok=True)
    (args.output_dir / "perf_script_sites.txt").write_text(
        render_weight_profile(weights), encoding="utf-8"
    )
    (args.output_dir / "lbr_indirect_call_site_targets.txt").write_text(
        render_target_profile(targets), encoding="utf-8"
    )
    metadata = {
        "profile_count": len(args.profiles),
        "profiles": [str(path.resolve()) for path in args.profiles],
        "weighted_sites": len(weights),
        "matched_site_weights": sum(hits for _, hits in weights),
        "long_target_sites": len({row.site for row in targets}),
        "site_target_pairs": len(targets),
        "long_target_hits": sum(row.hits for row in targets),
    }
    (args.output_dir / "merge_metadata.json").write_text(
        json.dumps(metadata, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    print(args.output_dir / "perf_script_sites.txt")
    print(args.output_dir / "lbr_indirect_call_site_targets.txt")
    print(args.output_dir / "merge_metadata.json")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
