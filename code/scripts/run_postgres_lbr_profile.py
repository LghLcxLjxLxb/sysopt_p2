#!/usr/bin/env python3
"""Collect one PostgreSQL LBR profile with perf active before client backends."""

from __future__ import annotations

import argparse
import json
import os
import shlex
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from scripts.workloads.config import ConfigError, load_workload_config
from scripts.workloads.postgres_lbr_profile import (
    PgbenchProfileOptions,
    build_profile_plan,
)
from scripts.workloads.runner import affinity_prefix, command_without_redirection


def command_executable(config: dict, name: str, fallback: str) -> str:
    configured = str(config.get("binaries", {}).get(name, "")).strip()
    if configured:
        return configured
    server = Path(config["binaries"]["server"])
    sibling = server.with_name(fallback)
    return str(sibling) if sibling.is_file() else fallback


def wait_until_ready(command: str, server: subprocess.Popen, timeout: float) -> None:
    deadline = time.monotonic() + timeout
    argv = shlex.split(command)
    while time.monotonic() < deadline:
        if server.poll() is not None:
            raise RuntimeError(f"PostgreSQL exited during startup: {server.returncode}")
        if subprocess.run(argv, stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL, check=False).returncode == 0:
            return
        time.sleep(1)
    raise RuntimeError("PostgreSQL readiness check timed out")


def terminate_group(process: subprocess.Popen, timeout: float = 10.0) -> None:
    if process.poll() is not None:
        return
    try:
        os.killpg(process.pid, signal.SIGTERM)
        process.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        process.wait(timeout=timeout)
    except ProcessLookupError:
        pass


def backend_snapshot(psql: str, options: PgbenchProfileOptions) -> list[dict[str, str]]:
    query = (
        "select pid,backend_type,coalesce(application_name,''),coalesce(datname,'') "
        "from pg_stat_activity order by pid"
    )
    command = [
        psql, "-h", options.host, "-p", str(options.port), "-U", options.user,
        "-d", options.database, "-At", "-F", "\t", "-c", query,
    ]
    completed = subprocess.run(command, text=True, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, check=False)
    if completed.returncode != 0:
        return [{"error": completed.stdout.strip()}]
    records = []
    for line in completed.stdout.splitlines():
        fields = line.split("\t")
        if len(fields) == 4:
            records.append(dict(zip(("pid", "backend_type", "application_name", "database"), fields)))
    return records


