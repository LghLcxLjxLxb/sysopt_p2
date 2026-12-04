"""Generate conservative BOLT skip rules from ELF unwind metadata."""

from __future__ import annotations

import bisect
import re
import struct
from dataclasses import dataclass
from typing import Iterable, Sequence


@dataclass(frozen=True)
class FdeRange:
    start: int
    size: int
    augmentation: str


@dataclass(frozen=True)
class SymbolRange:
    start: int
    size: int
    name: str


def parse_unwind_fdes(lines: Iterable[str]) -> list[FdeRange]:
    """Parse llvm-readobj --unwind output into FDE address ranges."""
    augmentation = ""
    waiting_for_augmentation = False
    pending_start: int | None = None
    ranges: list[FdeRange] = []

    for line in lines:
        if "CIE length=" in line:
            augmentation = ""
            waiting_for_augmentation = True
            continue
        if waiting_for_augmentation:
            match = re.search(r"augmentation:\s*(\S*)", line)
            if match:
                augmentation = match.group(1)
                waiting_for_augmentation = False
                continue
        match = re.search(r"initial_location:\s*0x([0-9a-fA-F]+)", line)
        if match:
            pending_start = int(match.group(1), 16)
            continue
        match = re.search(r"address_range:\s*0x([0-9a-fA-F]+)", line)
        if match and pending_start is not None:
            ranges.append(FdeRange(
                start=pending_start,
                size=int(match.group(1), 16),
                augmentation=augmentation,
            ))
            pending_start = None

    return ranges


def parse_nm_symbols(lines: Iterable[str]) -> list[SymbolRange]:
    """Parse nm -n -S --defined-only output without demangling names."""
    symbols: list[SymbolRange] = []
    for raw in lines:
        fields = raw.strip().split(maxsplit=3)
        if len(fields) != 4 or fields[2] not in "TtWw":
            continue
        try:
            start = int(fields[0], 16)
            size = int(fields[1], 16)
        except ValueError:
            continue
        if size <= 0:
            continue
        symbols.append(SymbolRange(start=start, size=size, name=fields[3]))
    return sorted(symbols, key=lambda symbol: (symbol.start, symbol.size, symbol.name))


def parse_bolted_map(data: bytes) -> list[int]:
    """Return original function entries from bolted_func_map.bin."""
    if len(data) < 8:
        raise ValueError("truncated bolted function map header")
    count = struct.unpack_from("<Q", data, 0)[0]
    expected = 8 + count * 16
    if len(data) < expected:
        raise ValueError(
            f"truncated bolted function map: expected {expected} bytes, got {len(data)}"
        )
    return [struct.unpack_from("<Q", data, 8 + index * 16)[0]
            for index in range(count)]


def _containing_index(starts: Sequence[int], address: int) -> int:
    return bisect.bisect_right(starts, address) - 1


def select_exception_symbols(fdes: Sequence[FdeRange],
                             symbols: Sequence[SymbolRange],
                             bolted_original_entries: Sequence[int]) -> list[str]:
    """Select current BOLT functions covered by personality-bearing FDEs."""
    sorted_fdes = sorted(fdes, key=lambda fde: (fde.start, fde.size))
    fde_starts = [fde.start for fde in sorted_fdes]
    sorted_symbols = sorted(symbols, key=lambda symbol: (symbol.start, symbol.size))
    symbol_starts = [symbol.start for symbol in sorted_symbols]
    selected: set[str] = set()

    for entry in bolted_original_entries:
        fde_index = _containing_index(fde_starts, entry)
        if fde_index < 0:
            continue
        fde = sorted_fdes[fde_index]
        if not (fde.start <= entry < fde.start + fde.size):
            continue
        if "P" not in fde.augmentation:
            continue

        symbol_index = _containing_index(symbol_starts, entry)
        if symbol_index < 0:
            continue
        symbol = sorted_symbols[symbol_index]
        if symbol.start <= entry < symbol.start + symbol.size:
            selected.add(symbol.name)

    return sorted(selected)


def select_fde_symbols(fdes: Sequence[FdeRange],
                       symbols: Sequence[SymbolRange],
                       bolted_original_entries: Sequence[int]) -> list[str]:
    """Select every current BOLT function covered by an unwind FDE.

    Runtime code replacement does not register relocated unwind metadata.
    A conservative safety mode therefore excludes all moved functions with an
    FDE, not only functions whose CIE carries a personality routine.
    """
    sorted_fdes = sorted(fdes, key=lambda fde: (fde.start, fde.size))
    fde_starts = [fde.start for fde in sorted_fdes]
    sorted_symbols = sorted(symbols, key=lambda symbol: (symbol.start, symbol.size))
    symbol_starts = [symbol.start for symbol in sorted_symbols]
    selected: set[str] = set()

    for entry in bolted_original_entries:
        fde_index = _containing_index(fde_starts, entry)
        if fde_index < 0:
            continue
        fde = sorted_fdes[fde_index]
        if not (fde.start <= entry < fde.start + fde.size):
            continue
        symbol_index = _containing_index(symbol_starts, entry)
        if symbol_index < 0:
            continue
        symbol = sorted_symbols[symbol_index]
        if symbol.start <= entry < symbol.start + symbol.size:
            selected.add(symbol.name)

    return sorted(selected)


def render_skip_file(base_rules: str,
                     symbols: Sequence[str],
                     *,
                     source_binary: str,
                     map_entries: int) -> str:
    """Append deterministic, exact regexes to an existing skip file."""
    prefix = base_rules.rstrip()
    lines = [prefix, ""] if prefix else []
    lines.extend([
        "# Automatically generated BOLT EH-risk exclusions.",
        (f"# source_binary={source_binary} map_entries={map_entries} "
         f"selected={len(symbols)}"),
    ])
    lines.extend(f"^{re.escape(symbol)}$" for symbol in sorted(set(symbols)))
    return "\n".join(lines) + "\n"
