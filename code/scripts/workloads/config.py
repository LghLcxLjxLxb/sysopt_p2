"""Load and validate a complete XOBO workload configuration."""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Any


class ConfigError(ValueError):
    """Raised when a workload configuration is incomplete or unsafe."""


_REQUIRED_STRINGS = (
    "workload_name",
    "workload.ready_cmd",
    "workload.benchmark_format",
    "binaries.server",
    "directories.tmp_data_dir",
    "directories.results_dir",
    "directories.lib",
    "commands.server_cmd",
    "commands.init_benchmark_cmd",
    "commands.run_benchmark_cmd",
)
_PLACEHOLDER_MARKERS = ("CHANGE_ME", "${", "/path/to")
_ANGLE_PLACEHOLDER = re.compile(r"<[A-Z][A-Z0-9_]*>")


def _contains_placeholder(value: str) -> bool:
    return any(marker in value for marker in _PLACEHOLDER_MARKERS) or bool(
        _ANGLE_PLACEHOLDER.search(value)
    )


def _get(config: dict[str, Any], dotted_key: str) -> Any:
    value: Any = config
    for component in dotted_key.split("."):
        if not isinstance(value, dict) or component not in value:
            raise ConfigError(f"missing required field: {dotted_key}")
        value = value[component]
    return value


def load_workload_config(path: str | Path) -> dict[str, Any]:
    config_path = Path(path).expanduser().resolve()
    if not config_path.is_file():
        raise ConfigError(f"configuration file does not exist: {config_path}")
    try:
        config = json.loads(config_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise ConfigError(f"cannot read configuration {config_path}: {error}") from error
    if not isinstance(config, dict):
        raise ConfigError("configuration root must be a JSON object")

    for dotted_key in _REQUIRED_STRINGS:
        value = _get(config, dotted_key)
        if not isinstance(value, str) or not value.strip():
            raise ConfigError(f"{dotted_key} must be a non-empty string")
        if _contains_placeholder(value):
            raise ConfigError(f"{dotted_key} contains an unedited placeholder")

    workload_name = _get(config, "workload_name")
    if re.fullmatch(r"[a-z0-9][a-z0-9_-]*", workload_name) is None:
        raise ConfigError("workload.name must use lowercase letters, digits, '_' or '-'")
    timeout = _get(config, "workload.startup_timeout_seconds")
    if not isinstance(timeout, (int, float)) or isinstance(timeout, bool) or timeout <= 0:
        raise ConfigError("workload.startup_timeout_seconds must be positive")
    artifact_parts = Path(_get(config, "directories.tmp_data_dir")).parts
    if workload_name not in artifact_parts:
        raise ConfigError("directories.tmp_data_dir must contain the workload name")
    result_parts = Path(_get(config, "directories.results_dir")).parts
    if workload_name not in result_parts:
        raise ConfigError("directories.results_dir must contain the workload name")

    # Keep the internal runner representation stable while the public XOBO
    # configuration follows task.md's top-level workload_name field.
    config.setdefault("workload", {})["name"] = workload_name

    config["_meta"] = {"path": str(config_path)}
    return config
