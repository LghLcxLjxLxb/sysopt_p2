#!/usr/bin/env python3
"""Generate BOLT skip rules for functions requiring runtime unwind safety."""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from scripts.workloads.bolt_eh_skip import (
    parse_bolted_map,
    parse_nm_symbols,
    parse_unwind_fdes,
    render_skip_file,
    select_exception_symbols,
    select_fde_symbols,
)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--bolted-map", required=True, type=Path)
    parser.add_argument("--base-skip", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--llvm-readobj", default="llvm-readobj", type=Path)
    parser.add_argument("--nm", default="nm", type=Path)
    parser.add_argument(
        "--all-fde",
        action="store_true",
        help="exclude every moved function covered by an unwind FDE",
    )
    args = parser.parse_args()

    for path in (args.binary, args.bolted_map, args.base_skip):
        if not path.is_file():
            parser.error(f"missing input file: {path}")

    unwind = subprocess.Popen(
        [str(args.llvm_readobj), "--unwind", str(args.binary)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    assert unwind.stdout is not None
    fdes = parse_unwind_fdes(unwind.stdout)
    _, unwind_error = unwind.communicate()
    if unwind.returncode != 0:
        raise RuntimeError(f"llvm-readobj failed: {unwind_error.strip()}")

    nm_result = subprocess.run(
        [str(args.nm), "-n", "-S", "--defined-only", str(args.binary)],
        check=True,
        capture_output=True,
        text=True,
    )
    symbols = parse_nm_symbols(nm_result.stdout.splitlines())
    entries = parse_bolted_map(args.bolted_map.read_bytes())
    selected = (select_fde_symbols if args.all_fde else select_exception_symbols)(
        fdes, symbols, entries
    )
    rendered = render_skip_file(
        args.base_skip.read_text(encoding="utf-8"),
        selected,
        source_binary=str(args.binary.resolve()),
        map_entries=len(entries),
    )

    args.output.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary = tempfile.mkstemp(
        prefix=f".{args.output.name}.", dir=args.output.parent, text=True
    )
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as stream:
            stream.write(rendered)
        os.replace(temporary, args.output)
    except BaseException:
        try:
            os.unlink(temporary)
        except FileNotFoundError:
            pass
        raise

    print(
        f"generated {args.output}: map_entries={len(entries)} "
        f"selected_functions={len(selected)} mode={'all-fde' if args.all_fde else 'personality'}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
