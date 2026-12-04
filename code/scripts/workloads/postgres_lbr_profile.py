"""Pure helpers for repeatable PostgreSQL indirect-call LBR profiles."""

from __future__ import annotations

import re
from collections import defaultdict
from dataclasses import dataclass


@dataclass(frozen=True)
class PgbenchProfileOptions:
    pgbench: str
    host: str
    port: int
    user: str
    database: str
    clients: int
    threads: int
    read_only: bool


@dataclass(frozen=True)
class ProfileStage:
    name: str
    command: list[str]


@dataclass(frozen=True)
class TargetRecord:
    site: int
    target: int
    hits: int
    rank: int


def build_pgbench_command(options: PgbenchProfileOptions,
                          duration: int) -> list[str]:
    command = [
        options.pgbench,
        "-h", options.host,
        "-p", str(options.port),
        "-U", options.user,
    ]
    if options.read_only:
        command.append("-S")
    command.extend((
        "-c", str(options.clients),
        "-j", str(options.threads),
        "-T", str(duration),
        options.database,
    ))
    return command


def build_profile_plan(options: PgbenchProfileOptions,
                       perf: str,
                       postmaster_pid: int,
                       perf_output: str,
                       warmup_seconds: int,
                       profile_seconds: int,
                       sample_period: int) -> list[ProfileStage]:
    if postmaster_pid <= 0:
        raise ValueError("postmaster PID must be positive")
    if warmup_seconds <= 0 or profile_seconds <= 0 or sample_period <= 0:
        raise ValueError("profile durations and sample period must be positive")
    perf_command = [
        perf, "record",
        "-e", "br_inst_retired.indirect:u",
        "-c", str(sample_period),
        "-j", "ind_call,u",
        "-p", str(postmaster_pid),
        "-o", perf_output,
        "--", "sleep", str(profile_seconds + 2),
    ]
    return [
        ProfileStage("warmup", build_pgbench_command(options, warmup_seconds)),
        ProfileStage("start_perf", perf_command),
        ProfileStage("profile_workload", build_pgbench_command(options, profile_seconds)),
    ]


def merge_weight_profiles(profile_texts: list[str]) -> list[tuple[int, int]]:
    totals: dict[int, int] = defaultdict(int)
    pattern = re.compile(r"^(0x[0-9a-fA-F]+)\s+(\d+)$")
    for text in profile_texts:
        for raw_line in text.splitlines():
            line = raw_line.strip()
            if not line:
                continue
            match = pattern.fullmatch(line)
            if match is None:
                raise ValueError(f"malformed weight profile line: {raw_line}")
            totals[int(match.group(1), 16)] += int(match.group(2))
    return sorted(totals.items(), key=lambda item: (-item[1], item[0]))


def merge_target_profiles(profile_texts: list[str]) -> list[TargetRecord]:
    totals: dict[int, dict[int, int]] = defaultdict(lambda: defaultdict(int))
    pattern = re.compile(
        r"^site=(0x[0-9a-fA-F]+)\s+orig=(0x[0-9a-fA-F]+)\s+"
        r"hits=(\d+)\s+rank=(\d+)$"
    )
    for text in profile_texts:
        for raw_line in text.splitlines():
            line = raw_line.strip()
            if not line or line.startswith("summary "):
                continue
            match = pattern.fullmatch(line)
            if match is None:
                raise ValueError(f"malformed target profile line: {raw_line}")
            site = int(match.group(1), 16)
            target = int(match.group(2), 16)
            totals[site][target] += int(match.group(3))

    records: list[TargetRecord] = []
    for site in sorted(totals):
        ranked = sorted(totals[site].items(), key=lambda item: (-item[1], item[0]))
        records.extend(
            TargetRecord(site=site, target=target, hits=hits, rank=rank)
            for rank, (target, hits) in enumerate(ranked, start=1)
        )
    return records


def render_weight_profile(weights: list[tuple[int, int]]) -> str:
    return "".join(f"0x{site:x} {hits}\n" for site, hits in weights)


def render_target_profile(records: list[TargetRecord]) -> str:
    body = "".join(
        f"site=0x{row.site:x} orig=0x{row.target:x} "
        f"hits={row.hits} rank={row.rank}\n"
        for row in records
    )
    sites = len({row.site for row in records})
    samples = sum(row.hits for row in records)
    return body + f"summary pairs={len(records)} sites={sites} samples={samples}\n"
