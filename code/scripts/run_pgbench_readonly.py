#!/usr/bin/env python3
"""Warm PostgreSQL with read-only pgbench, then run the measured interval."""

from __future__ import annotations

import argparse
import subprocess
from dataclasses import dataclass


@dataclass(frozen=True)
class PgbenchOptions:
    pgbench: str
    host: str
    port: int
    user: str
    clients: int
    threads: int
    database: str


def build_command(options: PgbenchOptions,
                  duration: int,
                  progress: int | None = None) -> list[str]:
    command = [
        options.pgbench,
        "-h", options.host,
        "-p", str(options.port),
        "-U", options.user,
        "-S",
        "-c", str(options.clients),
        "-j", str(options.threads),
        "-T", str(duration),
    ]
    if progress is not None:
        command.extend(("-P", str(progress)))
    command.append(options.database)
    return command


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--pgbench", required=True)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=5433)
    parser.add_argument("--user", default="xobo")
    parser.add_argument("--clients", type=int, default=16)
    parser.add_argument("--threads", type=int, default=16)
    parser.add_argument("--warmup-seconds", type=int, default=60)
    parser.add_argument("--duration-seconds", type=int, default=300)
    parser.add_argument("--progress-seconds", type=int, default=1)
    parser.add_argument("--database", required=True)
    args = parser.parse_args()

    options = PgbenchOptions(
        pgbench=args.pgbench,
        host=args.host,
        port=args.port,
        user=args.user,
        clients=args.clients,
        threads=args.threads,
        database=args.database,
    )
    warmup = subprocess.run(
        build_command(options, args.warmup_seconds),
        stdout=subprocess.DEVNULL,
        check=False,
    )
    if warmup.returncode != 0:
        return warmup.returncode
    measured = subprocess.run(
        build_command(options, args.duration_seconds, args.progress_seconds),
        stderr=subprocess.STDOUT,
        check=False,
    )
    return measured.returncode


if __name__ == "__main__":
    raise SystemExit(main())