def sampled_pid_counts(perf: str, perf_data: Path) -> dict[str, int]:
    command = [
        perf, "script", "-i", str(perf_data),
        "-F", "comm,pid,tid,time,event,ip,sym,dso,brstack",
    ]
    process = subprocess.Popen(command, text=True, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE)
    counts: dict[str, int] = {}
    assert process.stdout is not None
    for line in process.stdout:
        fields = line.split()
        if len(fields) < 6:
            continue
        key = f"{fields[0]} {fields[1]}"
        counts[key] = counts.get(key, 0) + 1
    stderr = process.communicate()[1]
    if process.returncode != 0:
        raise RuntimeError(f"perf script failed: {stderr.strip()}")
    return dict(sorted(counts.items()))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--config", required=True, type=Path)
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("--round", required=True, type=int)
    parser.add_argument("--database", required=True)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", default=5433, type=int)
    parser.add_argument("--user", default="xobo")
    parser.add_argument("--clients", default=16, type=int)
    parser.add_argument("--threads", default=16, type=int)
    parser.add_argument("--warmup-seconds", default=60, type=int)
    parser.add_argument("--profile-seconds", default=80, type=int)
    parser.add_argument("--sample-period", default=128, type=int)
    parser.add_argument("--read-only", action="store_true")
    parser.add_argument("--extractor", default=Path("build/bin/ExtractIndirectSiteWeights"), type=Path)
    args = parser.parse_args()
    if min(args.round, args.clients, args.threads, args.warmup_seconds,
           args.profile_seconds, args.sample_period) <= 0:
        parser.error("round, concurrency, durations, and sample period must be positive")

    try:
        config = load_workload_config(args.config)
    except ConfigError as error:
        parser.error(str(error))

    round_dir = args.output_dir.resolve() / f"profile_{args.round}"
    if round_dir.exists() and any(round_dir.iterdir()):
        parser.error(f"profile output already exists and is non-empty: {round_dir}")
    round_dir.mkdir(parents=True, exist_ok=True)

    source_sites = Path(config["directories"]["tmp_data_dir"]) / "indirect_call_sites_all.bin"
    if not source_sites.is_file():
        parser.error(f"static indirect-call site table is missing: {source_sites}")
    shutil.copy2(source_sites, round_dir / source_sites.name)

    pgbench = command_executable(config, "pgbench", "pgbench")
    perf = command_executable(config, "perf", "perf")
    psql = command_executable(config, "psql", "psql")
    options = PgbenchProfileOptions(
        pgbench=pgbench,
        host=args.host,
        port=args.port,
        user=args.user,
        database=args.database,
        clients=args.clients,
        threads=args.threads,
        read_only=args.read_only,
    )

    perf_data = round_dir / "lbr_icall_perf.data"
    started = time.time()
    metadata: dict = {
        "round": args.round,
        "config": str(args.config.resolve()),
        "database": args.database,
        "read_only": args.read_only,
        "clients": args.clients,
        "threads": args.threads,
        "warmup_seconds": args.warmup_seconds,
        "profile_seconds": args.profile_seconds,
        "sample_period": args.sample_period,
        "started_unix": started,
    }

    server_command = affinity_prefix(config) + command_without_redirection(
        config["commands"]["server_cmd"]
    )
    server_log_path = round_dir / "postgres.log"
    benchmark_log_path = round_dir / "pgbench_profile.txt"
    warmup_log_path = round_dir / "pgbench_warmup.txt"
    server = None
    perf_process = None
    status = 1
    try:
        with server_log_path.open("w", encoding="utf-8") as server_log:
            server = subprocess.Popen(server_command, stdout=server_log,
                                      stderr=subprocess.STDOUT, start_new_session=True)
            wait_until_ready(config["workload"]["ready_cmd"], server,
                             float(config["workload"]["startup_timeout_seconds"]))
            plan = build_profile_plan(
                options, perf, server.pid, str(perf_data), args.warmup_seconds,
                args.profile_seconds, args.sample_period,
            )
            metadata["postmaster_pid"] = server.pid
            metadata["commands"] = [stage.command for stage in plan]

            with warmup_log_path.open("w", encoding="utf-8") as warmup_log:
                warmup = subprocess.run(plan[0].command, stdout=warmup_log,
                                        stderr=subprocess.STDOUT, check=False)
            if warmup.returncode != 0:
                raise RuntimeError(f"pgbench warmup failed: {warmup.returncode}")

            perf_process = subprocess.Popen(plan[1].command, stdout=subprocess.DEVNULL,
                                            stderr=subprocess.PIPE, text=True,
                                            start_new_session=True)
            time.sleep(1)
            if perf_process.poll() is not None:
                stderr = perf_process.communicate()[1]
                raise RuntimeError(f"perf exited before workload start: {stderr.strip()}")

            with benchmark_log_path.open("w", encoding="utf-8") as benchmark_log:
                workload = subprocess.Popen(plan[2].command, stdout=benchmark_log,
                                            stderr=subprocess.STDOUT)
                time.sleep(1)
                metadata["backend_snapshot"] = backend_snapshot(psql, options)
                workload_status = workload.wait()
            if workload_status != 0:
                raise RuntimeError(f"profile pgbench failed: {workload_status}")

            perf_stderr = perf_process.communicate()[1]
            if perf_process.returncode != 0:
                raise RuntimeError(f"perf record failed: {perf_stderr.strip()}")
            (round_dir / "perf_record.log").write_text(perf_stderr, encoding="utf-8")

            profile_config = json.loads(args.config.read_text(encoding="utf-8"))
            profile_config["directories"]["tmp_data_dir"] = str(round_dir) + "/"
            profile_config["directories"]["results_dir"] = str(round_dir) + "/"
            profile_config_path = round_dir / "profile_config.json"
            profile_config_path.write_text(
                json.dumps(profile_config, indent=2, sort_keys=True) + "\n", encoding="utf-8"
            )
            environment = os.environ.copy()
            environment["XOBO_CONFIG"] = str(profile_config_path)
            extractor = subprocess.run(
                [str(args.extractor.resolve())], env=environment, text=True,
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False,
            )
            (round_dir / "extractor.log").write_text(extractor.stdout, encoding="utf-8")
            if extractor.returncode != 0:
                raise RuntimeError(f"profile extraction failed: {extractor.returncode}")

            metadata["sampled_processes"] = sampled_pid_counts(perf, perf_data)
            status = 0
    finally:
        if perf_process is not None and perf_process.poll() is None:
            terminate_group(perf_process)
        if server is not None:
            terminate_group(server)
        metadata["finished_unix"] = time.time()
        metadata["exit_status"] = status
        (round_dir / "profile_metadata.json").write_text(
            json.dumps(metadata, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )

    print(round_dir)
    return status


if __name__ == "__main__":
    raise SystemExit(main())
