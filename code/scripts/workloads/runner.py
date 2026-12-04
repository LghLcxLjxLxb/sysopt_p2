"""Run and archive one BASE or XOBO workload experiment."""

from __future__ import annotations

import hashlib
import json
import os
import shlex
import shutil
import signal
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any


_XOBO_ARTIFACTS = (
    "bolted_func_map.bin",
    "bolted_functions.bin",
    "code_intervals.bin",
    "indirect_call_sites_all.bin",
    "lbr_indirect_call_site_targets.txt",
    "perf_script_sites.txt",
    "server.bolted",
)
_EXPERIMENTAL_ENV = (
    "XOBO_ICALL_SELECTION",
    "XOBO_ICALL_DIRECT_ONLY",
    "XOBO_ICALL_HOT_FIRST",
    "XOBO_ICALL_FAST_MAP_CAP_LOG2",
    "XOBO_ICALL_SITE_CACHE",
    "XOBO_ICALL_TARGET_PROFILED_ONLY",
    "XOBO_ICALL_SITE_CACHE_TOPN",
    "XOBO_ICALL_SHORT_ONLY",
    "XOBO_ICALL_AGGRESSIVE_SHORT",
    "XOBO_ICALL_GUARDED_NOP_ISLAND",
    "XOBO_ICALL_EXCLUDE_TRAMPOLINE_MAP",
    "XOBO_ICALL_SHORT_LIMIT",
    "XOBO_ICALL_LONG_LIMIT",
    "XOBO_ICALL_LIMIT",
    "XOBO_ICALL_SKIP_SITE",
    "XOBO_ICALL_TARGET_PROFILE",
    "XOBO_ICALL_NO_REMAP",
    "XOBO_ICALL_HOT_INLINE",
    "XOBO_ICALL_DIRECT_REL32",
    "XOBO_ICALL_OMIT_ENDBR",
)


@dataclass(frozen=True)
class ExperimentPaths:
    benchmark: Path
    server_log: Path
    metadata: Path

    @classmethod
    def create(cls, results_dir: Path, workload: str, mode: str, run: int):
        stem = f"{workload}_{mode}_run{run}"
        return cls(
            benchmark=results_dir / f"benchmark_{stem}.txt",
            server_log=results_dir / f"server_{stem}.log",
            metadata=results_dir / f"metadata_{stem}.json",
        )


def affinity_prefix(config: dict[str, Any]) -> list[str]:
    binaries = config.get("binaries", {})
    generals = config.get("generals", {})
    prefix: list[str] = []
    bind_numa = str(generals.get("bind_numa", "")).strip()
    bind_core = str(generals.get("bind_core", "")).strip()
    if bind_numa:
        prefix.extend([str(binaries.get("numactl", "numactl")), *shlex.split(bind_numa)])
    if bind_core:
        prefix.extend([str(binaries.get("taskset", "taskset")), "-c", bind_core])
    return prefix


def command_without_redirection(command: str) -> list[str]:
    """Tokenize the subset of redirection syntax supported by Runtime.cpp.

    The runner already captures stdout/stderr in its per-run server log, so a
    configured ``> path 2>&1`` suffix must not be passed as literal argv.
    """
    tokens = shlex.split(command)
    if ">" not in tokens:
        return tokens
    redirect = tokens.index(">")
    if redirect + 1 >= len(tokens):
        raise ValueError("server command has '>' without an output path")
    remainder = tokens[redirect + 2:]
    if remainder == ["2>&1"]:
        remainder = []
    if remainder:
        raise ValueError("unsupported tokens after server output redirection")
    return tokens[:redirect]


def build_xobo_environment(config_path: Path, topk: int) -> dict[str, str]:
    return {
        "XOBO_CONFIG": str(config_path),
        "XOBO_REUSE_BOLT": "1",
        "XOBO_ICALL_TOPK": str(topk),
    }


def metadata_optimization_settings(mode: str, topk: int) -> dict[str, str]:
    if mode != "xobo":
        return {}
    return {
        "XOBO_REUSE_BOLT": "1",
        "XOBO_ICALL_TOPK": str(topk),
    }


def _missing_executable(command: str) -> str | None:
    try:
        executable = shlex.split(command)[0]
    except (ValueError, IndexError):
        return command or "<empty command>"
    if "/" in executable:
        path = Path(executable).expanduser()
        return None if path.is_file() and os.access(path, os.X_OK) else executable
    return None if shutil.which(executable) else executable


def validate_dependencies(config: dict[str, Any], mode: str, tracer: Path) -> list[str]:
    errors: list[str] = []
    commands = config["commands"]
    workload = config["workload"]
    for label, command in (
        ("server", commands["server_cmd"]),
        ("benchmark", commands["run_benchmark_cmd"]),
        ("readiness", workload["ready_cmd"]),
    ):
        missing = _missing_executable(command)
        if missing:
            errors.append(f"{label} executable not found: {missing}")
    for executable_key, argument_key in (("numactl", "bind_numa"), ("taskset", "bind_core")):
        if str(config.get("generals", {}).get(argument_key, "")).strip():
            missing = _missing_executable(str(config.get("binaries", {}).get(executable_key, "")))
            if missing:
                errors.append(f"affinity executable not found: {missing}")
    if mode == "xobo":
        if not tracer.is_file() or not os.access(tracer, os.X_OK):
            errors.append(f"Tracer is not executable: {tracer}")
        artifact_dir = Path(config["directories"]["tmp_data_dir"])
        for name in _XOBO_ARTIFACTS:
            if not (artifact_dir / name).is_file():
                errors.append(f"missing XOBO artifact: {artifact_dir / name}")
    return errors


def _terminate_process_group(process: subprocess.Popen[Any], timeout: float = 10.0) -> None:
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    try:
        process.wait(timeout=timeout)
        return
    except subprocess.TimeoutExpired:
        pass
    try:
        os.killpg(process.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    process.wait(timeout=timeout)


def _wait_until_ready(config: dict[str, Any], server: subprocess.Popen[Any]) -> None:
    deadline = time.monotonic() + float(config["workload"]["startup_timeout_seconds"])
    ready_command = shlex.split(config["workload"]["ready_cmd"])
    while time.monotonic() < deadline:
        if server.poll() is not None:
            raise RuntimeError(f"server exited during startup with status {server.returncode}")
        ready = subprocess.run(ready_command,
                               stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL,
                               check=False)
        if ready.returncode == 0:
            return
        time.sleep(1)
    raise RuntimeError("server readiness check timed out")


def _server_version(server_binary: str) -> str | None:
    completed = subprocess.run([server_binary, "--version"],
                               text=True,
                               stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT,
                               check=False)
    text = completed.stdout.strip()
    return text.splitlines()[0] if text else None


def _write_metadata(paths: ExperimentPaths,
                    config: dict[str, Any],
                    mode: str,
                    run: int,
                    topk: int,
                    commands: list[list[str]],
                    started_at: float,
                    exit_status: int) -> None:
    config_path = Path(config["_meta"]["path"])
    payload = {
        "workload": config["workload"]["name"],
        "mode": mode,
        "run": run,
        "optimization_environment": metadata_optimization_settings(mode, topk),
        "started_unix": started_at,
        "finished_unix": time.time(),
        "exit_status": exit_status,
        "server_version": _server_version(config["binaries"]["server"]),
        "config_path": str(config_path),
        "config_sha256": hashlib.sha256(config_path.read_bytes()).hexdigest(),
        "commands": commands,
        "artifact_dir": config["directories"]["tmp_data_dir"],
        "benchmark_output": str(paths.benchmark),
        "server_log": str(paths.server_log),
    }
    paths.metadata.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n",
                              encoding="utf-8")


def run_experiment(config: dict[str, Any],
                   mode: str,
                   run: int,
                   results_dir: Path,
                   tracer: Path,
                   topk: int = 1000) -> ExperimentPaths:
    results_dir.mkdir(parents=True, exist_ok=True)
    paths = ExperimentPaths.create(results_dir,
                                   config["workload"]["name"],
                                   mode,
                                   run)
    started_at = time.time()
    commands: list[list[str]] = []
    exit_status = 1

    if mode == "base":
        server_command = affinity_prefix(config) + command_without_redirection(
            config["commands"]["server_cmd"]
        )
        benchmark_command = shlex.split(config["commands"]["run_benchmark_cmd"])
        commands.extend((server_command, benchmark_command))
        with paths.server_log.open("w", encoding="utf-8") as server_log:
            server = subprocess.Popen(server_command,
                                      stdout=server_log,
                                      stderr=subprocess.STDOUT,
                                      start_new_session=True)
            try:
                _wait_until_ready(config, server)
                init_command = shlex.split(config["commands"]["init_benchmark_cmd"])
                commands.append(init_command)
                initialized = subprocess.run(init_command, check=False,
                                             stdout=server_log, stderr=subprocess.STDOUT)
                if initialized.returncode != 0:
                    raise RuntimeError(
                        f"benchmark initialization exited with status {initialized.returncode}"
                    )
                with paths.benchmark.open("w", encoding="utf-8") as benchmark:
                    completed = subprocess.run(benchmark_command,
                                               text=True,
                                               stdout=benchmark,
                                               stderr=subprocess.STDOUT,
                                               check=False)
                exit_status = completed.returncode
            finally:
                _terminate_process_group(server)
    elif mode == "xobo":
        tracer = tracer.resolve()
        command = [str(tracer)]
        commands.append(command)
        environment = os.environ.copy()
        for name in _EXPERIMENTAL_ENV:
            environment.pop(name, None)
        environment.update(build_xobo_environment(Path(config["_meta"]["path"]), topk))
        with paths.server_log.open("w", encoding="utf-8") as server_log:
            process = subprocess.Popen(command,
                                       cwd=tracer.parent,
                                       env=environment,
                                       stdout=server_log,
                                       stderr=subprocess.STDOUT,
                                       start_new_session=True)
            try:
                exit_status = process.wait()
            finally:
                _terminate_process_group(process)
        generated_benchmark = Path(config["directories"]["results_dir"]) / "benchmark_output.txt"
        if generated_benchmark.is_file():
            shutil.copy2(generated_benchmark, paths.benchmark)
        elif exit_status == 0:
            raise RuntimeError(f"Tracer succeeded but did not create {generated_benchmark}")
    else:
        raise ValueError(f"unsupported mode: {mode}")

    _write_metadata(paths, config, mode, run, topk, commands, started_at, exit_status)
    if exit_status != 0:
        raise RuntimeError(f"{mode} experiment exited with status {exit_status}")
    return paths
